#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "platform.h"

typedef struct {
    uint32_t uptime_ms;
    bool lcd_ready;
    bool uart_ready;
    bool i2c_ready;
    bool keyboard_ready;
    bool storage_mounted;
    bs_heap_metrics_t heap;
    bs_usb_state_t usb_state;
    bool usb_attached;
    bs_battery_snapshot_t battery;
    bs_keyboard_snapshot_t keyboard;
} bs_diag_snapshot_t;

void bs_diag_collect(bs_diag_snapshot_t *out_snapshot);
const char *bs_diag_error_string(bs_error_t error);
