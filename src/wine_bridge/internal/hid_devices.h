#ifndef CARAFE_WINE_HID_DEVICES_H
#define CARAFE_WINE_HID_DEVICES_H

#include "file_system.h"
#include "registry.h"
#include "windowing.h"

#define WINE_HID_LEGACY_INSTANCE "VID_045E&PID_028E&IG_00"
#define WINE_HID_XBOX_INSTANCE "VID_045E&PID_028E&XI_00"
#define WINE_HID_LEGACY_CLASS "{4d1e55b2-f16f-11cf-88cb-001111000030}"
#define WINE_HID_XBOX_CLASS "{6c53d5fd-6480-440f-b618-476750c5e1a6}"
#define WINE_HID_LEGACY_LINK "HID#" WINE_HID_LEGACY_INSTANCE "#0000#" WINE_HID_LEGACY_CLASS
#define WINE_HID_XBOX_LINK "HID#" WINE_HID_XBOX_INSTANCE "#0000#" WINE_HID_XBOX_CLASS
#define WINE_HID_NATIVE_PATH "\\Device\\CarafeHid"

enum {
    WINE_HID_IOCTL_GET_DEVICE_DESCRIPTOR = 0x000b0003,
    WINE_HID_IOCTL_GET_REPORT_DESCRIPTOR = 0x000b0007,
    WINE_HID_IOCTL_READ_REPORT = 0x000b000b,
    WINE_HID_IOCTL_GET_DEVICE_ATTRIBUTES = 0x000b0027,
    WINE_HID_IOCTL_GET_COLLECTION_DESCRIPTOR = 0x000b0193,
    WINE_HID_IOCTL_GET_FEATURE = 0x000b0192,
    WINE_HID_IOCTL_FLUSH_QUEUE = 0x000b0197,
    WINE_HID_IOCTL_SET_FEATURE = 0x000b0191,
    WINE_HID_IOCTL_SET_OUTPUT_REPORT = 0x000b0195,
    WINE_HID_IOCTL_GET_POLL_FREQUENCY = 0x000b0198,
    WINE_HID_IOCTL_SET_POLL_FREQUENCY = 0x000b019c,
    WINE_HID_IOCTL_GET_INPUT_BUFFERS = 0x000b01a0,
    WINE_HID_IOCTL_GET_INPUT_REPORT = 0x000b01a2,
    WINE_HID_IOCTL_SET_INPUT_BUFFERS = 0x000b01a4,
    WINE_HID_IOCTL_GET_COLLECTION_INFORMATION = 0x000b01a8,
    WINE_HID_IOCTL_GET_MANUFACTURER = 0x000b01ba,
    WINE_HID_IOCTL_GET_PRODUCT = 0x000b01be,
    WINE_HID_IOCTL_GET_SERIAL = 0x000b01c2,
    WINE_HID_IOCTL_GET_RAWINPUT_HANDLE = 0x000b04b0,
    WINE_HID_IOCTL_ARM_READ = 0x43414648
};

extern const FileSystemDeviceOps wine_hid_device_ops, wine_hid_xbox_device_ops;
extern const uint32_t wine_hid_rawinput_handle;

bool wine_hid_is_path(const char *path);
RuntimeStatus wine_hid_register_interfaces(RegistryStore *store);
RuntimeStatus wine_hid_preparsed(const WindowingHidDescription *, void *output, size_t capacity, size_t *written);
void wine_hid_observe_pad(void *runtime, const WindowingGamepad *gamepad);
bool wine_hid_has_endpoint(RuntimeContext *, uint32_t process_id, ServerHandle handle);

#endif
