#include "backend.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "bs_log.h"
#include "policy.h"
#include "rcm_exploit.h"
#include "rcm_usb.h"

#define BS_BACKEND_PROGRESS_SIGNAL_MIN_INTERVAL_MS 100U
#define BS_BACKEND_PROGRESS_MIN_STEP_CHUNKS 4U
#define BS_BACKEND_PROGRESS_MAX_STEP_CHUNKS 8U

typedef struct {
    QueueHandle_t request_queue;
    SemaphoreHandle_t lock;
    SemaphoreHandle_t update_signal;
    TaskHandle_t task;
    bs_backend_state_t state;
    bs_error_t error;
    bool cancel_requested;
    int attempt;
    size_t payload_size;
    size_t bytes_sent;
    size_t bytes_total;
    bool device_id_valid;
    uint8_t device_id[BS_RCM_DEVICE_ID_LEN];
    size_t last_signaled_bytes_sent;
    TickType_t last_progress_signal_tick;
} bs_backend_ctx_t;

typedef struct {
    char path[BS_MAX_PATH_LEN];
    bs_usb_device_snapshot_t device;
} bs_backend_request_t;

static bs_backend_ctx_t s_ctx;

static void signal_update(void)
{
    if (s_ctx.update_signal != NULL) {
        (void)xSemaphoreGive(s_ctx.update_signal);
    }
}

static void clear_update_signal(void)
{
    if (s_ctx.update_signal == NULL) {
        return;
    }

    while (xSemaphoreTake(s_ctx.update_signal, 0) == pdTRUE) {
    }
}

static size_t progress_signal_step_bytes(size_t bytes_total)
{
    size_t step_bytes = bytes_total / 100U;
    if (step_bytes < (BS_BULK_CHUNK_SIZE * BS_BACKEND_PROGRESS_MIN_STEP_CHUNKS)) {
        step_bytes = BS_BULK_CHUNK_SIZE * BS_BACKEND_PROGRESS_MIN_STEP_CHUNKS;
    }
    if (step_bytes > (BS_BULK_CHUNK_SIZE * BS_BACKEND_PROGRESS_MAX_STEP_CHUNKS)) {
        step_bytes = BS_BULK_CHUNK_SIZE * BS_BACKEND_PROGRESS_MAX_STEP_CHUNKS;
    }
    return step_bytes;
}

static void cleanup_backend_resources(void)
{
    if (s_ctx.task != NULL) {
        vTaskDelete(s_ctx.task);
        s_ctx.task = NULL;
    }
    if (s_ctx.request_queue != NULL) {
        vQueueDelete(s_ctx.request_queue);
        s_ctx.request_queue = NULL;
    }
    if (s_ctx.update_signal != NULL) {
        vSemaphoreDelete(s_ctx.update_signal);
        s_ctx.update_signal = NULL;
    }
    if (s_ctx.lock != NULL) {
        vSemaphoreDelete(s_ctx.lock);
        s_ctx.lock = NULL;
    }
}

static bs_error_t current_error(void)
{
    bs_error_t error = BS_ERROR_NONE;

    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    error = s_ctx.error;
    xSemaphoreGive(s_ctx.lock);

    return error;
}

static bool should_retry_error(bs_error_t error)
{
    switch (error) {
    case BS_ERROR_FILE_NOT_FOUND:
    case BS_ERROR_BACKEND_WRONG_DEVICE:
    case BS_ERROR_BACKEND_EXPLOIT_FAILED:
    case BS_ERROR_BACKEND_PAYLOAD_TOO_LARGE:
    case BS_ERROR_LOW_HEAP:
        return false;
    default:
        return true;
    }
}

static void reset_snapshot_locked(void)
{
    s_ctx.error = BS_ERROR_NONE;
    s_ctx.payload_size = 0;
    s_ctx.bytes_sent = 0;
    s_ctx.bytes_total = 0;
    s_ctx.device_id_valid = false;
    memset(s_ctx.device_id, 0, sizeof(s_ctx.device_id));
    s_ctx.last_signaled_bytes_sent = 0;
    s_ctx.last_progress_signal_tick = xTaskGetTickCount();
}

