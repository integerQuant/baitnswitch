#include "app.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "app_config.h"
#include "app_events.h"
#include "bs_log.h"
#include "diagnostics.h"
#include "platform.h"
#include "policy.h"
#include "storage.h"
#include "transfer.h"
#include "ui.h"
#include "usb_host_mgr.h"

typedef struct {
    QueueHandle_t event_queue;
    QueueSetHandle_t wait_set;
    SemaphoreHandle_t wake_signal;
    bs_view_t view;
    bs_preflight_report_t preflight;
    bs_storage_page_t page;
    bs_file_info_t current_file;
    bs_usb_device_snapshot_t usb_snapshot;
    bs_usb_state_t usb_state;
    bs_error_t last_error;
    char current_dir[BS_MAX_PATH_LEN];
    char hash_digest[BS_HASH_HEX_LEN];
    size_t page_offset;
    size_t selected_index;
    size_t hash_done;
    size_t hash_total;
    size_t transfer_done;
    size_t transfer_total;
    bs_backend_state_t backend_state;
    int transfer_attempt;
    uint32_t last_render_ms;
    uint32_t ignore_keys_until_ms;
    bool frame_dirty;
    bool current_file_valid;
    bool hash_running;
    bool hash_ready;
    bool result_success;
    bool transfer_available;
    bool usb_host_available;
} bs_app_state_t;

static bs_app_state_t s_app;

#define BS_APP_EVENT_QUEUE_LEN 64
#define BS_APP_WAKE_POLL_MS 100U

static void refresh_ready_state(bool mark_dirty);
static void render_frame(void);

static bool millis_before_deadline(uint32_t now, uint32_t deadline)
{
    return (int32_t)(now - deadline) < 0;
}

static bs_error_t map_storage_error(esp_err_t ret)
{
    switch (ret) {
    case ESP_ERR_INVALID_STATE:
        return BS_ERROR_NOT_MOUNTED;
    case ESP_ERR_NOT_FOUND:
        return BS_ERROR_FILE_NOT_FOUND;
    case ESP_ERR_NO_MEM:
        return BS_ERROR_LOW_HEAP;
    default:
        return BS_ERROR_GENERIC;
    }
}

static bs_error_t map_init_error(esp_err_t ret, bs_error_t fallback)
{
    return ret == ESP_ERR_NO_MEM ? BS_ERROR_LOW_HEAP : fallback;
}

static void enter_boot_failure_loop(void)
{
    BS_LOGE("APP", "boot failed: %s", bs_diag_error_string(s_app.last_error));
    render_frame();
    while (true) {
        bs_platform_feed_watchdog();
        vTaskDelay(pdMS_TO_TICKS(250));
    }
}

static const char *usb_state_name(bs_usb_state_t state)
{
    switch (state) {
    case BS_USB_STATE_OFF:
        return "off";
    case BS_USB_STATE_STARTING:
        return "starting";
    case BS_USB_STATE_WAITING:
        return "waiting";
    case BS_USB_STATE_DEVICE_ATTACHED:
        return "RCM detected";
    case BS_USB_STATE_STOPPING:
        return "stopping";
    case BS_USB_STATE_ERROR:
        return "error";
    default:
        return "unknown";
    }
}

static const char *transfer_state_name(bs_transfer_state_t state)
{
    switch (state) {
    case BS_TRANSFER_STATE_IDLE:
        return "idle";
    case BS_TRANSFER_STATE_PREPARING:
        return "preparing";
    case BS_TRANSFER_STATE_RUNNING:
        return "running";
    case BS_TRANSFER_STATE_CANCELLED:
        return "cancelled";
    case BS_TRANSFER_STATE_SUCCEEDED:
        return "done";
    case BS_TRANSFER_STATE_FAILED:
        return "failed";
    default:
        return "unknown";
    }
}

static const char *backend_state_name(bs_backend_state_t state)
{
    switch (state) {
    case BS_BACKEND_STATE_IDLE:
        return "idle";
    case BS_BACKEND_STATE_DETECTING:
        return "detecting";
    case BS_BACKEND_STATE_EXPLOITING:
        return "triggering";
    case BS_BACKEND_STATE_INJECTING:
        return "injecting";
    case BS_BACKEND_STATE_COMPLETE:
        return "complete";
    case BS_BACKEND_STATE_FAILED:
        return "failed";
    case BS_BACKEND_STATE_CANCELLED:
        return "cancelled";
    default:
        return "unknown";
    }
}

static const char *view_name(bs_view_t view)
{
    switch (view) {
    case BS_VIEW_HOME:
        return "home";
    case BS_VIEW_FILES:
        return "files";
    case BS_VIEW_FILE_DETAIL:
        return "file";
    case BS_VIEW_PREFLIGHT:
        return "preflight";
    case BS_VIEW_CONFIRM_ARM:
        return "confirm-arm";
    case BS_VIEW_WAITING_DEVICE:
        return "usb-wait";
    case BS_VIEW_CONFIRM_RUN:
        return "confirm-run";
    case BS_VIEW_SESSION_PROGRESS:
        return "session";
    case BS_VIEW_SESSION_RESULT:
        return "result";
    case BS_VIEW_LOGS:
        return "logs";
    case BS_VIEW_DIAGNOSTICS:
        return "diag";
    default:
        return "unknown";
    }
}

static const char *key_name(bs_key_action_t key)
{
    switch (key) {
    case BS_KEY_UP:
        return "up";
    case BS_KEY_DOWN:
        return "down";
    case BS_KEY_LEFT:
        return "left";
    case BS_KEY_RIGHT:
        return "right";
    case BS_KEY_SELECT:
        return "select";
    case BS_KEY_BACK:
        return "back";
    case BS_KEY_HOME:
        return "home";
    case BS_KEY_PAYLOADS:
        return "payloads";
    case BS_KEY_LOGS:
        return "logs";
    case BS_KEY_DIAGNOSTICS:
        return "diag";
    default:
        return "none";
    }
}

