#include "hid_devices.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <uchar.h>

#include "async_io.h"
#include "logging.h"
#include "processes.h"
#include "wine_bridge_internal.h"

typedef struct WineHidFile {
    struct WineHidFile *next;
    RuntimeContext *runtime;
    AsyncEndpointId endpoint;
    ServerHandle handle;
    uint32_t process_id, queue_depth;
    WindowingHidProfile profile;
    atomic_uint references;
    atomic_uint_fast64_t cursor;
} WineHidFile;

typedef struct WineHidCollectionInfo {
    uint32_t descriptor_size;
    uint8_t polled, reserved;
    uint16_t vendor_id, product_id, version;
} WineHidCollectionInfo;

typedef struct WineHidAttributes {
    uint32_t size;
    uint16_t vendor_id, product_id, version, reserved[11];
} WineHidAttributes;

enum { HID_REGISTRY_PATH_CAPACITY = 256, HID_ENDPOINT_BATCH = 16 };

static pthread_mutex_t endpoints_lock = PTHREAD_MUTEX_INITIALIZER;
static WineHidFile *endpoints;
static const char16_t product[] = u"Controller (XBOX 360 For Windows)";
static const char16_t manufacturer[] = u"Microsoft";
const uint32_t wine_hid_rawinput_handle = 0x10000;

_Static_assert(sizeof(WineHidCollectionInfo) == 12, "HID collection information width");
_Static_assert(sizeof(WineHidAttributes) == 32, "HID device attributes width");

static void lock_endpoints(void)
{
    if (pthread_mutex_lock(&endpoints_lock))
        abort();
}

static void unlock_endpoints(void)
{
    if (pthread_mutex_unlock(&endpoints_lock))
        abort();
}

static void release_hid_file(void *context)
{
    WineHidFile *file = context;
    if (atomic_fetch_sub_explicit(&file->references, 1, memory_order_acq_rel) == 1)
        free(file);
}

static AsyncResult hid_async_ready(void *context, const AsyncOperation *operation)
{
    (void)operation;
    WineHidFile *file = context;
    uint64_t cursor = atomic_load_explicit(&file->cursor, memory_order_acquire);
    return (AsyncResult){windowing_hid_report_ready(file->runtime, cursor) ? ASYNC_STATUS_ALERTED : ASYNC_STATUS_PENDING, 0};
}

static FileSystemStatus arm_hid_reads(WineHidFile *file, const FileSystemRequest *request)
{
    if (file->endpoint)
        return FILE_SYSTEM_SUCCESS;
    static const AsyncEndpointOps operations = {.start = hid_async_ready, .ready = hid_async_ready,
                                                 .release = release_hid_file};
    uint32_t synchronous;
    if (!request->arguments.control.input || request->arguments.control.input_size != sizeof(synchronous))
        return FILE_SYSTEM_INVALID_PARAMETER;
    memcpy(&synchronous, request->arguments.control.input, sizeof(synchronous));
    AsyncPoller *poller = async_queue_poller(async_io_runtime_queue(file->runtime));
    atomic_fetch_add_explicit(&file->references, 1, memory_order_relaxed);
    AsyncEndpointId endpoint;
    RuntimeStatus status = async_poller_register(poller, file->process_id, request->handle, ASYNC_READ,
                                                !synchronous, &operations, file, &endpoint);
    if (status != RUNTIME_STATUS_OK) {
        release_hid_file(file);
        return wine_bridge_runtime_to_ntstatus(status);
    }
    lock_endpoints();
    file->endpoint = endpoint;
    file->handle = request->handle;
    WineHidFile **slot = &endpoints;
    while (*slot && (*slot)->endpoint < endpoint)
        slot = &(*slot)->next;
    file->next = *slot;
    *slot = file;
    unlock_endpoints();
    return FILE_SYSTEM_SUCCESS;
}

bool wine_hid_has_endpoint(RuntimeContext *runtime, uint32_t process_id, ServerHandle handle)
{
    lock_endpoints();
    WineHidFile *file = endpoints;
    while (file && (file->runtime != runtime || file->process_id != process_id || file->handle != handle))
        file = file->next;
    unlock_endpoints();
    return file != NULL;
}

