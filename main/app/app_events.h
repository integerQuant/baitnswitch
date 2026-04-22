#pragma once

#include "bs_types.h"

typedef enum {
    BS_APP_EVENT_NONE = 0,
    BS_APP_EVENT_HASH_PROGRESS,
    BS_APP_EVENT_HASH_DONE,
    BS_APP_EVENT_HASH_FAILED,
    BS_APP_EVENT_USB_STATE_CHANGED,
    BS_APP_EVENT_USB_DEVICE_ATTACHED,
    BS_APP_EVENT_USB_DEVICE_REMOVED,
    BS_APP_EVENT_TRANSFER_PROGRESS,
    BS_APP_EVENT_TRANSFER_DONE,
    BS_APP_EVENT_TRANSFER_FAILED,
    BS_APP_EVENT_BACKEND_STATE_CHANGED,
    BS_APP_EVENT_BACKEND_PROGRESS,
    BS_APP_EVENT_BACKEND_DONE,
    BS_APP_EVENT_BACKEND_FAILED,
} bs_app_event_type_t;

typedef struct {
    bs_app_event_type_t type;
    union {
        struct {
            char path[BS_MAX_PATH_LEN];
            size_t bytes_done;
            size_t bytes_total;
        } hash_progress;
        struct {
            char path[BS_MAX_PATH_LEN];
            char digest[BS_HASH_HEX_LEN];
        } hash_done;
        struct {
            char path[BS_MAX_PATH_LEN];
            bs_error_t error;
        } hash_failed;
        struct {
            bs_usb_state_t state;
        } usb_state;
        struct {
            bs_usb_device_snapshot_t snapshot;
        } usb_device;
        struct {
            char path[BS_MAX_PATH_LEN];
            size_t bytes_done;
            size_t bytes_total;
            bs_backend_state_t backend_state;
            int attempt;
        } transfer_progress;
        struct {
            char path[BS_MAX_PATH_LEN];
        } transfer_done;
        struct {
            char path[BS_MAX_PATH_LEN];
            bs_error_t error;
        } transfer_failed;
        struct {
            bs_backend_state_t state;
        } backend_state;
        struct {
            char path[BS_MAX_PATH_LEN];
            size_t bytes_done;
            size_t bytes_total;
            int attempt;
        } backend_progress;
        struct {
            char path[BS_MAX_PATH_LEN];
        } backend_done;
        struct {
            char path[BS_MAX_PATH_LEN];
            bs_error_t error;
            int attempt;
        } backend_failed;
    } data;
} bs_app_event_t;
