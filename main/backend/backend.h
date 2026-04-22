#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"

#include "bs_types.h"
#include "esp_err.h"

typedef struct {
    bs_backend_state_t state;
    bs_error_t error;
    size_t bytes_sent;
    size_t bytes_total;
    size_t payload_size;
    int attempt;
    bool device_id_valid;
    uint8_t device_id[BS_RCM_DEVICE_ID_LEN];
} bs_backend_snapshot_t;

esp_err_t bs_backend_init(void);
esp_err_t bs_backend_start(const char *payload_path, const bs_usb_device_snapshot_t *device);
void bs_backend_cancel(void);
void bs_backend_get_snapshot(bs_backend_snapshot_t *out_snapshot);
esp_err_t bs_backend_wait_for_update(TickType_t timeout_ticks);
bs_backend_state_t bs_backend_state(void);
bool bs_backend_is_active(void);
bool bs_backend_validate_device(const bs_usb_device_snapshot_t *device);
