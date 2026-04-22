#pragma once

#include <stdbool.h>

#include "esp_err.h"

#include "bs_types.h"

typedef struct {
    int min_battery_mv;
    size_t min_free_heap_bytes;
    size_t min_largest_block_bytes;
    size_t max_session_file_bytes;
    int battery_sample_count;
    int battery_divider_numerator;
    int battery_divider_denominator;
    int battery_offset_mv;
    bool allow_unknown_battery;
    bool lcd_enabled;
    bool lcd_swap_xy;
    bool lcd_mirror_x;
    bool lcd_mirror_y;
    bool lcd_invert_colors;
    int lcd_gap_x;
    int lcd_gap_y;
    char config_path[BS_MAX_PATH_LEN];
    char log_export_path[BS_MAX_PATH_LEN];
} bs_runtime_config_t;

void bs_config_init_defaults(void);
const bs_runtime_config_t *bs_config_get(void);
esp_err_t bs_config_load_from_file(const char *path);