static void set_error_from_preflight(const bs_preflight_report_t *report)
{
    const bs_runtime_config_t *config = bs_config_get();

    if (!report->sd_ready) {
        s_app.last_error = BS_ERROR_NOT_MOUNTED;
    } else if (!report->file_present) {
        s_app.last_error = BS_ERROR_FILE_NOT_FOUND;
    } else if (!report->payload_ok) {
        s_app.last_error = BS_ERROR_INVALID_PAYLOAD;
    } else if (!report->file_size_ok) {
        s_app.last_error = BS_ERROR_FILE_TOO_LARGE;
    } else if (!report->battery_available && (config == NULL || !config->allow_unknown_battery)) {
        s_app.last_error = BS_ERROR_BATTERY_UNAVAILABLE;
    } else if (report->battery_available && !report->battery_ok) {
        s_app.last_error = BS_ERROR_LOW_BATTERY;
    } else if (!report->heap_ok) {
        s_app.last_error = BS_ERROR_LOW_HEAP;
    } else if (!report->largest_block_ok) {
        s_app.last_error = BS_ERROR_LOW_LARGEST_BLOCK;
    } else if (!report->build_allowed) {
        s_app.last_error = BS_ERROR_BUILD_POLICY_BLOCKED;
    } else if (!report->exploit_ready) {
        s_app.last_error = BS_ERROR_BACKEND_EXPLOIT_FAILED;
    } else if (!report->usb_ok) {
        s_app.last_error = BS_ERROR_USB_DEVICE_REQUIRED;
    } else {
        s_app.last_error = BS_ERROR_GENERIC;
    }
}

static void refresh_directory_page(void)
{
    memset(&s_app.page, 0, sizeof(s_app.page));
    if (!bs_storage_is_mounted()) {
        return;
    }

    esp_err_t ret = bs_storage_list_dir_page(s_app.current_dir, s_app.page_offset, BS_PAGE_ENTRY_COUNT, &s_app.page);
    if (ret != ESP_OK) {
        s_app.last_error = map_storage_error(ret);
        return;
    }

    if (s_app.page.count == 0) {
        s_app.selected_index = 0;
    } else if (s_app.selected_index >= s_app.page.count) {
        s_app.selected_index = s_app.page.count - 1;
    }

    s_app.frame_dirty = true;
}

static void enter_current_file(void)
{
    if (s_app.selected_index >= s_app.page.count) {
        return;
    }

    bs_file_info_t *entry = &s_app.page.entries[s_app.selected_index];
    BS_LOGI("APP", "select idx=%u name=%s path=%s dir=%d", (unsigned)s_app.selected_index, entry->name, entry->path,
            entry->is_dir);

    if (entry->is_dir) {
        snprintf(s_app.current_dir, sizeof(s_app.current_dir), "%s", entry->path);
        s_app.page_offset = 0;
        s_app.selected_index = 0;
        BS_LOGI("APP", "enter dir %s", s_app.current_dir);
        refresh_directory_page();
        return;
    }

    bs_storage_cancel_hash();
    s_app.current_file = *entry;
    s_app.current_file_valid = true;
    s_app.hash_running = false;
    s_app.hash_ready = false;
    s_app.hash_done = 0;
    s_app.hash_total = entry->size_bytes;
    memset(s_app.hash_digest, 0, sizeof(s_app.hash_digest));

    if (bs_policy_validate_payload_path(entry->path) == BS_ERROR_NONE) {
        esp_err_t hash_ret = bs_storage_start_hash(entry->path);
        if (hash_ret != ESP_OK) {
            BS_LOGW("APP", "hash start failed for %s: %s", entry->path, esp_err_to_name(hash_ret));
        } else {
            s_app.hash_running = true;
            BS_LOGI("APP", "hash start queued for %s", entry->path);
        }
    }

    refresh_ready_state(true);
    s_app.view = BS_VIEW_FILE_DETAIL;
    s_app.ignore_keys_until_ms = bs_platform_millis() + 150U;
    BS_LOGI("APP", "view -> %s", view_name(s_app.view));
    s_app.frame_dirty = true;
}

static void go_parent_directory(void)
{
    const char *mount_point = bs_storage_mount_point();
    if (strcmp(s_app.current_dir, mount_point) == 0) {
        s_app.view = BS_VIEW_HOME;
        s_app.frame_dirty = true;
        return;
    }

    char *last_slash = strrchr(s_app.current_dir, '/');
    if (last_slash == NULL || (size_t)(last_slash - s_app.current_dir) < strlen(mount_point)) {
        snprintf(s_app.current_dir, sizeof(s_app.current_dir), "%s", mount_point);
    } else {
        *last_slash = '\0';
    }
    s_app.page_offset = 0;
    s_app.selected_index = 0;
    refresh_directory_page();
}

static void run_preflight(bool require_usb, bool mark_dirty)
{
    bs_policy_run_preflight(s_app.current_file_valid ? s_app.current_file.path : NULL,
                            require_usb,
                            &s_app.usb_snapshot,
                            &s_app.preflight);
    if (!s_app.preflight.passed) {
        set_error_from_preflight(&s_app.preflight);
    } else if (!s_app.transfer_available) {
        s_app.preflight.passed = false;
        s_app.last_error = BS_ERROR_TRANSFER_FAILED;
    } else if (!s_app.usb_host_available) {
        s_app.preflight.passed = false;
        s_app.last_error = BS_ERROR_USB_HOST_START_FAILED;
    } else {
        s_app.last_error = BS_ERROR_NONE;
    }
    if (mark_dirty) {
        s_app.frame_dirty = true;
    }
}

static void refresh_ready_state(bool mark_dirty)
{
    if (!s_app.current_file_valid) {
        memset(&s_app.preflight, 0, sizeof(s_app.preflight));
        return;
    }

    run_preflight(s_app.usb_snapshot.attached, mark_dirty);
}

static bool current_usb_target_valid(void)
{
    return bs_policy_validate_rcm_device(&s_app.usb_snapshot);
}

static bool current_payload_staged(void)
{
    return s_app.transfer_available && s_app.usb_host_available && s_app.current_file_valid && s_app.preflight.passed &&
           !s_app.usb_snapshot.attached;
}

