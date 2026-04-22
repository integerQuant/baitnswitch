#include "platform.h"

#include "sdkconfig.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/i2c.h"
#include "driver/spi_master.h"
#include "driver/uart.h"
#include "esp_attr.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "app_config.h"
#include "bs_log.h"
#include "font5x7.h"

#define BS_PIN_LCD_BL 38
#define BS_PIN_LCD_RST 33
#define BS_PIN_LCD_DC 34
#define BS_PIN_LCD_MOSI 35
#define BS_PIN_LCD_SCK 36
#define BS_PIN_LCD_CS 37
#define BS_PIN_KEYBOARD_INT 11
#define BS_PIN_I2C_SDA 8
#define BS_PIN_I2C_SCL 9
#define BS_PIN_UART_RX 13
#define BS_PIN_UART_TX 15
#define BS_PIN_BATTERY_ADC 10

#define BS_LCD_HOST SPI2_HOST
#define BS_LCD_H_RES 240
#define BS_LCD_V_RES 135
#define BS_LCD_PIXEL_CLOCK_HZ (40 * 1000 * 1000)
#define BS_LCD_BK_LIGHT_ON_LEVEL 1
#define BS_LCD_BK_LIGHT_OFF_LEVEL 0

#define BS_TCA8418_ADDR 0x34
#define BS_TCA_REG_CFG 0x01
#define BS_TCA_REG_INT_STAT 0x02
#define BS_TCA_REG_KEY_LCK_EC 0x03
#define BS_TCA_REG_KEY_EVENT_A 0x04
#define BS_TCA_REG_KP_GPIO_1 0x1D
#define BS_TCA_REG_KP_GPIO_2 0x1E
#define BS_TCA_REG_KP_GPIO_3 0x1F
#define BS_TCA_REG_GPI_EM_1 0x20
#define BS_TCA_REG_GPI_EM_2 0x21
#define BS_TCA_REG_GPI_EM_3 0x22
#define BS_TCA_REG_GPIO_DIR_1 0x23
#define BS_TCA_REG_GPIO_DIR_2 0x24
#define BS_TCA_REG_GPIO_DIR_3 0x25
#define BS_TCA_REG_GPIO_INT_LVL_1 0x26
#define BS_TCA_REG_GPIO_INT_LVL_2 0x27
#define BS_TCA_REG_GPIO_INT_LVL_3 0x28
#define BS_TCA_REG_DEBOUNCE_DIS_1 0x29
#define BS_TCA_REG_DEBOUNCE_DIS_2 0x2A
#define BS_TCA_REG_DEBOUNCE_DIS_3 0x2B
#define BS_TCA_REG_GPIO_PULL_1 0x2C
#define BS_TCA_REG_GPIO_PULL_2 0x2D
#define BS_TCA_REG_GPIO_PULL_3 0x2E

#define BS_KEY_ACTION_QUEUE_LEN 8
#define BS_KEYBOARD_POLL_FALLBACK_MS 100
#define BS_LCD_TITLE_HEIGHT 14
#define BS_LCD_FOOTER_HEIGHT 14
#define BS_LCD_LINE_HEIGHT 10
#define BS_LCD_PROGRESS_BAR_HEIGHT 3
#define BS_LCD_CHAR_WIDTH 6
#define BS_LCD_CHAR_HEIGHT 8
#define BS_LCD_RENDER_DIRTY_ROW_THRESHOLD 72
#define BS_LCD_RENDER_MAX_PARTIAL_BANDS 6
#define BS_BATTERY_CACHE_MS 750U
#define BS_HEAP_CACHE_MS 250U
#define BS_UART_FRAME_BUFFER_SIZE ((BS_UI_MAX_LINES * BS_UI_MAX_SEGMENTS * BS_UI_SEGMENT_LEN) + 256U)

typedef struct {
    int start_y;
    int end_y;
} bs_lcd_dirty_band_t;

typedef struct {
    bool uart_ready;
    bool i2c_ready;
    bool keyboard_ready;
    bool battery_ready;
    bool battery_cali_ready;
    bool lcd_ready;
    bool lcd_backlight_on;
    bool fn_held;
    bool last_frame_valid;
    bool battery_snapshot_valid;
    bool battery_snapshot_available;
    bool heap_metrics_valid;
    volatile bool keyboard_irq_pending;
    volatile uint32_t keyboard_irq_count;
    uint32_t keyboard_event_count;
    uint32_t keyboard_last_poll_ms;
    uint32_t battery_snapshot_ms;
    uint32_t heap_metrics_ms;
    uint8_t last_raw_code;
    uint8_t last_row;
    uint8_t last_col;
    bool last_pressed;
    bs_key_action_t last_action;
    bs_key_action_t key_queue[BS_KEY_ACTION_QUEUE_LEN];
    size_t key_queue_head;
    size_t key_queue_count;
    SemaphoreHandle_t wake_signal;
    adc_oneshot_unit_handle_t adc_handle;
    adc_cali_handle_t adc_cali_handle;
    adc_channel_t adc_channel;
    adc_unit_t adc_unit;
    esp_lcd_panel_io_handle_t lcd_io_handle;
    esp_lcd_panel_handle_t lcd_panel_handle;
    uint16_t *lcd_framebuffer;
    bs_ui_frame_t last_frame;
    bs_battery_snapshot_t battery_snapshot;
    bs_heap_metrics_t heap_metrics;
} bs_platform_ctx_t;

static bs_platform_ctx_t s_ctx;
static portMUX_TYPE s_keyboard_irq_lock = portMUX_INITIALIZER_UNLOCKED;

static const char *reset_reason_name(esp_reset_reason_t reason)
{
    switch (reason) {
    case ESP_RST_UNKNOWN:
        return "unknown";
    case ESP_RST_POWERON:
        return "poweron";
    case ESP_RST_EXT:
        return "external";
    case ESP_RST_SW:
        return "software";
    case ESP_RST_PANIC:
        return "panic";
    case ESP_RST_INT_WDT:
        return "int-wdt";
    case ESP_RST_TASK_WDT:
        return "task-wdt";
    case ESP_RST_WDT:
        return "wdt";
    case ESP_RST_DEEPSLEEP:
        return "deepsleep";
    case ESP_RST_BROWNOUT:
        return "brownout";
    case ESP_RST_SDIO:
        return "sdio";
    default:
        return "other";
    }
}

