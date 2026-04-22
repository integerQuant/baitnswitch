#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define BS_MAX_PATH_LEN 256
#define BS_MAX_NAME_LEN 96
#define BS_HASH_HEX_LEN 65
#define BS_PAGE_ENTRY_COUNT 8
#define BS_UI_MAX_LINES 10
#define BS_UI_MAX_SEGMENTS 4
#define BS_UI_TITLE_LEN 40
#define BS_UI_SEGMENT_LEN 40
#define BS_UI_FOOTER_LEN 40

typedef enum {
    BS_KEY_NONE = 0,
    BS_KEY_UP,
    BS_KEY_DOWN,
    BS_KEY_LEFT,
    BS_KEY_RIGHT,
    BS_KEY_SELECT,
    BS_KEY_BACK,
    BS_KEY_HOME,
    BS_KEY_PAYLOADS,
    BS_KEY_LOGS,
    BS_KEY_DIAGNOSTICS,
} bs_key_action_t;

typedef enum {
    BS_VIEW_HOME = 0,
    BS_VIEW_FILES,
    BS_VIEW_FILE_DETAIL,
    BS_VIEW_PREFLIGHT,
    BS_VIEW_CONFIRM_ARM,
    BS_VIEW_WAITING_DEVICE,
    BS_VIEW_CONFIRM_RUN,
    BS_VIEW_SESSION_PROGRESS,
    BS_VIEW_SESSION_RESULT,
    BS_VIEW_LOGS,
    BS_VIEW_DIAGNOSTICS,
} bs_view_t;

typedef enum {
    BS_ERROR_NONE = 0,
    BS_ERROR_GENERIC,
    BS_ERROR_NOT_MOUNTED,
    BS_ERROR_FILE_NOT_FOUND,
    BS_ERROR_INVALID_PAYLOAD,
    BS_ERROR_FILE_TOO_LARGE,
    BS_ERROR_LOW_BATTERY,
    BS_ERROR_BATTERY_UNAVAILABLE,
    BS_ERROR_LOW_HEAP,
    BS_ERROR_LOW_LARGEST_BLOCK,
    BS_ERROR_BUILD_POLICY_BLOCKED,
    BS_ERROR_USB_HOST_START_FAILED,
    BS_ERROR_USB_HOST_STOP_FAILED,
    BS_ERROR_USB_DEVICE_REQUIRED,
    BS_ERROR_HASH_BUSY,
    BS_ERROR_HASH_FAILED,
    BS_ERROR_TRANSFER_BUSY,
    BS_ERROR_TRANSFER_CANCELLED,
    BS_ERROR_TRANSFER_FAILED,
    BS_ERROR_LOG_EXPORT_FAILED,
    BS_ERROR_BACKEND_NO_DEVICE,
    BS_ERROR_BACKEND_WRONG_DEVICE,
    BS_ERROR_BACKEND_PREP_FAILED,
    BS_ERROR_BACKEND_READ_FAILED,
    BS_ERROR_BACKEND_CONTROL_FAILED,
    BS_ERROR_BACKEND_BULK_FAILED,
    BS_ERROR_BACKEND_TRIGGER_FAILED,
    BS_ERROR_BACKEND_EXPLOIT_FAILED,
    BS_ERROR_BACKEND_PAYLOAD_TOO_LARGE,
    BS_ERROR_BACKEND_DEVICE_GONE,
    BS_ERROR_BACKEND_CANCELLED,
} bs_error_t;

typedef enum {
    BS_BACKEND_STATE_IDLE = 0,
    BS_BACKEND_STATE_DETECTING,
    BS_BACKEND_STATE_EXPLOITING,
    BS_BACKEND_STATE_INJECTING,
    BS_BACKEND_STATE_COMPLETE,
    BS_BACKEND_STATE_FAILED,
    BS_BACKEND_STATE_CANCELLED,
} bs_backend_state_t;

