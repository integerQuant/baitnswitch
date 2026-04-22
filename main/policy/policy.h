#pragma once

#include <stdbool.h>

#include "bs_types.h"

void bs_policy_run_preflight(const char *path,
                             bool require_usb_device,
                             const bs_usb_device_snapshot_t *device,
                             bs_preflight_report_t *out_report);

bs_error_t bs_policy_validate_payload_path(const char *path);

bool bs_policy_validate_rcm_device(const bs_usb_device_snapshot_t *device);

size_t bs_policy_max_payload_size(bool *out_exploit_ready);
