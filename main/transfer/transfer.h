#pragma once

#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#include "app_events.h"
#include "bs_types.h"
#include "esp_err.h"

esp_err_t bs_transfer_init(QueueHandle_t app_queue);
esp_err_t bs_transfer_start(const char *path, const bs_usb_device_snapshot_t *device);
void bs_transfer_cancel(void);
bs_transfer_state_t bs_transfer_state(void);
bool bs_transfer_is_active(void);
