#include "storage.h"

#include <ctype.h>
#include <dirent.h>
#include <mbedtls/sha256.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "driver/spi_common.h"
#include "driver/spi_master.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdmmc_cmd.h"

#include "bs_log.h"

#define BS_SD_PIN_CS 12
#define BS_SD_PIN_MOSI 14
#define BS_SD_PIN_CLK 40
#define BS_SD_PIN_MISO 39
#define BS_SD_HOST SPI3_HOST
#define BS_HASH_PROGRESS_MIN_STEP_BYTES (32U * 1024U)
#define BS_HASH_PROGRESS_MIN_INTERVAL_TICKS pdMS_TO_TICKS(100)

typedef struct {
    QueueHandle_t app_queue;
    QueueHandle_t hash_queue;
    TaskHandle_t hash_task;
    SemaphoreHandle_t hash_idle_signal;
    sdmmc_card_t *card;
    bool mounted;
    volatile uint32_t hash_generation;
    char mount_point[32];
    uint8_t hash_buffer[4096];
    bs_file_info_t *cached_entries;
    size_t cached_entry_count;
    size_t cached_entry_capacity;
    char cached_dir[BS_MAX_PATH_LEN];
    bool cache_valid;
} bs_storage_ctx_t;

typedef struct {
    char path[BS_MAX_PATH_LEN];
    uint32_t generation;
} bs_hash_request_t;

static bs_storage_ctx_t s_ctx;

static void post_app_event(const bs_app_event_t *event, const char *event_name)
{
    if (event == NULL || s_ctx.app_queue == NULL) {
        return;
    }

    if (xQueueSend(s_ctx.app_queue, event, portMAX_DELAY) != pdTRUE) {
        BS_LOGW("STORAGE", "dropped app event %s", event_name);
    }
}

static bool name_is_hidden(const char *name)
{
    return name != NULL && name[0] == '.';
}

static bool name_has_bin_extension(const char *name)
{
    if (name == NULL) {
        return false;
    }

    size_t name_len = strlen(name);
    if (name_len < 4) {
        return false;
    }

    const char *ext = name + name_len - 4;
    return ext[0] == '.' && tolower((unsigned char)ext[1]) == 'b' && tolower((unsigned char)ext[2]) == 'i' &&
           tolower((unsigned char)ext[3]) == 'n';
}

static bool should_list_browser_entry(const char *name, bool is_dir)
{
    if (name_is_hidden(name)) {
        return false;
    }

    return is_dir || name_has_bin_extension(name);
}

static bool path_is_within_mount_point(const char *path)
{
    if (path == NULL || s_ctx.mount_point[0] == '\0') {
        return false;
    }

    const size_t mount_len = strlen(s_ctx.mount_point);
    if (strncmp(path, s_ctx.mount_point, mount_len) != 0) {
        return false;
    }

    if (path[mount_len] != '\0' && path[mount_len] != '/') {
        return false;
    }

    const char *cursor = path + mount_len;
    while (*cursor != '\0') {
        while (*cursor == '/') {
            cursor++;
        }
        if (*cursor == '\0') {
            break;
        }

        const char *segment = cursor;
        while (*cursor != '\0' && *cursor != '/') {
            cursor++;
        }

        const size_t segment_len = (size_t)(cursor - segment);
        if ((segment_len == 1 && segment[0] == '.') ||
            (segment_len == 2 && segment[0] == '.' && segment[1] == '.')) {
            return false;
        }
    }

    return true;
}

static int compare_names_case_insensitive(const char *left, const char *right)
{
    if (left == NULL || right == NULL) {
        return 0;
    }

    while (*left != '\0' && *right != '\0') {
        const int left_char = tolower((unsigned char)*left);
        const int right_char = tolower((unsigned char)*right);
        if (left_char != right_char) {
            return left_char - right_char;
        }

        left++;
        right++;
    }

    if (*left == '\0' && *right == '\0') {
        return 0;
    }

    return *left == '\0' ? -1 : 1;
}