static void reset_attempt_snapshot(void)
{
    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    s_ctx.error = BS_ERROR_NONE;
    s_ctx.payload_size = 0;
    s_ctx.bytes_sent = 0;
    s_ctx.bytes_total = 0;
    s_ctx.device_id_valid = false;
    memset(s_ctx.device_id, 0, sizeof(s_ctx.device_id));
    s_ctx.last_signaled_bytes_sent = 0;
    s_ctx.last_progress_signal_tick = xTaskGetTickCount();
    xSemaphoreGive(s_ctx.lock);
    signal_update();
}

static void set_state(bs_backend_state_t state)
{
    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    s_ctx.state = state;
    xSemaphoreGive(s_ctx.lock);
    signal_update();
}

static void set_error(bs_error_t error)
{
    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    s_ctx.error = error;
    xSemaphoreGive(s_ctx.lock);
    signal_update();
}

static void set_attempt(int attempt)
{
    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    s_ctx.attempt = attempt;
    xSemaphoreGive(s_ctx.lock);
    signal_update();
}

static void set_payload_metrics(size_t payload_size, size_t bytes_total)
{
    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    s_ctx.payload_size = payload_size;
    s_ctx.bytes_total = bytes_total;
    s_ctx.bytes_sent = 0;
    s_ctx.last_signaled_bytes_sent = 0;
    s_ctx.last_progress_signal_tick = xTaskGetTickCount();
    xSemaphoreGive(s_ctx.lock);
    signal_update();
}

static void set_progress(size_t bytes_sent)
{
    bool should_signal = false;
    const TickType_t now = xTaskGetTickCount();

    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    s_ctx.bytes_sent = bytes_sent;

    const size_t step_bytes = progress_signal_step_bytes(s_ctx.bytes_total);
    const size_t bytes_since_signal = bytes_sent >= s_ctx.last_signaled_bytes_sent ? bytes_sent - s_ctx.last_signaled_bytes_sent : bytes_sent;
    const TickType_t ticks_since_signal = now - s_ctx.last_progress_signal_tick;
    const bool final_progress = s_ctx.bytes_total > 0 && bytes_sent >= s_ctx.bytes_total;
    if (final_progress || bytes_since_signal >= step_bytes ||
        ticks_since_signal >= pdMS_TO_TICKS(BS_BACKEND_PROGRESS_SIGNAL_MIN_INTERVAL_MS)) {
        s_ctx.last_signaled_bytes_sent = bytes_sent;
        s_ctx.last_progress_signal_tick = now;
        should_signal = true;
    }

    xSemaphoreGive(s_ctx.lock);

    if (should_signal) {
        signal_update();
    }
}

static void set_device_id(const uint8_t *device_id)
{
    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    memcpy(s_ctx.device_id, device_id, BS_RCM_DEVICE_ID_LEN);
    s_ctx.device_id_valid = true;
    xSemaphoreGive(s_ctx.lock);
    signal_update();
}

static bool is_cancel_requested(void)
{
    bool cancel_requested = false;
    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    cancel_requested = s_ctx.cancel_requested;
    xSemaphoreGive(s_ctx.lock);
    return cancel_requested;
}

static bool wait_retry_cooldown_or_cancel(TickType_t cooldown_ticks)
{
    if (cooldown_ticks == 0) {
        return is_cancel_requested();
    }

    (void)ulTaskNotifyTake(pdTRUE, cooldown_ticks);
    return is_cancel_requested();
}

static void log_device_id(const uint8_t *device_id)
{
    char buffer[(BS_RCM_DEVICE_ID_LEN * 2) + 1] = {0};
    for (size_t i = 0; i < BS_RCM_DEVICE_ID_LEN; ++i) {
        snprintf(buffer + (i * 2), sizeof(buffer) - (i * 2), "%02x", device_id[i]);
    }
    BS_LOGI("BACKEND", "device id %s", buffer);
}

static bs_error_t map_prepare_error(esp_err_t ret)
{
    switch (ret) {
    case ESP_ERR_NOT_FOUND:
        return BS_ERROR_BACKEND_NO_DEVICE;
    default:
        return BS_ERROR_BACKEND_PREP_FAILED;
    }
}

static bs_error_t map_transfer_error(bs_error_t phase_error, esp_err_t ret)
{
    switch (ret) {
    case ESP_ERR_NOT_FOUND:
        return BS_ERROR_BACKEND_DEVICE_GONE;
    case BS_ESP_ERR_CANCELED:
        return BS_ERROR_BACKEND_CANCELLED;
    default:
        return phase_error;
    }
}