void wine_hid_observe_pad(void *context, const WindowingGamepad *gamepad)
{
    (void)gamepad;
    RuntimeContext *runtime = context;
    AsyncEndpointId previous = 0;
    AsyncEndpointId batch[HID_ENDPOINT_BATCH];
    size_t count;
    do {
        count = 0;
        lock_endpoints();
        for (const WineHidFile *file = endpoints; file && count < HID_ENDPOINT_BATCH; file = file->next)
            if (file->runtime == runtime && file->endpoint > previous)
                batch[count++] = file->endpoint;
        unlock_endpoints();
        AsyncPoller *poller = async_queue_poller(async_io_runtime_queue(runtime));
        for (size_t index = 0; index < count; ++index) {
            RuntimeStatus status = async_poller_notify(poller, batch[index], ASYNC_READ);
            if (status != RUNTIME_STATUS_OK && status != RUNTIME_STATUS_NOT_FOUND)
                (void)logging_write(runtime, "wine_bridge: HID read notification failed");
        }
        if (count)
            previous = batch[count - 1];
    } while (count == HID_ENDPOINT_BATCH);
}

static void close_hid(void *context, void *device)
{
    RuntimeContext *runtime = context;
    WineHidFile *file = device;
    if (file->endpoint) {
        lock_endpoints();
        WineHidFile **slot = &endpoints;
        while (*slot && *slot != file)
            slot = &(*slot)->next;
        if (*slot)
            *slot = file->next;
        unlock_endpoints();
        RuntimeStatus status = async_poller_unregister(async_queue_poller(async_io_runtime_queue(runtime)),
                                                       file->endpoint);
        if (status != RUNTIME_STATUS_OK && status != RUNTIME_STATUS_NOT_FOUND)
            (void)logging_write(runtime, "wine_bridge: HID endpoint close failed");
    }
    release_hid_file(file);
}

static FileSystemStatus open_hid_profile(RuntimeContext *runtime, GuestProcess *process, const char *suffix,
                                         const FileSystemOpenRequest *request, WindowingHidProfile profile,
                                         void **out_device, uint64_t *out_action)
{
    if (*suffix) {
        if (!strcasecmp(suffix, "\\IG_00"))
            profile = WINDOWING_HID_LEGACY_GAMEPAD;
        else if (!strcasecmp(suffix, "\\XI_00"))
            profile = WINDOWING_HID_XBOX_GAMEPAD;
        else
            return FILE_SYSTEM_PATH_NOT_FOUND;
    }
    if (request->options & (FILE_SYSTEM_OPEN_DIRECTORY | FILE_SYSTEM_OPEN_DELETE_ON_CLOSE))
        return FILE_SYSTEM_INVALID_PARAMETER;
    if (request->disposition == FILE_SYSTEM_CREATE_NEW)
        return FILE_SYSTEM_NAME_COLLISION;
    if (request->disposition != FILE_SYSTEM_OPEN_EXISTING && request->disposition != FILE_SYSTEM_OPEN_OR_CREATE)
        return FILE_SYSTEM_INVALID_PARAMETER;
    uint64_t cursor;
    RuntimeStatus status = windowing_hid_start_reader(runtime, &cursor);
    if (status != RUNTIME_STATUS_OK)
        return wine_bridge_runtime_to_ntstatus(status);
    WineHidFile *file = calloc(1, sizeof(*file));
    if (!file)
        return FILE_SYSTEM_NO_MEMORY;
    file->runtime = runtime;
    file->process_id = processes_guest_process_id(process);
    file->queue_depth = WINDOWING_HID_QUEUE_DEFAULT;
    file->profile = profile;
    atomic_init(&file->references, 1);
    atomic_init(&file->cursor, cursor);
    *out_device = file;
    *out_action = FILE_SYSTEM_OPENED;
    return FILE_SYSTEM_SUCCESS;
}

static FileSystemStatus open_legacy_hid(void *context, GuestProcess *process, const char *suffix,
                                        const FileSystemOpenRequest *request, void **out_device, uint64_t *out_action)
{
    return open_hid_profile(context, process, suffix, request, WINDOWING_HID_LEGACY_GAMEPAD, out_device, out_action);
}

static FileSystemStatus open_xbox_hid(void *context, GuestProcess *process, const char *suffix,
                                      const FileSystemOpenRequest *request, void **out_device, uint64_t *out_action)
{
    return open_hid_profile(context, process, suffix, request, WINDOWING_HID_XBOX_GAMEPAD, out_device, out_action);
}

