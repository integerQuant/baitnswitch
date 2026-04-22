#include "bs_log.h"

#include "sdkconfig.h"

#include <stdlib.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "driver/uart.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define BS_LOG_EXPORT_PATH_BUFFER_SIZE 264U

static bs_log_entry_t s_entries[CONFIG_BAITNSWITCH_LOG_CAPACITY];
static size_t s_head;
static size_t s_count;
static SemaphoreHandle_t s_lock;
static int s_uart_port = -1;

static size_t clamp_format_length(int written, size_t buffer_size)
{
    if (written <= 0 || buffer_size == 0) {
        return 0;
    }

    return (size_t)written < buffer_size ? (size_t)written : buffer_size - 1U;
}

static bool build_sidecar_path(const char *path, const char *suffix, char *out_path, size_t out_path_size)
{
    if (path == NULL || suffix == NULL || out_path == NULL || out_path_size == 0) {
        return false;
    }

    int written = snprintf(out_path, out_path_size, "%s%s", path, suffix);
    return written >= 0 && (size_t)written < out_path_size;
}

static bool path_exists(const char *path)
{
    if (path == NULL) {
        return false;
    }

    struct stat st = {0};
    return stat(path, &st) == 0;
}

const char *bs_log_level_name(bs_log_level_t level)
{
    switch (level) {
    case BS_LOG_LEVEL_DEBUG:
        return "DBG";
    case BS_LOG_LEVEL_INFO:
        return "INF";
    case BS_LOG_LEVEL_WARN:
        return "WRN";
    case BS_LOG_LEVEL_ERROR:
        return "ERR";
    default:
        return "UNK";
    }
}

void bs_log_init(void)
{
    memset(s_entries, 0, sizeof(s_entries));
    s_head = 0;
    s_count = 0;
    s_uart_port = -1;

    if (s_lock == NULL) {
        s_lock = xSemaphoreCreateMutex();
    }
}

void bs_log_attach_uart(int uart_port)
{
    s_uart_port = uart_port;
}

void bs_log_write(bs_log_level_t level, const char *module, const char *fmt, ...)
{
    if (s_lock == NULL) {
        bs_log_init();
    }

    va_list args;
    va_start(args, fmt);
    char message[96];
    vsnprintf(message, sizeof(message), fmt, args);
    va_end(args);

    char module_copy[sizeof(s_entries[0].module)] = {0};
    char message_copy[sizeof(s_entries[0].message)] = {0};
    uint32_t timestamp_ms = 0;

    xSemaphoreTake(s_lock, portMAX_DELAY);

    bs_log_entry_t *entry = &s_entries[s_head];
    entry->timestamp_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);
    entry->level = level;
    snprintf(entry->module, sizeof(entry->module), "%s", module != NULL ? module : "APP");
    snprintf(entry->message, sizeof(entry->message), "%s", message);

    s_head = (s_head + 1) % CONFIG_BAITNSWITCH_LOG_CAPACITY;
    if (s_count < CONFIG_BAITNSWITCH_LOG_CAPACITY) {
        s_count++;
    }

    timestamp_ms = entry->timestamp_ms;
    memcpy(module_copy, entry->module, sizeof(module_copy));
    memcpy(message_copy, entry->message, sizeof(message_copy));

    xSemaphoreGive(s_lock);

    if (s_uart_port >= 0) {
        char line[160];
        int written = snprintf(line, sizeof(line), "[%10lu] %-3s %-12s %s\r\n",
                               (unsigned long)timestamp_ms,
                               bs_log_level_name(level),
                               module_copy,
                               message_copy);
        size_t line_len = clamp_format_length(written, sizeof(line));
        if (line_len > 0) {
            uart_write_bytes(s_uart_port, line, line_len);
        }
    }
}

size_t bs_log_copy_recent(bs_log_entry_t *out_entries, size_t max_entries)
{
    if (out_entries == NULL || max_entries == 0 || s_lock == NULL) {
        return 0;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);

    size_t to_copy = (s_count < max_entries) ? s_count : max_entries;
    size_t start = (s_head + CONFIG_BAITNSWITCH_LOG_CAPACITY - to_copy) % CONFIG_BAITNSWITCH_LOG_CAPACITY;
    for (size_t i = 0; i < to_copy; ++i) {
        out_entries[i] = s_entries[(start + i) % CONFIG_BAITNSWITCH_LOG_CAPACITY];
    }

    xSemaphoreGive(s_lock);
    return to_copy;
}

esp_err_t bs_log_export_to_file(const char *path)
{
    if (path == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (s_lock == NULL) {
        return ESP_FAIL;
    }

    bs_log_entry_t *snapshot = NULL;
    size_t snapshot_count = 0;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    snapshot_count = s_count;
    if (snapshot_count > 0) {
        snapshot = calloc(snapshot_count, sizeof(*snapshot));
    }
    if (snapshot_count > 0 && snapshot == NULL) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }

    size_t start = (s_head + CONFIG_BAITNSWITCH_LOG_CAPACITY - snapshot_count) % CONFIG_BAITNSWITCH_LOG_CAPACITY;
    for (size_t i = 0; i < snapshot_count; ++i) {
        snapshot[i] = s_entries[(start + i) % CONFIG_BAITNSWITCH_LOG_CAPACITY];
    }
    xSemaphoreGive(s_lock);

    char temp_path[BS_LOG_EXPORT_PATH_BUFFER_SIZE];
    char backup_path[BS_LOG_EXPORT_PATH_BUFFER_SIZE];
    if (!build_sidecar_path(path, ".tmp", temp_path, sizeof(temp_path)) ||
        !build_sidecar_path(path, ".bak", backup_path, sizeof(backup_path))) {
        free(snapshot);
        return ESP_ERR_INVALID_SIZE;
    }

    remove(temp_path);
    remove(backup_path);

    FILE *file = fopen(temp_path, "w");
    if (file == NULL) {
        free(snapshot);
        return ESP_FAIL;
    }

    esp_err_t ret = ESP_OK;
    for (size_t i = 0; i < snapshot_count; ++i) {
        const bs_log_entry_t *entry = &snapshot[i];
        if (fprintf(file,
                    "[%10lu] %-3s %-12s %s\n",
                    (unsigned long)entry->timestamp_ms,
                    bs_log_level_name(entry->level),
                    entry->module,
                    entry->message) < 0) {
            ret = ESP_FAIL;
            break;
        }
    }

    free(snapshot);
    if (fclose(file) != 0) {
        ret = ESP_FAIL;
    }
    if (ret != ESP_OK) {
        remove(temp_path);
        return ret;
    }

    const bool had_existing_file = path_exists(path);
    if (had_existing_file && rename(path, backup_path) != 0) {
        remove(temp_path);
        return ESP_FAIL;
    }

    if (rename(temp_path, path) != 0) {
        if (had_existing_file) {
            (void)rename(backup_path, path);
        }
        remove(temp_path);
        return ESP_FAIL;
    }

    if (had_existing_file) {
        (void)remove(backup_path);
    }

    return ESP_OK;
}
