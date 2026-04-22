#include "diagnostics.h"

#include <string.h>

#include "platform.h"
#include "storage.h"
#include "usb_host_mgr.h"

void bs_diag_collect(bs_diag_snapshot_t *out_snapshot)
{
    if (out_snapshot == NULL) {
        return;
    }

    memset(out_snapshot, 0, sizeof(*out_snapshot));
    out_snapshot->uptime_ms = bs_platform_millis();
    out_snapshot->lcd_ready = bs_platform_lcd_ready();
    out_snapshot->uart_ready = bs_platform_uart_ready();
    out_snapshot->i2c_ready = bs_platform_i2c_ready();
    out_snapshot->keyboard_ready = bs_platform_keyboard_ready();
    (void)bs_platform_get_battery_snapshot(&out_snapshot->battery);
    bs_platform_get_keyboard_snapshot(&out_snapshot->keyboard);
    out_snapshot->storage_mounted = bs_storage_is_mounted();
    bs_platform_get_heap_metrics(&out_snapshot->heap);
    out_snapshot->usb_state = bs_usb_host_state();
    out_snapshot->usb_attached = bs_usb_host_is_attached();
}

const char *bs_diag_error_string(bs_error_t error)
{
    switch (error) {
    case BS_ERROR_NONE:
        return "none";
    case BS_ERROR_NOT_MOUNTED:
        return "storage not mounted";
    case BS_ERROR_FILE_NOT_FOUND:
        return "file not found";
    case BS_ERROR_INVALID_PAYLOAD:
        return "invalid payload";
    case BS_ERROR_FILE_TOO_LARGE:
        return "file too large";
    case BS_ERROR_LOW_BATTERY:
        return "low battery";
    case BS_ERROR_BATTERY_UNAVAILABLE:
        return "battery unavailable";
    case BS_ERROR_LOW_HEAP:
        return "low heap";
    case BS_ERROR_LOW_LARGEST_BLOCK:
        return "largest block too small";
    case BS_ERROR_BUILD_POLICY_BLOCKED:
        return "build policy blocked";
    case BS_ERROR_USB_HOST_START_FAILED:
        return "usb host start failed";
    case BS_ERROR_USB_HOST_STOP_FAILED:
        return "usb host stop failed";
    case BS_ERROR_USB_DEVICE_REQUIRED:
        return "usb device required";
    case BS_ERROR_HASH_BUSY:
        return "hash busy";
    case BS_ERROR_HASH_FAILED:
        return "hash failed";
    case BS_ERROR_TRANSFER_BUSY:
        return "transfer busy";
    case BS_ERROR_TRANSFER_CANCELLED:
        return "transfer cancelled";
    case BS_ERROR_TRANSFER_FAILED:
        return "transfer failed";
    case BS_ERROR_LOG_EXPORT_FAILED:
        return "log export failed";
    case BS_ERROR_BACKEND_NO_DEVICE:
        return "backend device missing";
    case BS_ERROR_BACKEND_WRONG_DEVICE:
        return "wrong backend device";
    case BS_ERROR_BACKEND_PREP_FAILED:
        return "backend usb prep failed";
    case BS_ERROR_BACKEND_READ_FAILED:
        return "backend read failed";
    case BS_ERROR_BACKEND_CONTROL_FAILED:
        return "backend control failed";
    case BS_ERROR_BACKEND_BULK_FAILED:
        return "backend bulk failed";
    case BS_ERROR_BACKEND_TRIGGER_FAILED:
        return "backend trigger failed";
    case BS_ERROR_BACKEND_EXPLOIT_FAILED:
        return "backend exploit failed";
    case BS_ERROR_BACKEND_PAYLOAD_TOO_LARGE:
        return "backend payload too large";
    case BS_ERROR_BACKEND_DEVICE_GONE:
        return "backend device gone";
    case BS_ERROR_BACKEND_CANCELLED:
        return "backend cancelled";
    case BS_ERROR_GENERIC:
    default:
        return "generic error";
    }
}
