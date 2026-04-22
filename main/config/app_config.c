#include "app_config.h"

#include "sdkconfig.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "bs_log.h"

static bs_runtime_config_t s_config;

static char *trim(char *text)
{
    while (*text != '\0' && isspace((unsigned char)*text)) {
        text++;
    }

    size_t len = strlen(text);
    while (len > 0 && isspace((unsigned char)text[len - 1])) {
        text[--len] = '\0';
    }

    return text;
}

static bool parse_bool(const char *value, bool *out)
{
    if (strcasecmp(value, "1") == 0 || strcasecmp(value, "true") == 0 || strcasecmp(value, "yes") == 0 ||
        strcasecmp(value, "on") == 0) {
        *out = true;
        return true;
    }

    if (strcasecmp(value, "0") == 0 || strcasecmp(value, "false") == 0 || strcasecmp(value, "no") == 0 ||
        strcasecmp(value, "off") == 0) {
        *out = false;
        return true;
    }

    return false;
}

static bool parse_int_value(const char *value, int *out)
{
    if (value == NULL || out == NULL) {
        return false;
    }

    errno = 0;
    char *end = NULL;
    long parsed = strtol(value, &end, 10);
    if (errno != 0 || end == value || *end != '\0' || parsed < INT_MIN || parsed > INT_MAX) {
        return false;
    }

    *out = (int)parsed;
    return true;
}

static bool parse_size_value(const char *value, size_t *out)
{
    if (value == NULL || out == NULL) {
        return false;
    }

    errno = 0;
    char *end = NULL;
    unsigned long long parsed = strtoull(value, &end, 10);
    if (errno != 0 || end == value || *end != '\0' || parsed > SIZE_MAX) {
        return false;
    }

    *out = (size_t)parsed;
    return true;
}

static bool has_disallowed_path_segment(const char *path)
{
    if (path == NULL) {
        return true;
    }

    const char *segment = path;
    while (*segment != '\0') {
        while (*segment == '/') {
            segment++;
        }

        if (*segment == '\0') {
            break;
        }

        const char *segment_end = strchr(segment, '/');
        size_t segment_len = segment_end != NULL ? (size_t)(segment_end - segment) : strlen(segment);
        if ((segment_len == 1 && segment[0] == '.') || (segment_len == 2 && segment[0] == '.' && segment[1] == '.')) {
            return true;
        }

        segment += segment_len;
    }

    return false;
}

static bool parse_sdcard_path_value(const char *value, char *out, size_t out_size)
{
    static const char *prefix = "/sdcard/";
    const size_t prefix_len = strlen(prefix);
    char sanitized_path[BS_MAX_PATH_LEN] = {0};

    if (value == NULL || out == NULL || out_size == 0) {
        return false;
    }

    if (strncmp(value, prefix, prefix_len) != 0 || value[prefix_len] == '\0' || value[strlen(value) - 1U] == '/' ||
        strstr(value, "//") != NULL || has_disallowed_path_segment(value)) {
        return false;
    }

    int written = snprintf(sanitized_path, sizeof(sanitized_path), "%s", value);
    if (written < 0 || (size_t)written >= sizeof(sanitized_path)) {
        return false;
    }

    written = snprintf(out, out_size, "%s", sanitized_path);
    return written >= 0 && (size_t)written < out_size;
}

static void warn_invalid_value(const char *key, const char *value)
{
    BS_LOGW("CONFIG", "ignoring invalid %s=%s", key, value != NULL ? value : "");
}

static void warn_immutable_value(const char *key)
{
    BS_LOGW("CONFIG", "ignoring runtime override for immutable %s", key != NULL ? key : "setting");
}

void bs_config_init_defaults(void)
{
    memset(&s_config, 0, sizeof(s_config));
    s_config.min_battery_mv = CONFIG_BAITNSWITCH_MIN_BATTERY_MV;
    s_config.min_free_heap_bytes = (size_t)CONFIG_BAITNSWITCH_MIN_FREE_HEAP_BYTES;
    s_config.min_largest_block_bytes = (size_t)CONFIG_BAITNSWITCH_MIN_LARGEST_BLOCK_BYTES;
    s_config.max_session_file_bytes = (size_t)CONFIG_BAITNSWITCH_MAX_SESSION_FILE_BYTES;
    s_config.battery_sample_count = 8;
    s_config.battery_divider_numerator = CONFIG_BAITNSWITCH_BATTERY_DIVIDER_NUMERATOR;
    s_config.battery_divider_denominator = CONFIG_BAITNSWITCH_BATTERY_DIVIDER_DENOMINATOR;
    s_config.battery_offset_mv = 0;
    s_config.allow_unknown_battery = false;
#ifdef CONFIG_BAITNSWITCH_ALLOW_UNKNOWN_BATTERY
    s_config.allow_unknown_battery = true;
#endif
    s_config.lcd_enabled = true;
    s_config.lcd_swap_xy = true;
    s_config.lcd_mirror_x = true;
    s_config.lcd_mirror_y = false;
    s_config.lcd_invert_colors = true;
    s_config.lcd_gap_x = 40;
    s_config.lcd_gap_y = 53;
    snprintf(s_config.config_path, sizeof(s_config.config_path), "/sdcard/baitnswitch.cfg");
    snprintf(s_config.log_export_path, sizeof(s_config.log_export_path), "/sdcard/baitnswitch-logs.txt");
}

const bs_runtime_config_t *bs_config_get(void)
{
    return &s_config;
}