static void IRAM_ATTR keyboard_isr_handler(void *arg)
{
    (void)arg;

    portENTER_CRITICAL_ISR(&s_keyboard_irq_lock);
    s_ctx.keyboard_irq_pending = true;
    s_ctx.keyboard_irq_count++;
    portEXIT_CRITICAL_ISR(&s_keyboard_irq_lock);

    if (s_ctx.wake_signal != NULL) {
        BaseType_t higher_priority_task_woken = pdFALSE;
        xSemaphoreGiveFromISR(s_ctx.wake_signal, &higher_priority_task_woken);
        if (higher_priority_task_woken == pdTRUE) {
            portYIELD_FROM_ISR();
        }
    }
}

static inline uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r & 0xF8U) << 8) | ((g & 0xFCU) << 3) | ((b & 0xF8U) >> 3));
}

static inline uint16_t *lcd_pixel_ptr(int x, int y)
{
    return &s_ctx.lcd_framebuffer[(y * BS_LCD_H_RES) + x];
}

static int clamp_int(int value, int min_value, int max_value)
{
    if (value < min_value) {
        return min_value;
    }
    if (value > max_value) {
        return max_value;
    }
    return value;
}

static int lcd_progress_bar_y(int next_line_y, int footer_y)
{
    const int max_y = footer_y - BS_LCD_PROGRESS_BAR_HEIGHT - 1;
    return clamp_int(next_line_y, 0, max_y);
}

static int lcd_progress_bar_y_for_line_count(size_t line_count)
{
    const int body_y = BS_LCD_TITLE_HEIGHT;
    const int footer_y = BS_LCD_V_RES - BS_LCD_FOOTER_HEIGHT;
    int next_line_y = body_y + 5;

    for (size_t i = 0; i < line_count && next_line_y + BS_LCD_CHAR_HEIGHT <= footer_y; ++i) {
        next_line_y += BS_LCD_LINE_HEIGHT;
    }

    return lcd_progress_bar_y(next_line_y, footer_y);
}

static void invalidate_cached_metrics(void)
{
    s_ctx.battery_snapshot_valid = false;
    s_ctx.battery_snapshot_available = false;
    s_ctx.heap_metrics_valid = false;
}

static bool ui_frame_equal(const bs_ui_frame_t *left, const bs_ui_frame_t *right)
{
    return left != NULL && right != NULL && memcmp(left, right, sizeof(*left)) == 0;
}

static bool ui_line_equal(const bs_ui_line_t *left, const bs_ui_line_t *right)
{
    return left != NULL && right != NULL && memcmp(left, right, sizeof(*left)) == 0;
}

static void add_dirty_band(bs_lcd_dirty_band_t *bands, size_t *band_count, int start_y, int end_y)
{
    if (bands == NULL || band_count == NULL) {
        return;
    }

    start_y = clamp_int(start_y, 0, BS_LCD_V_RES);
    end_y = clamp_int(end_y, 0, BS_LCD_V_RES);
    if (start_y >= end_y) {
        return;
    }

    if (*band_count > 0) {
        bs_lcd_dirty_band_t *last_band = &bands[*band_count - 1U];
        if (start_y <= last_band->end_y) {
            if (end_y > last_band->end_y) {
                last_band->end_y = end_y;
            }
            return;
        }
    }

    if (*band_count >= (size_t)(BS_UI_MAX_LINES + 2U)) {
        bands[0].start_y = 0;
        bands[0].end_y = BS_LCD_V_RES;
        *band_count = 1;
        return;
    }

    bands[*band_count].start_y = start_y;
    bands[*band_count].end_y = end_y;
    (*band_count)++;
}

static size_t total_dirty_rows(const bs_lcd_dirty_band_t *bands, size_t band_count)
{
    size_t total_rows = 0;
    if (bands == NULL) {
        return 0;
    }

    for (size_t i = 0; i < band_count; ++i) {
        if (bands[i].end_y > bands[i].start_y) {
            total_rows += (size_t)(bands[i].end_y - bands[i].start_y);
        }
    }

    return total_rows;
}

static void collect_dirty_bands(const bs_ui_frame_t *previous_frame,
                                const bs_ui_frame_t *frame,
                                bs_lcd_dirty_band_t *bands,
                                size_t *band_count)
{
    const int panel_y = 0;
    const int panel_h = BS_LCD_V_RES;
    const int body_y = panel_y + BS_LCD_TITLE_HEIGHT;
    const int footer_y = panel_y + panel_h - BS_LCD_FOOTER_HEIGHT;

    if (bands == NULL || band_count == NULL || previous_frame == NULL || frame == NULL) {
        return;
    }

    *band_count = 0;

    if (memcmp(previous_frame->title, frame->title, sizeof(frame->title)) != 0) {
        add_dirty_band(bands, band_count, 0, body_y + 1);
    }

    for (size_t i = 0; i < BS_UI_MAX_LINES; ++i) {
        const bool previous_used = i < previous_frame->line_count;
        const bool current_used = i < frame->line_count;
        if (!previous_used && !current_used) {
            continue;
        }

        if (!previous_used || !current_used || !ui_line_equal(&previous_frame->lines[i], &frame->lines[i])) {
            const int line_y = body_y + 5 + ((int)i * BS_LCD_LINE_HEIGHT);
            add_dirty_band(bands, band_count, line_y - 1, line_y - 1 + BS_LCD_LINE_HEIGHT);
        }
    }

    if (memcmp(previous_frame->footer, frame->footer, sizeof(frame->footer)) != 0) {
        add_dirty_band(bands, band_count, footer_y, BS_LCD_V_RES);
    }

    if (previous_frame->progress_percent != frame->progress_percent ||
        ((previous_frame->progress_percent >= 0 || frame->progress_percent >= 0) &&
         previous_frame->line_count != frame->line_count)) {
        const int previous_bar_y = previous_frame->progress_percent >= 0 ?
                                       lcd_progress_bar_y_for_line_count(previous_frame->line_count) :
                                       footer_y;
        const int current_bar_y = frame->progress_percent >= 0 ?
                                      lcd_progress_bar_y_for_line_count(frame->line_count) :
                                      footer_y;
        const int progress_start_y = previous_bar_y < current_bar_y ? previous_bar_y : current_bar_y;
        add_dirty_band(bands, band_count, progress_start_y - 1, footer_y);
    }
}

static esp_err_t lcd_flush_band(const bs_lcd_dirty_band_t *band)
{
    if (band == NULL || band->start_y >= band->end_y) {
        return ESP_ERR_INVALID_ARG;
    }

    return esp_lcd_panel_draw_bitmap(s_ctx.lcd_panel_handle,
                                     0,
                                     band->start_y,
                                     BS_LCD_H_RES,
                                     band->end_y,
                                     s_ctx.lcd_framebuffer + ((size_t)band->start_y * BS_LCD_H_RES));
}