static bool current_target_ready(void)
{
    return s_app.transfer_available && s_app.usb_host_available && s_app.current_file_valid &&
           s_app.usb_snapshot.attached && s_app.preflight.passed;
}

static void maybe_advance_to_confirm_run(void)
{
    if (s_app.view == BS_VIEW_WAITING_DEVICE && current_target_ready()) {
        s_app.view = BS_VIEW_CONFIRM_RUN;
        s_app.frame_dirty = true;
    }
}

static void set_root_footer(bs_ui_frame_t *frame)
{
    bs_ui_frame_set_footer(frame, "P: payloads L: logs D: diag");
}

static void set_back_footer(bs_ui_frame_t *frame)
{
    bs_ui_frame_set_footer(frame, "P: payloads L: logs D: diag ESC: back");
}

static void set_logs_footer(bs_ui_frame_t *frame)
{
    bs_ui_frame_set_footer(frame, "Enter: export P/L/D ESC: back");
}

static void add_marker_message_line(bs_ui_frame_t *frame,
                                    bs_ui_line_style_t marker_style,
                                    char marker,
                                    bs_ui_line_style_t text_style,
                                    const char *text)
{
    char marker_text[3] = {marker, ' ', '\0'};
    const bs_ui_segment_spec_t segments[] = {
        {.style = marker_style, .text = marker_text},
        {.style = text_style, .text = text},
    };
    bs_ui_frame_add_segments(frame, BS_UI_LINE_STYLE_NORMAL, segments, 2);
}

static void add_marker_value_line(bs_ui_frame_t *frame,
                                  bs_ui_line_style_t marker_style,
                                  char marker,
                                  const char *label,
                                  bs_ui_line_style_t value_style,
                                  const char *value)
{
    char marker_text[3] = {marker, ' ', '\0'};
    const bs_ui_segment_spec_t segments[] = {
        {.style = marker_style, .text = marker_text},
        {.style = BS_UI_LINE_STYLE_NORMAL, .text = label},
        {.style = value_style, .text = value},
    };
    bs_ui_frame_add_segments(frame, BS_UI_LINE_STYLE_NORMAL, segments, 3);
}

static void add_plain_value_line(bs_ui_frame_t *frame,
                                 const char *label,
                                 bs_ui_line_style_t value_style,
                                 const char *value)
{
    const bs_ui_segment_spec_t segments[] = {
        {.style = BS_UI_LINE_STYLE_NORMAL, .text = label},
        {.style = value_style, .text = value},
    };
    bs_ui_frame_add_segments(frame, BS_UI_LINE_STYLE_NORMAL, segments, 2);
}

static void add_rcm_target_line(bs_ui_frame_t *frame, const char *suffix)
{
    char target_id[16];
    snprintf(target_id, sizeof(target_id), "%04x:%04x", s_app.usb_snapshot.vid, s_app.usb_snapshot.pid);

    const bs_ui_segment_spec_t segments[] = {
        {.style = BS_UI_LINE_STYLE_NORMAL, .text = "RCM Target "},
        {.style = BS_UI_LINE_STYLE_HIGHLIGHT, .text = target_id},
        {.style = BS_UI_LINE_STYLE_NORMAL, .text = suffix},
    };
    bs_ui_frame_add_segments(frame, BS_UI_LINE_STYLE_NORMAL, segments, 3);
}

static void add_hash_lines(bs_ui_frame_t *frame)
{
    if (!s_app.hash_ready || strlen(s_app.hash_digest) < 64U) {
        if (s_app.hash_running && s_app.hash_total > 0) {
            bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_WARNING, "Hash: running %u%%",
                                        (unsigned)((s_app.hash_done * 100U) / s_app.hash_total));
        } else {
            bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_WARNING, "Hash: pending");
        }
        return;
    }

    char digest_head[33];
    snprintf(digest_head, sizeof(digest_head), "%.32s", s_app.hash_digest);
    add_plain_value_line(frame, "Hash: ", BS_UI_LINE_STYLE_SUCCESS, digest_head);
    bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_SUCCESS, "      %.32s", s_app.hash_digest + 32);
}

static void render_home(bs_ui_frame_t *frame)
{
    int battery_mv = 0;
    bool battery_ok = bs_platform_battery_read(&battery_mv);

    if (s_app.current_file_valid) {
        refresh_ready_state(false);
    }

    bs_ui_frame_reset(frame, "baitnswitch RCM payload injector");
    add_marker_message_line(frame,
                            bs_storage_is_mounted() ? BS_UI_LINE_STYLE_SUCCESS : BS_UI_LINE_STYLE_WARNING,
                            bs_storage_is_mounted() ? '*' : '!',
                            BS_UI_LINE_STYLE_NORMAL,
                            bs_storage_is_mounted() ? "SD card mounted" : "SD card missing");
    add_marker_message_line(frame,
                            current_usb_target_valid() ? BS_UI_LINE_STYLE_SUCCESS : BS_UI_LINE_STYLE_WARNING,
                            current_usb_target_valid() ? '*' : '!',
                            BS_UI_LINE_STYLE_NORMAL,
                            current_usb_target_valid() ? "RCM ready!" : "RCM not detected, waiting...");

    if (!s_app.current_file_valid) {
        add_marker_value_line(frame, BS_UI_LINE_STYLE_WARNING, '!', "Payload: ", BS_UI_LINE_STYLE_HIGHLIGHT,
                              "none selected");
        if (s_app.last_error != BS_ERROR_NONE) {
            add_marker_message_line(frame, BS_UI_LINE_STYLE_WARNING, '!', BS_UI_LINE_STYLE_NORMAL,
                                    bs_diag_error_string(s_app.last_error));
        }
        bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_ACCENT, "P to browse payloads");
    } else {
        add_marker_value_line(frame, BS_UI_LINE_STYLE_SUCCESS, '*', "Payload: ", BS_UI_LINE_STYLE_ACCENT,
                              s_app.current_file.name);
        if (s_app.last_error != BS_ERROR_NONE && !current_payload_staged() && !current_target_ready()) {
            add_marker_message_line(frame, BS_UI_LINE_STYLE_WARNING, '!', BS_UI_LINE_STYLE_NORMAL,
                                    bs_diag_error_string(s_app.last_error));
        } else if (current_target_ready() && s_app.hash_ready) {
            bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_SUCCESS, "* All OK!");
        } else if (s_app.hash_running) {
            add_marker_message_line(frame, BS_UI_LINE_STYLE_WARNING, '!', BS_UI_LINE_STYLE_NORMAL, "Hash running...");
        } else if (!s_app.hash_ready) {
            add_marker_message_line(frame, BS_UI_LINE_STYLE_WARNING, '!', BS_UI_LINE_STYLE_NORMAL, "Hash pending");
        }

        if (current_payload_staged() || current_target_ready()) {
            bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_ACCENT, "* Enter to smash");
        } else {
            bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_ACCENT, "P to change payload");
        }
    }

    bs_ui_frame_add_line(frame, "");
    if (battery_ok) {
        bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_SUCCESS, "* Battery %dmV", battery_mv);
    } else {
        bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_WARNING, "! Battery unavailable");
    }

    set_root_footer(frame);
}

