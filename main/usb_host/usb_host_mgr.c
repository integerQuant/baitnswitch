#include "usb_host_mgr.h"

#include <stdlib.h>
#include <string.h>

#include "esp_intr_alloc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "usb/usb_helpers.h"
#include "usb/usb_host.h"

#include "bs_log.h"

typedef enum {
    BS_USB_RCM_REQ_ACQUIRE = 0,
    BS_USB_RCM_REQ_RELEASE,
    BS_USB_RCM_REQ_BULK_READ,
    BS_USB_RCM_REQ_BULK_WRITE,
    BS_USB_RCM_REQ_SMASH_STACK,
} bs_usb_rcm_request_type_t;

typedef struct bs_usb_rcm_request {
    bs_usb_rcm_request_type_t type;
    SemaphoreHandle_t completion;
    uint32_t ref_count;
    esp_err_t result;
    size_t actual;
    volatile bool cancelled;
    uint8_t *buffer;
    size_t buffer_size;
    bs_usb_rcm_device_t acquired_device;
    union {
        struct {
            uint8_t dev_addr;
        } acquire;
        struct {
            uint8_t ep_addr;
            uint16_t max_packet_size;
            size_t length;
            uint8_t *data;
        } bulk_read;
        struct {
            uint8_t ep_addr;
            size_t length;
            bool zero_packet;
            const uint8_t *data;
        } bulk_write;
        struct {
            uint16_t length;
        } smash_stack;
    } args;
} bs_usb_rcm_request_t;

typedef struct {
    bool completed;
    usb_transfer_status_t status;
    size_t actual_num_bytes;
} bs_usb_transfer_result_t;

typedef struct {
    QueueHandle_t app_queue;
    QueueHandle_t rcm_queue;
    SemaphoreHandle_t lock;
    TaskHandle_t lib_task;
    TaskHandle_t client_task;
    usb_host_client_handle_t client_handle;
    usb_device_handle_t device_handle;
    bs_usb_state_t state;
    bs_usb_device_snapshot_t snapshot;
    bool client_registered;
    bool shutdown_requested;
    bool pending_open;
    bool pending_close;
    uint8_t pending_dev_addr;
    bool rcm_claimed;
    bs_usb_rcm_device_t rcm_device;
    usb_transfer_t *bulk_in_transfer;
    size_t bulk_in_transfer_size;
    bs_usb_transfer_result_t bulk_in_result;
    usb_transfer_t *bulk_out_transfer;
    size_t bulk_out_transfer_size;
    bs_usb_transfer_result_t bulk_out_result;
    usb_transfer_t *deferred_smash_transfer;
    bs_usb_transfer_result_t *deferred_smash_result;
} bs_usb_ctx_t;

static bs_usb_ctx_t s_ctx;
static portMUX_TYPE s_rcm_request_ref_lock = portMUX_INITIALIZER_UNLOCKED;

static void clear_rcm_state_locked(void);
static void abort_active_rcm_io(void);

static bs_usb_rcm_request_t *allocate_rcm_request(bs_usb_rcm_request_type_t type)
{
    bs_usb_rcm_request_t *request = calloc(1, sizeof(*request));
    if (request == NULL) {
        return NULL;
    }

    request->completion = xSemaphoreCreateBinary();
    if (request->completion == NULL) {
        free(request);
        return NULL;
    }

    request->type = type;
    request->ref_count = 1;
    request->result = ESP_FAIL;
    return request;
}

