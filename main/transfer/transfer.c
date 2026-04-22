#include "transfer.h"

#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "bs_log.h"
#include "backend/backend.h"

typedef struct {
    QueueHandle_t app_queue;
    QueueHandle_t request_queue;
    TaskHandle_t task;
    SemaphoreHandle_t lock;
    bs_transfer_state_t state;
    bool cancel_requested;
} bs_transfer_ctx_t;

typedef struct {
    char path[BS_MAX_PATH_LEN];
    bs_usb_device_snapshot_t device;
} bs_transfer_request_t;

static bs_transfer_ctx_t s_ctx;

#define BS_TRANSFER_BACKEND_WAIT_MS 250U

static void post_app_event(const bs_app_event_t *event, const char *event_name)
{
    if (event == NULL || s_ctx.app_queue == NULL) {
        return;
    }

    if (xQueueSend(s_ctx.app_queue, event, portMAX_DELAY) != pdTRUE) {
        BS_LOGW("TRANSFER", "dropped app event %s", event_name);
    }
}

static void set_state(bs_transfer_state_t state)
{
    if (s_ctx.lock == NULL) {
        return;
    }

    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    s_ctx.state = state;
    xSemaphoreGive(s_ctx.lock);
}

static void set_cancel_requested(bool cancel_requested)
{
    if (s_ctx.lock == NULL) {
        return;
    }

    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    s_ctx.cancel_requested = cancel_requested;
    xSemaphoreGive(s_ctx.lock);
}

static bool is_cancel_requested(void)
{
    bool cancel_requested = false;
    if (s_ctx.lock == NULL) {
        return false;
    }

    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    cancel_requested = s_ctx.cancel_requested;
    xSemaphoreGive(s_ctx.lock);
    return cancel_requested;
}

static bs_transfer_state_t current_state(void)
{
    bs_transfer_state_t state = BS_TRANSFER_STATE_IDLE;
    if (s_ctx.lock == NULL) {
        return state;
    }

    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    state = s_ctx.state;
    xSemaphoreGive(s_ctx.lock);
    return state;
}

static void post_progress(const char *path, size_t done, size_t total, bs_backend_state_t backend_state, int attempt)
{
    bs_app_event_t event = {0};
    event.type = BS_APP_EVENT_TRANSFER_PROGRESS;
    snprintf(event.data.transfer_progress.path, sizeof(event.data.transfer_progress.path), "%s", path);
    event.data.transfer_progress.bytes_done = done;
    event.data.transfer_progress.bytes_total = total;
    event.data.transfer_progress.backend_state = backend_state;
    event.data.transfer_progress.attempt = attempt;
    post_app_event(&event, "transfer_progress");
}

static void post_done(const char *path)
{
    bs_app_event_t event = {0};
    event.type = BS_APP_EVENT_TRANSFER_DONE;
    snprintf(event.data.transfer_done.path, sizeof(event.data.transfer_done.path), "%s", path);
    post_app_event(&event, "transfer_done");
}

static void post_failed(const char *path, bs_error_t error)
{
    bs_app_event_t event = {0};
    event.type = BS_APP_EVENT_TRANSFER_FAILED;
    snprintf(event.data.transfer_failed.path, sizeof(event.data.transfer_failed.path), "%s", path);
    event.data.transfer_failed.error = error;
    post_app_event(&event, "transfer_failed");
}

static bool publish_snapshot_if_changed(const char *path,
                                        const bs_backend_snapshot_t *snapshot,
                                        bs_backend_snapshot_t *last_snapshot,
                                        bool *have_snapshot)
{
    if (path == NULL || snapshot == NULL || last_snapshot == NULL || have_snapshot == NULL) {
        return false;
    }

    const bool changed = !(*have_snapshot) || snapshot->bytes_sent != last_snapshot->bytes_sent ||
                         snapshot->bytes_total != last_snapshot->bytes_total || snapshot->attempt != last_snapshot->attempt ||
                         snapshot->state != last_snapshot->state;
    if (!changed) {
        return false;
    }

    post_progress(path,
                  snapshot->bytes_sent,
                  snapshot->bytes_total,
                  snapshot->state,
                  snapshot->attempt > 0 ? snapshot->attempt : 1);
    *last_snapshot = *snapshot;
    *have_snapshot = true;
    return true;
}