static FileSystemStatus hid_read(WineHidFile *file, bool queued, void *buffer, size_t capacity, FileSystemReply *reply)
{
    const WindowingHidDescription *description = windowing_hid_description(file->profile);
    if (capacity < description->input_size)
        return FILE_SYSTEM_BUFFER_TOO_SMALL;
    uint64_t cursor = atomic_load_explicit(&file->cursor, memory_order_relaxed);
    RuntimeStatus status = windowing_hid_read(file->runtime, file->profile, queued ? &cursor : NULL,
                                              file->queue_depth, buffer, capacity);
    if (status == RUNTIME_STATUS_BUSY)
        return FILE_SYSTEM_PENDING;
    if (status == RUNTIME_STATUS_OK) {
        if (queued)
            atomic_store_explicit(&file->cursor, cursor, memory_order_release);
        reply->io.information = description->input_size;
    }
    return wine_bridge_runtime_to_ntstatus(status);
}

static FileSystemStatus hid_output(const FileSystemRequest *request, FileSystemReply *reply,
                                    const void *value, size_t size)
{
    if (request->arguments.control.output_size < size)
        return FILE_SYSTEM_BUFFER_TOO_SMALL;
    if (!request->arguments.control.output)
        return FILE_SYSTEM_INVALID_PARAMETER;
    memcpy(request->arguments.control.output, value, size);
    reply->io.information = size;
    return FILE_SYSTEM_SUCCESS;
}

static FileSystemStatus control_hid(WineHidFile *file, const FileSystemRequest *request, FileSystemReply *reply)
{
    const WindowingHidDescription *description = windowing_hid_description(file->profile);
    size_t size = 0;
    switch (request->arguments.control.code) {
    case WINE_HID_IOCTL_GET_DEVICE_DESCRIPTOR: {
        enum { HID_HEADER_SIZE = 9, HID_DESCRIPTOR = 0x21, HID_REPORT_DESCRIPTOR = 0x22, HID_VERSION_1_11 = 0x0111 };
        const uint8_t descriptor[] = {HID_HEADER_SIZE, HID_DESCRIPTOR, HID_VERSION_1_11 & 0xff, HID_VERSION_1_11 >> 8,
            0, 1, HID_REPORT_DESCRIPTOR, (uint8_t)description->descriptor_size, (uint8_t)(description->descriptor_size >> 8)};
        return hid_output(request, reply, descriptor, sizeof(descriptor));
    }
    case WINE_HID_IOCTL_GET_REPORT_DESCRIPTOR:
        return hid_output(request, reply, description->report_descriptor, description->descriptor_size);
    case WINE_HID_IOCTL_GET_DEVICE_ATTRIBUTES: {
        const WineHidAttributes attributes = {.size = sizeof(attributes), .vendor_id = description->vendor_id,
            .product_id = description->product_id, .version = description->version};
        return hid_output(request, reply, &attributes, sizeof(attributes));
    }
    case WINE_HID_IOCTL_GET_COLLECTION_INFORMATION: {
        RuntimeStatus status = wine_hid_preparsed(description, NULL, 0, &size);
        if (status != RUNTIME_STATUS_LIMIT_REACHED)
            return wine_bridge_runtime_to_ntstatus(status);
        const WineHidCollectionInfo information = {.descriptor_size = (uint32_t)size,
            .vendor_id = description->vendor_id, .product_id = description->product_id, .version = description->version};
        return hid_output(request, reply, &information, sizeof(information));
    }
    case WINE_HID_IOCTL_GET_COLLECTION_DESCRIPTOR: {
        RuntimeStatus status = wine_hid_preparsed(description, request->arguments.control.output,
                                                  request->arguments.control.output_size, &size);
        if (status == RUNTIME_STATUS_LIMIT_REACHED)
            return FILE_SYSTEM_BUFFER_TOO_SMALL;
        if (status == RUNTIME_STATUS_OK)
            reply->io.information = size;
        return wine_bridge_runtime_to_ntstatus(status);
    }
    case WINE_HID_IOCTL_READ_REPORT:
    case WINE_HID_IOCTL_GET_INPUT_REPORT:
        return hid_read(file, request->arguments.control.code == WINE_HID_IOCTL_READ_REPORT,
                        request->arguments.control.output, request->arguments.control.output_size, reply);
    case WINE_HID_IOCTL_GET_FEATURE:
    case WINE_HID_IOCTL_SET_FEATURE:
    case WINE_HID_IOCTL_SET_OUTPUT_REPORT:
    case WINE_HID_IOCTL_GET_SERIAL:
        return FILE_SYSTEM_INVALID_PARAMETER;
    case WINE_HID_IOCTL_GET_PRODUCT:
        return hid_output(request, reply, product, sizeof(product));
    case WINE_HID_IOCTL_GET_MANUFACTURER:
        return hid_output(request, reply, manufacturer, sizeof(manufacturer));
    case WINE_HID_IOCTL_GET_RAWINPUT_HANDLE:
        return hid_output(request, reply, &wine_hid_rawinput_handle, sizeof(wine_hid_rawinput_handle));
    case WINE_HID_IOCTL_GET_POLL_FREQUENCY: {
        const uint32_t frequency = 0;
        return hid_output(request, reply, &frequency, sizeof(frequency));
    }
    case WINE_HID_IOCTL_SET_POLL_FREQUENCY:
        return request->arguments.control.input_size == sizeof(uint32_t) ?
            FILE_SYSTEM_SUCCESS : FILE_SYSTEM_INVALID_PARAMETER;
    case WINE_HID_IOCTL_GET_INPUT_BUFFERS:
        return hid_output(request, reply, &file->queue_depth, sizeof(file->queue_depth));
    case WINE_HID_IOCTL_SET_INPUT_BUFFERS: {
        uint32_t count;
        if (!request->arguments.control.input || request->arguments.control.input_size != sizeof(count))
            return FILE_SYSTEM_INVALID_PARAMETER;
        memcpy(&count, request->arguments.control.input, sizeof(count));
        if (count < WINDOWING_HID_QUEUE_MIN || count > WINDOWING_HID_QUEUE_MAX)
            return FILE_SYSTEM_INVALID_PARAMETER;
        file->queue_depth = count;
        return FILE_SYSTEM_SUCCESS;
    }
    case WINE_HID_IOCTL_FLUSH_QUEUE: {
        uint64_t cursor;
        RuntimeStatus status = windowing_hid_start_reader(file->runtime, &cursor);
        if (status == RUNTIME_STATUS_OK)
            atomic_store_explicit(&file->cursor, cursor + 1, memory_order_release);
        return wine_bridge_runtime_to_ntstatus(status);
    }
    case WINE_HID_IOCTL_ARM_READ:
        return arm_hid_reads(file, request);
    default:
        return FILE_SYSTEM_INVALID_DEVICE_REQUEST;
    }
}