static int compare_browser_entries(const void *left, const void *right)
{
    const bs_file_info_t *left_entry = (const bs_file_info_t *)left;
    const bs_file_info_t *right_entry = (const bs_file_info_t *)right;
    if (left_entry == NULL || right_entry == NULL) {
        return 0;
    }

    if (left_entry->is_dir != right_entry->is_dir) {
        return left_entry->is_dir ? -1 : 1;
    }

    const int name_cmp = compare_names_case_insensitive(left_entry->name, right_entry->name);
    if (name_cmp != 0) {
        return name_cmp;
    }

    return strcmp(left_entry->name, right_entry->name);
}

static bool build_entry_path(const char *dir_path, const char *entry_name, char *out_path, size_t out_path_size)
{
    if (dir_path == NULL || entry_name == NULL || out_path == NULL || out_path_size == 0) {
        return false;
    }

    const char *separator = (dir_path[0] != '\0' && dir_path[strlen(dir_path) - 1] != '/') ? "/" : "";
    int written = snprintf(out_path, out_path_size, "%s%s%s", dir_path, separator, entry_name);
    return written >= 0 && (size_t)written < out_path_size;
}

static bool should_show_parent_entry(const char *dir_path)
{
    return dir_path != NULL && strcmp(dir_path, s_ctx.mount_point) != 0;
}

static void invalidate_dir_cache(void)
{
    s_ctx.cached_entry_count = 0;
    s_ctx.cached_dir[0] = '\0';
    s_ctx.cache_valid = false;
}

static void free_dir_cache(void)
{
    free(s_ctx.cached_entries);
    s_ctx.cached_entries = NULL;
    s_ctx.cached_entry_capacity = 0;
    invalidate_dir_cache();
}

static bool dir_cache_matches(const char *dir_path)
{
    return dir_path != NULL && s_ctx.cache_valid && strcmp(s_ctx.cached_dir, dir_path) == 0;
}

static esp_err_t ensure_cached_entry_capacity(size_t needed)
{
    if (needed <= s_ctx.cached_entry_capacity) {
        return ESP_OK;
    }

    size_t new_capacity = s_ctx.cached_entry_capacity == 0 ? 16U : s_ctx.cached_entry_capacity;
    while (new_capacity < needed) {
        new_capacity *= 2U;
    }

    bs_file_info_t *resized_entries = realloc(s_ctx.cached_entries, new_capacity * sizeof(*resized_entries));
    if (resized_entries == NULL) {
        return ESP_ERR_NO_MEM;
    }

    s_ctx.cached_entries = resized_entries;
    s_ctx.cached_entry_capacity = new_capacity;
    return ESP_OK;
}

static esp_err_t rebuild_dir_cache(const char *dir_path)
{
    if (dir_path == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    DIR *dir = opendir(dir_path);
    if (dir == NULL) {
        invalidate_dir_cache();
        return ESP_FAIL;
    }

    invalidate_dir_cache();

    struct dirent *entry = NULL;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }

        char entry_path[BS_MAX_PATH_LEN] = {0};
        if (!build_entry_path(dir_path, entry->d_name, entry_path, sizeof(entry_path))) {
            continue;
        }

        bs_file_info_t item = {0};
        if (bs_storage_stat_path(entry_path, &item) != ESP_OK) {
            continue;
        }

        if (!should_list_browser_entry(item.name, item.is_dir)) {
            continue;
        }

        esp_err_t ret = ensure_cached_entry_capacity(s_ctx.cached_entry_count + 1U);
        if (ret != ESP_OK) {
            closedir(dir);
            invalidate_dir_cache();
            return ret;
        }

        s_ctx.cached_entries[s_ctx.cached_entry_count++] = item;
    }

    closedir(dir);

    if (s_ctx.cached_entry_count > 1) {
        qsort(s_ctx.cached_entries, s_ctx.cached_entry_count, sizeof(*s_ctx.cached_entries), compare_browser_entries);
    }

    int written = snprintf(s_ctx.cached_dir, sizeof(s_ctx.cached_dir), "%s", dir_path);
    if (written < 0 || (size_t)written >= sizeof(s_ctx.cached_dir)) {
        invalidate_dir_cache();
        return ESP_ERR_INVALID_SIZE;
    }

    s_ctx.cache_valid = true;
    return ESP_OK;
}