static void render_files(bs_ui_frame_t *frame)
{
    bs_ui_frame_reset(frame, "baitnswitch RCM payload injector");
    bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_HIGHLIGHT, "%s", s_app.current_dir);
    if (!bs_storage_is_mounted()) {
        bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_WARNING, "! SD card not mounted");
        set_back_footer(frame);
        return;
    }
    if (s_app.page.count == 0) {
        bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_WARNING, "! No folders or .bin files");
        set_back_footer(frame);
        return;
    }

    for (size_t i = 0; i < s_app.page.count; ++i) {
        const bs_file_info_t *entry = &s_app.page.entries[i];
        char entry_text[BS_UI_SEGMENT_LEN];
        snprintf(entry_text, sizeof(entry_text), "   %s%s", entry->name, entry->is_dir ? "/" : "");
        if (i == s_app.selected_index) {
            const bs_ui_segment_spec_t segments[] = {{.style = entry->is_dir ? BS_UI_LINE_STYLE_HIGHLIGHT :
                                                              BS_UI_LINE_STYLE_ACCENT,
                                                      .text = entry_text}};
            bs_ui_frame_add_segments(frame, BS_UI_LINE_STYLE_SELECTED, segments, 1);
        } else {
            bs_ui_frame_add_styled_line(frame, entry->is_dir ? BS_UI_LINE_STYLE_HIGHLIGHT : BS_UI_LINE_STYLE_ACCENT,
                                        "%s", entry_text);
        }
    }
    if (s_app.page.total_count > s_app.page.offset + s_app.page.count) {
        bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_MUTED, "... more ...");
    }

    set_back_footer(frame);
}

static void render_file_detail(bs_ui_frame_t *frame)
{
    if (s_app.current_file_valid) {
        refresh_ready_state(false);
    }

    bs_ui_frame_reset(frame, "baitnswitch RCM payload injector");
    if (!s_app.current_file_valid) {
        bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_WARNING, "! No payload selected");
        set_back_footer(frame);
        return;
    }

    bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_ACCENT, "%s", s_app.current_file.name);
    bs_ui_frame_add_line(frame, "Size: %u bytes", (unsigned)s_app.current_file.size_bytes);
    add_hash_lines(frame);

    if (current_target_ready()) {
        add_rcm_target_line(frame, " ready");
        bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_ACCENT, "Enter to lock-in");
    } else if (s_app.usb_snapshot.attached && !current_usb_target_valid()) {
        bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_WARNING, "! USB %04x:%04x not RCM", s_app.usb_snapshot.vid,
                                    s_app.usb_snapshot.pid);
    } else if (s_app.last_error != BS_ERROR_NONE) {
        bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_WARNING, "! %s", bs_diag_error_string(s_app.last_error));
    } else if (current_payload_staged()) {
        add_marker_message_line(frame, BS_UI_LINE_STYLE_WARNING, '!', BS_UI_LINE_STYLE_NORMAL,
                                "RCM not detected, waiting...");
        bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_ACCENT, "Enter to monitor target");
    } else {
        bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_WARNING, "! Payload not ready");
    }

    set_back_footer(frame);
}

static void render_preflight(bs_ui_frame_t *frame)
{
    render_file_detail(frame);
}

static void render_confirm_arm(bs_ui_frame_t *frame)
{
    render_file_detail(frame);
}

static void render_waiting_device(bs_ui_frame_t *frame)
{
    if (s_app.current_file_valid) {
        refresh_ready_state(false);
    }

    bs_ui_frame_reset(frame, "baitnswitch RCM payload injector");
    if (s_app.current_file_valid) {
        bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_ACCENT, "%s", s_app.current_file.name);
    }
    add_marker_message_line(frame, BS_UI_LINE_STYLE_WARNING, '!', BS_UI_LINE_STYLE_NORMAL, "Put Switch in RCM mode");
    if (s_app.usb_snapshot.attached) {
        if (current_usb_target_valid()) {
            add_rcm_target_line(frame, " ready");
            bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_ACCENT, "Enter to lock-in");
        } else {
            bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_WARNING, "! USB %04x:%04x not RCM", s_app.usb_snapshot.vid,
                                        s_app.usb_snapshot.pid);
        }
    } else {
        add_marker_message_line(frame, BS_UI_LINE_STYLE_WARNING, '!', BS_UI_LINE_STYLE_NORMAL,
                                "RCM not detected, waiting...");
    }
    if (s_app.last_error != BS_ERROR_NONE && !current_target_ready()) {
        bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_WARNING, "! %s", bs_diag_error_string(s_app.last_error));
    }
    set_back_footer(frame);
}

