#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "esp_err.h"

#include "bs_types.h"

typedef struct {
    bool adc_ready;
    bool calibration_ready;
    int raw_avg;
    int pin_mv;
    int battery_mv;
    int sample_count;
    int offset_mv;
} bs_battery_snapshot_t;

typedef struct {
    bool ready;
    bool irq_pending;
    bool fn_held;
    uint32_t irq_count;
    uint32_t event_count;
    uint8_t last_raw_code;
    uint8_t last_row;
    uint8_t last_col;
    bool last_pressed;
    bs_key_action_t last_action;
} bs_keyboard_snapshot_t;

esp_err_t bs_platform_init(void);
esp_err_t bs_platform_apply_config(void);
void bs_platform_feed_watchdog(void);
void bs_platform_set_wakeup_semaphore(SemaphoreHandle_t wake_signal);
bool bs_platform_poll_key(bs_key_action_t *out_action);
bool bs_platform_keyboard_ready(void);
bool bs_platform_uart_ready(void);
bool bs_platform_i2c_ready(void);
bool bs_platform_lcd_ready(void);
bool bs_platform_battery_read(int *battery_mv);
bool bs_platform_get_battery_snapshot(bs_battery_snapshot_t *out_snapshot);
void bs_platform_get_keyboard_snapshot(bs_keyboard_snapshot_t *out_snapshot);
void bs_platform_get_heap_metrics(bs_heap_metrics_t *out_metrics);
esp_err_t bs_platform_render_frame(const bs_ui_frame_t *frame);
uint32_t bs_platform_millis(void);