static FileSystemStatus dispatch_hid(void *context, void *device, FileSystemOperation operation,
                                     const FileSystemRequest *request, FileSystemReply *reply)
{
    (void)context;
    switch (operation) {
    case FILE_SYSTEM_OP_READ:
        return hid_read(device, true, request->arguments.read.buffer, request->arguments.read.size, reply);
    case FILE_SYSTEM_OP_CONTROL:
        return control_hid(device, request, reply);
    default:
        return FILE_SYSTEM_INVALID_DEVICE_REQUEST;
    }
}

const FileSystemDeviceOps wine_hid_device_ops = {open_legacy_hid, dispatch_hid, close_hid};
const FileSystemDeviceOps wine_hid_xbox_device_ops = {open_xbox_hid, dispatch_hid, close_hid};

bool wine_hid_is_path(const char *path)
{
    size_t length = sizeof(WINE_HID_NATIVE_PATH) - 1;
    return (!strncasecmp(path, WINE_HID_NATIVE_PATH, length) && (!path[length] || path[length] == '\\')) ||
           !strcasecmp(path, "\\??\\" WINE_HID_LEGACY_LINK) || !strcasecmp(path, "\\??\\" WINE_HID_XBOX_LINK);
}

static RegistryName registry_name(const char *name)
{
    return (RegistryName){name, strlen(name), REGISTRY_UTF8};
}

static RuntimeStatus open_hid_registry_key(RegistryStore *store, RegistryKey parent, const char *path,
                                           RegistryKeyInfo *key)
{
    RegistryName name = registry_name(path);
    RuntimeStatus status = registry_create_device_key(store, parent, name, key);
    return status == RUNTIME_STATUS_ALREADY_EXISTS ? registry_open_key(store, parent, name, 0, key) : status;
}