typedef enum {
    BS_USB_STATE_OFF = 0,
    BS_USB_STATE_STARTING,
    BS_USB_STATE_WAITING,
    BS_USB_STATE_DEVICE_ATTACHED,
    BS_USB_STATE_STOPPING,
    BS_USB_STATE_ERROR,
} bs_usb_state_t;

typedef enum {
    BS_TRANSFER_STATE_IDLE = 0,
    BS_TRANSFER_STATE_PREPARING,
    BS_TRANSFER_STATE_RUNNING,
    BS_TRANSFER_STATE_CANCELLED,
    BS_TRANSFER_STATE_SUCCEEDED,
    BS_TRANSFER_STATE_FAILED,
} bs_transfer_state_t;

typedef struct {
    size_t free_bytes;
    size_t largest_block_bytes;
    size_t min_free_bytes;
} bs_heap_metrics_t;

typedef struct {
    char name[BS_MAX_NAME_LEN];
    char path[BS_MAX_PATH_LEN];
    bool is_dir;
    size_t size_bytes;
    time_t modified_at;
} bs_file_info_t;

typedef struct {
    bs_file_info_t entries[BS_PAGE_ENTRY_COUNT];
    size_t offset;
    size_t count;
    size_t total_count;
} bs_storage_page_t;

typedef struct {
    bool attached;
    uint8_t dev_addr;
    uint16_t vid;
    uint16_t pid;
    uint8_t speed;
    uint8_t configuration_value;
} bs_usb_device_snapshot_t;

typedef struct {
    bool sd_ready;
    bool file_present;
    bool payload_ok;
    bool file_size_ok;
    bool battery_available;
    bool battery_ok;
    bool heap_ok;
    bool largest_block_ok;
    bool build_allowed;
    bool exploit_ready;
    bool build_ok;
    bool usb_ok;
    bool passed;
    int battery_mv;
    size_t file_size_bytes;
    bs_heap_metrics_t heap;
} bs_preflight_report_t;

typedef enum {
    BS_UI_LINE_STYLE_NORMAL = 0,
    BS_UI_LINE_STYLE_SUCCESS,
    BS_UI_LINE_STYLE_WARNING,
    BS_UI_LINE_STYLE_ACCENT,
    BS_UI_LINE_STYLE_HIGHLIGHT,
    BS_UI_LINE_STYLE_SELECTED,
    BS_UI_LINE_STYLE_MUTED,
} bs_ui_line_style_t;

typedef struct {
    char text[BS_UI_SEGMENT_LEN];
    bs_ui_line_style_t style;
} bs_ui_text_segment_t;

typedef struct {
    bs_ui_line_style_t style;
    const char *text;
} bs_ui_segment_spec_t;

typedef struct {
    bs_ui_text_segment_t segments[BS_UI_MAX_SEGMENTS];
    bs_ui_line_style_t background_style;
    size_t segment_count;
} bs_ui_line_t;

typedef struct {
    char title[BS_UI_TITLE_LEN];
    bs_ui_line_t lines[BS_UI_MAX_LINES];
    char footer[BS_UI_FOOTER_LEN];
    int progress_percent;
    size_t line_count;
} bs_ui_frame_t;

#define BS_RCM_VID 0x0955
#define BS_RCM_PID 0x7321
#define BS_MAX_PAYLOAD_SIZE (130392 * 2)
#define BS_RCM_DEVICE_ID_LEN 16
#define BS_RCM_TOTAL_TRANSFER_BYTES (192 * 1024)
#define BS_RCM_SMASH_LENGTH 0x7000
#define BS_BULK_CHUNK_SIZE 4096
#define BS_MAX_RETRIES 5
#define BS_RETRY_COOLDOWN_MS 2000
#define BS_ESP_ERR_CANCELED 0x10E

typedef struct {
    uint8_t dev_addr;
    void *dev_hdl;
    bool opened;
} bs_backend_device_t;
