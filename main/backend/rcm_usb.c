#include "rcm_usb.h"

#include <string.h>

#include "usb_host_mgr.h"

esp_err_t rcm_usb_init(void)
{
    return ESP_OK;
}

esp_err_t rcm_usb_open_device(uint8_t dev_addr, rcm_device_t *out_device)
{
    if (out_device == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(out_device, 0, sizeof(*out_device));

    bs_usb_rcm_device_t usb_device = {0};
    esp_err_t ret = bs_usb_host_rcm_acquire(dev_addr, &usb_device);
    if (ret != ESP_OK) {
        return ret;
    }

    out_device->dev_addr = dev_addr;
    out_device->interface_number = usb_device.interface_number;
    out_device->alternate_setting = usb_device.alternate_setting;
    out_device->bulk_in_ep = usb_device.bulk_in_ep;
    out_device->bulk_out_ep = usb_device.bulk_out_ep;
    out_device->bulk_in_mps = usb_device.bulk_in_mps;
    out_device->bulk_out_mps = usb_device.bulk_out_mps;
    out_device->opened = true;
    return ESP_OK;
}

void rcm_usb_close_device(rcm_device_t *device)
{
    (void)bs_usb_host_rcm_release();

    if (device != NULL) {
        memset(device, 0, sizeof(*device));
    }
}

void rcm_usb_cancel(void)
{
    (void)bs_usb_host_rcm_cancel();
}

esp_err_t rcm_usb_read_device_id(rcm_device_t *device, uint8_t *data, size_t length)
{
    if (device == NULL || !device->opened || data == NULL || length == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    size_t actual = 0;
    esp_err_t ret = bs_usb_host_rcm_bulk_read(device->bulk_in_ep, device->bulk_in_mps, data, length, &actual);
    if (ret != ESP_OK) {
        return ret;
    }

    return actual == length ? ESP_OK : ESP_FAIL;
}

esp_err_t rcm_usb_bulk_write(rcm_device_t *device, const uint8_t *data, size_t length, size_t *written)
{
    if (device == NULL || !device->opened || data == NULL || length == 0 || written == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    *written = 0;
    return bs_usb_host_rcm_bulk_write(device->bulk_out_ep, data, length, written, false);
}

esp_err_t rcm_usb_smash_stack(rcm_device_t *device, uint16_t length)
{
    if (device == NULL || !device->opened || length == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    return bs_usb_host_rcm_smash_stack(length);
}
