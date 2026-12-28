#include "usb_storage.h"

#include <inttypes.h>
#include <string.h>

#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "usb/msc_host.h"
#include "usb/msc_host_vfs.h"
#include "usb/usb_host.h"

static const char *TAG = "usb_storage";

#define USB_EVENT_QUEUE_LEN  4
#define USB_HOST_TASK_STACK  4096
#define USB_HOST_TASK_PRIO   4
#define USB_MSC_TASK_STACK   4096
#define USB_MSC_TASK_PRIO    5
#define USB_HOST_POLL_MS     20
#define USB_FAT_MAX_FILES    5
#define USB_FAT_ALLOC_UNIT   4096

typedef struct {
    enum {
        USB_EVT_CONNECTED,
        USB_EVT_DISCONNECTED,
    } id;
    union {
        uint8_t address;
        msc_host_device_handle_t handle;
    } data;
} usb_msg_t;

static QueueHandle_t s_usb_q;
static msc_host_device_handle_t s_msc_dev;
static msc_host_vfs_handle_t s_vfs;
static volatile bool s_mounted;
static usb_storage_cb_t s_cb;
static TaskHandle_t s_usb_task;

/* Releases the VFS mount (if any) and the MSC device handle. */
static void release_msc_device(void)
{
    if (s_vfs != NULL) {
        esp_err_t err = msc_host_vfs_unregister(s_vfs);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "msc_host_vfs_unregister failed: %s", esp_err_to_name(err));
        }
        s_vfs = NULL;
    }
    if (s_msc_dev != NULL) {
        msc_host_uninstall_device(s_msc_dev);
        s_msc_dev = NULL;
    }
}

static void msc_event_cb(const msc_host_event_t *event, void *arg)
{
    (void)arg;
    usb_msg_t msg = {0};
    if (event->event == MSC_DEVICE_CONNECTED) {
        msg.id = USB_EVT_CONNECTED;
        msg.data.address = event->device.address;
        ESP_LOGI(TAG, "U disk connected (usb_addr=%d)", event->device.address);
    } else if (event->event == MSC_DEVICE_DISCONNECTED) {
        msg.id = USB_EVT_DISCONNECTED;
        msg.data.handle = event->device.handle;
        ESP_LOGI(TAG, "U disk disconnected");
    } else {
        ESP_LOGD(TAG, "MSC event %d ignored", (int)event->event);
        return;
    }
    if (s_usb_q != NULL) {
        xQueueSend(s_usb_q, &msg, 0);
    }
}

static void mount_device(uint8_t address)
{
    if (s_msc_dev != NULL) {
        ESP_LOGW(TAG, "A U disk is already mounted; ignoring new device");
        return;
    }
    if (msc_host_install_device(address, &s_msc_dev) != ESP_OK) {
        ESP_LOGE(TAG, "msc_host_install_device failed");
        s_msc_dev = NULL;
        return;
    }

    const esp_vfs_fat_mount_config_t mount_cfg = {
        .format_if_mount_failed = false,
        .max_files = USB_FAT_MAX_FILES,
        .allocation_unit_size = USB_FAT_ALLOC_UNIT,
    };
    esp_err_t err = msc_host_vfs_register(s_msc_dev, USB_STORAGE_MOUNT_PATH, &mount_cfg, &s_vfs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to mount U disk at %s: %s (only FAT/FAT32 is supported)",
                 USB_STORAGE_MOUNT_PATH, esp_err_to_name(err));
        release_msc_device();
        return;
    }

    msc_host_device_info_t info;
    if (msc_host_get_device_info(s_msc_dev, &info) == ESP_OK) {
        uint64_t mb = ((uint64_t)info.sector_size * info.sector_count) / (1024ULL * 1024ULL);
        ESP_LOGI(TAG, "U disk mounted at %s (%llu MB, VID=0x%04X PID=0x%04X)",
                 USB_STORAGE_MOUNT_PATH, (unsigned long long)mb, info.idVendor, info.idProduct);
    } else {
        ESP_LOGI(TAG, "U disk mounted at %s", USB_STORAGE_MOUNT_PATH);
    }

    s_mounted = true;
    if (s_cb != NULL) {
        s_cb(true);
    }
}

static void unmount_device(msc_host_device_handle_t handle)
{
    if (s_msc_dev == NULL || handle != s_msc_dev) {
        return;
    }
    s_mounted = false;
    /* Let listeners (music player) close files before the volume goes away. */
    if (s_cb != NULL) {
        s_cb(false);
    }
    release_msc_device();
    ESP_LOGI(TAG, "U disk unmounted");
}

static void usb_task(void *arg)
{
    (void)arg;

    usb_host_config_t host_cfg = {
        .intr_flags = ESP_INTR_FLAG_LOWMED,
    };
    esp_err_t err = usb_host_install(&host_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "usb_host_install failed: %s", esp_err_to_name(err));
        s_usb_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    msc_host_driver_config_t msc_cfg = {
        .create_backround_task = true,
        .task_priority = USB_MSC_TASK_PRIO,
        .stack_size = USB_MSC_TASK_STACK,
        .callback = msc_event_cb,
    };
    err = msc_host_install(&msc_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "msc_host_install failed: %s", esp_err_to_name(err));
        usb_host_uninstall();
        s_usb_task = NULL;
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "USB host ready; plug a FAT32 U disk into the USB Host port");

    for (;;) {
        uint32_t event_flags = 0;
        usb_host_lib_handle_events(pdMS_TO_TICKS(USB_HOST_POLL_MS), &event_flags);

        usb_msg_t msg;
        while (xQueueReceive(s_usb_q, &msg, 0) == pdTRUE) {
            if (msg.id == USB_EVT_CONNECTED) {
                mount_device(msg.data.address);
            } else {
                unmount_device(msg.data.handle);
            }
        }
    }
}

void usb_storage_register_cb(usb_storage_cb_t cb)
{
    s_cb = cb;
    if (s_cb != NULL && s_mounted) {
        s_cb(true);
    }
}

esp_err_t usb_storage_init(void)
{
    if (s_usb_task != NULL) {
        return ESP_OK;
    }
    s_usb_q = xQueueCreate(USB_EVENT_QUEUE_LEN, sizeof(usb_msg_t));
    if (s_usb_q == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(usb_task, "usb_host", USB_HOST_TASK_STACK, NULL, USB_HOST_TASK_PRIO, &s_usb_task) != pdPASS) {
        vQueueDelete(s_usb_q);
        s_usb_q = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

bool usb_storage_is_mounted(void)
{
    return s_mounted;
}