static void collect_heap_metrics(bs_heap_metrics_t *out_metrics)
{
    if (out_metrics == NULL) {
        return;
    }

    out_metrics->free_bytes = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    out_metrics->largest_block_bytes = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    out_metrics->min_free_bytes = heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT);
}

static esp_err_t tca_write_reg(uint8_t reg, uint8_t value)
{
    uint8_t data[2] = {reg, value};
    return i2c_master_write_to_device(I2C_NUM_0, BS_TCA8418_ADDR, data, sizeof(data), pdMS_TO_TICKS(20));
}

static esp_err_t tca_read_reg(uint8_t reg, uint8_t *value)
{
    return i2c_master_write_read_device(I2C_NUM_0, BS_TCA8418_ADDR, &reg, 1, value, 1, pdMS_TO_TICKS(20));
}

static void remap_key(uint8_t *row, uint8_t *col)
{
    uint8_t mapped_col = (uint8_t)((*row) * 2U);
    if (*col > 3U) {
        mapped_col++;
    }

    uint8_t mapped_row = (uint8_t)((*col + 4U) % 4U);
    *row = mapped_row;
    *col = mapped_col;
}

static void lcd_fill_screen(uint16_t color)
{
    if (s_ctx.lcd_framebuffer == NULL) {
        return;
    }

    for (size_t i = 0; i < (size_t)(BS_LCD_H_RES * BS_LCD_V_RES); ++i) {
        s_ctx.lcd_framebuffer[i] = color;
    }
}

static void lcd_fill_rect(int x, int y, int width, int height, uint16_t color)
{
    if (s_ctx.lcd_framebuffer == NULL || width <= 0 || height <= 0) {
        return;
    }

    if (x < 0) {
        width += x;
        x = 0;
    }
    if (y < 0) {
        height += y;
        y = 0;
    }
    if (x >= BS_LCD_H_RES || y >= BS_LCD_V_RES) {
        return;
    }
    if (width <= 0 || height <= 0) {
        return;
    }
    if (x + width > BS_LCD_H_RES) {
        width = BS_LCD_H_RES - x;
    }
    if (y + height > BS_LCD_V_RES) {
        height = BS_LCD_V_RES - y;
    }

    for (int row = 0; row < height; ++row) {
        uint16_t *pixel = lcd_pixel_ptr(x, y + row);
        for (int col = 0; col < width; ++col) {
            pixel[col] = color;
        }
    }
}

static void lcd_fill_rounded_rect(int x, int y, int width, int height, int radius, bool round_top, bool round_bottom,
                                  uint16_t color)
{
    if (s_ctx.lcd_framebuffer == NULL || width <= 0 || height <= 0) {
        return;
    }

    if (radius <= 0 || (!round_top && !round_bottom)) {
        lcd_fill_rect(x, y, width, height, color);
        return;
    }

    if (radius * 2 > width) {
        radius = width / 2;
    }
    if (radius * 2 > height) {
        radius = height / 2;
    }

    for (int row = 0; row < height; ++row) {
        int py = y + row;
        if (py < 0 || py >= BS_LCD_V_RES) {
            continue;
        }

        for (int col = 0; col < width; ++col) {
            int px = x + col;
            if (px < 0 || px >= BS_LCD_H_RES) {
                continue;
            }

            bool cut_corner = false;
            if (radius > 0 && col < radius) {
                if (round_top && row < radius) {
                    int dx = radius - 1 - col;
                    int dy = radius - 1 - row;
                    cut_corner = (dx * dx) + (dy * dy) >= radius * radius;
                } else if (round_bottom && row >= height - radius) {
                    int dx = radius - 1 - col;
                    int dy = row - (height - radius);
                    cut_corner = (dx * dx) + (dy * dy) >= radius * radius;
                }
            } else if (radius > 0 && col >= width - radius) {
                if (round_top && row < radius) {
                    int dx = col - (width - radius);
                    int dy = radius - 1 - row;
                    cut_corner = (dx * dx) + (dy * dy) >= radius * radius;
                } else if (round_bottom && row >= height - radius) {
                    int dx = col - (width - radius);
                    int dy = row - (height - radius);
                    cut_corner = (dx * dx) + (dy * dy) >= radius * radius;
                }
            }

            if (!cut_corner) {
                *lcd_pixel_ptr(px, py) = color;
            }
        }
    }
}

static void lcd_draw_char(int x, int y, unsigned char ch, uint16_t fg, uint16_t bg)
{
    if (s_ctx.lcd_framebuffer == NULL) {
        return;
    }

    if (x + BS_LCD_CHAR_WIDTH <= 0 || y + BS_LCD_CHAR_HEIGHT <= 0 || x >= BS_LCD_H_RES || y >= BS_LCD_V_RES) {
        return;
    }

    const uint8_t *glyph = &bs_font_5x7[(size_t)ch * 5U];
    for (int col = 0; col < 5; ++col) {
        uint8_t bits = glyph[col];
        for (int row = 0; row < 8; ++row) {
            int px = x + col;
            int py = y + row;
            if (px < 0 || py < 0 || px >= BS_LCD_H_RES || py >= BS_LCD_V_RES) {
                continue;
            }
            *lcd_pixel_ptr(px, py) = (bits & (1U << row)) ? fg : bg;
        }
    }

    for (int row = 0; row < 8; ++row) {
        int px = x + 5;
        int py = y + row;
        if (px >= 0 && py >= 0 && px < BS_LCD_H_RES && py < BS_LCD_V_RES) {
            *lcd_pixel_ptr(px, py) = bg;
        }
    }
}

static void lcd_draw_text(int x, int y, const char *text, uint16_t fg, uint16_t bg)
{
    if (text == NULL) {
        return;
    }

    int cursor_x = x;
    size_t max_chars = (size_t)((BS_LCD_H_RES - x) / BS_LCD_CHAR_WIDTH);
    for (size_t i = 0; text[i] != '\0' && i < max_chars; ++i) {
        lcd_draw_char(cursor_x, y, (unsigned char)text[i], fg, bg);
        cursor_x += BS_LCD_CHAR_WIDTH;
    }
}

static int lcd_draw_text_clipped(int x, int y, const char *text, uint16_t fg, uint16_t bg, int max_x)
{
    if (text == NULL || x >= max_x) {
        return x;
    }

    int cursor_x = x;
    while (*text != '\0' && cursor_x + BS_LCD_CHAR_WIDTH <= max_x) {
        lcd_draw_char(cursor_x, y, (unsigned char)*text, fg, bg);
        cursor_x += BS_LCD_CHAR_WIDTH;
        text++;
    }

    return cursor_x;
}

