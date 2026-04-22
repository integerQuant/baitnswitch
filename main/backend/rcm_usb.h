#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

typedef struct {
    uint8_t dev_addr;
    uint8_t interface_number;
    uint8_t alternate_setting;
    uint8_t bulk_in_ep;
    uint8_t bulk_out_ep;
    uint16_t bulk_in_mps;
    uint16_t bulk_out_mps;
    bool opened;
} rcm_device_t;

esp_err_t rcm_usb_init(void);
esp_err_t rcm_usb_open_device(uint8_t dev_addr, rcm_device_t *out_device);
void rcm_usb_close_device(rcm_device_t *device);
void rcm_usb_cancel(void);
esp_err_t rcm_usb_read_device_id(rcm_device_t *device, uint8_t *data, size_t length);
esp_err_t rcm_usb_bulk_write(rcm_device_t *device, const uint8_t *data, size_t length, size_t *written);
esp_err_t rcm_usb_smash_stack(rcm_device_t *device, uint16_t length);
