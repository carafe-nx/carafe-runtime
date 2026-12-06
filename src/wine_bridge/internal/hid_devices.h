#ifndef CARAFE_WINE_HID_DEVICES_H
#define CARAFE_WINE_HID_DEVICES_H

#include "file_system.h"
#include "registry.h"
#include "windowing.h"

#include "hid_wire.h"

extern const FileSystemDeviceOps wine_hid_device_ops, wine_hid_xbox_device_ops;

bool wine_hid_is_path(const char *path);
RuntimeStatus wine_hid_preparsed(const WindowingHidDescription *, void *output, size_t capacity, size_t *written);
void wine_hid_observe_pad(void *runtime, const WindowingGamepad *gamepad);
bool wine_hid_has_endpoint(RuntimeContext *, uint32_t process_id, ServerHandle handle);

#endif