static void render_confirm_run(bs_ui_frame_t *frame)
{
    if (s_app.current_file_valid) {
        refresh_ready_state(false);
    }

    bs_ui_frame_reset(frame, "baitnswitch RCM payload injector");
    if (!s_app.current_file_valid) {
        bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_WARNING, "! No payload selected");
        set_back_footer(frame);
        return;
    }

    bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_ACCENT, "%s", s_app.current_file.name);
    add_hash_lines(frame);
    if (s_app.usb_snapshot.attached) {
        add_rcm_target_line(frame, " locked");
    } else {
        add_marker_message_line(frame, BS_UI_LINE_STYLE_WARNING, '!', BS_UI_LINE_STYLE_NORMAL, "Target missing");
    }
    if (current_target_ready()) {
        bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_HIGHLIGHT, "Final confirmation!");
        bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_ACCENT, "Enter to inject");
    } else {
        bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_WARNING, "! %s", bs_diag_error_string(s_app.last_error));
    }

    set_back_footer(frame);
}

static void render_progress(bs_ui_frame_t *frame)
{
    bs_ui_frame_reset(frame, "baitnswitch RCM payload injector");
    bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_ACCENT, "%s", s_app.current_file.name);
    bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_HIGHLIGHT, "Injecting payload...");
    bs_ui_frame_add_line(frame, "State: %s", transfer_state_name(bs_transfer_state()));
    bs_ui_frame_add_line(frame, "Phase: %s", backend_state_name(s_app.backend_state));
    bs_ui_frame_add_line(frame, "Attempt: %d/%d", s_app.transfer_attempt > 0 ? s_app.transfer_attempt : 1, BS_MAX_RETRIES);
    if (s_app.transfer_total > 0) {
        int progress_percent = (int)((s_app.transfer_done * 100U) / s_app.transfer_total);
        bs_ui_frame_add_line(frame, "%u / %u bytes", (unsigned)s_app.transfer_done, (unsigned)s_app.transfer_total);
        bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_SUCCESS, "%u%% complete", (unsigned)progress_percent);
        bs_ui_frame_set_progress(frame, progress_percent);
    } else {
        bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_WARNING, "Preparing payload image");
    }

    bs_ui_frame_set_footer(frame, "ESC: cancel");
}

static void render_result(bs_ui_frame_t *frame)
{
    bs_ui_frame_reset(frame, "baitnswitch RCM payload injector");
    bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_ACCENT, "%s", s_app.current_file_valid ? s_app.current_file.name : "No payload");
    if (s_app.result_success) {
        bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_SUCCESS, "* Payload sent successfully");
        bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_SUCCESS, "* Target should boot now");
    } else if (s_app.last_error == BS_ERROR_TRANSFER_CANCELLED) {
        bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_WARNING, "! Injection cancelled");
    } else {
        bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_WARNING, "! Injection failed");
        bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_WARNING, "! %s", bs_diag_error_string(s_app.last_error));
    }
    set_back_footer(frame);
}

static void render_logs(bs_ui_frame_t *frame)
{
    bs_ui_frame_reset(frame, "baitnswitch RCM payload injector");
    bs_log_entry_t entries[8];
    size_t count = bs_log_copy_recent(entries, 8);
    if (count == 0) {
        bs_ui_frame_add_styled_line(frame, BS_UI_LINE_STYLE_WARNING, "No logs");
        set_logs_footer(frame);
        return;
    }

    for (size_t i = 0; i < count; ++i) {
        bs_ui_frame_add_line(frame, "%s %s", entries[i].module, entries[i].message);
    }
    set_logs_footer(frame);
}

static void render_diagnostics(bs_ui_frame_t *frame)
{
    bs_diag_snapshot_t diag = {0};
    bs_diag_collect(&diag);

    bs_ui_frame_reset(frame, "baitnswitch RCM payload injector");
    bs_ui_frame_add_line(frame, "Uptime: %lu ms", (unsigned long)diag.uptime_ms);
    bs_ui_frame_add_line(frame, "LCD/UART/I2C: %d/%d/%d", diag.lcd_ready, diag.uart_ready, diag.i2c_ready);
    bs_ui_frame_add_line(frame, "KBD irq:%lu ev:%lu", (unsigned long)diag.keyboard.irq_count,
                         (unsigned long)diag.keyboard.event_count);
    bs_ui_frame_add_line(frame, "KBD last: r%u c%u a%u", diag.keyboard.last_row, diag.keyboard.last_col,
                         (unsigned)diag.keyboard.last_action);
    bs_ui_frame_add_line(frame, "SD: %d USB: %s", diag.storage_mounted, usb_state_name(diag.usb_state));
    if (diag.battery.calibration_ready) {
        bs_ui_frame_add_line(frame, "BAT raw:%d pin:%d", diag.battery.raw_avg, diag.battery.pin_mv);
        bs_ui_frame_add_line(frame, "BAT mv:%d n:%d", diag.battery.battery_mv, diag.battery.sample_count);
    } else {
        bs_ui_frame_add_line(frame, "BAT raw:%d cal:%d", diag.battery.raw_avg, diag.battery.calibration_ready);
    }
    bs_ui_frame_add_line(frame, "Heap: %u KiB", (unsigned)(diag.heap.free_bytes / 1024));
    bs_ui_frame_add_line(frame, "Largest: %u KiB", (unsigned)(diag.heap.largest_block_bytes / 1024));
    set_back_footer(frame);
}

static void render_frame(void)
{
    bs_ui_frame_t frame;

    switch (s_app.view) {
    case BS_VIEW_HOME:
        render_home(&frame);
        break;
    case BS_VIEW_FILES:
        render_files(&frame);
        break;
    case BS_VIEW_FILE_DETAIL:
        render_file_detail(&frame);
        break;
    case BS_VIEW_PREFLIGHT:
        render_preflight(&frame);
        break;
    case BS_VIEW_CONFIRM_ARM:
        render_confirm_arm(&frame);
        break;
    case BS_VIEW_WAITING_DEVICE:
        render_waiting_device(&frame);
        break;
    case BS_VIEW_CONFIRM_RUN:
        render_confirm_run(&frame);
        break;
    case BS_VIEW_SESSION_PROGRESS:
        render_progress(&frame);
        break;
    case BS_VIEW_SESSION_RESULT:
        render_result(&frame);
        break;
    case BS_VIEW_LOGS:
        render_logs(&frame);
        break;
    case BS_VIEW_DIAGNOSTICS:
        render_diagnostics(&frame);
        break;
    default:
        render_home(&frame);
        break;
    }

    if (s_app.last_error != BS_ERROR_NONE && frame.line_count < BS_UI_MAX_LINES && s_app.view != BS_VIEW_HOME &&
        s_app.view != BS_VIEW_FILE_DETAIL &&
        s_app.view != BS_VIEW_PREFLIGHT && s_app.view != BS_VIEW_CONFIRM_ARM && s_app.view != BS_VIEW_WAITING_DEVICE &&
        s_app.view != BS_VIEW_CONFIRM_RUN && s_app.view != BS_VIEW_SESSION_RESULT) {
        bs_ui_frame_add_styled_line(&frame, BS_UI_LINE_STYLE_WARNING, "! %s", bs_diag_error_string(s_app.last_error));
    }

    (void)bs_platform_render_frame(&frame);
    s_app.last_render_ms = bs_platform_millis();
    s_app.frame_dirty = false;
}