static uint16_t lcd_style_fg(bs_ui_line_style_t style,
                             uint16_t color_text,
                             uint16_t color_success,
                             uint16_t color_warning,
                             uint16_t color_accent,
                             uint16_t color_highlight,
                             uint16_t color_muted,
                             uint16_t color_selected_fg)
{
    switch (style) {
    case BS_UI_LINE_STYLE_SUCCESS:
        return color_success;
    case BS_UI_LINE_STYLE_WARNING:
        return color_warning;
    case BS_UI_LINE_STYLE_ACCENT:
        return color_accent;
    case BS_UI_LINE_STYLE_HIGHLIGHT:
        return color_highlight;
    case BS_UI_LINE_STYLE_MUTED:
        return color_muted;
    case BS_UI_LINE_STYLE_SELECTED:
        return color_selected_fg;
    case BS_UI_LINE_STYLE_NORMAL:
    default:
        return color_text;
    }
}

static void lcd_render_frame(const bs_ui_frame_t *frame)
{
    const bs_runtime_config_t *config = bs_config_get();
    if (!config->lcd_enabled || !s_ctx.lcd_ready || frame == NULL || s_ctx.lcd_framebuffer == NULL) {
        return;
    }

    const uint16_t color_bg = rgb565(0, 0, 0);
    const uint16_t color_panel = rgb565(0, 0, 0);
    const uint16_t color_title_bg = rgb565(10, 185, 230);
    const uint16_t color_footer_bg = rgb565(255, 66, 41);
    const uint16_t color_text = rgb565(255, 255, 255);
    const uint16_t color_footer_text = rgb565(255, 255, 255);
    const uint16_t color_success = rgb565(0, 255, 64);
    const uint16_t color_warning = rgb565(255, 96, 96);
    const uint16_t color_accent = rgb565(255, 0, 255);
    const uint16_t color_highlight = rgb565(255, 255, 0);
    const uint16_t color_muted = rgb565(180, 180, 180);
    const uint16_t color_selected_bg = rgb565(0, 12, 32);
    const uint16_t color_selected_fg = rgb565(0, 168, 255);
    const uint16_t color_progress_bg = rgb565(72, 72, 72);
    const uint16_t color_progress_fill = rgb565(0, 220, 48);
    const char *footer_text = frame->footer[0] != '\0' ? frame->footer : "P: payloads L: logs D: diag";

    const int panel_x = 0;
    const int panel_y = 0;
    const int panel_w = BS_LCD_H_RES;
    const int panel_h = BS_LCD_V_RES;
    const int panel_radius = 12;
    const int body_y = panel_y + BS_LCD_TITLE_HEIGHT;
    const int footer_y = panel_y + panel_h - BS_LCD_FOOTER_HEIGHT;
    const int content_x = panel_x + 4;
    const int content_max_x = panel_x + panel_w - 4;
    const int title_x = panel_x + 4;
    const int footer_x = panel_x + 4;

    lcd_fill_screen(color_bg);
    lcd_fill_rounded_rect(panel_x, panel_y, panel_w, panel_h, panel_radius, true, true, color_panel);
    lcd_fill_rounded_rect(panel_x, panel_y, panel_w, BS_LCD_TITLE_HEIGHT, panel_radius, true, false, color_title_bg);
    lcd_fill_rounded_rect(panel_x, footer_y, panel_w, BS_LCD_FOOTER_HEIGHT, panel_radius, false, true, color_footer_bg);

    lcd_draw_text(title_x, panel_y + 3, frame->title, color_text, color_title_bg);

    int y = body_y + 5;
    for (size_t i = 0; i < frame->line_count && y + BS_LCD_CHAR_HEIGHT <= footer_y; ++i) {
        const bs_ui_line_t *line = &frame->lines[i];
        uint16_t bg = color_panel;
        int text_x = content_x;

        if (line->background_style == BS_UI_LINE_STYLE_SELECTED) {
            bg = color_selected_bg;
            lcd_fill_rect(panel_x, y - 1, panel_w, BS_LCD_LINE_HEIGHT, bg);
        }

        for (size_t segment_index = 0; segment_index < line->segment_count && text_x < content_max_x; ++segment_index) {
            const bs_ui_text_segment_t *segment = &line->segments[segment_index];
            uint16_t fg = line->background_style == BS_UI_LINE_STYLE_SELECTED ?
                              color_selected_fg :
                              lcd_style_fg(segment->style,
                                           color_text,
                                           color_success,
                                           color_warning,
                                           color_accent,
                                           color_highlight,
                                           color_muted,
                                           color_selected_fg);
            text_x = lcd_draw_text_clipped(text_x, y, segment->text, fg, bg, content_max_x);
        }

        y += BS_LCD_LINE_HEIGHT;
    }

    if (frame->progress_percent >= 0) {
        int bar_x = panel_x + 6;
        int bar_y = lcd_progress_bar_y(y, footer_y);
        int bar_w = panel_w - 12;
        int fill_w = (bar_w * frame->progress_percent) / 100;
        lcd_fill_rect(bar_x, bar_y, bar_w, BS_LCD_PROGRESS_BAR_HEIGHT, color_progress_bg);
        lcd_fill_rect(bar_x, bar_y, fill_w, BS_LCD_PROGRESS_BAR_HEIGHT, color_progress_fill);
    }

    lcd_draw_text_clipped(footer_x, footer_y + 4, footer_text, color_footer_text, color_footer_bg, panel_x + panel_w - 6);
}

static bs_key_action_t map_key_action(uint8_t row, uint8_t col, bool fn_held)
{
    (void)fn_held;

    if (row == 2 && col == 13) {
        return BS_KEY_SELECT;
    }
    if (row == 0 && col == 0) {
        return BS_KEY_BACK;
    }
    if (row == 2 && col == 11) {
        return BS_KEY_UP;
    }
    if (row == 3 && col == 10) {
        return BS_KEY_LEFT;
    }
    if (row == 3 && col == 11) {
        return BS_KEY_DOWN;
    }
    if (row == 3 && col == 12) {
        return BS_KEY_RIGHT;
    }
    if (row == 1 && col == 10) {
        return BS_KEY_PAYLOADS;
    }
    if (row == 2 && col == 10) {
        return BS_KEY_LOGS;
    }
    if (row == 2 && col == 4) {
        return BS_KEY_DIAGNOSTICS;
    }
    return BS_KEY_NONE;
}

static void queue_key_action(bs_key_action_t action)
{
    if (action == BS_KEY_NONE || s_ctx.key_queue_count >= BS_KEY_ACTION_QUEUE_LEN) {
        return;
    }

    size_t tail = (s_ctx.key_queue_head + s_ctx.key_queue_count) % BS_KEY_ACTION_QUEUE_LEN;
    s_ctx.key_queue[tail] = action;
    s_ctx.key_queue_count++;
}

