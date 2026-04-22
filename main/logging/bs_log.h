#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

typedef enum {
    BS_LOG_LEVEL_DEBUG = 0,
    BS_LOG_LEVEL_INFO,
    BS_LOG_LEVEL_WARN,
    BS_LOG_LEVEL_ERROR,
} bs_log_level_t;

typedef struct {
    uint32_t timestamp_ms;
    bs_log_level_t level;
    char module[16];
    char message[96];
} bs_log_entry_t;

void bs_log_init(void);
void bs_log_attach_uart(int uart_port);
void bs_log_write(bs_log_level_t level, const char *module, const char *fmt, ...);
size_t bs_log_copy_recent(bs_log_entry_t *out_entries, size_t max_entries);
esp_err_t bs_log_export_to_file(const char *path);
const char *bs_log_level_name(bs_log_level_t level);

#define BS_LOGD(module, fmt, ...) bs_log_write(BS_LOG_LEVEL_DEBUG, module, fmt, ##__VA_ARGS__)
#define BS_LOGI(module, fmt, ...) bs_log_write(BS_LOG_LEVEL_INFO, module, fmt, ##__VA_ARGS__)
#define BS_LOGW(module, fmt, ...) bs_log_write(BS_LOG_LEVEL_WARN, module, fmt, ##__VA_ARGS__)
#define BS_LOGE(module, fmt, ...) bs_log_write(BS_LOG_LEVEL_ERROR, module, fmt, ##__VA_ARGS__)