static esp_err_t run_exploit_cycle(const bs_backend_request_t *request)
{
    struct stat st = {0};
    if (request == NULL) {
        set_error(BS_ERROR_GENERIC);
        return ESP_ERR_INVALID_ARG;
    }

    if (stat(request->path, &st) != 0) {
        set_error(BS_ERROR_FILE_NOT_FOUND);
        return ESP_ERR_NOT_FOUND;
    }

    if (st.st_size <= 0) {
        set_error(BS_ERROR_FILE_NOT_FOUND);
        return ESP_ERR_INVALID_SIZE;
    }

    const size_t max_payload_bytes = bs_policy_max_payload_size(NULL);
    if (max_payload_bytes == 0 || (size_t)st.st_size > max_payload_bytes) {
        set_error(BS_ERROR_BACKEND_PAYLOAD_TOO_LARGE);
        return ESP_ERR_INVALID_SIZE;
    }

    esp_err_t ret = rcm_exploit_validate();
    if (ret != ESP_OK) {
        set_error(BS_ERROR_BACKEND_EXPLOIT_FAILED);
        return ret;
    }

    FILE *file = fopen(request->path, "rb");
    if (file == NULL) {
        set_error(BS_ERROR_FILE_NOT_FOUND);
        return ESP_ERR_NOT_FOUND;
    }

    uint8_t *chunk = heap_caps_malloc(BS_BULK_CHUNK_SIZE, MALLOC_CAP_8BIT);
    if (chunk == NULL) {
        fclose(file);
        set_error(BS_ERROR_LOW_HEAP);
        return ESP_ERR_NO_MEM;
    }

    rcm_exploit_stream_t stream = {0};
    ret = rcm_exploit_begin_stream((size_t)st.st_size, &stream);
    if (ret != ESP_OK) {
        free(chunk);
        fclose(file);
        set_error(ret == ESP_ERR_INVALID_SIZE ? BS_ERROR_BACKEND_PAYLOAD_TOO_LARGE : BS_ERROR_BACKEND_EXPLOIT_FAILED);
        return ret;
    }

    set_payload_metrics((size_t)st.st_size, stream.total_bytes);
    set_state(BS_BACKEND_STATE_DETECTING);

    rcm_device_t device = {0};
    ret = rcm_usb_open_device(request->device.dev_addr, &device);
    if (ret != ESP_OK) {
        free(chunk);
        fclose(file);
        set_error(map_prepare_error(ret));
        return ret;
    }

    uint8_t device_id[BS_RCM_DEVICE_ID_LEN] = {0};
    ret = rcm_usb_read_device_id(&device, device_id, sizeof(device_id));
    if (ret != ESP_OK) {
        rcm_usb_close_device(&device);
        free(chunk);
        fclose(file);
        set_error(map_transfer_error(BS_ERROR_BACKEND_READ_FAILED, ret));
        return ret;
    }

    set_device_id(device_id);
    log_device_id(device_id);

    set_state(BS_BACKEND_STATE_INJECTING);

    size_t bytes_sent = 0;
    while (stream.position < stream.total_bytes) {
        if (is_cancel_requested()) {
            rcm_usb_close_device(&device);
            free(chunk);
            fclose(file);
            set_error(BS_ERROR_BACKEND_CANCELLED);
            return BS_ESP_ERR_CANCELED;
        }

        size_t chunk_len = 0;
        ret = rcm_exploit_fill_next_chunk(&stream, file, chunk, BS_BULK_CHUNK_SIZE, &chunk_len);
        if (ret != ESP_OK || chunk_len == 0) {
            rcm_usb_close_device(&device);
            free(chunk);
            fclose(file);
            set_error(BS_ERROR_BACKEND_EXPLOIT_FAILED);
            return ret != ESP_OK ? ret : ESP_FAIL;
        }

        size_t written = 0;
        ret = rcm_usb_bulk_write(&device, chunk, chunk_len, &written);
        if (ret != ESP_OK || written != chunk_len) {
            rcm_usb_close_device(&device);
            free(chunk);
            fclose(file);
            set_error(map_transfer_error(BS_ERROR_BACKEND_BULK_FAILED, ret != ESP_OK ? ret : ESP_FAIL));
            return ret != ESP_OK ? ret : ESP_FAIL;
        }

        bytes_sent += written;
        set_progress(bytes_sent);
    }

    if (is_cancel_requested()) {
        rcm_usb_close_device(&device);
        free(chunk);
        fclose(file);
        set_error(BS_ERROR_BACKEND_CANCELLED);
        return BS_ESP_ERR_CANCELED;
    }

    set_state(BS_BACKEND_STATE_EXPLOITING);
    ret = rcm_usb_smash_stack(&device, rcm_exploit_smash_length());
    rcm_usb_close_device(&device);
    free(chunk);
    fclose(file);

    if (ret != ESP_OK) {
        set_error(map_transfer_error(BS_ERROR_BACKEND_TRIGGER_FAILED, ret));
        return ret;
    }

    return ESP_OK;
}