static bool build_parent_path(const char *dir_path, char *out_path, size_t out_path_size)
{
    if (!should_show_parent_entry(dir_path) || out_path == NULL || out_path_size == 0) {
        return false;
    }

    int written = snprintf(out_path, out_path_size, "%s", dir_path);
    if (written < 0 || (size_t)written >= out_path_size) {
        return false;
    }

    char *last_slash = strrchr(out_path, '/');
    if (last_slash == NULL || (size_t)(last_slash - out_path) < strlen(s_ctx.mount_point)) {
        written = snprintf(out_path, out_path_size, "%s", s_ctx.mount_point);
        return written >= 0 && (size_t)written < out_path_size;
    }

    *last_slash = '\0';
    return true;
}

static bool populate_parent_entry(const char *dir_path, bs_file_info_t *out_entry)
{
    if (out_entry == NULL) {
        return false;
    }

    char parent_path[BS_MAX_PATH_LEN] = {0};
    if (!build_parent_path(dir_path, parent_path, sizeof(parent_path))) {
        return false;
    }

    memset(out_entry, 0, sizeof(*out_entry));
    snprintf(out_entry->name, sizeof(out_entry->name), "..");
    snprintf(out_entry->path, sizeof(out_entry->path), "%s", parent_path);
    out_entry->is_dir = true;
    return true;
}

static void post_hash_progress(const char *path, size_t done, size_t total)
{
    bs_app_event_t event = {0};
    event.type = BS_APP_EVENT_HASH_PROGRESS;
    snprintf(event.data.hash_progress.path, sizeof(event.data.hash_progress.path), "%s", path);
    event.data.hash_progress.bytes_done = done;
    event.data.hash_progress.bytes_total = total;
    post_app_event(&event, "hash_progress");
}

static void post_hash_done(const char *path, const char *digest)
{
    bs_app_event_t event = {0};
    event.type = BS_APP_EVENT_HASH_DONE;
    snprintf(event.data.hash_done.path, sizeof(event.data.hash_done.path), "%s", path);
    snprintf(event.data.hash_done.digest, sizeof(event.data.hash_done.digest), "%s", digest);
    post_app_event(&event, "hash_done");
}

static void post_hash_failed(const char *path, bs_error_t error)
{
    bs_app_event_t event = {0};
    event.type = BS_APP_EVENT_HASH_FAILED;
    snprintf(event.data.hash_failed.path, sizeof(event.data.hash_failed.path), "%s", path);
    event.data.hash_failed.error = error;
    post_app_event(&event, "hash_failed");
}