static bool pop_key_action(bs_key_action_t *out_action)
{
    if (out_action == NULL || s_ctx.key_queue_count == 0) {
        return false;
    }

    *out_action = s_ctx.key_queue[s_ctx.key_queue_head];
    s_ctx.key_queue_head = (s_ctx.key_queue_head + 1U) % BS_KEY_ACTION_QUEUE_LEN;
    s_ctx.key_queue_count--;
    return true;
}

static size_t append_frame_text(char *buffer, size_t buffer_size, size_t used, const char *fmt, ...)
{
    if (buffer == NULL || buffer_size == 0 || fmt == NULL || used >= buffer_size) {
        return buffer_size > 0 ? buffer_size - 1U : 0U;
    }

    va_list args;
    va_start(args, fmt);
    int written = vsnprintf(buffer + used, buffer_size - used, fmt, args);
    va_end(args);
    if (written < 0) {
        return used;
    }

    const size_t available = buffer_size - used;
    const size_t stored = (size_t)written < available ? (size_t)written : available - 1U;
    return used + stored;
}

static void drain_keyboard_events(void)
{
    if (!s_ctx.keyboard_ready) {
        return;
    }

    for (size_t processed = 0; processed < 16; ++processed) {
        uint8_t available = 0;
        if (tca_read_reg(BS_TCA_REG_KEY_LCK_EC, &available) != ESP_OK || (available & 0x0FU) == 0) {
            break;
        }

        uint8_t event_raw = 0;
        if (tca_read_reg(BS_TCA_REG_KEY_EVENT_A, &event_raw) != ESP_OK) {
            break;
        }

        if ((event_raw & 0x7FU) == 0U) {
            break;
        }

        bool pressed = (event_raw & 0x80U) != 0U;
        uint8_t code = (uint8_t)((event_raw & 0x7FU) - 1U);
        uint8_t row = (uint8_t)(code / 10U);
        uint8_t col = (uint8_t)(code % 10U);
        remap_key(&row, &col);

        s_ctx.keyboard_event_count++;
        s_ctx.last_raw_code = code;
        s_ctx.last_row = row;
        s_ctx.last_col = col;
        s_ctx.last_pressed = pressed;
        s_ctx.last_action = BS_KEY_NONE;

        if (row == 2U && col == 0U) {
            s_ctx.fn_held = pressed;
        }

        if (pressed) {
            bs_key_action_t action = map_key_action(row, col, s_ctx.fn_held);
            s_ctx.last_action = action;
            queue_key_action(action);
        }

        (void)tca_write_reg(BS_TCA_REG_INT_STAT, 0x01);
    }

    uint32_t irq_count_before = s_ctx.keyboard_irq_count;
    uint8_t int_status = 0;
    if (tca_read_reg(BS_TCA_REG_INT_STAT, &int_status) == ESP_OK && (int_status & 0x01U) == 0U) {
        taskENTER_CRITICAL(&s_keyboard_irq_lock);
        if (s_ctx.keyboard_irq_count == irq_count_before) {
            s_ctx.keyboard_irq_pending = false;
        }
        taskEXIT_CRITICAL(&s_keyboard_irq_lock);
    }
}

static bool sample_battery_snapshot(bs_battery_snapshot_t *out_snapshot)
{
    if (out_snapshot == NULL) {
        return false;
    }

    memset(out_snapshot, 0, sizeof(*out_snapshot));
    out_snapshot->adc_ready = s_ctx.battery_ready;
    out_snapshot->calibration_ready = s_ctx.battery_cali_ready;

    const bs_runtime_config_t *config = bs_config_get();
    out_snapshot->sample_count = config->battery_sample_count;
    out_snapshot->offset_mv = config->battery_offset_mv;

    if (!s_ctx.battery_ready) {
        return false;
    }

    int raw_sum = 0;
    int pin_sum = 0;
    int valid_samples = 0;
    int valid_pin_samples = 0;
    for (int i = 0; i < config->battery_sample_count; ++i) {
        int raw = 0;
        if (adc_oneshot_read(s_ctx.adc_handle, s_ctx.adc_channel, &raw) != ESP_OK) {
            continue;
        }

        raw_sum += raw;
        valid_samples++;

        if (s_ctx.battery_cali_ready) {
            int pin_mv = 0;
            if (adc_cali_raw_to_voltage(s_ctx.adc_cali_handle, raw, &pin_mv) == ESP_OK) {
                pin_sum += pin_mv;
                valid_pin_samples++;
            }
        }
    }

    if (valid_samples == 0) {
        return false;
    }

    out_snapshot->raw_avg = raw_sum / valid_samples;
    if (s_ctx.battery_cali_ready && valid_pin_samples > 0) {
        out_snapshot->pin_mv = pin_sum / valid_pin_samples;
        int64_t battery_mv = (((int64_t)out_snapshot->pin_mv * (int64_t)config->battery_divider_numerator) /
                              (int64_t)config->battery_divider_denominator) +
                             (int64_t)config->battery_offset_mv;
        if (battery_mv > INT32_MAX) {
            battery_mv = INT32_MAX;
        } else if (battery_mv < INT32_MIN) {
            battery_mv = INT32_MIN;
        }
        out_snapshot->battery_mv = (int)battery_mv;
    } else {
        out_snapshot->calibration_ready = false;
    }

    return true;
}

static bool measure_battery(bs_battery_snapshot_t *out_snapshot)
{
    const uint32_t now = bs_platform_millis();
    if (s_ctx.battery_snapshot_valid && (now - s_ctx.battery_snapshot_ms) < BS_BATTERY_CACHE_MS) {
        if (out_snapshot != NULL) {
            *out_snapshot = s_ctx.battery_snapshot;
        }
        return s_ctx.battery_snapshot_available;
    }

    bs_battery_snapshot_t snapshot = {0};
    const bool available = sample_battery_snapshot(&snapshot);
    s_ctx.battery_snapshot = snapshot;
    s_ctx.battery_snapshot_ms = now;
    s_ctx.battery_snapshot_valid = true;
    s_ctx.battery_snapshot_available = available;

    if (out_snapshot != NULL) {
        *out_snapshot = snapshot;
    }
    return available;
}