esp_err_t bs_config_load_from_file(const char *path)
{
    FILE *file = fopen(path, "r");
    if (file == NULL) {
        return ESP_ERR_NOT_FOUND;
    }

    char line[256];
    while (fgets(line, sizeof(line), file) != NULL) {
        char *comment = strchr(line, '#');
        if (comment != NULL) {
            *comment = '\0';
        }

        char *equals = strchr(line, '=');
        if (equals == NULL) {
            continue;
        }

        *equals = '\0';
        char *key = trim(line);
        char *value = trim(equals + 1);

        if (*key == '\0' || *value == '\0') {
            continue;
        }

        if (strcmp(key, "min_battery_mv") == 0) {
            int parsed = 0;
            if (parse_int_value(value, &parsed)) {
                s_config.min_battery_mv = parsed;
            } else {
                warn_invalid_value(key, value);
            }
        } else if (strcmp(key, "battery_sample_count") == 0) {
            int parsed = 0;
            if (parse_int_value(value, &parsed)) {
                s_config.battery_sample_count = parsed;
            } else {
                warn_invalid_value(key, value);
            }
        } else if (strcmp(key, "battery_divider_numerator") == 0) {
            int parsed = 0;
            if (parse_int_value(value, &parsed)) {
                s_config.battery_divider_numerator = parsed;
            } else {
                warn_invalid_value(key, value);
            }
        } else if (strcmp(key, "battery_divider_denominator") == 0) {
            int parsed = 0;
            if (parse_int_value(value, &parsed)) {
                s_config.battery_divider_denominator = parsed;
            } else {
                warn_invalid_value(key, value);
            }
        } else if (strcmp(key, "battery_offset_mv") == 0) {
            int parsed = 0;
            if (parse_int_value(value, &parsed)) {
                s_config.battery_offset_mv = parsed;
            } else {
                warn_invalid_value(key, value);
            }
        } else if (strcmp(key, "min_free_heap_bytes") == 0) {
            size_t parsed = 0;
            if (parse_size_value(value, &parsed)) {
                s_config.min_free_heap_bytes = parsed;
            } else {
                warn_invalid_value(key, value);
            }
        } else if (strcmp(key, "min_largest_block_bytes") == 0) {
            size_t parsed = 0;
            if (parse_size_value(value, &parsed)) {
                s_config.min_largest_block_bytes = parsed;
            } else {
                warn_invalid_value(key, value);
            }
        } else if (strcmp(key, "max_session_file_bytes") == 0) {
            size_t parsed = 0;
            if (parse_size_value(value, &parsed)) {
                s_config.max_session_file_bytes = parsed;
            } else {
                warn_invalid_value(key, value);
            }
        } else if (strcmp(key, "allow_unknown_battery") == 0) {
            bool parsed = false;
            if (parse_bool(value, &parsed)) {
                s_config.allow_unknown_battery = parsed;
            } else {
                warn_invalid_value(key, value);
            }
        } else if (strcmp(key, "allow_sessions_in_this_build") == 0) {
            warn_immutable_value(key);
        } else if (strcmp(key, "lcd_enabled") == 0) {
            bool parsed = false;
            if (parse_bool(value, &parsed)) {
                s_config.lcd_enabled = parsed;
            } else {
                warn_invalid_value(key, value);
            }
        } else if (strcmp(key, "lcd_swap_xy") == 0) {
            bool parsed = false;
            if (parse_bool(value, &parsed)) {
                s_config.lcd_swap_xy = parsed;
            } else {
                warn_invalid_value(key, value);
            }
        } else if (strcmp(key, "lcd_mirror_x") == 0) {
            bool parsed = false;
            if (parse_bool(value, &parsed)) {
                s_config.lcd_mirror_x = parsed;
            } else {
                warn_invalid_value(key, value);
            }
        } else if (strcmp(key, "lcd_mirror_y") == 0) {
            bool parsed = false;
            if (parse_bool(value, &parsed)) {
                s_config.lcd_mirror_y = parsed;
            } else {
                warn_invalid_value(key, value);
            }
        } else if (strcmp(key, "lcd_invert_colors") == 0) {
            bool parsed = false;
            if (parse_bool(value, &parsed)) {
                s_config.lcd_invert_colors = parsed;
            } else {
                warn_invalid_value(key, value);
            }
        } else if (strcmp(key, "lcd_gap_x") == 0) {
            int parsed = 0;
            if (parse_int_value(value, &parsed)) {
                s_config.lcd_gap_x = parsed;
            } else {
                warn_invalid_value(key, value);
            }
        } else if (strcmp(key, "lcd_gap_y") == 0) {
            int parsed = 0;
            if (parse_int_value(value, &parsed)) {
                s_config.lcd_gap_y = parsed;
            } else {
                warn_invalid_value(key, value);
            }
        } else if (strcmp(key, "log_export_path") == 0) {
            if (!parse_sdcard_path_value(value, s_config.log_export_path, sizeof(s_config.log_export_path))) {
                warn_invalid_value(key, value);
            }
        }
    }

    if (s_config.battery_sample_count < 1) {
        s_config.battery_sample_count = 1;
    } else if (s_config.battery_sample_count > 32) {
        s_config.battery_sample_count = 32;
    }

    if (s_config.battery_divider_numerator < 1) {
        s_config.battery_divider_numerator = 1;
    }
    if (s_config.battery_divider_denominator < 1) {
        s_config.battery_divider_denominator = 1;
    }

    fclose(file);
    return ESP_OK;
}