static void handle_event(const bs_app_event_t *event)
{
    switch (event->type) {
    case BS_APP_EVENT_HASH_PROGRESS:
        if (strcmp(event->data.hash_progress.path, s_app.current_file.path) == 0) {
            s_app.hash_done = event->data.hash_progress.bytes_done;
            s_app.hash_total = event->data.hash_progress.bytes_total;
            s_app.hash_running = true;
            s_app.frame_dirty = true;
        }
        break;
    case BS_APP_EVENT_HASH_DONE:
        if (strcmp(event->data.hash_done.path, s_app.current_file.path) == 0) {
            snprintf(s_app.hash_digest, sizeof(s_app.hash_digest), "%s", event->data.hash_done.digest);
            s_app.hash_running = false;
            s_app.hash_ready = true;
            s_app.frame_dirty = true;
        }
        break;
    case BS_APP_EVENT_HASH_FAILED:
        if (strcmp(event->data.hash_failed.path, s_app.current_file.path) == 0) {
            s_app.hash_running = false;
            s_app.hash_ready = false;
            s_app.last_error = event->data.hash_failed.error;
            s_app.frame_dirty = true;
        }
        break;
    case BS_APP_EVENT_USB_STATE_CHANGED:
        s_app.usb_state = event->data.usb_state.state;
        if (s_app.usb_state == BS_USB_STATE_ERROR) {
            memset(&s_app.usb_snapshot, 0, sizeof(s_app.usb_snapshot));
            refresh_ready_state(true);
            if (s_app.view == BS_VIEW_WAITING_DEVICE || s_app.view == BS_VIEW_CONFIRM_RUN) {
                s_app.view = BS_VIEW_FILE_DETAIL;
            }
        }
        s_app.frame_dirty = true;
        break;
    case BS_APP_EVENT_USB_DEVICE_ATTACHED:
        s_app.usb_snapshot = event->data.usb_device.snapshot;
        refresh_ready_state(true);
        maybe_advance_to_confirm_run();
        break;
    case BS_APP_EVENT_USB_DEVICE_REMOVED:
        memset(&s_app.usb_snapshot, 0, sizeof(s_app.usb_snapshot));
        refresh_ready_state(true);
        if (s_app.view == BS_VIEW_CONFIRM_RUN) {
            s_app.view = BS_VIEW_FILE_DETAIL;
        }
        break;
    case BS_APP_EVENT_TRANSFER_PROGRESS:
        if (strcmp(event->data.transfer_progress.path, s_app.current_file.path) == 0) {
            s_app.transfer_done = event->data.transfer_progress.bytes_done;
            s_app.transfer_total = event->data.transfer_progress.bytes_total;
            s_app.backend_state = event->data.transfer_progress.backend_state;
            s_app.transfer_attempt = event->data.transfer_progress.attempt;
            s_app.frame_dirty = true;
        }
        break;
    case BS_APP_EVENT_TRANSFER_DONE:
        if (!s_app.current_file_valid || strcmp(event->data.transfer_done.path, s_app.current_file.path) != 0) {
            break;
        }
        s_app.result_success = true;
        s_app.backend_state = BS_BACKEND_STATE_COMPLETE;
        s_app.last_error = BS_ERROR_NONE;
        s_app.view = BS_VIEW_SESSION_RESULT;
        s_app.frame_dirty = true;
        break;
    case BS_APP_EVENT_TRANSFER_FAILED:
        if (!s_app.current_file_valid || strcmp(event->data.transfer_failed.path, s_app.current_file.path) != 0) {
            break;
        }
        s_app.result_success = false;
        s_app.backend_state = event->data.transfer_failed.error == BS_ERROR_TRANSFER_CANCELLED ?
                                  BS_BACKEND_STATE_CANCELLED :
                                  BS_BACKEND_STATE_FAILED;
        s_app.last_error = event->data.transfer_failed.error;
        s_app.view = BS_VIEW_SESSION_RESULT;
        s_app.frame_dirty = true;
        break;
    default:
        break;
    }
}

static void handle_home_key(bs_key_action_t key)
{
    if (key == BS_KEY_SELECT) {
        if (!s_app.current_file_valid) {
            s_app.view = BS_VIEW_FILES;
        } else {
            refresh_ready_state(true);
            if (current_target_ready()) {
                s_app.view = BS_VIEW_FILE_DETAIL;
            } else if (current_payload_staged()) {
                s_app.view = (s_app.usb_state == BS_USB_STATE_OFF || s_app.usb_state == BS_USB_STATE_ERROR) ?
                                 BS_VIEW_FILE_DETAIL :
                                 BS_VIEW_WAITING_DEVICE;
            } else {
                s_app.view = BS_VIEW_FILE_DETAIL;
            }
        }
    } else if (key == BS_KEY_RIGHT) {
        s_app.view = BS_VIEW_FILES;
    } else if (key == BS_KEY_DOWN) {
        s_app.view = BS_VIEW_LOGS;
    } else if (key == BS_KEY_UP) {
        s_app.view = BS_VIEW_DIAGNOSTICS;
    }

    s_app.frame_dirty = true;
}