static void backend_task(void *arg)
{
    (void)arg;

    while (true) {
        bs_backend_request_t request = {0};
        if (xQueueReceive(s_ctx.request_queue, &request, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        while (ulTaskNotifyTake(pdTRUE, 0) > 0) {
        }

        xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
        s_ctx.cancel_requested = false;
        s_ctx.attempt = 0;
        reset_snapshot_locked();
        s_ctx.state = BS_BACKEND_STATE_DETECTING;
        xSemaphoreGive(s_ctx.lock);
        signal_update();

        bool complete = false;
        for (int attempt = 1; attempt <= BS_MAX_RETRIES; ++attempt) {
            reset_attempt_snapshot();
            set_attempt(attempt);
            set_state(BS_BACKEND_STATE_DETECTING);
            set_error(BS_ERROR_NONE);

            esp_err_t ret = run_exploit_cycle(&request);
            if (ret == ESP_OK) {
                set_error(BS_ERROR_NONE);
                set_state(BS_BACKEND_STATE_COMPLETE);
                BS_LOGI("BACKEND", "exploit succeeded on attempt %d", attempt);
                complete = true;
                break;
            }

            if (ret == BS_ESP_ERR_CANCELED) {
                set_state(BS_BACKEND_STATE_CANCELLED);
                BS_LOGI("BACKEND", "backend cancelled on attempt %d", attempt);
                complete = true;
                break;
            }

            const bs_error_t error = current_error();
            if (!should_retry_error(error)) {
                BS_LOGI("BACKEND", "attempt %d failed with non-retryable error %d", attempt, error);
                break;
            }

            if (attempt < BS_MAX_RETRIES) {
                BS_LOGI("BACKEND", "attempt %d failed, retrying in %dms", attempt, BS_RETRY_COOLDOWN_MS);
                set_state(BS_BACKEND_STATE_DETECTING);
                if (wait_retry_cooldown_or_cancel(pdMS_TO_TICKS(BS_RETRY_COOLDOWN_MS))) {
                    set_error(BS_ERROR_BACKEND_CANCELLED);
                    set_state(BS_BACKEND_STATE_CANCELLED);
                    BS_LOGI("BACKEND", "backend cancelled during cooldown after attempt %d", attempt);
                    complete = true;
                    break;
                }
            }
        }

        if (!complete) {
            set_state(BS_BACKEND_STATE_FAILED);
            BS_LOGI("BACKEND", "all %d attempts failed", BS_MAX_RETRIES);
        }
    }
}

esp_err_t bs_backend_init(void)
{
    memset(&s_ctx, 0, sizeof(s_ctx));
    s_ctx.state = BS_BACKEND_STATE_IDLE;
    s_ctx.error = BS_ERROR_NONE;
    s_ctx.lock = xSemaphoreCreateMutex();
    if (s_ctx.lock == NULL) {
        return ESP_ERR_NO_MEM;
    }

    s_ctx.update_signal = xSemaphoreCreateBinary();
    if (s_ctx.update_signal == NULL) {
        vSemaphoreDelete(s_ctx.lock);
        s_ctx.lock = NULL;
        return ESP_ERR_NO_MEM;
    }

    s_ctx.request_queue = xQueueCreate(1, sizeof(bs_backend_request_t));
    if (s_ctx.request_queue == NULL) {
        vSemaphoreDelete(s_ctx.update_signal);
        vSemaphoreDelete(s_ctx.lock);
        s_ctx.update_signal = NULL;
        s_ctx.lock = NULL;
        return ESP_ERR_NO_MEM;
    }

    if (xTaskCreate(backend_task, "bs_backend", 8192, NULL, 5, &s_ctx.task) != pdPASS) {
        vQueueDelete(s_ctx.request_queue);
        vSemaphoreDelete(s_ctx.update_signal);
        vSemaphoreDelete(s_ctx.lock);
        s_ctx.request_queue = NULL;
        s_ctx.update_signal = NULL;
        s_ctx.lock = NULL;
        return ESP_ERR_NO_MEM;
    }

    esp_err_t ret = rcm_usb_init();
    if (ret != ESP_OK) {
        cleanup_backend_resources();
        return ret;
    }

    return ESP_OK;
}

esp_err_t bs_backend_start(const char *payload_path, const bs_usb_device_snapshot_t *device)
{
    if (payload_path == NULL || device == NULL) {
        set_error(BS_ERROR_GENERIC);
        return ESP_ERR_INVALID_ARG;
    }

    if (!bs_backend_validate_device(device)) {
        set_error(BS_ERROR_BACKEND_WRONG_DEVICE);
        return ESP_ERR_INVALID_ARG;
    }

    if (rcm_exploit_validate() != ESP_OK) {
        set_error(BS_ERROR_BACKEND_EXPLOIT_FAILED);
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    const bool busy = (s_ctx.state != BS_BACKEND_STATE_IDLE && s_ctx.state != BS_BACKEND_STATE_COMPLETE &&
                       s_ctx.state != BS_BACKEND_STATE_FAILED && s_ctx.state != BS_BACKEND_STATE_CANCELLED);
    xSemaphoreGive(s_ctx.lock);
    if (busy) {
        set_error(BS_ERROR_TRANSFER_BUSY);
        return ESP_ERR_INVALID_STATE;
    }

    bs_backend_request_t request = {0};
    snprintf(request.path, sizeof(request.path), "%s", payload_path);
    request.device = *device;

    clear_update_signal();
    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    s_ctx.cancel_requested = false;
    s_ctx.attempt = 0;
    reset_snapshot_locked();
    s_ctx.state = BS_BACKEND_STATE_DETECTING;
    xSemaphoreGive(s_ctx.lock);
    signal_update();

    return xQueueOverwrite(s_ctx.request_queue, &request) == pdPASS ? ESP_OK : ESP_FAIL;
}

void bs_backend_cancel(void)
{
    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    s_ctx.cancel_requested = true;
    xSemaphoreGive(s_ctx.lock);
    rcm_usb_cancel();
    signal_update();

    if (s_ctx.task != NULL) {
        xTaskNotifyGive(s_ctx.task);
    }
}

void bs_backend_get_snapshot(bs_backend_snapshot_t *out_snapshot)
{
    if (out_snapshot == NULL) {
        return;
    }

    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    out_snapshot->state = s_ctx.state;
    out_snapshot->error = s_ctx.error;
    out_snapshot->bytes_sent = s_ctx.bytes_sent;
    out_snapshot->bytes_total = s_ctx.bytes_total;
    out_snapshot->payload_size = s_ctx.payload_size;
    out_snapshot->attempt = s_ctx.attempt;
    out_snapshot->device_id_valid = s_ctx.device_id_valid;
    memcpy(out_snapshot->device_id, s_ctx.device_id, sizeof(out_snapshot->device_id));
    xSemaphoreGive(s_ctx.lock);
}

esp_err_t bs_backend_wait_for_update(TickType_t timeout_ticks)
{
    if (s_ctx.update_signal == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    return xSemaphoreTake(s_ctx.update_signal, timeout_ticks) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

bs_backend_state_t bs_backend_state(void)
{
    bs_backend_state_t state = BS_BACKEND_STATE_IDLE;
    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    state = s_ctx.state;
    xSemaphoreGive(s_ctx.lock);
    return state;
}

bool bs_backend_is_active(void)
{
    bool active = false;
    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    active = s_ctx.state == BS_BACKEND_STATE_DETECTING || s_ctx.state == BS_BACKEND_STATE_EXPLOITING ||
             s_ctx.state == BS_BACKEND_STATE_INJECTING;
    xSemaphoreGive(s_ctx.lock);
    return active;
}

bool bs_backend_validate_device(const bs_usb_device_snapshot_t *device)
{
    if (device == NULL) {
        return false;
    }

    return device->attached && device->vid == BS_RCM_VID && device->pid == BS_RCM_PID;
}