static void hash_task(void *arg)
{
    (void)arg;

    while (true) {
        bs_hash_request_t request;
        if (xQueueReceive(s_ctx.hash_queue, &request, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        if (s_ctx.hash_idle_signal == NULL || xSemaphoreTake(s_ctx.hash_idle_signal, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        if (!s_ctx.mounted || request.generation != s_ctx.hash_generation) {
            xSemaphoreGive(s_ctx.hash_idle_signal);
            continue;
        }

        FILE *file = fopen(request.path, "rb");
        if (file == NULL) {
            xSemaphoreGive(s_ctx.hash_idle_signal);
            post_hash_failed(request.path, BS_ERROR_FILE_NOT_FOUND);
            continue;
        }

        struct stat st = {0};
        if (stat(request.path, &st) != 0) {
            fclose(file);
            xSemaphoreGive(s_ctx.hash_idle_signal);
            post_hash_failed(request.path, BS_ERROR_FILE_NOT_FOUND);
            continue;
        }

        BS_LOGI("STORAGE", "hashing %s", request.path);

        mbedtls_sha256_context ctx;
        mbedtls_sha256_init(&ctx);
        mbedtls_sha256_starts(&ctx, 0);

        size_t total_done = 0;
        size_t last_reported_done = 0;
        TickType_t last_reported_tick = xTaskGetTickCount();
        while (!feof(file)) {
            size_t count = fread(s_ctx.hash_buffer, 1, sizeof(s_ctx.hash_buffer), file);
            if (count > 0) {
                mbedtls_sha256_update(&ctx, s_ctx.hash_buffer, count);
                total_done += count;

                TickType_t now = xTaskGetTickCount();
                if (total_done == (size_t)st.st_size || (total_done - last_reported_done) >= BS_HASH_PROGRESS_MIN_STEP_BYTES ||
                    (now - last_reported_tick) >= BS_HASH_PROGRESS_MIN_INTERVAL_TICKS) {
                    post_hash_progress(request.path, total_done, (size_t)st.st_size);
                    last_reported_done = total_done;
                    last_reported_tick = now;
                }
            }

            if (ferror(file) != 0) {
                fclose(file);
                mbedtls_sha256_free(&ctx);
                xSemaphoreGive(s_ctx.hash_idle_signal);
                post_hash_failed(request.path, BS_ERROR_HASH_FAILED);
                goto next_request;
            }

            if (request.generation != s_ctx.hash_generation) {
                fclose(file);
                mbedtls_sha256_free(&ctx);
                xSemaphoreGive(s_ctx.hash_idle_signal);
                goto next_request;
            }

            vTaskDelay(pdMS_TO_TICKS(5));
        }

        unsigned char digest[32];
        mbedtls_sha256_finish(&ctx, digest);
        mbedtls_sha256_free(&ctx);
        fclose(file);

        char digest_hex[BS_HASH_HEX_LEN];
        for (size_t i = 0; i < sizeof(digest); ++i) {
            snprintf(&digest_hex[i * 2], 3, "%02x", digest[i]);
        }
        digest_hex[BS_HASH_HEX_LEN - 1] = '\0';
        xSemaphoreGive(s_ctx.hash_idle_signal);
        post_hash_done(request.path, digest_hex);

    next_request:
        continue;
    }
}

esp_err_t bs_storage_init(QueueHandle_t app_queue, const char *mount_point)
{
    if (app_queue == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(&s_ctx, 0, sizeof(s_ctx));
    s_ctx.app_queue = app_queue;
    snprintf(s_ctx.mount_point, sizeof(s_ctx.mount_point), "%s", mount_point != NULL ? mount_point : "/sdcard");

    s_ctx.hash_queue = xQueueCreate(1, sizeof(bs_hash_request_t));
    if (s_ctx.hash_queue == NULL) {
        return ESP_ERR_NO_MEM;
    }

    s_ctx.hash_idle_signal = xSemaphoreCreateBinary();
    if (s_ctx.hash_idle_signal == NULL) {
        vQueueDelete(s_ctx.hash_queue);
        s_ctx.hash_queue = NULL;
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreGive(s_ctx.hash_idle_signal);

    if (xTaskCreate(hash_task, "bs_hash", 8192, NULL, 4, &s_ctx.hash_task) != pdPASS) {
        vQueueDelete(s_ctx.hash_queue);
        vSemaphoreDelete(s_ctx.hash_idle_signal);
        s_ctx.hash_queue = NULL;
        s_ctx.hash_idle_signal = NULL;
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}

esp_err_t bs_storage_mount(void)
{
    if (s_ctx.mounted) {
        return ESP_OK;
    }

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = BS_SD_HOST;

    spi_bus_config_t bus_cfg = {
        .mosi_io_num = BS_SD_PIN_MOSI,
        .miso_io_num = BS_SD_PIN_MISO,
        .sclk_io_num = BS_SD_PIN_CLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = 4096,
    };

    esp_err_t ret = spi_bus_initialize(host.slot, &bus_cfg, SPI_DMA_CH_AUTO);
    if (ret != ESP_OK) {
        BS_LOGE("STORAGE", "spi bus init failed: %s", esp_err_to_name(ret));
        return ret;
    }

    sdspi_device_config_t slot_config = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot_config.gpio_cs = BS_SD_PIN_CS;
    slot_config.host_id = host.slot;

    esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .max_files = 6,
        .allocation_unit_size = 16 * 1024,
    };

    ret = esp_vfs_fat_sdspi_mount(s_ctx.mount_point, &host, &slot_config, &mount_config, &s_ctx.card);
    if (ret != ESP_OK) {
        spi_bus_free(host.slot);
        BS_LOGW("STORAGE", "sd mount failed: %s", esp_err_to_name(ret));
        return ret;
    }

    s_ctx.mounted = true;
    BS_LOGI("STORAGE", "mounted SD at %s", s_ctx.mount_point);
    return ESP_OK;
}

void bs_storage_unmount(void)
{
    if (!s_ctx.mounted) {
        return;
    }

    s_ctx.hash_generation++;
    s_ctx.mounted = false;
    if (s_ctx.hash_idle_signal != NULL && xSemaphoreTake(s_ctx.hash_idle_signal, portMAX_DELAY) == pdTRUE) {
        xSemaphoreGive(s_ctx.hash_idle_signal);
    }

    esp_vfs_fat_sdcard_unmount(s_ctx.mount_point, s_ctx.card);
    spi_bus_free(BS_SD_HOST);
    s_ctx.card = NULL;
    free_dir_cache();
    BS_LOGI("STORAGE", "sd unmounted");
}

bool bs_storage_is_mounted(void)
{
    return s_ctx.mounted;
}

const char *bs_storage_mount_point(void)
{
    return s_ctx.mount_point;
}

esp_err_t bs_storage_stat_path(const char *path, bs_file_info_t *out_info)
{
    if (!s_ctx.mounted) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!path_is_within_mount_point(path)) {
        return ESP_ERR_NOT_FOUND;
    }

    struct stat st = {0};
    if (stat(path, &st) != 0) {
        return ESP_ERR_NOT_FOUND;
    }

    if (out_info != NULL) {
        memset(out_info, 0, sizeof(*out_info));
        snprintf(out_info->path, sizeof(out_info->path), "%s", path);
        const char *name = strrchr(path, '/');
        snprintf(out_info->name, sizeof(out_info->name), "%s", name != NULL ? name + 1 : path);
        out_info->is_dir = S_ISDIR(st.st_mode);
        out_info->size_bytes = (size_t)st.st_size;
        out_info->modified_at = st.st_mtime;
    }

    return ESP_OK;
}

esp_err_t bs_storage_list_dir_page(const char *dir_path, size_t offset, size_t limit, bs_storage_page_t *out_page)
{
    if (!s_ctx.mounted) {
        return ESP_ERR_INVALID_STATE;
    }
    if (dir_path == NULL || out_page == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!path_is_within_mount_point(dir_path)) {
        return ESP_ERR_NOT_FOUND;
    }

    memset(out_page, 0, sizeof(*out_page));
    out_page->offset = offset;

    const bool show_parent_entry = should_show_parent_entry(dir_path);

    if (!dir_cache_matches(dir_path)) {
        esp_err_t ret = rebuild_dir_cache(dir_path);
        if (ret != ESP_OK) {
            return ret;
        }
    }

    out_page->total_count = s_ctx.cached_entry_count + (show_parent_entry ? 1U : 0U);
    if (out_page->total_count == 0) {
        return ESP_OK;
    }

    const size_t page_limit = limit < BS_PAGE_ENTRY_COUNT ? limit : BS_PAGE_ENTRY_COUNT;
    if (show_parent_entry && offset == 0 && out_page->count < page_limit) {
        (void)populate_parent_entry(dir_path, &out_page->entries[out_page->count]);
        out_page->count++;
    }

    const size_t parent_offset = show_parent_entry ? 1U : 0U;
    const size_t actual_start = offset > parent_offset ? offset - parent_offset : 0U;
    for (size_t i = actual_start; i < s_ctx.cached_entry_count && out_page->count < page_limit; ++i) {
        out_page->entries[out_page->count++] = s_ctx.cached_entries[i];
    }

    return ESP_OK;
}

esp_err_t bs_storage_start_hash(const char *path)
{
    if (!s_ctx.mounted) {
        return ESP_ERR_INVALID_STATE;
    }
    if (path == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!path_is_within_mount_point(path)) {
        return ESP_ERR_NOT_FOUND;
    }
    if (s_ctx.hash_queue == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    bs_hash_request_t request = {0};
    request.generation = ++s_ctx.hash_generation;
    snprintf(request.path, sizeof(request.path), "%s", path);
    if (xQueueOverwrite(s_ctx.hash_queue, &request) != pdPASS) {
        return ESP_FAIL;
    }

    return ESP_OK;
}

void bs_storage_cancel_hash(void)
{
    s_ctx.hash_generation++;
}