static esp_err_t init_uart(void)
{
    const uart_config_t config = {
        .baud_rate = CONFIG_BAITNSWITCH_UART_BAUD_RATE,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    ESP_RETURN_ON_ERROR(uart_driver_install(CONFIG_BAITNSWITCH_UART_PORT_NUM, 4096, 0, 0, NULL, 0), "platform",
                        "uart_driver_install failed");
    ESP_RETURN_ON_ERROR(uart_param_config(CONFIG_BAITNSWITCH_UART_PORT_NUM, &config), "platform",
                        "uart_param_config failed");
    ESP_RETURN_ON_ERROR(uart_set_pin(CONFIG_BAITNSWITCH_UART_PORT_NUM, BS_PIN_UART_TX, BS_PIN_UART_RX,
                                     UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE),
                        "platform", "uart_set_pin failed");

    s_ctx.uart_ready = true;
    bs_log_attach_uart(CONFIG_BAITNSWITCH_UART_PORT_NUM);
    return ESP_OK;
}

static esp_err_t init_lcd(void)
{
    gpio_config_t bk_gpio_config = {
        .mode = GPIO_MODE_OUTPUT,
        .pin_bit_mask = 1ULL << BS_PIN_LCD_BL,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&bk_gpio_config), "platform", "lcd backlight gpio failed");
    gpio_set_level(BS_PIN_LCD_BL, BS_LCD_BK_LIGHT_OFF_LEVEL);

    spi_bus_config_t bus_cfg = {
        .sclk_io_num = BS_PIN_LCD_SCK,
        .mosi_io_num = BS_PIN_LCD_MOSI,
        .miso_io_num = -1,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = BS_LCD_H_RES * BS_LCD_V_RES * sizeof(uint16_t) + 8,
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(BS_LCD_HOST, &bus_cfg, SPI_DMA_CH_AUTO), "platform",
                        "lcd spi bus init failed");

    esp_lcd_panel_io_spi_config_t io_config = {
        .dc_gpio_num = BS_PIN_LCD_DC,
        .cs_gpio_num = BS_PIN_LCD_CS,
        .pclk_hz = BS_LCD_PIXEL_CLOCK_HZ,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .spi_mode = 0,
        .trans_queue_depth = 10,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)BS_LCD_HOST, &io_config,
                                                 &s_ctx.lcd_io_handle),
                        "platform", "lcd panel io failed");

    esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = BS_PIN_LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        // The renderer keeps pixels in a native little-endian uint16_t RGB565
        // framebuffer, so make the panel consume that byte order directly.
        .data_endian = LCD_RGB_DATA_ENDIAN_LITTLE,
        .bits_per_pixel = 16,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_st7789(s_ctx.lcd_io_handle, &panel_config, &s_ctx.lcd_panel_handle),
                        "platform", "lcd panel create failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(s_ctx.lcd_panel_handle), "platform", "lcd reset failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(s_ctx.lcd_panel_handle), "platform", "lcd init failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(s_ctx.lcd_panel_handle, true), "platform",
                        "lcd display on failed");

    size_t framebuffer_bytes = (size_t)(BS_LCD_H_RES * BS_LCD_V_RES * sizeof(uint16_t));
    s_ctx.lcd_framebuffer = heap_caps_malloc(framebuffer_bytes, MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
    if (s_ctx.lcd_framebuffer == NULL) {
        s_ctx.lcd_framebuffer = heap_caps_malloc(framebuffer_bytes, MALLOC_CAP_8BIT);
    }
    if (s_ctx.lcd_framebuffer == NULL) {
        return ESP_ERR_NO_MEM;
    }

    s_ctx.lcd_ready = true;
    lcd_fill_screen(rgb565(0, 0, 0));
    return ESP_OK;
}

static esp_err_t init_i2c(void)
{
    i2c_config_t config = {
        .mode = I2C_MODE_MASTER,
        .sda_io_num = BS_PIN_I2C_SDA,
        .scl_io_num = BS_PIN_I2C_SCL,
        .sda_pullup_en = GPIO_PULLUP_ENABLE,
        .scl_pullup_en = GPIO_PULLUP_ENABLE,
        .master.clk_speed = 400000,
    };

    ESP_RETURN_ON_ERROR(i2c_param_config(I2C_NUM_0, &config), "platform", "i2c_param_config failed");
    ESP_RETURN_ON_ERROR(i2c_driver_install(I2C_NUM_0, I2C_MODE_MASTER, 0, 0, 0), "platform",
                        "i2c_driver_install failed");

    s_ctx.i2c_ready = true;
    return ESP_OK;
}

static esp_err_t init_keyboard(void)
{
    if (!s_ctx.i2c_ready) {
        return ESP_ERR_INVALID_STATE;
    }

    ESP_RETURN_ON_ERROR(tca_write_reg(BS_TCA_REG_GPIO_DIR_1, 0x00), "platform", "tca dir1 failed");
    ESP_RETURN_ON_ERROR(tca_write_reg(BS_TCA_REG_GPIO_DIR_2, 0x00), "platform", "tca dir2 failed");
    ESP_RETURN_ON_ERROR(tca_write_reg(BS_TCA_REG_GPIO_DIR_3, 0x00), "platform", "tca dir3 failed");
    ESP_RETURN_ON_ERROR(tca_write_reg(BS_TCA_REG_GPI_EM_1, 0xFF), "platform", "tca gpi1 failed");
    ESP_RETURN_ON_ERROR(tca_write_reg(BS_TCA_REG_GPI_EM_2, 0xFF), "platform", "tca gpi2 failed");
    ESP_RETURN_ON_ERROR(tca_write_reg(BS_TCA_REG_GPI_EM_3, 0xFF), "platform", "tca gpi3 failed");
    ESP_RETURN_ON_ERROR(tca_write_reg(BS_TCA_REG_GPIO_INT_LVL_1, 0x00), "platform", "tca lvl1 failed");
    ESP_RETURN_ON_ERROR(tca_write_reg(BS_TCA_REG_GPIO_INT_LVL_2, 0x00), "platform", "tca lvl2 failed");
    ESP_RETURN_ON_ERROR(tca_write_reg(BS_TCA_REG_GPIO_INT_LVL_3, 0x00), "platform", "tca lvl3 failed");
    ESP_RETURN_ON_ERROR(tca_write_reg(BS_TCA_REG_GPIO_PULL_1, 0xFF), "platform", "tca pull1 failed");
    ESP_RETURN_ON_ERROR(tca_write_reg(BS_TCA_REG_GPIO_PULL_2, 0xFF), "platform", "tca pull2 failed");
    ESP_RETURN_ON_ERROR(tca_write_reg(BS_TCA_REG_GPIO_PULL_3, 0xFF), "platform", "tca pull3 failed");
    ESP_RETURN_ON_ERROR(tca_write_reg(BS_TCA_REG_DEBOUNCE_DIS_1, 0x00), "platform", "tca db1 failed");
    ESP_RETURN_ON_ERROR(tca_write_reg(BS_TCA_REG_DEBOUNCE_DIS_2, 0x00), "platform", "tca db2 failed");
    ESP_RETURN_ON_ERROR(tca_write_reg(BS_TCA_REG_DEBOUNCE_DIS_3, 0x00), "platform", "tca db3 failed");
    ESP_RETURN_ON_ERROR(tca_write_reg(BS_TCA_REG_KP_GPIO_1, 0x7F), "platform", "tca kp1 failed");
    ESP_RETURN_ON_ERROR(tca_write_reg(BS_TCA_REG_KP_GPIO_2, 0xFF), "platform", "tca kp2 failed");
    ESP_RETURN_ON_ERROR(tca_write_reg(BS_TCA_REG_KP_GPIO_3, 0x00), "platform", "tca kp3 failed");
    ESP_RETURN_ON_ERROR(tca_write_reg(BS_TCA_REG_CFG, 0x03), "platform", "tca cfg failed");

    gpio_config_t io_conf = {
        .intr_type = GPIO_INTR_NEGEDGE,
        .mode = GPIO_MODE_INPUT,
        .pin_bit_mask = 1ULL << BS_PIN_KEYBOARD_INT,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .pull_up_en = GPIO_PULLUP_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&io_conf), "platform", "keyboard int gpio failed");

    esp_err_t ret = gpio_install_isr_service(ESP_INTR_FLAG_IRAM);
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        return ret;
    }
    ESP_RETURN_ON_ERROR(gpio_isr_handler_add((gpio_num_t)BS_PIN_KEYBOARD_INT, keyboard_isr_handler, NULL),
                        "platform", "keyboard isr add failed");

    s_ctx.keyboard_ready = true;
    return ESP_OK;
}