static RuntimeStatus set_hid_registry_text(RegistryStore *store, RegistryKey key, const char *name, const char *value)
{
    char16_t wide[HID_REGISTRY_PATH_CAPACITY];
    size_t size = strlen(value) + 1;
    if (size > sizeof(wide) / sizeof(*wide))
        return RUNTIME_STATUS_LIMIT_REACHED;
    for (size_t index = 0; index < size; ++index)
        wide[index] = (unsigned char)value[index];
    return registry_set_value(store, key, registry_name(name), REGISTRY_REG_SZ, wide, size * sizeof(*wide));
}

static RuntimeStatus register_hid_enum_key(RegistryStore *store, const char *instance)
{
    char path[HID_REGISTRY_PATH_CAPACITY];
    int size = snprintf(path, sizeof(path), "\\Registry\\Machine\\System\\CurrentControlSet\\Enum\\%s", instance);
    if (size < 0 || (size_t)size >= sizeof(path))
        return RUNTIME_STATUS_LIMIT_REACHED;
    RegistryKeyInfo key;
    RuntimeStatus status = open_hid_registry_key(store, REGISTRY_ABSOLUTE_PATH, path, &key);
    if (status == RUNTIME_STATUS_OK)
        status = set_hid_registry_text(store, key.key, "ClassGUID", "{745a17a0-74d3-11d0-b6fe-00a0c90f57da}");
    if (status == RUNTIME_STATUS_OK)
        status = set_hid_registry_text(store, key.key, "Class", "HIDClass");
    if (status == RUNTIME_STATUS_OK)
        status = registry_set_value(store, key.key, registry_name("DeviceDesc"), REGISTRY_REG_SZ, product, sizeof(product));
    return status;
}

static RuntimeStatus register_hid_interface(RegistryStore *store, const char *instance, const char *guid, const char *link)
{
    RuntimeStatus status = register_hid_enum_key(store, instance);
    if (status != RUNTIME_STATUS_OK)
        return status;
    char path[HID_REGISTRY_PATH_CAPACITY], symbolic_link[HID_REGISTRY_PATH_CAPACITY];
    int size = snprintf(path, sizeof(path), "\\Registry\\Machine\\System\\CurrentControlSet\\Control\\DeviceClasses\\%s\\##?#%s",
                        guid, link);
    int target_size = snprintf(symbolic_link, sizeof(symbolic_link), "\\\\?\\%s", link);
    if (size < 0 || target_size < 0 || (size_t)size >= sizeof(path) || (size_t)target_size >= sizeof(symbolic_link))
        return RUNTIME_STATUS_LIMIT_REACHED;
    RegistryKeyInfo parent, reference, control;
    status = open_hid_registry_key(store, REGISTRY_ABSOLUTE_PATH, path, &parent);
    if (status == RUNTIME_STATUS_OK)
        status = set_hid_registry_text(store, parent.key, "DeviceInstance", instance);
    if (status == RUNTIME_STATUS_OK)
        status = open_hid_registry_key(store, parent.key, "#", &reference);
    if (status == RUNTIME_STATUS_OK)
        status = set_hid_registry_text(store, reference.key, "SymbolicLink", symbolic_link);
    if (status == RUNTIME_STATUS_OK)
        status = open_hid_registry_key(store, reference.key, "Control", &control);
    if (status == RUNTIME_STATUS_OK) {
        static const uint32_t linked = 1;
        status = registry_set_value(store, control.key, registry_name("Linked"), REGISTRY_REG_DWORD, &linked, sizeof(linked));
    }
    return status;
}

RuntimeStatus wine_hid_register_interfaces(RegistryStore *store)
{
    RuntimeStatus status = register_hid_interface(store, "HID\\" WINE_HID_LEGACY_INSTANCE "\\0000",
                                                   WINE_HID_LEGACY_CLASS, WINE_HID_LEGACY_LINK);
    if (status == RUNTIME_STATUS_OK)
        status = register_hid_interface(store, "HID\\" WINE_HID_XBOX_INSTANCE "\\0000",
                                        WINE_HID_XBOX_CLASS, WINE_HID_XBOX_LINK);
    return status;
}
