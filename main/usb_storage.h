#pragma once

#include <stdbool.h>
#include "esp_err.h"

/* USB Host Mass Storage (U disk) support.
 *
 * A FAT32/FAT U disk plugged into the board's USB Host / OTG port is mounted
 * at USB_STORAGE_MOUNT_PATH ("/usb"). The mount callback is invoked from the
 * USB task when a disk is mounted (true) or removed (false). */
#define USB_STORAGE_MOUNT_PATH "/usb"

typedef void (*usb_storage_cb_t)(bool mounted);

/* Starts the USB host task that enumerates and mounts MSC devices. */
esp_err_t usb_storage_init(void);

/* Registers a mount/unmount callback. Call before usb_storage_init() to be
 * notified about a disk that is already plugged in at boot. */
void usb_storage_register_cb(usb_storage_cb_t cb);

bool usb_storage_is_mounted(void);