static esp_err_t allocate_rcm_request_buffer(bs_usb_rcm_request_t *request, size_t buffer_size)
{
    if (request == NULL || buffer_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    request->buffer = malloc(buffer_size);
    if (request->buffer == NULL) {
        return ESP_ERR_NO_MEM;
    }

    request->buffer_size = buffer_size;
    return ESP_OK;
}

static void retain_rcm_request(bs_usb_rcm_request_t *request)
{
    if (request == NULL) {
        return;
    }

    taskENTER_CRITICAL(&s_rcm_request_ref_lock);
    request->ref_count++;
    taskEXIT_CRITICAL(&s_rcm_request_ref_lock);
}

static void release_rcm_request(bs_usb_rcm_request_t *request)
{
    if (request == NULL) {
        return;
    }

    bool should_free = false;
    taskENTER_CRITICAL(&s_rcm_request_ref_lock);
    if (request->ref_count > 0) {
        request->ref_count--;
    }
    should_free = request->ref_count == 0;
    taskEXIT_CRITICAL(&s_rcm_request_ref_lock);

    if (should_free) {
        if (request->completion != NULL) {
            vSemaphoreDelete(request->completion);
        }
        free(request->buffer);
        free(request);
    }
}

static void post_app_event(const bs_app_event_t *event, const char *event_name)
{
    if (event == NULL || s_ctx.app_queue == NULL) {
        return;
    }

    if (xQueueSend(s_ctx.app_queue, event, portMAX_DELAY) != pdTRUE) {
        BS_LOGW("USB", "dropped app event %s", event_name);
    }
}

static void reject_pending_rcm_requests(esp_err_t result)
{
    if (s_ctx.rcm_queue == NULL) {
        return;
    }

    bs_usb_rcm_request_t *request = NULL;
    while (xQueueReceive(s_ctx.rcm_queue, &request, 0) == pdTRUE) {
        if (request != NULL) {
            request->result = result;
            xSemaphoreGive(request->completion);
            release_rcm_request(request);
        }
    }
}

static void cleanup_deferred_smash_transfer(void)
{
    usb_transfer_t *transfer = NULL;
    bs_usb_transfer_result_t *result = NULL;

    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    transfer = s_ctx.deferred_smash_transfer;
    result = s_ctx.deferred_smash_result;
    s_ctx.deferred_smash_transfer = NULL;
    s_ctx.deferred_smash_result = NULL;
    xSemaphoreGive(s_ctx.lock);

    if (transfer != NULL) {
        usb_host_transfer_free(transfer);
    }
    free(result);
}

static void cleanup_rcm_bulk_transfers(void)
{
    if (s_ctx.bulk_in_transfer != NULL) {
        usb_host_transfer_free(s_ctx.bulk_in_transfer);
        s_ctx.bulk_in_transfer = NULL;
        s_ctx.bulk_in_transfer_size = 0;
    }

    if (s_ctx.bulk_out_transfer != NULL) {
        usb_host_transfer_free(s_ctx.bulk_out_transfer);
        s_ctx.bulk_out_transfer = NULL;
        s_ctx.bulk_out_transfer_size = 0;
    }

    memset(&s_ctx.bulk_in_result, 0, sizeof(s_ctx.bulk_in_result));
    memset(&s_ctx.bulk_out_result, 0, sizeof(s_ctx.bulk_out_result));
}

static esp_err_t ensure_rcm_bulk_transfer(usb_transfer_t **transfer, size_t *current_size, size_t required_size)
{
    if (transfer == NULL || current_size == NULL || required_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    if (*transfer != NULL && *current_size >= required_size) {
        return ESP_OK;
    }

    if (*transfer != NULL) {
        usb_host_transfer_free(*transfer);
        *transfer = NULL;
        *current_size = 0;
    }

    esp_err_t ret = usb_host_transfer_alloc(required_size, 0, transfer);
    if (ret != ESP_OK || *transfer == NULL) {
        *transfer = NULL;
        *current_size = 0;
        return ret != ESP_OK ? ret : ESP_ERR_NO_MEM;
    }

    *current_size = required_size;
    return ESP_OK;
}

static size_t min_size(size_t left, size_t right)
{
    return (left < right) ? left : right;
}

static void post_state(bs_usb_state_t state)
{
    bs_app_event_t event = {
        .type = BS_APP_EVENT_USB_STATE_CHANGED,
        .data.usb_state.state = state,
    };
    post_app_event(&event, "usb_state");
}

static void post_device(const bs_usb_device_snapshot_t *snapshot, bool attached)
{
    bs_app_event_t event = {0};
    event.type = attached ? BS_APP_EVENT_USB_DEVICE_ATTACHED : BS_APP_EVENT_USB_DEVICE_REMOVED;
    if (snapshot != NULL) {
        event.data.usb_device.snapshot = *snapshot;
    }
    post_app_event(&event, attached ? "usb_attached" : "usb_removed");
}

static void set_state(bs_usb_state_t state)
{
    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    if (state == BS_USB_STATE_ERROR) {
        if (s_ctx.device_handle != NULL) {
            s_ctx.pending_close = true;
        }
        memset(&s_ctx.snapshot, 0, sizeof(s_ctx.snapshot));
        clear_rcm_state_locked();
    }
    s_ctx.state = state;
    xSemaphoreGive(s_ctx.lock);
    post_state(state);
}

static void clear_rcm_state_locked(void)
{
    s_ctx.rcm_claimed = false;
    memset(&s_ctx.rcm_device, 0, sizeof(s_ctx.rcm_device));
}

static void abort_active_rcm_io(void)
{
    usb_device_handle_t device_handle = NULL;
    bool claimed = false;
    bs_usb_rcm_device_t rcm_device = {0};

    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    device_handle = s_ctx.device_handle;
    claimed = s_ctx.rcm_claimed;
    rcm_device = s_ctx.rcm_device;
    xSemaphoreGive(s_ctx.lock);

    if (!claimed || device_handle == NULL) {
        return;
    }

    if (rcm_device.bulk_in_ep != 0) {
        (void)usb_host_endpoint_halt(device_handle, rcm_device.bulk_in_ep);
        (void)usb_host_endpoint_flush(device_handle, rcm_device.bulk_in_ep);
    }
    if (rcm_device.bulk_out_ep != 0) {
        (void)usb_host_endpoint_halt(device_handle, rcm_device.bulk_out_ep);
        (void)usb_host_endpoint_flush(device_handle, rcm_device.bulk_out_ep);
    }

    (void)usb_host_endpoint_halt(device_handle, 0);
    (void)usb_host_endpoint_flush(device_handle, 0);
}

static void signal_rcm_request(bs_usb_rcm_request_t *request, esp_err_t result)
{
    if (request == NULL) {
        return;
    }

    request->result = result;
    xSemaphoreGive(request->completion);
}

static esp_err_t map_transfer_status(usb_transfer_status_t status)
{
    switch (status) {
    case USB_TRANSFER_STATUS_COMPLETED:
        return ESP_OK;
    case USB_TRANSFER_STATUS_CANCELED:
        return BS_ESP_ERR_CANCELED;
    case USB_TRANSFER_STATUS_NO_DEVICE:
        return ESP_ERR_NOT_FOUND;
    default:
        return ESP_FAIL;
    }
}

static void client_event_cb(const usb_host_client_event_msg_t *event_msg, void *arg)
{
    (void)arg;
    switch (event_msg->event) {
    case USB_HOST_CLIENT_EVENT_NEW_DEV:
        xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
        s_ctx.pending_dev_addr = event_msg->new_dev.address;
        s_ctx.pending_open = true;
        xSemaphoreGive(s_ctx.lock);
        break;
    case USB_HOST_CLIENT_EVENT_DEV_GONE:
        xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
        if (s_ctx.device_handle == event_msg->dev_gone.dev_hdl) {
            s_ctx.pending_close = true;
        }
        xSemaphoreGive(s_ctx.lock);
        break;
    default:
        break;
    }
}

static void transfer_callback(usb_transfer_t *transfer)
{
    if (transfer == NULL || transfer->context == NULL) {
        return;
    }

    bs_usb_transfer_result_t *result = (bs_usb_transfer_result_t *)transfer->context;
    result->status = transfer->status;
    result->actual_num_bytes = (size_t)transfer->actual_num_bytes;
    result->completed = true;
}

static esp_err_t find_rcm_interface(usb_device_handle_t device_handle, bs_usb_rcm_device_t *out_device)
{
    if (device_handle == NULL || out_device == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    const usb_config_desc_t *config_desc = NULL;
    esp_err_t ret = usb_host_get_active_config_descriptor(device_handle, &config_desc);
    if (ret != ESP_OK || config_desc == NULL) {
        return ret != ESP_OK ? ret : ESP_FAIL;
    }

    memset(out_device, 0, sizeof(*out_device));

    int offset = 0;
    const usb_standard_desc_t *cursor = (const usb_standard_desc_t *)config_desc;
    const usb_intf_desc_t *current_intf = NULL;
    uint8_t bulk_in_ep = 0;
    uint8_t bulk_out_ep = 0;
    uint16_t bulk_in_mps = 0;
    uint16_t bulk_out_mps = 0;

    while ((cursor = usb_parse_next_descriptor(cursor, config_desc->wTotalLength, &offset)) != NULL) {
        if (cursor->bDescriptorType == USB_B_DESCRIPTOR_TYPE_INTERFACE) {
            if (current_intf != NULL && bulk_in_ep != 0 && bulk_out_ep != 0) {
                break;
            }

            const usb_intf_desc_t *intf_desc = (const usb_intf_desc_t *)cursor;
            if (intf_desc->bAlternateSetting != 0) {
                current_intf = NULL;
                bulk_in_ep = 0;
                bulk_out_ep = 0;
                bulk_in_mps = 0;
                bulk_out_mps = 0;
                continue;
            }

            current_intf = intf_desc;
            bulk_in_ep = 0;
            bulk_out_ep = 0;
            bulk_in_mps = 0;
            bulk_out_mps = 0;
            continue;
        }

        if (cursor->bDescriptorType != USB_B_DESCRIPTOR_TYPE_ENDPOINT || current_intf == NULL) {
            continue;
        }

        const usb_ep_desc_t *ep_desc = (const usb_ep_desc_t *)cursor;
        if (USB_EP_DESC_GET_XFERTYPE(ep_desc) != USB_TRANSFER_TYPE_BULK) {
            continue;
        }

        if (USB_EP_DESC_GET_EP_DIR(ep_desc) != 0) {
            bulk_in_ep = ep_desc->bEndpointAddress;
            bulk_in_mps = USB_EP_DESC_GET_MPS(ep_desc);
        } else {
            bulk_out_ep = ep_desc->bEndpointAddress;
            bulk_out_mps = USB_EP_DESC_GET_MPS(ep_desc);
        }
    }

    if (current_intf == NULL || bulk_in_ep == 0 || bulk_out_ep == 0) {
        return ESP_ERR_NOT_FOUND;
    }

    out_device->interface_number = current_intf->bInterfaceNumber;
    out_device->alternate_setting = current_intf->bAlternateSetting;
    out_device->bulk_in_ep = bulk_in_ep;
    out_device->bulk_out_ep = bulk_out_ep;
    out_device->bulk_in_mps = bulk_in_mps;
    out_device->bulk_out_mps = bulk_out_mps;
    return ESP_OK;
}

static esp_err_t release_claimed_interface(void)
{
    usb_host_client_handle_t client_handle = NULL;
    usb_device_handle_t device_handle = NULL;
    uint8_t interface_number = 0;
    bool claimed = false;

    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    client_handle = s_ctx.client_handle;
    device_handle = s_ctx.device_handle;
    interface_number = s_ctx.rcm_device.interface_number;
    claimed = s_ctx.rcm_claimed;
    clear_rcm_state_locked();
    xSemaphoreGive(s_ctx.lock);

    if (!claimed || client_handle == NULL || device_handle == NULL) {
        return ESP_OK;
    }

    esp_err_t ret = usb_host_interface_release(client_handle, device_handle, interface_number);
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE && ret != ESP_ERR_NOT_FOUND) {
        BS_LOGW("USB", "failed to release interface %u (%s)", interface_number, esp_err_to_name(ret));
        return ret;
    }

    cleanup_rcm_bulk_transfers();
    return ESP_OK;
}

static esp_err_t wait_for_transfer_completion(usb_transfer_t *transfer,
                                              bs_usb_transfer_result_t *result,
                                              uint8_t endpoint_address,
                                              bool abort_ep0_after_delay,
                                              TickType_t abort_delay_ticks,
                                              TickType_t timeout_ticks)
{
    if (transfer == NULL || result == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    const TickType_t start_tick = xTaskGetTickCount();
    TickType_t abort_tick = 0;
    bool aborted = false;

    while (!result->completed) {
        esp_err_t ret = usb_host_client_handle_events(s_ctx.client_handle, pdMS_TO_TICKS(20));
        if (ret != ESP_OK && ret != ESP_ERR_TIMEOUT) {
            return ret;
        }

        if (abort_ep0_after_delay && !aborted && (xTaskGetTickCount() - start_tick) >= abort_delay_ticks) {
            if (s_ctx.device_handle != NULL) {
                (void)usb_host_endpoint_halt(s_ctx.device_handle, endpoint_address);
                (void)usb_host_endpoint_flush(s_ctx.device_handle, endpoint_address);
            }
            aborted = true;
            abort_tick = xTaskGetTickCount();
        }

        if (!aborted && timeout_ticks > 0 && (xTaskGetTickCount() - start_tick) >= timeout_ticks) {
            if (s_ctx.device_handle != NULL) {
                (void)usb_host_endpoint_halt(s_ctx.device_handle, endpoint_address);
                (void)usb_host_endpoint_flush(s_ctx.device_handle, endpoint_address);
            }
            aborted = true;
            abort_tick = xTaskGetTickCount();
        }

        if (aborted && abort_tick > 0 && (xTaskGetTickCount() - abort_tick) >= pdMS_TO_TICKS(500)) {
            transfer->context = NULL;
            return ESP_ERR_TIMEOUT;
        }
    }

    if (aborted && s_ctx.device_handle != NULL && s_ctx.snapshot.attached) {
        (void)usb_host_endpoint_clear(s_ctx.device_handle, endpoint_address);
    }

    return ESP_OK;
}

static esp_err_t process_rcm_acquire(bs_usb_rcm_request_t *request)
{
    if (request == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (s_ctx.device_handle == NULL || !s_ctx.snapshot.attached || s_ctx.snapshot.dev_addr != request->args.acquire.dev_addr) {
        return ESP_ERR_NOT_FOUND;
    }

    if (s_ctx.rcm_claimed) {
        request->acquired_device = s_ctx.rcm_device;
        return ESP_OK;
    }

    bs_usb_rcm_device_t discovered = {0};
    esp_err_t ret = find_rcm_interface(s_ctx.device_handle, &discovered);
    if (ret != ESP_OK) {
        return ret;
    }

    ret = usb_host_interface_claim(s_ctx.client_handle,
                                   s_ctx.device_handle,
                                   discovered.interface_number,
                                   discovered.alternate_setting);
    if (ret != ESP_OK) {
        return ret;
    }

    const int rounded_read_len = usb_round_up_to_mps(BS_RCM_DEVICE_ID_LEN, (int)discovered.bulk_in_mps);
    if (rounded_read_len <= 0) {
        (void)usb_host_interface_release(s_ctx.client_handle, s_ctx.device_handle, discovered.interface_number);
        return ESP_ERR_INVALID_SIZE;
    }

    ret = ensure_rcm_bulk_transfer(&s_ctx.bulk_in_transfer, &s_ctx.bulk_in_transfer_size, (size_t)rounded_read_len);
    if (ret != ESP_OK) {
        (void)usb_host_interface_release(s_ctx.client_handle, s_ctx.device_handle, discovered.interface_number);
        return ret;
    }

    ret = ensure_rcm_bulk_transfer(&s_ctx.bulk_out_transfer, &s_ctx.bulk_out_transfer_size, BS_BULK_CHUNK_SIZE);
    if (ret != ESP_OK) {
        cleanup_rcm_bulk_transfers();
        (void)usb_host_interface_release(s_ctx.client_handle, s_ctx.device_handle, discovered.interface_number);
        return ret;
    }

    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    s_ctx.rcm_claimed = true;
    s_ctx.rcm_device = discovered;
    xSemaphoreGive(s_ctx.lock);

    request->acquired_device = discovered;
    BS_LOGI("USB",
            "claimed RCM interface=%u alt=%u out=%02x in=%02x",
            discovered.interface_number,
            discovered.alternate_setting,
            discovered.bulk_out_ep,
            discovered.bulk_in_ep);
    return ESP_OK;
}

static esp_err_t process_rcm_bulk_read(bs_usb_rcm_request_t *request)
{
    if (request == NULL || request->args.bulk_read.length == 0 || request->args.bulk_read.max_packet_size == 0 ||
        request->buffer == NULL || request->buffer_size < request->args.bulk_read.length) {
        return ESP_ERR_INVALID_ARG;
    }

    if (!s_ctx.rcm_claimed || s_ctx.device_handle == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    const int rounded_len = usb_round_up_to_mps((int)request->args.bulk_read.length,
                                                (int)request->args.bulk_read.max_packet_size);
    if (rounded_len <= 0) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t ret = ensure_rcm_bulk_transfer(&s_ctx.bulk_in_transfer, &s_ctx.bulk_in_transfer_size, (size_t)rounded_len);
    if (ret != ESP_OK || s_ctx.bulk_in_transfer == NULL) {
        return ret != ESP_OK ? ret : ESP_ERR_NO_MEM;
    }

    usb_transfer_t *transfer = s_ctx.bulk_in_transfer;
    memset(&s_ctx.bulk_in_result, 0, sizeof(s_ctx.bulk_in_result));

    transfer->device_handle = s_ctx.device_handle;
    transfer->bEndpointAddress = request->args.bulk_read.ep_addr;
    transfer->num_bytes = rounded_len;
    transfer->flags = 0;
    transfer->callback = transfer_callback;
    transfer->context = &s_ctx.bulk_in_result;

    bool submitted = false;
    ret = usb_host_transfer_submit(transfer);
    if (ret == ESP_OK) {
        submitted = true;
        ret = wait_for_transfer_completion(transfer,
                                           &s_ctx.bulk_in_result,
                                           request->args.bulk_read.ep_addr,
                                           false,
                                           0,
                                           pdMS_TO_TICKS(5000));
    }

    if (ret == ESP_OK) {
        ret = map_transfer_status(s_ctx.bulk_in_result.status);
        request->actual = min_size((size_t)s_ctx.bulk_in_result.actual_num_bytes, request->args.bulk_read.length);
        if (ret == ESP_OK) {
            memcpy(request->buffer, transfer->data_buffer, request->actual);
        }
    } else {
        request->actual = 0;
    }

    if (submitted && !s_ctx.bulk_in_result.completed) {
        set_state(BS_USB_STATE_ERROR);
        BS_LOGE("USB", "bulk read aborted without completion on ep %02x", request->args.bulk_read.ep_addr);
    }
    return ret;
}

static esp_err_t process_rcm_bulk_write(bs_usb_rcm_request_t *request)
{
    if (request == NULL || request->args.bulk_write.length == 0 || request->buffer == NULL ||
        request->buffer_size < request->args.bulk_write.length) {
        return ESP_ERR_INVALID_ARG;
    }

    if (!s_ctx.rcm_claimed || s_ctx.device_handle == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t ret = ensure_rcm_bulk_transfer(&s_ctx.bulk_out_transfer,
                                             &s_ctx.bulk_out_transfer_size,
                                             request->args.bulk_write.length);
    if (ret != ESP_OK || s_ctx.bulk_out_transfer == NULL) {
        return ret != ESP_OK ? ret : ESP_ERR_NO_MEM;
    }

    usb_transfer_t *transfer = s_ctx.bulk_out_transfer;
    memset(&s_ctx.bulk_out_result, 0, sizeof(s_ctx.bulk_out_result));

    transfer->device_handle = s_ctx.device_handle;
    transfer->bEndpointAddress = request->args.bulk_write.ep_addr;
    transfer->num_bytes = (int)request->args.bulk_write.length;
    transfer->flags = request->args.bulk_write.zero_packet ? USB_TRANSFER_FLAG_ZERO_PACK : 0;
    transfer->callback = transfer_callback;
    transfer->context = &s_ctx.bulk_out_result;
    memcpy(transfer->data_buffer, request->buffer, request->args.bulk_write.length);

    bool submitted = false;
    ret = usb_host_transfer_submit(transfer);
    if (ret == ESP_OK) {
        submitted = true;
        ret = wait_for_transfer_completion(transfer,
                                           &s_ctx.bulk_out_result,
                                           request->args.bulk_write.ep_addr,
                                           false,
                                           0,
                                           pdMS_TO_TICKS(5000));
    }

    if (ret == ESP_OK) {
        ret = map_transfer_status(s_ctx.bulk_out_result.status);
        request->actual = s_ctx.bulk_out_result.actual_num_bytes;
    } else {
        request->actual = 0;
    }

    if (submitted && !s_ctx.bulk_out_result.completed) {
        set_state(BS_USB_STATE_ERROR);
        BS_LOGE("USB", "bulk write aborted without completion on ep %02x", request->args.bulk_write.ep_addr);
    }
    return ret;
}

static esp_err_t process_rcm_smash_stack(bs_usb_rcm_request_t *request)
{
    if (request == NULL || !s_ctx.rcm_claimed || s_ctx.device_handle == NULL || request->args.smash_stack.length == 0) {
        return ESP_ERR_INVALID_STATE;
    }

    usb_transfer_t *transfer = NULL;
    const size_t buffer_size = USB_SETUP_PACKET_SIZE + request->args.smash_stack.length;
    esp_err_t ret = usb_host_transfer_alloc(buffer_size, 0, &transfer);
    if (ret != ESP_OK || transfer == NULL) {
        return ret != ESP_OK ? ret : ESP_ERR_NO_MEM;
    }

    bs_usb_transfer_result_t *result = calloc(1, sizeof(*result));
    if (result == NULL) {
        usb_host_transfer_free(transfer);
        return ESP_ERR_NO_MEM;
    }

    transfer->device_handle = s_ctx.device_handle;
    transfer->bEndpointAddress = 0;
    transfer->num_bytes = (int)buffer_size;
    transfer->callback = transfer_callback;
    transfer->context = result;

    usb_setup_packet_t *setup = (usb_setup_packet_t *)transfer->data_buffer;
    setup->bmRequestType = USB_BM_REQUEST_TYPE_DIR_IN | USB_BM_REQUEST_TYPE_RECIP_ENDPOINT;
    setup->bRequest = USB_B_REQUEST_GET_STATUS;
    setup->wValue = 0;
    setup->wIndex = 0;
    setup->wLength = request->args.smash_stack.length;

    bool submitted = false;
    ret = usb_host_transfer_submit_control(s_ctx.client_handle, transfer);
    if (ret == ESP_OK) {
        submitted = true;
        ret = wait_for_transfer_completion(transfer,
                                           result,
                                           0,
                                           true,
                                           pdMS_TO_TICKS(10),
                                           pdMS_TO_TICKS(1000));
    }

    if (ret == ESP_OK) {
        switch (result->status) {
        case USB_TRANSFER_STATUS_CANCELED:
        case USB_TRANSFER_STATUS_NO_DEVICE:
            ret = ESP_OK;
            break;
        default:
            ret = ESP_FAIL;
            break;
        }
    } else if (ret == ESP_ERR_TIMEOUT || ret == ESP_ERR_NOT_FOUND) {
        // After the payload lands, the target often drops off USB before the
        // control request can complete. Treat that as a successful trigger.
        BS_LOGI("USB", "stack smash ended with %s; treating as expected disconnect", esp_err_to_name(ret));
        ret = ESP_OK;
    }

    if (!submitted || result->completed) {
        usb_host_transfer_free(transfer);
        free(result);
    } else {
        xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
        s_ctx.deferred_smash_transfer = transfer;
        s_ctx.deferred_smash_result = result;
        xSemaphoreGive(s_ctx.lock);
        if (ret == ESP_OK) {
            BS_LOGI("USB", "deferring smash transfer cleanup until device close");
        } else {
            set_state(BS_USB_STATE_ERROR);
            BS_LOGE("USB", "stack smash control request aborted without completion");
        }
    }
    return ret;
}

static void process_rcm_request(bs_usb_rcm_request_t *request)
{
    esp_err_t ret = ESP_ERR_INVALID_ARG;

    if (request == NULL) {
        return;
    }
    if (request->cancelled) {
        signal_rcm_request(request, ESP_ERR_TIMEOUT);
        return;
    }

    switch (request->type) {
    case BS_USB_RCM_REQ_ACQUIRE:
        ret = process_rcm_acquire(request);
        break;
    case BS_USB_RCM_REQ_RELEASE:
        ret = release_claimed_interface();
        break;
    case BS_USB_RCM_REQ_BULK_READ:
        ret = process_rcm_bulk_read(request);
        break;
    case BS_USB_RCM_REQ_BULK_WRITE:
        ret = process_rcm_bulk_write(request);
        break;
    case BS_USB_RCM_REQ_SMASH_STACK:
        ret = process_rcm_smash_stack(request);
        break;
    default:
        break;
    }

    signal_rcm_request(request, ret);
}

static void handle_open(void)
{
    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    uint8_t dev_addr = s_ctx.pending_dev_addr;
    s_ctx.pending_open = false;
    xSemaphoreGive(s_ctx.lock);

    if (dev_addr == 0 || s_ctx.client_handle == NULL) {
        return;
    }

    usb_device_handle_t device_handle = NULL;
    if (usb_host_device_open(s_ctx.client_handle, dev_addr, &device_handle) != ESP_OK) {
        set_state(BS_USB_STATE_ERROR);
        return;
    }

    usb_device_info_t info = {0};
    const usb_device_desc_t *desc = NULL;
    if (usb_host_device_info(device_handle, &info) != ESP_OK ||
        usb_host_get_device_descriptor(device_handle, &desc) != ESP_OK) {
        usb_host_device_close(s_ctx.client_handle, device_handle);
        set_state(BS_USB_STATE_ERROR);
        return;
    }

    bs_usb_device_snapshot_t snapshot = {
        .attached = true,
        .dev_addr = dev_addr,
        .vid = desc->idVendor,
        .pid = desc->idProduct,
        .speed = info.speed,
        .configuration_value = info.bConfigurationValue,
    };

    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    s_ctx.device_handle = device_handle;
    s_ctx.snapshot = snapshot;
    clear_rcm_state_locked();
    xSemaphoreGive(s_ctx.lock);

    set_state(BS_USB_STATE_DEVICE_ATTACHED);
    post_device(&snapshot, true);
    BS_LOGI("USB", "device attached addr=%u vid=%04x pid=%04x", snapshot.dev_addr, snapshot.vid, snapshot.pid);
}

static void handle_close(void)
{
    bs_usb_device_snapshot_t snapshot = {0};
    usb_host_client_handle_t client_handle = NULL;
    usb_device_handle_t device_handle = NULL;
    uint8_t interface_number = 0;
    bool claimed = false;

    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    s_ctx.pending_close = false;
    snapshot = s_ctx.snapshot;
    client_handle = s_ctx.client_handle;
    device_handle = s_ctx.device_handle;
    interface_number = s_ctx.rcm_device.interface_number;
    claimed = s_ctx.rcm_claimed;
    memset(&s_ctx.snapshot, 0, sizeof(s_ctx.snapshot));
    s_ctx.device_handle = NULL;
    clear_rcm_state_locked();
    xSemaphoreGive(s_ctx.lock);

    if (claimed && client_handle != NULL && device_handle != NULL) {
        esp_err_t ret = usb_host_interface_release(client_handle, device_handle, interface_number);
        if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE && ret != ESP_ERR_NOT_FOUND) {
            BS_LOGW("USB", "failed to release interface %u on close (%s)", interface_number, esp_err_to_name(ret));
        }
    }

    if (device_handle != NULL && client_handle != NULL) {
        usb_host_device_close(client_handle, device_handle);
    }

    cleanup_rcm_bulk_transfers();
    cleanup_deferred_smash_transfer();

    if (!s_ctx.shutdown_requested) {
        set_state(BS_USB_STATE_WAITING);
    }
    post_device(&snapshot, false);
    BS_LOGI("USB", "device removed");
}

static void usb_client_task(void *arg)
{
    (void)arg;

    usb_host_client_config_t client_config = {
        .is_synchronous = false,
        .max_num_event_msg = 5,
        .async = {
            .client_event_callback = client_event_cb,
            .callback_arg = NULL,
        },
    };

    if (usb_host_client_register(&client_config, &s_ctx.client_handle) != ESP_OK) {
        set_state(BS_USB_STATE_ERROR);
        vTaskDelete(NULL);
        return;
    }

    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    s_ctx.client_registered = true;
    xSemaphoreGive(s_ctx.lock);

    while (true) {
        bool pending_open = false;
        bool pending_close = false;
        bool shutdown_requested = false;

        xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
        pending_open = s_ctx.pending_open;
        pending_close = s_ctx.pending_close;
        shutdown_requested = s_ctx.shutdown_requested;
        xSemaphoreGive(s_ctx.lock);

        if (pending_open) {
            handle_open();
        }
        if (pending_close) {
            handle_close();
        }

        bs_usb_rcm_request_t *request = NULL;
        if (xQueueReceive(s_ctx.rcm_queue, &request, 0) == pdTRUE) {
            process_rcm_request(request);
            release_rcm_request(request);
            continue;
        }

        if (shutdown_requested) {
            if (s_ctx.device_handle != NULL) {
                handle_close();
            }
            break;
        }

        esp_err_t ret = usb_host_client_handle_events(s_ctx.client_handle, pdMS_TO_TICKS(20));
        if (ret != ESP_OK && ret != ESP_ERR_TIMEOUT) {
            set_state(BS_USB_STATE_ERROR);
            if (s_ctx.device_handle != NULL) {
                handle_close();
            }
            break;
        }
    }

    reject_pending_rcm_requests(ESP_ERR_INVALID_STATE);
    usb_host_client_deregister(s_ctx.client_handle);
    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    s_ctx.client_registered = false;
    s_ctx.client_handle = NULL;
    xSemaphoreGive(s_ctx.lock);
    vTaskDelete(NULL);
}

static void usb_lib_task(void *arg)
{
    (void)arg;

    usb_host_config_t host_config = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
    };
    if (usb_host_install(&host_config) != ESP_OK) {
        set_state(BS_USB_STATE_ERROR);
        vTaskDelete(NULL);
        return;
    }

    if (xTaskCreate(usb_client_task, "bs_usb_client", 6144, NULL, 4, &s_ctx.client_task) != pdPASS) {
        usb_host_uninstall();
        set_state(BS_USB_STATE_ERROR);
        vTaskDelete(NULL);
        return;
    }

    set_state(BS_USB_STATE_WAITING);

    bool done = false;
    while (!done) {
        uint32_t flags = 0;
        esp_err_t ret = usb_host_lib_handle_events(pdMS_TO_TICKS(100), &flags);
        if (ret != ESP_OK && ret != ESP_ERR_TIMEOUT) {
            set_state(BS_USB_STATE_ERROR);
            break;
        }

        bool shutdown_requested = false;
        bool client_registered = false;
        xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
        shutdown_requested = s_ctx.shutdown_requested;
        client_registered = s_ctx.client_registered;
        xSemaphoreGive(s_ctx.lock);

        if (shutdown_requested && !client_registered) {
            if (usb_host_device_free_all() == ESP_OK) {
                done = true;
            }
        }

        if ((flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) && shutdown_requested) {
            if (usb_host_device_free_all() == ESP_OK) {
                done = true;
            }
        }

        if ((flags & USB_HOST_LIB_EVENT_FLAGS_ALL_FREE) && shutdown_requested) {
            done = true;
        }
    }

    usb_host_uninstall();
    cleanup_rcm_bulk_transfers();
    cleanup_deferred_smash_transfer();
    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    s_ctx.lib_task = NULL;
    s_ctx.client_task = NULL;
    s_ctx.shutdown_requested = false;
    memset(&s_ctx.snapshot, 0, sizeof(s_ctx.snapshot));
    clear_rcm_state_locked();
    xSemaphoreGive(s_ctx.lock);
    set_state(BS_USB_STATE_OFF);
    vTaskDelete(NULL);
}

static esp_err_t submit_rcm_request(bs_usb_rcm_request_t *request)
{
    if (request == NULL || request->completion == NULL || s_ctx.rcm_queue == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (s_ctx.client_task == NULL || s_ctx.client_handle == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    retain_rcm_request(request);
    if (xQueueSend(s_ctx.rcm_queue, &request, pdMS_TO_TICKS(1000)) != pdTRUE) {
        release_rcm_request(request);
        return ESP_ERR_TIMEOUT;
    }

    if (xSemaphoreTake(request->completion, pdMS_TO_TICKS(10000)) != pdTRUE) {
        request->cancelled = true;
        abort_active_rcm_io();
        return ESP_ERR_TIMEOUT;
    }

    return request->result;
}

esp_err_t bs_usb_host_init(QueueHandle_t app_queue)
{
    if (app_queue == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(&s_ctx, 0, sizeof(s_ctx));
    s_ctx.app_queue = app_queue;
    s_ctx.state = BS_USB_STATE_OFF;
    s_ctx.lock = xSemaphoreCreateMutex();
    if (s_ctx.lock == NULL) {
        return ESP_ERR_NO_MEM;
    }

    s_ctx.rcm_queue = xQueueCreate(1, sizeof(bs_usb_rcm_request_t *));
    if (s_ctx.rcm_queue == NULL) {
        vSemaphoreDelete(s_ctx.lock);
        s_ctx.lock = NULL;
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}

esp_err_t bs_usb_host_start(void)
{
    if (s_ctx.lock == NULL || s_ctx.rcm_queue == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    if (s_ctx.state != BS_USB_STATE_OFF) {
        return ESP_ERR_INVALID_STATE;
    }

    set_state(BS_USB_STATE_STARTING);
    if (xTaskCreate(usb_lib_task, "bs_usb_lib", 4096, NULL, 3, &s_ctx.lib_task) != pdPASS) {
        set_state(BS_USB_STATE_ERROR);
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}

esp_err_t bs_usb_host_stop(void)
{
    if (s_ctx.state == BS_USB_STATE_OFF) {
        return ESP_OK;
    }

    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    s_ctx.shutdown_requested = true;
    xSemaphoreGive(s_ctx.lock);

    set_state(BS_USB_STATE_STOPPING);
    if (s_ctx.client_handle != NULL) {
        usb_host_client_unblock(s_ctx.client_handle);
    }
    return ESP_OK;
}

bs_usb_state_t bs_usb_host_state(void)
{
    return s_ctx.state;
}

bool bs_usb_host_is_attached(void)
{
    return s_ctx.snapshot.attached;
}

void bs_usb_host_get_snapshot(bs_usb_device_snapshot_t *out_snapshot)
{
    if (out_snapshot == NULL) {
        return;
    }

    xSemaphoreTake(s_ctx.lock, portMAX_DELAY);
    *out_snapshot = s_ctx.snapshot;
    xSemaphoreGive(s_ctx.lock);
}

esp_err_t bs_usb_host_rcm_acquire(uint8_t dev_addr, bs_usb_rcm_device_t *out_device)
{
    if (out_device == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    bs_usb_rcm_request_t *request = allocate_rcm_request(BS_USB_RCM_REQ_ACQUIRE);
    if (request == NULL) {
        return ESP_ERR_NO_MEM;
    }

    request->args.acquire.dev_addr = dev_addr;
    esp_err_t ret = submit_rcm_request(request);
    if (ret == ESP_OK) {
        *out_device = request->acquired_device;
    }
    release_rcm_request(request);
    return ret;
}

esp_err_t bs_usb_host_rcm_release(void)
{
    bs_usb_rcm_request_t *request = allocate_rcm_request(BS_USB_RCM_REQ_RELEASE);
    if (request == NULL) {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t ret = submit_rcm_request(request);
    release_rcm_request(request);
    return ret;
}

esp_err_t bs_usb_host_rcm_cancel(void)
{
    abort_active_rcm_io();
    return ESP_OK;
}

esp_err_t bs_usb_host_rcm_bulk_read(uint8_t ep_addr, uint16_t max_packet_size, uint8_t *data, size_t length, size_t *actual)
{
    if (data == NULL || actual == NULL || length == 0 || max_packet_size == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    bs_usb_rcm_request_t *request = allocate_rcm_request(BS_USB_RCM_REQ_BULK_READ);
    if (request == NULL) {
        return ESP_ERR_NO_MEM;
    }

    request->args.bulk_read.ep_addr = ep_addr;
    request->args.bulk_read.max_packet_size = max_packet_size;
    request->args.bulk_read.length = length;
    esp_err_t ret = allocate_rcm_request_buffer(request, length);
    if (ret != ESP_OK) {
        release_rcm_request(request);
        return ret;
    }

    request->args.bulk_read.data = request->buffer;

    ret = submit_rcm_request(request);
    if (ret == ESP_OK && request->actual > 0) {
        memcpy(data, request->buffer, request->actual);
    }
    *actual = ret == ESP_OK ? request->actual : 0;
    release_rcm_request(request);
    return ret;
}

esp_err_t bs_usb_host_rcm_bulk_write(uint8_t ep_addr, const uint8_t *data, size_t length, size_t *actual, bool zero_packet)
{
    if (data == NULL || actual == NULL || length == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    bs_usb_rcm_request_t *request = allocate_rcm_request(BS_USB_RCM_REQ_BULK_WRITE);
    if (request == NULL) {
        return ESP_ERR_NO_MEM;
    }

    request->args.bulk_write.ep_addr = ep_addr;
    request->args.bulk_write.length = length;
    request->args.bulk_write.zero_packet = zero_packet;
    esp_err_t ret = allocate_rcm_request_buffer(request, length);
    if (ret != ESP_OK) {
        release_rcm_request(request);
        return ret;
    }

    memcpy(request->buffer, data, length);
    request->args.bulk_write.data = request->buffer;

    ret = submit_rcm_request(request);
    *actual = ret == ESP_OK ? request->actual : 0;
    release_rcm_request(request);
    return ret;
}

esp_err_t bs_usb_host_rcm_smash_stack(uint16_t length)
{
    if (length == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    bs_usb_rcm_request_t *request = allocate_rcm_request(BS_USB_RCM_REQ_SMASH_STACK);
    if (request == NULL) {
        return ESP_ERR_NO_MEM;
    }

    request->args.smash_stack.length = length;
    esp_err_t ret = submit_rcm_request(request);
    release_rcm_request(request);
    return ret;
}
