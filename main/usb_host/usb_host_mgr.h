#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#include "app_events.h"
#include "bs_types.h"
#include "esp_err.h"

typedef struct {
    uint8_t interface_number;
    uint8_t alternate_setting;
    uint8_t bulk_in_ep;
    uint8_t bulk_out_ep;
    uint16_t bulk_in_mps;
    uint16_t bulk_out_mps;
} bs_usb_rcm_device_t;

esp_err_t bs_usb_host_init(QueueHandle_t app_queue);
esp_err_t bs_usb_host_start(void);
esp_err_t bs_usb_host_stop(void);
bs_usb_state_t bs_usb_host_state(void);
bool bs_usb_host_is_attached(void);
void bs_usb_host_get_snapshot(bs_usb_device_snapshot_t *out_snapshot);
esp_err_t bs_usb_host_rcm_acquire(uint8_t dev_addr, bs_usb_rcm_device_t *out_device);
esp_err_t bs_usb_host_rcm_release(void);
esp_err_t bs_usb_host_rcm_cancel(void);
esp_err_t bs_usb_host_rcm_bulk_read(uint8_t ep_addr, uint16_t max_packet_size, uint8_t *data, size_t length, size_t *actual);
esp_err_t bs_usb_host_rcm_bulk_write(uint8_t ep_addr, const uint8_t *data, size_t length, size_t *actual, bool zero_packet);
esp_err_t bs_usb_host_rcm_smash_stack(uint16_t length);
