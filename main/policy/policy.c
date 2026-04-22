#include "policy.h"

#include "sdkconfig.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "app_config.h"
#include "rcm_exploit.h"
#include "platform.h"
#include "storage.h"

size_t bs_policy_max_payload_size(bool *out_exploit_ready)
{
    const bs_runtime_config_t *config = bs_config_get();
    size_t max_file_bytes = config->max_session_file_bytes;
    const bool exploit_ready = (rcm_exploit_validate() == ESP_OK);
    if (exploit_ready) {
        const size_t backend_max_file_bytes = rcm_exploit_max_payload_size();
        if (backend_max_file_bytes > 0 && backend_max_file_bytes < max_file_bytes) {
            max_file_bytes = backend_max_file_bytes;
        }
    }

    if (out_exploit_ready != NULL) {
        *out_exploit_ready = exploit_ready;
    }

    return max_file_bytes;
}

static bool sessions_allowed_in_this_build(void)
{
#ifdef CONFIG_BAITNSWITCH_ALLOW_SESSIONS_IN_THIS_BUILD
    return true;
#else
    return false;
#endif
}

static bool name_is_hidden(const char *name)
{
    return name != NULL && name[0] == '.';
}

static bool name_has_bin_extension(const char *name)
{
    if (name == NULL) {
        return false;
    }

    size_t name_len = strlen(name);
    if (name_len < 4) {
        return false;
    }

    const char *ext = name + name_len - 4;
    return ext[0] == '.' && tolower((unsigned char)ext[1]) == 'b' && tolower((unsigned char)ext[2]) == 'i' &&
           tolower((unsigned char)ext[3]) == 'n';
}

bs_error_t bs_policy_validate_payload_path(const char *path)
{
    if (!bs_storage_is_mounted()) {
        return BS_ERROR_NOT_MOUNTED;
    }
    if (path == NULL || path[0] == '\0') {
        return BS_ERROR_FILE_NOT_FOUND;
    }

    bs_file_info_t info = {0};
    if (bs_storage_stat_path(path, &info) != ESP_OK) {
        return BS_ERROR_FILE_NOT_FOUND;
    }
    if (info.is_dir || name_is_hidden(info.name) || !name_has_bin_extension(info.name) || info.size_bytes == 0) {
        return BS_ERROR_INVALID_PAYLOAD;
    }
    if (info.size_bytes > bs_policy_max_payload_size(NULL)) {
        return BS_ERROR_FILE_TOO_LARGE;
    }

    FILE *payload = fopen(path, "rb");
    if (payload == NULL) {
        return BS_ERROR_INVALID_PAYLOAD;
    }

    fclose(payload);
    return BS_ERROR_NONE;
}

bool bs_policy_validate_rcm_device(const bs_usb_device_snapshot_t *device)
{
    if (device == NULL || !device->attached) {
        return false;
    }
    return device->vid == BS_RCM_VID && device->pid == BS_RCM_PID;
}

void bs_policy_run_preflight(const char *path,
                             bool require_usb_device,
                             const bs_usb_device_snapshot_t *device,
                             bs_preflight_report_t *out_report)
{
    memset(out_report, 0, sizeof(*out_report));

    out_report->sd_ready = bs_storage_is_mounted();
    const bs_runtime_config_t *config = bs_config_get();
    bool exploit_ready = false;
    const size_t max_file_bytes = bs_policy_max_payload_size(&exploit_ready);

    bs_file_info_t info = {0};
    if (out_report->sd_ready && path != NULL && bs_storage_stat_path(path, &info) == ESP_OK && !info.is_dir) {
        out_report->file_present = true;
        out_report->payload_ok = true;
        out_report->file_size_bytes = info.size_bytes;
        out_report->file_size_ok = info.size_bytes <= max_file_bytes;

        bs_error_t payload_error = bs_policy_validate_payload_path(path);
        if (payload_error == BS_ERROR_INVALID_PAYLOAD) {
            out_report->payload_ok = false;
        }
    }

    out_report->battery_available = bs_platform_battery_read(&out_report->battery_mv);
    out_report->battery_ok = out_report->battery_available && out_report->battery_mv >= config->min_battery_mv;

    bs_platform_get_heap_metrics(&out_report->heap);
    out_report->heap_ok = out_report->heap.free_bytes >= config->min_free_heap_bytes;
    out_report->largest_block_ok = out_report->heap.largest_block_bytes >= config->min_largest_block_bytes;
    out_report->build_allowed = sessions_allowed_in_this_build();
    out_report->exploit_ready = exploit_ready;
    out_report->build_ok = out_report->build_allowed && out_report->exploit_ready;
    out_report->usb_ok = !require_usb_device || bs_policy_validate_rcm_device(device);

    bool battery_gate = out_report->battery_ok || (!out_report->battery_available && config->allow_unknown_battery);

    out_report->passed = out_report->sd_ready && out_report->file_present && out_report->payload_ok &&
                         out_report->file_size_ok && battery_gate && out_report->heap_ok &&
                         out_report->largest_block_ok && out_report->build_ok && out_report->usb_ok;
}