static esp_err_t init_battery_adc(void)
{
    if (adc_oneshot_io_to_channel(BS_PIN_BATTERY_ADC, &s_ctx.adc_unit, &s_ctx.adc_channel) != ESP_OK) {
        return ESP_FAIL;
    }

    adc_oneshot_unit_init_cfg_t unit_cfg = {
        .unit_id = s_ctx.adc_unit,
        .ulp_mode = ADC_ULP_MODE_DISABLE,
    };
    ESP_RETURN_ON_ERROR(adc_oneshot_new_unit(&unit_cfg, &s_ctx.adc_handle), "platform", "adc unit failed");

    adc_oneshot_chan_cfg_t chan_cfg = {
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    ESP_RETURN_ON_ERROR(adc_oneshot_config_channel(s_ctx.adc_handle, s_ctx.adc_channel, &chan_cfg), "platform",
                        "adc channel failed");

    adc_cali_curve_fitting_config_t cali_cfg = {
        .unit_id = s_ctx.adc_unit,
        .chan = s_ctx.adc_channel,
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    if (adc_cali_create_scheme_curve_fitting(&cali_cfg, &s_ctx.adc_cali_handle) == ESP_OK) {
        s_ctx.battery_cali_ready = true;
    }

    s_ctx.battery_ready = true;
    return ESP_OK;
}

esp_err_t bs_platform_init(void)
{
    memset(&s_ctx, 0, sizeof(s_ctx));

    bs_log_init();
    esp_err_t ret = init_uart();
    if (ret != ESP_OK) {
        return ret;
    }
    BS_LOGI("PLATFORM", "external UART ready on port %d", CONFIG_BAITNSWITCH_UART_PORT_NUM);
    esp_reset_reason_t reset_reason = esp_reset_reason();
    BS_LOGI("PLATFORM", "reset reason %s (%d)", reset_reason_name(reset_reason), (int)reset_reason);

    if (init_lcd() == ESP_OK) {
        BS_LOGI("PLATFORM", "lcd framebuffer renderer initialized");
    } else {
        BS_LOGW("PLATFORM", "lcd init failed, uart renderer only");
    }

    if (init_i2c() == ESP_OK) {
        BS_LOGI("PLATFORM", "i2c ready on GPIO %d/%d", BS_PIN_I2C_SDA, BS_PIN_I2C_SCL);
        if (init_keyboard() == ESP_OK) {
            BS_LOGI("PLATFORM", "keyboard interrupt path initialized");
        } else {
            BS_LOGW("PLATFORM", "keyboard init failed");
        }
    } else {
        BS_LOGW("PLATFORM", "i2c init failed");
    }

    if (init_battery_adc() == ESP_OK) {
        BS_LOGI("PLATFORM", "battery ADC initialized");
    } else {
        BS_LOGW("PLATFORM", "battery ADC init failed");
    }

    (void)bs_platform_apply_config();
    return ESP_OK;
}

esp_err_t bs_platform_apply_config(void)
{
    if (!s_ctx.lcd_ready || s_ctx.lcd_panel_handle == NULL) {
        return ESP_OK;
    }

    const bs_runtime_config_t *config = bs_config_get();
    ESP_RETURN_ON_ERROR(esp_lcd_panel_swap_xy(s_ctx.lcd_panel_handle, config->lcd_swap_xy), "platform",
                        "lcd swap_xy failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_mirror(s_ctx.lcd_panel_handle, config->lcd_mirror_x, config->lcd_mirror_y),
                        "platform", "lcd mirror failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_set_gap(s_ctx.lcd_panel_handle, config->lcd_gap_x, config->lcd_gap_y),
                        "platform", "lcd gap failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_invert_color(s_ctx.lcd_panel_handle, config->lcd_invert_colors), "platform",
                        "lcd invert failed");

    if (config->lcd_enabled) {
        ESP_RETURN_ON_ERROR(esp_lcd_panel_disp_on_off(s_ctx.lcd_panel_handle, true), "platform",
                            "lcd display on failed");
        gpio_set_level(BS_PIN_LCD_BL, BS_LCD_BK_LIGHT_ON_LEVEL);
        s_ctx.lcd_backlight_on = true;
    } else {
        gpio_set_level(BS_PIN_LCD_BL, BS_LCD_BK_LIGHT_OFF_LEVEL);
        (void)esp_lcd_panel_disp_on_off(s_ctx.lcd_panel_handle, false);
        s_ctx.lcd_backlight_on = false;
    }

    invalidate_cached_metrics();
    s_ctx.last_frame_valid = false;
    return ESP_OK;
}

void bs_platform_set_wakeup_semaphore(SemaphoreHandle_t wake_signal)
{
    s_ctx.wake_signal = wake_signal;
}

void bs_platform_feed_watchdog(void)
{
    esp_task_wdt_reset();
}

bool bs_platform_keyboard_ready(void)
{
    return s_ctx.keyboard_ready;
}

bool bs_platform_uart_ready(void)
{
    return s_ctx.uart_ready;
}

bool bs_platform_i2c_ready(void)
{
    return s_ctx.i2c_ready;
}

bool bs_platform_lcd_ready(void)
{
    return s_ctx.lcd_ready;
}

bool bs_platform_battery_read(int *battery_mv)
{
    bs_battery_snapshot_t snapshot = {0};
    if (!measure_battery(&snapshot) || !snapshot.calibration_ready || battery_mv == NULL) {
        return false;
    }

    *battery_mv = snapshot.battery_mv;
    return true;
}

bool bs_platform_get_battery_snapshot(bs_battery_snapshot_t *out_snapshot)
{
    return measure_battery(out_snapshot);
}

void bs_platform_get_keyboard_snapshot(bs_keyboard_snapshot_t *out_snapshot)
{
    if (out_snapshot == NULL) {
        return;
    }

    memset(out_snapshot, 0, sizeof(*out_snapshot));
    out_snapshot->ready = s_ctx.keyboard_ready;
    out_snapshot->irq_pending = s_ctx.keyboard_irq_pending;
    out_snapshot->fn_held = s_ctx.fn_held;
    out_snapshot->irq_count = s_ctx.keyboard_irq_count;
    out_snapshot->event_count = s_ctx.keyboard_event_count;
    out_snapshot->last_raw_code = s_ctx.last_raw_code;
    out_snapshot->last_row = s_ctx.last_row;
    out_snapshot->last_col = s_ctx.last_col;
    out_snapshot->last_pressed = s_ctx.last_pressed;
    out_snapshot->last_action = s_ctx.last_action;
}

void bs_platform_get_heap_metrics(bs_heap_metrics_t *out_metrics)
{
    if (out_metrics == NULL) {
        return;
    }

    const uint32_t now = bs_platform_millis();
    if (!s_ctx.heap_metrics_valid || (now - s_ctx.heap_metrics_ms) >= BS_HEAP_CACHE_MS) {
        collect_heap_metrics(&s_ctx.heap_metrics);
        s_ctx.heap_metrics_ms = now;
        s_ctx.heap_metrics_valid = true;
    }

    *out_metrics = s_ctx.heap_metrics;
}

bool bs_platform_poll_key(bs_key_action_t *out_action)
{
    if (out_action == NULL || !s_ctx.keyboard_ready) {
        return false;
    }

    *out_action = BS_KEY_NONE;

    uint32_t now = bs_platform_millis();
    if (s_ctx.keyboard_irq_pending || (now - s_ctx.keyboard_last_poll_ms) >= BS_KEYBOARD_POLL_FALLBACK_MS) {
        s_ctx.keyboard_last_poll_ms = now;
        drain_keyboard_events();
    }

    return pop_key_action(out_action);
}

esp_err_t bs_platform_render_frame(const bs_ui_frame_t *frame)
{
    if (frame == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    const bool lcd_enabled = s_ctx.lcd_ready && bs_config_get()->lcd_enabled;
    const bool output_available = s_ctx.uart_ready || lcd_enabled;
    const bool frame_changed = !s_ctx.last_frame_valid || !ui_frame_equal(&s_ctx.last_frame, frame);
    bool cache_frame = frame_changed;
    bool rendered = false;
    esp_err_t lcd_render_ret = ESP_OK;

    if (!output_available) {
        return ESP_ERR_INVALID_STATE;
    }

    if (s_ctx.uart_ready && frame_changed) {
        char buffer[BS_UART_FRAME_BUFFER_SIZE];
        const char *footer_text = frame->footer[0] != '\0' ? frame->footer : "P: payloads L: logs D: diag";
        size_t used = append_frame_text(buffer, sizeof(buffer), 0, "\x1b[2J\x1b[H== %-20s ==\r\n", frame->title);
        for (size_t i = 0; i < frame->line_count && used < sizeof(buffer) - 1U; ++i) {
            for (size_t segment_index = 0;
                 segment_index < frame->lines[i].segment_count && used < sizeof(buffer) - 1U;
                 ++segment_index) {
                used = append_frame_text(
                    buffer, sizeof(buffer), used, "%s", frame->lines[i].segments[segment_index].text);
            }
            used = append_frame_text(buffer, sizeof(buffer), used, "\r\n");
        }
        if (frame->progress_percent >= 0) {
            used = append_frame_text(buffer, sizeof(buffer), used, "Progress: %d%%\r\n", frame->progress_percent);
        }
        used = append_frame_text(buffer, sizeof(buffer), used, "\r\n%s\r\n", footer_text);
        if (used > 0) {
            uart_write_bytes(CONFIG_BAITNSWITCH_UART_PORT_NUM, buffer, used);
        }
        rendered = true;
    }

    if (lcd_enabled && frame_changed) {
        bs_lcd_dirty_band_t dirty_bands[BS_UI_MAX_LINES + 2] = {0};
        size_t dirty_band_count = 0;
        bool full_flush = !s_ctx.last_frame_valid;
        if (!full_flush) {
            collect_dirty_bands(&s_ctx.last_frame, frame, dirty_bands, &dirty_band_count);
            const size_t dirty_rows = total_dirty_rows(dirty_bands, dirty_band_count);
            full_flush = dirty_band_count == 0 || dirty_band_count > BS_LCD_RENDER_MAX_PARTIAL_BANDS ||
                         dirty_rows >= BS_LCD_RENDER_DIRTY_ROW_THRESHOLD;
        }

        lcd_render_frame(frame);

        esp_err_t ret = ESP_OK;
        if (full_flush) {
            const bs_lcd_dirty_band_t full_band = {.start_y = 0, .end_y = BS_LCD_V_RES};
            ret = lcd_flush_band(&full_band);
        } else {
            for (size_t i = 0; i < dirty_band_count; ++i) {
                ret = lcd_flush_band(&dirty_bands[i]);
                if (ret != ESP_OK) {
                    break;
                }
            }
        }

        if (ret == ESP_OK) {
            rendered = true;
        } else {
            cache_frame = false;
            lcd_render_ret = ret;
            BS_LOGW("PLATFORM", "lcd flush failed: %s", esp_err_to_name(ret));
        }
    }

    if (cache_frame) {
        s_ctx.last_frame = *frame;
        s_ctx.last_frame_valid = true;
    }

    if (rendered) {
        return ESP_OK;
    }

    if (lcd_enabled && !s_ctx.uart_ready && lcd_render_ret != ESP_OK) {
        return lcd_render_ret;
    }

    return ESP_OK;
}

uint32_t bs_platform_millis(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}