static void handle_files_key(bs_key_action_t key)
{
    if (key == BS_KEY_UP) {
        if (s_app.selected_index > 0) {
            s_app.selected_index--;
        } else if (s_app.page_offset > 0) {
            s_app.page_offset--;
            refresh_directory_page();
        }
    } else if (key == BS_KEY_DOWN) {
        if (s_app.selected_index + 1 < s_app.page.count) {
            s_app.selected_index++;
        } else if (s_app.page.total_count > s_app.page_offset + s_app.page.count) {
            s_app.page_offset++;
            refresh_directory_page();
        }
    } else if (key == BS_KEY_SELECT || key == BS_KEY_RIGHT) {
        enter_current_file();
    } else if (key == BS_KEY_BACK || key == BS_KEY_LEFT) {
        go_parent_directory();
    }
    s_app.frame_dirty = true;
}

static void handle_file_detail_key(bs_key_action_t key)
{
    if (key == BS_KEY_SELECT) {
        refresh_ready_state(true);
        if (current_target_ready()) {
            s_app.view = BS_VIEW_CONFIRM_RUN;
        } else if (current_payload_staged()) {
            if (s_app.usb_state == BS_USB_STATE_OFF || s_app.usb_state == BS_USB_STATE_ERROR) {
                if (bs_usb_host_start() != ESP_OK) {
                    s_app.last_error = BS_ERROR_USB_HOST_START_FAILED;
                    s_app.frame_dirty = true;
                    return;
                }
            }
            s_app.view = BS_VIEW_WAITING_DEVICE;
        }
    } else if (key == BS_KEY_BACK) {
        s_app.view = BS_VIEW_FILES;
    }
    s_app.frame_dirty = true;
}

static void handle_preflight_key(bs_key_action_t key)
{
    handle_file_detail_key(key);
}

static void handle_confirm_arm_key(bs_key_action_t key)
{
    handle_file_detail_key(key);
}

static void handle_waiting_key(bs_key_action_t key)
{
    if (key == BS_KEY_BACK) {
        s_app.view = BS_VIEW_FILE_DETAIL;
    } else if ((key == BS_KEY_SELECT || key == BS_KEY_RIGHT) && s_app.usb_snapshot.attached) {
        refresh_ready_state(true);
        if (current_target_ready()) {
            s_app.view = BS_VIEW_CONFIRM_RUN;
        }
    }
    s_app.frame_dirty = true;
}

static void handle_confirm_run_key(bs_key_action_t key)
{
    if (key == BS_KEY_SELECT) {
        refresh_ready_state(true);
        esp_err_t transfer_ret = ESP_ERR_INVALID_STATE;
        if (current_target_ready()) {
            transfer_ret = bs_transfer_start(s_app.current_file.path, &s_app.usb_snapshot);
        }

        if (current_target_ready() && transfer_ret == ESP_OK) {
            s_app.transfer_done = 0;
            s_app.transfer_total = 0;
            s_app.backend_state = BS_BACKEND_STATE_DETECTING;
            s_app.transfer_attempt = 1;
            s_app.view = BS_VIEW_SESSION_PROGRESS;
            s_app.last_error = BS_ERROR_NONE;
        } else if (!current_target_ready()) {
            s_app.view = BS_VIEW_FILE_DETAIL;
        } else if (transfer_ret == ESP_ERR_INVALID_STATE && bs_transfer_is_active()) {
            s_app.last_error = BS_ERROR_TRANSFER_BUSY;
        } else {
            s_app.last_error = BS_ERROR_TRANSFER_FAILED;
        }
    } else if (key == BS_KEY_BACK) {
        s_app.view = BS_VIEW_FILE_DETAIL;
    }
    s_app.frame_dirty = true;
}

static void handle_progress_key(bs_key_action_t key)
{
    if (key == BS_KEY_BACK) {
        bs_transfer_cancel();
        s_app.frame_dirty = true;
    }
}

static void handle_result_key(bs_key_action_t key)
{
    if (key == BS_KEY_BACK || key == BS_KEY_SELECT) {
        s_app.view = BS_VIEW_FILE_DETAIL;
        s_app.frame_dirty = true;
    }
}

static void handle_global_key(bs_key_action_t key)
{
    BS_LOGI("APP", "key=%s view=%s usb=%s", key_name(key), view_name(s_app.view), usb_state_name(s_app.usb_state));

    if (s_app.view != BS_VIEW_SESSION_PROGRESS) {
        if (key == BS_KEY_PAYLOADS) {
            s_app.view = BS_VIEW_FILES;
            s_app.frame_dirty = true;
            return;
        }
        if (key == BS_KEY_LOGS) {
            s_app.view = BS_VIEW_LOGS;
            s_app.frame_dirty = true;
            return;
        }
        if (key == BS_KEY_DIAGNOSTICS) {
            s_app.view = BS_VIEW_DIAGNOSTICS;
            s_app.frame_dirty = true;
            return;
        }
    }

    if (key == BS_KEY_HOME && s_app.view != BS_VIEW_SESSION_PROGRESS) {
        BS_LOGW("APP", "home requested from %s", view_name(s_app.view));
        s_app.view = BS_VIEW_HOME;
        s_app.frame_dirty = true;
        return;
    }

    switch (s_app.view) {
    case BS_VIEW_HOME:
        handle_home_key(key);
        break;
    case BS_VIEW_FILES:
        handle_files_key(key);
        break;
    case BS_VIEW_FILE_DETAIL:
        handle_file_detail_key(key);
        break;
    case BS_VIEW_PREFLIGHT:
        handle_preflight_key(key);
        break;
    case BS_VIEW_CONFIRM_ARM:
        handle_confirm_arm_key(key);
        break;
    case BS_VIEW_WAITING_DEVICE:
        handle_waiting_key(key);
        break;
    case BS_VIEW_CONFIRM_RUN:
        handle_confirm_run_key(key);
        break;
    case BS_VIEW_SESSION_PROGRESS:
        handle_progress_key(key);
        break;
    case BS_VIEW_SESSION_RESULT:
        handle_result_key(key);
        break;
    case BS_VIEW_LOGS:
        if (key == BS_KEY_SELECT && bs_storage_is_mounted()) {
            const bs_runtime_config_t *config = bs_config_get();
            BS_LOGI("APP", "exporting logs to %s", config->log_export_path);
            esp_err_t ret = bs_log_export_to_file(config->log_export_path);
            if (ret == ESP_OK) {
                BS_LOGI("APP", "exported logs to %s", config->log_export_path);
                s_app.last_error = BS_ERROR_NONE;
            } else {
                BS_LOGW("APP", "log export failed to %s: %s", config->log_export_path, esp_err_to_name(ret));
                s_app.last_error = BS_ERROR_LOG_EXPORT_FAILED;
            }
            s_app.frame_dirty = true;
        } else if (key == BS_KEY_BACK || key == BS_KEY_HOME) {
            s_app.view = BS_VIEW_HOME;
            s_app.frame_dirty = true;
        }
        break;
    case BS_VIEW_DIAGNOSTICS:
        if (key == BS_KEY_BACK || key == BS_KEY_HOME || key == BS_KEY_DOWN) {
            s_app.view = BS_VIEW_HOME;
            s_app.frame_dirty = true;
        }
        break;
    default:
        break;
    }
}