static void transfer_task(void *arg)
{
    (void)arg;

    while (true) {
        bs_transfer_request_t request;
        if (xQueueReceive(s_ctx.request_queue, &request, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        set_cancel_requested(false);
        set_state(BS_TRANSFER_STATE_PREPARING);

        if (!bs_backend_validate_device(&request.device)) {
            set_state(BS_TRANSFER_STATE_FAILED);
            post_failed(request.path, BS_ERROR_BACKEND_WRONG_DEVICE);
            continue;
        }

        esp_err_t ret = bs_backend_start(request.path, &request.device);
        if (ret != ESP_OK) {
            bs_backend_snapshot_t snapshot = {0};
            bs_backend_get_snapshot(&snapshot);
            set_state(BS_TRANSFER_STATE_FAILED);
            post_failed(request.path, snapshot.error != BS_ERROR_NONE ? snapshot.error : BS_ERROR_TRANSFER_FAILED);
            continue;
        }

        set_state(BS_TRANSFER_STATE_RUNNING);

        bs_backend_snapshot_t last_snapshot = {0};
        bs_backend_snapshot_t snapshot = {0};
        bool have_snapshot = false;

        bs_backend_get_snapshot(&snapshot);
        (void)publish_snapshot_if_changed(request.path, &snapshot, &last_snapshot, &have_snapshot);

        while (snapshot.state == BS_BACKEND_STATE_DETECTING || snapshot.state == BS_BACKEND_STATE_INJECTING ||
               snapshot.state == BS_BACKEND_STATE_EXPLOITING) {
            if (is_cancel_requested()) {
                bs_backend_cancel();
            }

            esp_err_t wait_ret = bs_backend_wait_for_update(pdMS_TO_TICKS(BS_TRANSFER_BACKEND_WAIT_MS));
            if (wait_ret != ESP_OK && wait_ret != ESP_ERR_TIMEOUT) {
                BS_LOGW("TRANSFER", "backend wait failed: %s", esp_err_to_name(wait_ret));
            }

            bs_backend_get_snapshot(&snapshot);
            (void)publish_snapshot_if_changed(request.path, &snapshot, &last_snapshot, &have_snapshot);
        }

        bs_backend_get_snapshot(&snapshot);
        (void)publish_snapshot_if_changed(request.path, &snapshot, &last_snapshot, &have_snapshot);

        if (snapshot.state == BS_BACKEND_STATE_COMPLETE) {
            set_state(BS_TRANSFER_STATE_SUCCEEDED);
            post_done(request.path);
            BS_LOGI("TRANSFER", "backend completed successfully");
        } else if (snapshot.state == BS_BACKEND_STATE_CANCELLED || snapshot.error == BS_ERROR_BACKEND_CANCELLED) {
            set_state(BS_TRANSFER_STATE_CANCELLED);
            post_failed(request.path, BS_ERROR_TRANSFER_CANCELLED);
            BS_LOGI("TRANSFER", "backend cancelled");
        } else {
            set_state(BS_TRANSFER_STATE_FAILED);
            post_failed(request.path, snapshot.error != BS_ERROR_NONE ? snapshot.error : BS_ERROR_TRANSFER_FAILED);
            BS_LOGI("TRANSFER", "backend failed with state %d error %d", snapshot.state, snapshot.error);
        }
    }
}

esp_err_t bs_transfer_init(QueueHandle_t app_queue)
{
    if (app_queue == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(&s_ctx, 0, sizeof(s_ctx));
    s_ctx.app_queue = app_queue;
    s_ctx.state = BS_TRANSFER_STATE_IDLE;
    s_ctx.lock = xSemaphoreCreateMutex();
    if (s_ctx.lock == NULL) {
        return ESP_ERR_NO_MEM;
    }

    s_ctx.request_queue = xQueueCreate(1, sizeof(bs_transfer_request_t));
    if (s_ctx.request_queue == NULL) {
        vSemaphoreDelete(s_ctx.lock);
        s_ctx.lock = NULL;
        return ESP_ERR_NO_MEM;
    }

    if (xTaskCreate(transfer_task, "bs_transfer", 6144, NULL, 4, &s_ctx.task) != pdPASS) {
        vQueueDelete(s_ctx.request_queue);
        vSemaphoreDelete(s_ctx.lock);
        s_ctx.request_queue = NULL;
        s_ctx.lock = NULL;
        return ESP_ERR_NO_MEM;
    }

    esp_err_t ret = bs_backend_init();
    if (ret != ESP_OK) {
        vTaskDelete(s_ctx.task);
        vQueueDelete(s_ctx.request_queue);
        vSemaphoreDelete(s_ctx.lock);
        s_ctx.task = NULL;
        s_ctx.request_queue = NULL;
        s_ctx.lock = NULL;
        return ret;
    }

    return ESP_OK;
}

esp_err_t bs_transfer_start(const char *path, const bs_usb_device_snapshot_t *device)
{
    if (path == NULL || device == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_ctx.request_queue == NULL || s_ctx.lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    bs_transfer_state_t state = current_state();
    if (state == BS_TRANSFER_STATE_PREPARING || state == BS_TRANSFER_STATE_RUNNING) {
        return ESP_ERR_INVALID_STATE;
    }

    bs_transfer_request_t request = {0};
    snprintf(request.path, sizeof(request.path), "%s", path);
    memcpy(&request.device, device, sizeof(request.device));
    set_cancel_requested(false);
    set_state(BS_TRANSFER_STATE_PREPARING);
    if (xQueueOverwrite(s_ctx.request_queue, &request) != pdPASS) {
        set_state(BS_TRANSFER_STATE_IDLE);
        return ESP_FAIL;
    }

    return ESP_OK;
}

void bs_transfer_cancel(void)
{
    if (s_ctx.lock == NULL) {
        return;
    }

    set_cancel_requested(true);
    bs_backend_cancel();
}

bs_transfer_state_t bs_transfer_state(void)
{
    return current_state();
}

bool bs_transfer_is_active(void)
{
    bs_transfer_state_t state = current_state();
    return state == BS_TRANSFER_STATE_PREPARING || state == BS_TRANSFER_STATE_RUNNING;
}
