#pragma once

#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#include "app_events.h"
#include "bs_types.h"
#include "esp_err.h"

esp_err_t bs_storage_init(QueueHandle_t app_queue, const char *mount_point);
esp_err_t bs_storage_mount(void);
void bs_storage_unmount(void);
bool bs_storage_is_mounted(void);
const char *bs_storage_mount_point(void);
esp_err_t bs_storage_list_dir_page(const char *dir_path, size_t offset, size_t limit, bs_storage_page_t *out_page);
esp_err_t bs_storage_stat_path(const char *path, bs_file_info_t *out_info);
esp_err_t bs_storage_start_hash(const char *path);
void bs_storage_cancel_hash(void);