void bs_app_main(void)
{
    memset(&s_app, 0, sizeof(s_app));
    s_app.view = BS_VIEW_HOME;
    s_app.frame_dirty = true;
    s_app.usb_state = BS_USB_STATE_OFF;
    snprintf(s_app.current_dir, sizeof(s_app.current_dir), "/sdcard");

    bs_config_init_defaults();
    esp_err_t platform_ret = bs_platform_init();
    if (platform_ret != ESP_OK) {
        s_app.last_error = map_init_error(platform_ret, BS_ERROR_GENERIC);
        enter_boot_failure_loop();
    }

    s_app.event_queue = xQueueCreate(BS_APP_EVENT_QUEUE_LEN, sizeof(bs_app_event_t));
    if (s_app.event_queue == NULL) {
        s_app.last_error = BS_ERROR_LOW_HEAP;
        enter_boot_failure_loop();
    }

    s_app.wake_signal = xSemaphoreCreateBinary();
    s_app.wait_set = xQueueCreateSet(BS_APP_EVENT_QUEUE_LEN + 1);
    if (s_app.wake_signal == NULL || s_app.wait_set == NULL || xQueueAddToSet(s_app.event_queue, s_app.wait_set) != pdPASS ||
        xQueueAddToSet(s_app.wake_signal, s_app.wait_set) != pdPASS) {
        s_app.last_error = BS_ERROR_LOW_HEAP;
        enter_boot_failure_loop();
    }
    bs_platform_set_wakeup_semaphore(s_app.wake_signal);

    esp_err_t storage_init_ret = bs_storage_init(s_app.event_queue, "/sdcard");
    if (storage_init_ret != ESP_OK) {
        s_app.last_error = map_init_error(storage_init_ret, BS_ERROR_GENERIC);
        BS_LOGE("APP", "storage init failed: %s", esp_err_to_name(storage_init_ret));
    }

    esp_err_t transfer_init_ret = bs_transfer_init(s_app.event_queue);
    s_app.transfer_available = transfer_init_ret == ESP_OK;
    if (transfer_init_ret != ESP_OK) {
        s_app.last_error = map_init_error(transfer_init_ret, BS_ERROR_TRANSFER_FAILED);
        BS_LOGE("APP", "transfer init failed: %s", esp_err_to_name(transfer_init_ret));
    }

    esp_err_t usb_init_ret = bs_usb_host_init(s_app.event_queue);
    s_app.usb_host_available = usb_init_ret == ESP_OK;
    if (usb_init_ret != ESP_OK) {
        s_app.last_error = map_init_error(usb_init_ret, BS_ERROR_USB_HOST_START_FAILED);
        BS_LOGE("APP", "usb host init failed: %s", esp_err_to_name(usb_init_ret));
    } else if (bs_usb_host_start() != ESP_OK) {
        s_app.last_error = BS_ERROR_USB_HOST_START_FAILED;
    }

    if (storage_init_ret == ESP_OK && bs_storage_mount() == ESP_OK) {
        const bs_runtime_config_t *config = bs_config_get();
        if (bs_config_load_from_file(config->config_path) == ESP_OK) {
            BS_LOGI("APP", "loaded config from %s", config->config_path);
        } else {
            BS_LOGW("APP", "using built-in config defaults");
        }
        (void)bs_platform_apply_config();
        refresh_directory_page();
    } else if (storage_init_ret == ESP_OK) {
        s_app.last_error = BS_ERROR_NOT_MOUNTED;
    }

    BS_LOGI("APP", "boot complete");
    render_frame();

    while (true) {
        bs_platform_feed_watchdog();

        uint32_t now = bs_platform_millis();
        uint32_t render_wait_ms = 0;
        if (!s_app.frame_dirty && (now - s_app.last_render_ms) < 750U) {
            render_wait_ms = 750U - (now - s_app.last_render_ms);
        }
        if (render_wait_ms == 0 || render_wait_ms > BS_APP_WAKE_POLL_MS) {
            render_wait_ms = BS_APP_WAKE_POLL_MS;
        }

        QueueSetMemberHandle_t ready = xQueueSelectFromSet(s_app.wait_set, pdMS_TO_TICKS(render_wait_ms));
        if (ready == s_app.wake_signal) {
            while (xSemaphoreTake(s_app.wake_signal, 0) == pdTRUE) {
            }
        }

        bs_key_action_t key = BS_KEY_NONE;
        while (bs_platform_poll_key(&key)) {
            uint32_t key_now = bs_platform_millis();
            if (millis_before_deadline(key_now, s_app.ignore_keys_until_ms)) {
                BS_LOGI("APP", "ignored key=%s during settle in %s", key_name(key), view_name(s_app.view));
            } else {
                handle_global_key(key);
            }
        }

        bs_app_event_t event;
        while (xQueueReceive(s_app.event_queue, &event, 0) == pdTRUE) {
            handle_event(&event);
        }

        if (s_app.frame_dirty || (bs_platform_millis() - s_app.last_render_ms) > 750U) {
            render_frame();
        }
    }
}
