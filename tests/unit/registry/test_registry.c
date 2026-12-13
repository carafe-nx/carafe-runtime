#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "registry.h"
#include "runtime.h"
#include "../../../src/modules/registry/internal/registry_title.h"

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

#define CHECK_STATUS(expression, expected) do { \
    RuntimeStatus actual_status = (expression); \
    if (actual_status != (expected)) { \
        fprintf(stderr, "%s:%d: %s returned %s, expected %s\n", __FILE__, __LINE__, #expression, \
                runtime_status_to_string(actual_status), runtime_status_to_string(expected)); \
        exit(EXIT_FAILURE); \
    } \
} while (0)

#define CHECK_OK(expression) CHECK_STATUS(expression, RUNTIME_STATUS_OK)

typedef struct MemoryHive {
    const char *scope;
    const char *name;
    const char *initial;
    char *snapshot;
    size_t snapshot_size;
} MemoryHive;

typedef struct MemoryProvider {
    MemoryHive *hives;
    size_t hive_count;
    const char *reads[32];
    size_t read_count;
    size_t release_count;
    size_t write_count;
    bool fail_write;
    RegistryStore *mutate_store;
    RegistryKey mutate_key;
} MemoryProvider;

struct GuestProcess {
    unsigned identifier;
};

static const char classes_hive[] =
    "WINE REGISTRY Version 2\r\n"
    "\r\n[Software\\\\Classes] 10\r\n"
    "#time=01dab6190a430000\r\n"
    "#class=\"Sample\"\r\n"
    "\"Priority\"=\"classes\"\r\n"
    "\"BuiltIn\"=dword:01020304\r\n";

static const char system_hive[] =
    "WINE REGISTRY Version 2\n"
    "[Software\\\\Classes]\n"
    "\"priority\"=str(2):\"syst\\x00e8me\"\n"
    "[Software\\\\OnlyInSystem]\n"
    "\"Number\"=hex(b):08,07,06,05,\\\n  04,03,02,01\n"
    "\"List\"=str(7):\"one\\0two\\0\"\n"
    "[Software\\\\Classes\\\\wide\\x00e9\\]]\n"
    "\"\\\"quoted\"=hex:22,23\n";

static const char user_hive[] =
    "WINE REGISTRY Version 2\n[Software]\n@=\"current user\"\n";
static const char default_user_hive[] =
    "WINE REGISTRY Version 2\n[Software]\n@=\"default user\"\n";
static const char mounted_hive[] =
    "WINE REGISTRY Version 2\n[Child]\n\"Value\"=dword:001234ab\n";
static const char damaged_hive[] =
    "WINE REGISTRY Version 2\n[Child]\n\"Value\"=hex:02,broken\n";

static RegistryName name(const char *text)
{
    return (RegistryName){text, strlen(text), REGISTRY_UTF8};
}

static RegistryName wide_name(const uint16_t *text, size_t units)
{
    return (RegistryName){text, units, REGISTRY_UTF16};
}

static RegistryKey open_key(RegistryStore *store, RegistryKey base, const char *path)
{
    RegistryKeyInfo info;
    RuntimeStatus status = registry_open_key(store, base, name(path), 0, &info);
    if (status != RUNTIME_STATUS_OK)
        fprintf(stderr, "cannot open registry key %s\n", path);
    CHECK_OK(status);
    CHECK(!info.created);
    return info.key;
}

static RegistryKey create_key(RegistryStore *store, RegistryKey base, const char *path, uint32_t options)
{
    RegistryKeyInfo info;
    CHECK_OK(registry_create_key(store, base, name(path), options, &info));
    CHECK(info.created);
    return info.key;
}

static void expect_value(RegistryStore *store, RegistryKey key, RegistryName value_name, uint32_t type,
                         const void *data, size_t size)
{
    unsigned char bytes[128];
    RegistryValueBuffer value = {bytes, sizeof(bytes), 0, 0};
    CHECK(size <= sizeof(bytes));
    CHECK_OK(registry_query_value(store, key, value_name, &value));
    CHECK(value.size == size && value.type == type);
    CHECK(!size || !memcmp(bytes, data, size));
}

static MemoryHive *lookup_hive(MemoryProvider *provider, const char *scope, const char *name_value)
{
    for (size_t index = 0; index < provider->hive_count; ++index) {
        MemoryHive *hive = &provider->hives[index];
        if (!strcmp(hive->scope, scope) && !strcmp(hive->name, name_value)) {
            return hive;
        }
    }
    return NULL;
}

static RuntimeStatus read_memory_hive(void *context, const char *scope, const char *name_value,
                                      const void **data, size_t *size)
{
    MemoryProvider *provider = context;
    MemoryHive *hive = lookup_hive(provider, scope, name_value);
    CHECK(provider->read_count < sizeof(provider->reads) / sizeof(*provider->reads));
    provider->reads[provider->read_count++] = hive ? hive->name : NULL;
    if (!hive || (!hive->initial && !hive->snapshot)) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    *data = hive->snapshot ? hive->snapshot : hive->initial;
    *size = hive->snapshot ? hive->snapshot_size : strlen(hive->initial);
    return RUNTIME_STATUS_OK;
}

static void release_memory_hive(void *context, const void *data, size_t size)
{
    MemoryProvider *provider = context;
    CHECK(data && size);
    ++provider->release_count;
}

static RuntimeStatus write_memory_hive(void *context, const char *scope, const char *name_value,
                                       const void *data, size_t size)
{
    MemoryProvider *provider = context;
    ++provider->write_count;
    if (provider->fail_write) {
        return RUNTIME_STATUS_IO_ERROR;
    }
    MemoryHive *hive = lookup_hive(provider, scope, name_value);
    if (!hive) {
        return RUNTIME_STATUS_NOT_FOUND;
    }
    char *copy = malloc(size + 1);
    if (!copy) {
        return RUNTIME_STATUS_OUT_OF_MEMORY;
    }
    memcpy(copy, data, size);
    copy[size] = '\0';
    free(hive->snapshot);
    hive->snapshot = copy;
    hive->snapshot_size = size;

    if (provider->mutate_store) {
        const unsigned char marker[] = {7};
        CHECK_OK(registry_set_value(provider->mutate_store, provider->mutate_key, name("AfterSnapshot"),
                                    REGISTRY_REG_BINARY, marker, sizeof(marker)));
        provider->mutate_store = NULL;
    }
    return RUNTIME_STATUS_OK;
}

static RegistryStoreOptions options_for(MemoryProvider *provider, const char *scope)
{
    return (RegistryStoreOptions){
        .scope = scope,
        .persistence = {read_memory_hive, release_memory_hive, write_memory_hive},
        .persistence_context = provider
    };
}

static void free_snapshots(MemoryProvider *provider)
{
    for (size_t index = 0; index < provider->hive_count; ++index) {
        free(provider->hives[index].snapshot);
    }
}

static void test_audio_driver_default(void)
{
    const char *drivers_path = "\\Registry\\User\\S-1-5-21-0-0-0-1000\\Software\\Wine\\Drivers";
    static const uint16_t default_driver[] = u"nxaudio";
    static const uint16_t disabled_driver[] = u"";
    static const char disabled_audio_hive[] =
        "WINE REGISTRY Version 2\n[Software\\\\Wine\\\\Drivers]\n\"Audio\"=\"\"\n";

    RegistryStore *store;
    CHECK_OK(registry_store_create(NULL, &store));
    RegistryKey drivers = open_key(store, REGISTRY_ABSOLUTE_PATH, drivers_path);
    expect_value(store, drivers, name("Audio"), REGISTRY_REG_SZ, default_driver, sizeof(default_driver));
    registry_store_release(store);

    MemoryHive hives[] = {{"profile", "user.reg", disabled_audio_hive, NULL, 0}};
    MemoryProvider provider = {.hives = hives, .hive_count = sizeof(hives) / sizeof(*hives)};
    RegistryStoreOptions options = options_for(&provider, "profile");
    CHECK_OK(registry_store_create(&options, &store));
    drivers = open_key(store, REGISTRY_ABSOLUTE_PATH, drivers_path);
    expect_value(store, drivers, name("Audio"), REGISTRY_REG_SZ, disabled_driver, sizeof(disabled_driver));
    registry_store_release(store);
}

static void test_user_shell_folders_defaults(void)
{
    const char *user_shell_path =
        "\\Registry\\User\\S-1-5-21-0-0-0-1000\\Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\User Shell Folders";
    const char *shell_path =
        "\\Registry\\User\\S-1-5-21-0-0-0-1000\\Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Shell Folders";
    const char *default_user_shell_path =
        "\\Registry\\User\\.Default\\Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\User Shell Folders";
    const char *machine_user_shell_path =
        "\\Registry\\Machine\\Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\User Shell Folders";
    const char *machine_shell_path =
        "\\Registry\\Machine\\Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Shell Folders";
    static const uint16_t documents[] = u"C:\\users\\steamuser\\Documents";
    static const uint16_t appdata[] = u"C:\\users\\steamuser\\AppData\\Roaming";
    static const uint16_t local_appdata[] = u"C:\\users\\steamuser\\AppData\\Local";
    static const uint16_t saved_games[] = u"C:\\users\\steamuser\\Saved Games";
    static const uint16_t common_appdata[] = u"C:\\ProgramData";
    static const uint16_t common_documents[] = u"C:\\users\\Public\\Documents";

    RegistryStore *store;
    CHECK_OK(registry_store_create(NULL, &store));
    RegistryKey user_shell = open_key(store, REGISTRY_ABSOLUTE_PATH, user_shell_path);
    expect_value(store, user_shell, name("Personal"), REGISTRY_REG_SZ, documents, sizeof(documents));
    expect_value(store, user_shell, name("AppData"), REGISTRY_REG_SZ, appdata, sizeof(appdata));
    expect_value(store, user_shell, name("Local AppData"), REGISTRY_REG_SZ, local_appdata, sizeof(local_appdata));
    expect_value(store, user_shell, name("{4C5C32FF-BB9D-43B0-B5B4-2D72E54EAAA4}"), REGISTRY_REG_SZ,
                 saved_games, sizeof(saved_games));

    RegistryKey shell = open_key(store, REGISTRY_ABSOLUTE_PATH, shell_path);
    expect_value(store, shell, name("Personal"), REGISTRY_REG_SZ, documents, sizeof(documents));
    expect_value(store, shell, name("AppData"), REGISTRY_REG_SZ, appdata, sizeof(appdata));

    RegistryKey default_shell = open_key(store, REGISTRY_ABSOLUTE_PATH, default_user_shell_path);
    expect_value(store, default_shell, name("Personal"), REGISTRY_REG_SZ, documents, sizeof(documents));
    expect_value(store, default_shell, name("Local AppData"), REGISTRY_REG_SZ, local_appdata, sizeof(local_appdata));

    RegistryKey machine_user_shell = open_key(store, REGISTRY_ABSOLUTE_PATH, machine_user_shell_path);
    expect_value(store, machine_user_shell, name("Common AppData"), REGISTRY_REG_SZ,
                 common_appdata, sizeof(common_appdata));
    expect_value(store, machine_user_shell, name("Common Documents"), REGISTRY_REG_SZ,
                 common_documents, sizeof(common_documents));

    RegistryKey machine_shell = open_key(store, REGISTRY_ABSOLUTE_PATH, machine_shell_path);
    expect_value(store, machine_shell, name("Common AppData"), REGISTRY_REG_SZ,
                 common_appdata, sizeof(common_appdata));
    expect_value(store, machine_shell, name("Common Documents"), REGISTRY_REG_SZ,
                 common_documents, sizeof(common_documents));
    registry_store_release(store);
}

static void test_keys_and_names(void)
{
    RegistryStore *store;
    CHECK_OK(registry_store_create(NULL, &store));
    RegistryKey software = open_key(store, REGISTRY_ABSOLUTE_PATH, "\\rEgiSTry\\MACHINE\\SOFTWARE");
    RegistryKeyInfo info;
    CHECK_STATUS(registry_create_key(store, software, name("Missing\\Child"), 0, &info), RUNTIME_STATUS_NOT_FOUND);
    CHECK_STATUS(registry_open_key(store, software, name("Missing"), 0, &info), RUNTIME_STATUS_NOT_FOUND);
    RegistryKey cyrillic = create_key(store, software, "\xd0\x81\xd0\xb6", 0);
    uint16_t lowercase_cyrillic[] = {0x0451, 0x0416};
    CHECK_OK(registry_open_key(store, software, wide_name(lowercase_cyrillic, 2), 0, &info));
    CHECK(info.key == cyrillic);
    RegistryKey deseret = create_key(store, software, "\xf0\x90\x90\xa8", 0);
    uint16_t uppercase_deseret[] = {0xd801, 0xdc00};
    CHECK_OK(registry_create_key(store, software, wide_name(uppercase_deseret, 2), 0, &info));
    CHECK(!info.created && info.key == deseret);
    uint16_t malformed_wide[] = {0xd801, 'a'};
    CHECK_STATUS(registry_open_key(store, software, wide_name(malformed_wide, 2), 0, &info),
                 RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK_STATUS(registry_open_key(store, software, name("\xc0\xab"), 0, &info), RUNTIME_STATUS_INVALID_ARGUMENT);

    RegistryKey action = create_key(store, software, "Action", 0);
    char text[16];
    RegistryNameBuffer output = {text, sizeof(text), 0, REGISTRY_UTF8};
    CHECK_OK(registry_enum_key(store, software, 0, &output, &info));
    CHECK(output.size == 6 && !memcmp(text, "Action", output.size) && info.key == action);
    uint16_t wide_text[4];
    output = (RegistryNameBuffer){wide_text, 1, 0, REGISTRY_UTF16};
    CHECK_STATUS(registry_enum_key(store, software, 3, &output, &info), RUNTIME_STATUS_LIMIT_REACHED);
    CHECK(output.size == 2 && info.key == cyrillic);
    output.capacity = 4;
    CHECK_OK(registry_enum_key(store, software, 3, &output, &info));
    CHECK(wide_text[0] == 0x0401 && wide_text[1] == 0x0436);
    CHECK_STATUS(registry_enum_key(store, software, 5, &output, &info), RUNTIME_STATUS_NOT_FOUND);

    RegistryKey child = create_key(store, action, "Leaf", 0);
    CHECK_STATUS(registry_delete_key(store, action), RUNTIME_STATUS_BUSY);
    CHECK_OK(registry_delete_key(store, child));
    CHECK_OK(registry_delete_key(store, action));
    RegistryKey replacement = create_key(store, software, "AcTiOn", 0);
    CHECK(action != replacement);
    CHECK_STATUS(registry_delete_key(store, action), RUNTIME_STATUS_NOT_FOUND);
    CHECK(open_key(store, software, "ACTION") == replacement);
    registry_store_release(store);
}


typedef struct ValueCase {
    const char *name;
    uint32_t type;
    size_t size;
    unsigned char bytes[12];
} ValueCase;

static const ValueCase values[] = {
    {"", REGISTRY_REG_SZ, 6, {'O', 0, 'K', 0, 0, 0}},
    {"Binary", REGISTRY_REG_BINARY, 4, {0, 0xff, 0xa2, 0}},
    {"DWORD", REGISTRY_REG_DWORD, 4, {0x78, 0x56, 0x34, 0x12}},
    {"Expand", REGISTRY_REG_EXPAND_SZ, 8, {'%', 0, 'A', 0, '%', 0, 0, 0}},
    {"Multi", REGISTRY_REG_MULTI_SZ, 10, {'A', 0, 0, 0, 'B', 0, 0, 0, 0, 0}},
    {"QWORD", REGISTRY_REG_QWORD, 8, {1, 2, 3, 4, 5, 6, 7, 8}},
    {"Raw", 0x12345678, 3, {0xaa, 0xff, 0}},
    {"\xc3\x89gal", REGISTRY_REG_BINARY, 0, {0}}
};

static void set_all_values(RegistryStore *store, RegistryKey key)
{
    for (size_t index = 0; index < sizeof(values) / sizeof(*values); ++index) {
        const ValueCase *entry = &values[index];
        CHECK_OK(registry_set_value(store, key, name(entry->name), entry->type, entry->bytes, entry->size));
    }
}

static void expect_all_values(RegistryStore *store, RegistryKey key)
{
    for (size_t index = 0; index < sizeof(values) / sizeof(*values); ++index) {
        const ValueCase *entry = &values[index];
        expect_value(store, key, name(entry->name), entry->type, entry->bytes, entry->size);
    }
}

static void test_value_enumeration(void)
{
    RegistryStore *store;
    CHECK_OK(registry_store_create(NULL, &store));
    RegistryKey key = open_key(store, REGISTRY_ABSOLUTE_PATH, "\\Registry\\Machine");
    set_all_values(store, key);
    expect_all_values(store, key);
    uint16_t lower_accent[] = {0x00e9, 'G', 'a', 'L'};
    expect_value(store, key, wide_name(lower_accent, 4), REGISTRY_REG_BINARY, NULL, 0);

    RegistryValueBuffer value = {0};
    CHECK_STATUS(registry_query_value(store, key, name("dword"), &value), RUNTIME_STATUS_LIMIT_REACHED);
    CHECK(value.type == REGISTRY_REG_DWORD && value.size == 4);
    RegistryNameBuffer output = {.encoding = REGISTRY_UTF8};
    CHECK_STATUS(registry_enum_value(store, key, 1, &output, &value), RUNTIME_STATUS_LIMIT_REACHED);
    CHECK(output.size == 6 && value.size == 4);
    unsigned char data[8];
    char text[16];
    value = (RegistryValueBuffer){data, sizeof(data), 0, 0};
    output = (RegistryNameBuffer){text, sizeof(text), 0, REGISTRY_UTF8};
    CHECK_OK(registry_enum_value(store, key, 1, &output, &value));
    CHECK(output.size == 6 && !memcmp(text, "Binary", output.size));
    CHECK(value.type == REGISTRY_REG_BINARY && !memcmp(data, values[1].bytes, value.size));
    CHECK_STATUS(registry_enum_value(store, key, sizeof(values) / sizeof(*values), &output, &value),
                 RUNTIME_STATUS_NOT_FOUND);

    CHECK_OK(registry_delete_value(store, key, name("BINARY")));
    CHECK_STATUS(registry_delete_value(store, key, name("binary")), RUNTIME_STATUS_NOT_FOUND);
    CHECK_STATUS(registry_query_value(store, key, name("binary"), &value), RUNTIME_STATUS_NOT_FOUND);
    registry_store_release(store);
}


static void set_link(RegistryStore *store, RegistryKey link, const char *target_path)
{
    unsigned char data[256] = {0};
    size_t units = strlen(target_path);
    CHECK((units + 1) * 2 <= sizeof(data));
    for (size_t index = 0; index < units; ++index) {
        data[index * 2] = (unsigned char)target_path[index];
    }
    CHECK_OK(registry_set_value(store, link, name("SymbolicLinkValue"), REGISTRY_REG_LINK, data, (units + 1) * 2));
}

static void test_symbolic_links(void)
{
    RegistryStore *store;
    CHECK_OK(registry_store_create(NULL, &store));
    RegistryKey machine = open_key(store, REGISTRY_ABSOLUTE_PATH, "\\Registry\\Machine");
    RegistryKey target = create_key(store, machine, "Target", 0);
    RegistryKey child = create_key(store, target, "Child", 0);
    RegistryKey link = create_key(store, machine, "Link", REGISTRY_KEY_CREATE_LINK);
    RegistryKeyInfo info;
    CHECK_STATUS(registry_open_key(store, machine, name("Link"), 0, &info), RUNTIME_STATUS_NOT_FOUND);
    CHECK_STATUS(registry_create_key(store, machine, name("Link"), REGISTRY_KEY_CREATE_LINK, &info),
                 RUNTIME_STATUS_ALREADY_EXISTS);
    CHECK_STATUS(registry_set_value(store, link, name("OtherValue"), REGISTRY_REG_BINARY, NULL, 0),
                 RUNTIME_STATUS_INVALID_ARGUMENT);
    set_link(store, link, "\\Registry\\Machine\\Target");
    CHECK(open_key(store, machine, "LINK\\CHILD") == child);
    CHECK(open_key(store, machine, "LINK") == target);
    CHECK_OK(registry_open_key(store, machine, name("Link"), REGISTRY_KEY_OPEN_LINK, &info));
    CHECK(info.key == link && info.flags == REGISTRY_KEY_CREATE_LINK);
    set_link(store, link, "\\Registry\\Machine\\Link");
    CHECK_STATUS(registry_open_key(store, machine, name("Link"), 0, &info), RUNTIME_STATUS_CYCLE_DETECTED);
    CHECK_OK(registry_delete_key(store, link));
    CHECK(open_key(store, machine, "Target") == target);
    registry_store_release(store);
}


static void registry_loaded(void *context, RegistryStore *store)
{
    unsigned *count = context;
    ++*count;
    RegistryKey classes = open_key(store, REGISTRY_ABSOLUTE_PATH, "\\Registry\\Machine\\Software\\Classes");
    const unsigned char priority[] = {'s', 0, 'y', 0, 's', 0, 't', 0, 0xe8, 0, 'm', 0, 'e', 0, 0, 0};
    const unsigned char built_in[] = {4, 3, 2, 1};
    expect_value(store, classes, name("PRIORITY"), REGISTRY_REG_EXPAND_SZ, priority, sizeof(priority));
    expect_value(store, classes, name("builtin"), REGISTRY_REG_DWORD, built_in, sizeof(built_in));

    RegistryKey user = open_key(store, REGISTRY_ABSOLUTE_PATH, "\\Registry\\User\\S-1-5-21-0-0-0-1000\\Software");
    RegistryKey default_user = open_key(store, REGISTRY_ABSOLUTE_PATH, "\\Registry\\User\\.Default\\Software");
    const unsigned char user_data[] = {'c', 0, 'u', 0, 'r', 0, 'r', 0, 'e', 0, 'n', 0, 't', 0,
                                       ' ', 0, 'u', 0, 's', 0, 'e', 0, 'r', 0, 0, 0};
    const unsigned char default_data[] = {'d', 0, 'e', 0, 'f', 0, 'a', 0, 'u', 0, 'l', 0, 't', 0,
                                          ' ', 0, 'u', 0, 's', 0, 'e', 0, 'r', 0, 0, 0};
    expect_value(store, user, name(""), REGISTRY_REG_SZ, user_data, sizeof(user_data));
    expect_value(store, default_user, name(""), REGISTRY_REG_SZ, default_data, sizeof(default_data));
}

static void test_hive_persistence(void)
{
    MemoryHive hives[] = {
        {"profile", "classes.reg", classes_hive, NULL, 0},
        {"profile", "system.reg", system_hive, NULL, 0},
        {"profile", "user.reg", user_hive, NULL, 0},
        {"profile", "userdef.reg", default_user_hive, NULL, 0}
    };
    MemoryProvider provider = {.hives = hives, .hive_count = sizeof(hives) / sizeof(*hives)};
    RegistryStoreOptions options = options_for(&provider, "profile");
    unsigned notifications = 0;
    options.loaded = registry_loaded;
    options.loaded_context = &notifications;
    RegistryStore *store;
    CHECK_OK(registry_store_create(&options, &store));
    CHECK(notifications == 1 && provider.read_count == 4 && provider.release_count == 4);
    for (size_t index = 0; index < provider.read_count; ++index) {
        CHECK(!strcmp(provider.reads[index], hives[index].name));
    }

    RegistryKey machine = open_key(store, REGISTRY_ABSOLUTE_PATH, "\\Registry\\Machine");
    RegistryKey seeded = open_key(store, machine, "Software\\OnlyInSystem");
    const unsigned char qword[] = {8, 7, 6, 5, 4, 3, 2, 1};
    const unsigned char multi[] = {'o', 0, 'n', 0, 'e', 0, 0, 0, 't', 0, 'w', 0, 'o', 0, 0, 0, 0, 0};
    expect_value(store, seeded, name("number"), REGISTRY_REG_QWORD, qword, sizeof(qword));
    expect_value(store, seeded, name("list"), REGISTRY_REG_MULTI_SZ, multi, sizeof(multi));
    RegistryKey escaped = open_key(store, machine, "Software\\Classes\\wide\xc3\xa9]");
    const unsigned char escaped_value[] = {0x22, 0x23};
    expect_value(store, escaped, name("\"quoted"), REGISTRY_REG_BINARY, escaped_value, sizeof(escaped_value));

    RegistryKey persistent = create_key(store, machine, "Persistent", 0);
    set_all_values(store, persistent);
    RegistryKeyInfo device;
    CHECK_OK(registry_create_device_key(store, machine, name("Devices\\SessionDevice"), &device));
    CHECK(device.created && (device.flags & REGISTRY_KEY_VOLATILE));
    RegistryKeyInfo duplicate;
    CHECK_OK(registry_create_device_key(store, machine, name("devices\\sessiondevice"), &duplicate));
    CHECK(!duplicate.created && duplicate.key == device.key);
    CHECK_OK(registry_create_device_key(store, device.key, name("OnlyInMemory\\Child"), &duplicate));
    CHECK(duplicate.flags & REGISTRY_KEY_VOLATILE);
    CHECK_STATUS(registry_create_key(store, device.key, name("NonVolatile"), 0, &duplicate),
                 RUNTIME_STATUS_INVALID_ARGUMENT);
    RegistryKey devices = open_key(store, machine, "Devices");
    create_key(store, devices, "PersistentDevice", 0);
    CHECK_STATUS(registry_create_device_key(store, devices, name("PersistentDevice"), &duplicate),
                 RUNTIME_STATUS_ALREADY_EXISTS);
    RegistryKey link = create_key(store, machine, "PersistedLink", REGISTRY_KEY_CREATE_LINK);
    set_link(store, link, "\\Registry\\Machine\\Persistent");
    provider.fail_write = true;
    CHECK_STATUS(registry_flush_key(store, persistent), RUNTIME_STATUS_IO_ERROR);
    CHECK(!hives[1].snapshot);
    provider.fail_write = false;
    CHECK_OK(registry_flush_key(store, persistent));
    CHECK_OK(registry_flush_key(store, persistent));
    CHECK(provider.write_count == 2);
    CHECK(strstr(hives[1].snapshot, "PersistentDevice"));
    CHECK(!strstr(hives[1].snapshot, "SessionDevice") && !strstr(hives[1].snapshot, "OnlyInMemory"));

    registry_store_release(store);
    CHECK_OK(registry_store_create(&options, &store));
    CHECK(notifications == 2);
    machine = open_key(store, REGISTRY_ABSOLUTE_PATH, "\\Registry\\Machine");
    persistent = open_key(store, machine, "PERSISTENT");
    expect_all_values(store, persistent);
    CHECK(open_key(store, machine, "PersistedLink") == persistent);
    open_key(store, machine, "devices\\PersistentDevice");
    CHECK_STATUS(registry_open_key(store, machine, name("Devices\\SessionDevice"), 0, &device),
                 RUNTIME_STATUS_NOT_FOUND);
    escaped = open_key(store, machine, "Software\\Classes\\wide\xc3\xa9]");
    expect_value(store, escaped, name("\"quoted"), REGISTRY_REG_BINARY, escaped_value, sizeof(escaped_value));
    registry_store_release(store);
    free_snapshots(&provider);
}

static void test_mount_unmount(void)
{
    MemoryHive hives[] = {
        {"mount-scope", "system.reg", NULL, NULL, 0},
        {"mount-scope", "extra.reg", mounted_hive, NULL, 0},
        {"mount-scope", "damaged.reg", damaged_hive, NULL, 0}
    };
    MemoryProvider provider = {.hives = hives, .hive_count = sizeof(hives) / sizeof(*hives)};
    RegistryStoreOptions options = options_for(&provider, "mount-scope");
    RegistryStore *store;
    CHECK_OK(registry_store_create(&options, &store));
    RegistryKey machine = open_key(store, REGISTRY_ABSOLUTE_PATH, "\\Registry\\Machine");
    RegistryKeyInfo mount;
    CHECK_STATUS(registry_load_key(store, machine, name("Bad"), "damaged.reg", &mount), RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK_STATUS(registry_open_key(store, machine, name("Bad"), 0, &mount), RUNTIME_STATUS_NOT_FOUND);
    CHECK_STATUS(registry_load_key(store, machine, name("Bad"), "../extra.reg", &mount), RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK_OK(registry_load_key(store, machine, name("MountedHive"), "extra.reg", &mount));
    RegistryKey original = mount.key;
    CHECK_STATUS(registry_load_key(store, machine, name("Duplicate"), "EXTRA.REG", &mount),
                 RUNTIME_STATUS_ALREADY_EXISTS);
    create_key(store, machine, "Other", 0);
    CHECK_OK(registry_flush_key(store, machine));
    CHECK(!strstr(hives[0].snapshot, "MountedHive"));
    RegistryKey child = open_key(store, original, "Child");
    const unsigned char parsed[] = {0xab, 0x34, 0x12, 0};
    expect_value(store, child, name("Value"), REGISTRY_REG_DWORD, parsed, sizeof(parsed));
    CHECK_OK(registry_delete_value(store, child, name("Value")));
    provider.fail_write = true;
    CHECK_STATUS(registry_unload_key(store, original), RUNTIME_STATUS_IO_ERROR);
    CHECK(open_key(store, machine, "MountedHive\\Child") == child);
    provider.fail_write = false;
    provider.mutate_store = store;
    provider.mutate_key = child;
    CHECK_STATUS(registry_unload_key(store, original), RUNTIME_STATUS_BUSY);
    CHECK(open_key(store, machine, "MountedHive\\Child") == child);
    CHECK_OK(registry_unload_key(store, original));
    CHECK_STATUS(registry_open_key(store, child, name(""), 0, &mount), RUNTIME_STATUS_NOT_FOUND);
    CHECK_OK(registry_load_key(store, machine, name("MountedHive"), "extra.reg", &mount));
    CHECK(mount.key != original);
    child = open_key(store, mount.key, "Child");
    const unsigned char marker[] = {7};
    expect_value(store, child, name("AfterSnapshot"), REGISTRY_REG_BINARY, marker, sizeof(marker));
    RegistryValueBuffer value = {0};
    CHECK_STATUS(registry_query_value(store, child, name("Value"), &value), RUNTIME_STATUS_NOT_FOUND);
    registry_store_release(store);
    free_snapshots(&provider);
}

static RuntimeStatus server_call(RuntimeContext *runtime, GuestProcess *process, RegistryOpcode opcode,
                                  RegistryServerRequest input, void *output, size_t capacity, size_t *size)
{
    ServerRequest request = {(uint32_t)opcode, &input, sizeof(input)};
    ServerReply reply = {output, capacity, 0};
    RuntimeStatus status = server_bus_dispatch(runtime_server_bus(runtime), runtime, process, &request, &reply);
    *size = reply.size;
    return status;
}

static void test_server_and_guest_isolation(void)
{
    static const RuntimeModule file_system = {.name = "file_system"};
    static const RuntimeModule synchronization = {.name = "synchronization"};
    static const RuntimeModule processes = {.name = "processes"};
    RuntimeContext *runtime;
    CHECK_OK(runtime_create(&runtime));
    CHECK_OK(runtime_register_module(runtime, &file_system));
    CHECK_OK(runtime_register_module(runtime, &synchronization));
    CHECK_OK(runtime_register_module(runtime, &processes));
    CHECK_OK(runtime_register_module(runtime, &registry_module));
    CHECK_OK(runtime_initialize(runtime));

    MemoryHive hives[] = {
        {"first", "system.reg", NULL, NULL, 0},
        {"first", "extra.reg", mounted_hive, NULL, 0},
        {"second", "system.reg", NULL, NULL, 0},
        {"first", "user.reg", NULL, NULL, 0}
    };
    MemoryProvider provider = {.hives = hives, .hive_count = sizeof(hives) / sizeof(*hives)};
    RegistryStoreOptions first_options = options_for(&provider, "first");
    RegistryStoreOptions second_options = options_for(&provider, "second");
    RegistryStore *first_store;
    RegistryStore *second_store;
    CHECK_OK(registry_store_create(&first_options, &first_store));
    CHECK_OK(registry_store_create(&second_options, &second_store));
    GuestProcess first = {1};
    GuestProcess sibling = {2};
    GuestProcess isolated = {3};
    GuestProcess unbound = {4};
    CHECK_OK(registry_bind_guest(runtime, &first, first_store));
    CHECK_OK(registry_bind_guest(runtime, &sibling, first_store));
    CHECK_OK(registry_bind_guest(runtime, NULL, first_store));
    CHECK_STATUS(registry_bind_guest(runtime, &first, second_store), RUNTIME_STATUS_ALREADY_EXISTS);
    CHECK_OK(registry_bind_guest(runtime, &isolated, second_store));
    registry_store_release(first_store);
    registry_store_release(second_store);

    RegistryServerRequest request = {.name = name("\\Registry\\Machine\\Private")};
    unsigned char output[sizeof(RegistryServerReply) + 32];
    RegistryServerReply header;
    size_t size;
    CHECK_STATUS(server_call(runtime, &unbound, REGISTRY_OPCODE_CREATE_KEY, request, output, sizeof(output), &size),
                 RUNTIME_STATUS_NOT_FOUND);
    CHECK(size == 0);
    CHECK_OK(server_call(runtime, &first, REGISTRY_OPCODE_CREATE_KEY, request, output, sizeof(output), &size));
    CHECK(size == sizeof(header));
    memcpy(&header, output, sizeof(header));
    CHECK(header.key.created);
    RegistryKey key = header.key.key;
    CHECK_OK(server_call(runtime, &sibling, REGISTRY_OPCODE_OPEN_KEY, request, output, sizeof(output), &size));
    memcpy(&header, output, sizeof(header));
    CHECK(header.key.key == key);
    CHECK_STATUS(server_call(runtime, &isolated, REGISTRY_OPCODE_OPEN_KEY, request, output, sizeof(output), &size),
                 RUNTIME_STATUS_NOT_FOUND);

    const unsigned char bytes[] = {3, 2, 1};
    request = (RegistryServerRequest){.key = key, .name = name("Entry"), .type = REGISTRY_REG_BINARY,
                                      .data = bytes, .data_size = sizeof(bytes)};
    CHECK_OK(server_call(runtime, &first, REGISTRY_OPCODE_SET_VALUE, request, NULL, 0, &size));
    CHECK(size == 0);
    CHECK_STATUS(server_call(runtime, &first, REGISTRY_OPCODE_QUERY_VALUE, request, output, sizeof(header), &size),
                 RUNTIME_STATUS_LIMIT_REACHED);
    memcpy(&header, output, sizeof(header));
    CHECK(size == sizeof(header) && header.value_size == sizeof(bytes));
    CHECK_OK(server_call(runtime, &sibling, REGISTRY_OPCODE_QUERY_VALUE, request, output, sizeof(output), &size));
    CHECK(size == sizeof(header) + sizeof(bytes) && !memcmp(output + sizeof(header), bytes, sizeof(bytes)));
    request.options = REGISTRY_UTF16;
    CHECK_OK(server_call(runtime, &sibling, REGISTRY_OPCODE_ENUM_VALUE, request, output, sizeof(output), &size));
    memcpy(&header, output, sizeof(header));
    CHECK(header.name_size == 10 && header.value_size == sizeof(bytes));
    CHECK(!memcmp(output + sizeof(header), "E\0n\0t\0r\0y", header.name_size));
    CHECK(!memcmp(output + sizeof(header) + header.name_size, bytes, sizeof(bytes)));
    CHECK_OK(server_call(runtime, &first, REGISTRY_OPCODE_DELETE_VALUE, request, NULL, 0, &size));
    CHECK_OK(server_call(runtime, &first, REGISTRY_OPCODE_FLUSH_KEY, request, NULL, 0, &size));
    CHECK(hives[0].snapshot && !hives[2].snapshot && strstr(hives[0].snapshot, "Private"));

    request = (RegistryServerRequest){.name = name("\\Registry\\Machine")};
    CHECK_OK(server_call(runtime, &first, REGISTRY_OPCODE_OPEN_KEY, request, output, sizeof(output), &size));
    memcpy(&header, output, sizeof(header));
    request.key = header.key.key;
    CHECK_OK(server_call(runtime, &first, REGISTRY_OPCODE_ENUM_KEY, request, output, sizeof(output), &size));
    memcpy(&header, output, sizeof(header));
    CHECK(header.key.key == key && header.name_size == 7 && !memcmp(output + sizeof(header), "Private", 7));

    request.name = name("Mount");
    request.hive_name = "extra.reg";
    CHECK_OK(server_call(runtime, &first, REGISTRY_OPCODE_LOAD_KEY, request, output, sizeof(output), &size));
    memcpy(&header, output, sizeof(header));
    request.key = header.key.key;
    RegistryKey mounted = request.key;
    create_key(first_store, mounted, "ChangedMount", 0);
    create_key(first_store, 0, "\\Registry\\Machine\\ChangedSystem", 0);
    create_key(first_store, 0, "\\Registry\\User\\S-1-5-21-0-0-0-1000\\ChangedUser", 0);
    CHECK_STATUS(registry_flush_all(runtime, &unbound), RUNTIME_STATUS_NOT_FOUND);
    provider.fail_write = true;
    unsigned int previous_writes = provider.write_count;
    CHECK_STATUS(registry_flush_all(runtime, &first), RUNTIME_STATUS_IO_ERROR);
    CHECK(provider.write_count == previous_writes + 3);
    provider.fail_write = false;
    CHECK_OK(registry_flush_all(runtime, &sibling));
    CHECK(hives[0].snapshot && strstr(hives[0].snapshot, "ChangedSystem"));
    CHECK(hives[1].snapshot && strstr(hives[1].snapshot, "ChangedMount"));
    CHECK(hives[3].snapshot && strstr(hives[3].snapshot, "ChangedUser"));
    CHECK(!hives[2].snapshot);
    CHECK_OK(server_call(runtime, &first, REGISTRY_OPCODE_UNLOAD_KEY, request, NULL, 0, &size));
    request.key = key;

    CHECK_OK(runtime_notify_process_exited(runtime, &first));
    CHECK_STATUS(server_call(runtime, &first, REGISTRY_OPCODE_DELETE_KEY, request, NULL, 0, &size),
                 RUNTIME_STATUS_NOT_FOUND);
    CHECK_OK(server_call(runtime, &sibling, REGISTRY_OPCODE_DELETE_KEY, request, NULL, 0, &size));
    CHECK_OK(runtime_destroy(runtime));
    free_snapshots(&provider);
}

static void write_title_fixture(const char *path, const char *text)
{
    FILE *file = fopen(path, "wb");
    CHECK(file);
    CHECK(fputs(text, file) >= 0);
    CHECK(fclose(file) == 0);
}

static void check_title_fixture(const char *path, const char *text)
{
    FILE *file = fopen(path, "rb");
    CHECK(file);
    for (const char *character = text; *character; ++character)
        CHECK(fgetc(file) == (unsigned char)*character);
    CHECK(fgetc(file) == EOF && !ferror(file));
    CHECK(fclose(file) == 0);
}

static void clear_title_fixture(const char *path)
{
    if (remove(path) != 0)
        CHECK(errno == ENOENT);
}

static void expect_missing_key(RegistryStore *store, RegistryKey base, const char *path)
{
    RegistryKeyInfo info;
    CHECK_STATUS(registry_open_key(store, base, name(path), 0, &info), RUNTIME_STATUS_NOT_FOUND);
}

static void expect_missing_value(RegistryStore *store, RegistryKey key, const char *value)
{
    RegistryValueBuffer output = {0};
    CHECK_STATUS(registry_query_value(store, key, name(value), &output), RUNTIME_STATUS_NOT_FOUND);
}

static const char title_system_path[] = "save/switch/wine/registry/system.reg";
static const char title_user_path[] = "save/switch/wine/registry/user.reg";
static const char title_old_system_path[] = "save/switch/wine/system.reg.tmp";
static const char title_old_user_path[] = "save/switch/wine/user.reg";
static const char title_user_temp_path[] = "save/switch/wine/registry/user.reg.tmp";
static const char title_package_path[] = "romfs/carafe/registry.txt";
static const char title_marker_path[] = "save/switch/wine/carafe/registry-applied";
static const char title_pending_path[] = "save/switch/wine/carafe/registry-pending.txt";
static const char title_removed_path[] = "save/switch/wine/carafe/registry-removed.txt";
static const char title_rollback_path[] = "save/switch/wine/carafe/registry-rollback.txt";
static const char title_retired_rollback_path[] = "save/switch/wine/carafe/registry-legacy-rollback-retired";
static const RegistryTitlePaths title_paths = {"save", "romfs"};
static const char title_user_software[] = "\\Registry\\User\\S-1-5-21-0-0-0-1000\\Software";
static const char title_machine_software[] = "\\Registry\\Machine\\Software";

static void reset_title_fixtures(void)
{
    clear_title_fixture(title_system_path);
    clear_title_fixture(title_user_path);
    clear_title_fixture(title_old_system_path);
    clear_title_fixture(title_old_user_path);
    clear_title_fixture(title_user_temp_path);
    clear_title_fixture(title_package_path);
    clear_title_fixture(title_marker_path);
    clear_title_fixture(title_pending_path);
    clear_title_fixture(title_removed_path);
    clear_title_fixture(title_rollback_path);
    clear_title_fixture(title_retired_rollback_path);
}

static void test_title_hive_migration(void)
{
    reset_title_fixtures();
    write_title_fixture("romfs/switch/wine/horizon-dlls/classes.reg", classes_hive);
    write_title_fixture("romfs/switch/wine/horizon-dlls/system.reg", mounted_hive);
    write_title_fixture(title_old_system_path, system_hive);
    write_title_fixture(title_old_user_path, default_user_hive);
    write_title_fixture(title_user_temp_path, user_hive);

    RegistryStore *store;
    CHECK_OK(registry_store_open_title(&title_paths, &store));
    RegistryKey user = open_key(store, 0, title_user_software);
    static const char current_user[] = "c\0u\0r\0r\0e\0n\0t\0 \0u\0s\0e\0r\0\0";
    expect_value(store, user, name(""), REGISTRY_REG_SZ, current_user, sizeof(current_user));
    RegistryKey machine = open_key(store, 0, title_machine_software);
    RegistryKey classes = open_key(store, machine, "Classes");
    static const unsigned char built_in[] = {4, 3, 2, 1};
    expect_value(store, classes, name("BuiltIn"), REGISTRY_REG_DWORD, built_in, sizeof(built_in));
    open_key(store, classes, "wide\xc3\xa9]");
    expect_missing_key(store, 0, "\\Registry\\Machine\\Child");
    registry_store_release(store);

    check_title_fixture(title_system_path, system_hive);
    check_title_fixture(title_user_path, user_hive);
    check_title_fixture(title_old_system_path, system_hive);
    check_title_fixture(title_old_user_path, default_user_hive);
    check_title_fixture(title_user_temp_path, user_hive);
    write_title_fixture(title_old_system_path, damaged_hive);
    CHECK_OK(registry_store_open_title(&title_paths, &store));
    open_key(store, 0, "\\Registry\\Machine\\Software\\OnlyInSystem");
    registry_store_release(store);
    reset_title_fixtures();
}

static void test_title_package(void)
{
    reset_title_fixtures();
    static const char once[] = "carafe-registry\t1\nmode\tonce\n"
        "set\tHKLM\tSoftware\\Example\tChoice\t4\t01000000\n"
        "set\tHKCU\tSoftware\\Example\tChoice\t4\t02000000\n";
    static const char saved_system[] = "WINE REGISTRY Version 2\n[Software\\\\Example]\n\"Choice\"=dword:00000009\n";
    write_title_fixture(title_package_path, once);
    write_title_fixture(title_marker_path, "d899ee2f1f0dcd98");
    RegistryStore *store;
    write_title_fixture(title_old_system_path, damaged_hive);
    CHECK_STATUS(registry_store_open_title(&title_paths, &store), RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK(store == NULL);
    check_title_fixture(title_marker_path, "d899ee2f1f0dcd98");
    check_title_fixture(title_old_system_path, damaged_hive);
    FILE *invalid_migration = fopen(title_system_path, "rb");
    CHECK(!invalid_migration && errno == ENOENT);
    write_title_fixture(title_old_system_path, saved_system);
    CHECK_OK(registry_store_open_title(&title_paths, &store));
    const unsigned char saved[] = {9, 0, 0, 0};
    const unsigned char second[] = {2, 0, 0, 0};
    RegistryKey machine = open_key(store, 0, title_machine_software);
    RegistryKey user = open_key(store, 0, title_user_software);
    expect_value(store, open_key(store, machine, "Example"), name("Choice"), REGISTRY_REG_DWORD, saved, sizeof(saved));
    expect_value(store, open_key(store, user, "Example"), name("Choice"), REGISTRY_REG_DWORD, second, sizeof(second));
    registry_store_release(store);
    check_title_fixture(title_old_system_path, saved_system);
    check_title_fixture(title_marker_path, "d899ee2f1f0dcd98");

    static const char always[] = "carafe-registry\t1\r\nmode\talways\n"
        "row\tPreset\tHint\n"
        "set\tHKEY_LOCAL_MACHINE\tSoftware\\Example\tChoice\t4\t03000000\n"
        "set\tHKLM\tSoftware\\Example\tDuplicate\t4\t04000000\n"
        "set\tHKLM\tSoftware\\Example\\Node\\Child\tValue\t3\t0040\n"
        "delete\tHKLM\tSoftware\\Example\tDuplicate\n"
        "deletekey\tHKLM\tSoftware\\Example\\Node\n"
        "restore\tHKCU\tSoftware\\Example\tChoice\t4\t06000000\n"
        "restore\tHKCU\tSoftware\\Example\tRetired\t4\t07000000\n"
        "restore\tHKCU\tSoftware\\Example\\Removed\\Subkey\tChild\t3\tab\n"
        "restore\tHKCU\tSoftware\\Example\\RestoreMe\t\t1\te9000000\n"
        "restorekey\tHKCU\tSoftware\\Example\\Empty\n"
        "restorekey\tHKCU\tSoftware\\Example\\Removed";
    static const char pending[] = "carafe-registry-pending\t1\r\n"
        "set\tHKLM\tSoftware\\Example\tChoice\t4\t09000000\n"
        "set\tHKCU\tSoftware\\Example\tReinstated\t4\t01000000\n"
        "delete\tHKCU\tSoftware\\Example\tRetired\n"
        "deletekey\tHKCU\t\\Software\\Example\\Removed\\\n";
    static const char previously_removed[] = "carafe-registry-removed\t1\r\n"
        "delete\tHKCU\tsoftware\\example\treinstated\r\n";
    write_title_fixture(title_package_path, always);
    write_title_fixture(title_pending_path, pending);
    write_title_fixture(title_removed_path, previously_removed);
    CHECK_OK(registry_store_open_title(&title_paths, &store));
    RegistryKey scope = open_key(store, 0, "\\Registry\\Machine\\Software\\Example");
    expect_value(store, scope, name("Choice"), REGISTRY_REG_DWORD, saved, sizeof(saved));
    expect_missing_value(store, scope, "Duplicate");
    expect_missing_key(store, scope, "Node");
    scope = open_key(store, 0, "\\Registry\\User\\S-1-5-21-0-0-0-1000\\Software\\Example");
    expect_value(store, scope, name("Choice"), REGISTRY_REG_DWORD, second, sizeof(second));
    expect_missing_value(store, scope, "Retired");
    expect_missing_key(store, scope, "Removed");
    open_key(store, scope, "Empty");
    const unsigned char restored[] = {0xe9, 0, 0, 0};
    expect_value(store, open_key(store, scope, "RestoreMe"), name(""), REGISTRY_REG_SZ, restored, sizeof(restored));
    registry_store_release(store);
    check_title_fixture(title_pending_path, "carafe-registry-pending\t1");
    check_title_fixture(title_removed_path, "carafe-registry-removed\t1\n"
        "delete\tHKCU\tSoftware\\Example\tRetired\n"
        "deletekey\tHKCU\tSoftware\\Example\\Removed\n");

    CHECK_OK(registry_store_open_title(&title_paths, &store));
    scope = open_key(store, 0, "\\Registry\\Machine\\Software\\Example");
    const unsigned char third[] = {3, 0, 0, 0};
    expect_value(store, scope, name("Choice"), REGISTRY_REG_DWORD, third, sizeof(third));
    scope = open_key(store, 0, "\\Registry\\User\\S-1-5-21-0-0-0-1000\\Software\\Example");
    expect_missing_value(store, scope, "Retired");
    expect_missing_key(store, scope, "Removed");
    registry_store_release(store);

    write_title_fixture(title_pending_path, "carafe-registry-pending\t1\nset\tHKLM\tSoftware\tInvalid\t4\t0z\n");
    CHECK_STATUS(registry_store_open_title(&title_paths, &store), RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK(store == NULL);
    check_title_fixture(title_pending_path, "carafe-registry-pending\t1\nset\tHKLM\tSoftware\tInvalid\t4\t0z\n");
    reset_title_fixtures();
}

static void test_invalid_package_preserves_pending(void)
{
    reset_title_fixtures();
    static const char invalid[] = "carafe-registry\t99\nset\tHKLM\tSoftware\tWrong\t4\t01000000\n";
    write_title_fixture(title_package_path, invalid);
    write_title_fixture(title_pending_path, "carafe-registry-pending\t1\nset\tHKLM\tSoftware\tPending\t3\tfe\n");
    RegistryStore *store;
    CHECK_OK(registry_store_open_title(&title_paths, &store));
    RegistryKey key = open_key(store, 0, title_machine_software);
    expect_missing_value(store, key, "Wrong");
    const unsigned char expected[] = {0xfe};
    expect_value(store, key, name("Pending"), REGISTRY_REG_BINARY, expected, sizeof(expected));
    registry_store_release(store);
    check_title_fixture(title_package_path, invalid);
    reset_title_fixtures();
}

static void test_editor_tombstones(void)
{
    reset_title_fixtures();
    write_title_fixture(title_package_path, "carafe-registry\t1\nrestore\tHKCU\tSoftware\tExample\t3\tab\n");
    const unsigned char initial[] = {0xab}, edited[] = {0xde, 0xad};
    RegistryStore *store;
    CHECK_OK(registry_store_open_title(&title_paths, &store));
    RegistryKey user = open_key(store, 0, title_user_software);
    expect_value(store, user, name("Example"), REGISTRY_REG_BINARY, initial, sizeof(initial));
    CHECK_OK(registry_editor_delete_value(store, user, name("EXAMPLE")));
    registry_store_release(store);
    check_title_fixture(title_removed_path, "carafe-registry-removed\t1\ndelete\tHKCU\tSoftware\tEXAMPLE\n");

    CHECK_OK(registry_store_open_title(&title_paths, &store));
    user = open_key(store, 0, title_user_software);
    expect_missing_value(store, user, "Example");
    CHECK_OK(registry_editor_set_value(store, user, name("Example"), REGISTRY_REG_BINARY, edited, sizeof(edited)));
    registry_store_release(store);
    check_title_fixture(title_removed_path, "carafe-registry-removed\t1\n");
    CHECK_OK(registry_store_open_title(&title_paths, &store));
    expect_value(store, open_key(store, 0, title_user_software), name("Example"), REGISTRY_REG_BINARY,
                 edited, sizeof(edited));
    registry_store_release(store);
    reset_title_fixtures();
}

static void test_trial_rollback(void)
{
    reset_title_fixtures();
    static const char removed[] = "carafe-registry-removed\t1\ndelete\tHKCU\tSoftware\tRetired\n";
    write_title_fixture(title_removed_path, removed);
    RegistryStore *store;
    CHECK_OK(registry_store_open_title(&title_paths, &store));
    RegistryKey machine = open_key(store, 0, title_machine_software);
    RegistryKey user = open_key(store, 0, title_user_software);
    RegistryKeyInfo branch, leaf, created;
    CHECK_OK(registry_create_key(store, machine, name("Branch"), 0, &branch));
    CHECK_OK(registry_create_key(store, branch.key, name("Leaf"), 0, &leaf));
    const unsigned char original[] = {0, 0xff, 0x80}, edited[] = {1, 0, 0, 0};
    CHECK_OK(registry_set_value(store, leaf.key, name(""), REGISTRY_REG_BINARY, original, sizeof(original)));
    CHECK_OK(registry_set_value(store, user, name("Choice"), REGISTRY_REG_BINARY, original, sizeof(original)));
    write_title_fixture(title_marker_path, "baseline-marker");
    CHECK_OK(registry_trial_snapshot(store));

    CHECK_OK(registry_editor_delete_key(store, branch.key));
    CHECK_OK(registry_editor_set_value(store, user, name("Retired"), REGISTRY_REG_DWORD, edited, sizeof(edited)));
    CHECK_OK(registry_editor_set_value(store, user, name("Choice"), REGISTRY_REG_DWORD, edited, sizeof(edited)));
    CHECK_OK(registry_create_key(store, machine, name("CreatedByTrial"), 0, &created));
    CHECK_OK(registry_flush_key(store, machine));
    CHECK_OK(registry_trial_snapshot(store));
    registry_store_release(store);

    CHECK_OK(registry_store_open_title(&title_paths, &store));
    machine = open_key(store, 0, title_machine_software);
    expect_missing_key(store, machine, "Branch");
    open_key(store, machine, "CreatedByTrial");
    write_title_fixture(title_marker_path, "trial-marker");
    write_title_fixture(title_pending_path, "carafe-registry-pending\t1\n");
    static const char obstructed_hive_backup[] = "save/switch/wine/registry/user.reg.test-backup";
    CHECK(rename(title_user_path, obstructed_hive_backup) == 0);
#ifdef _WIN32
    CHECK(_mkdir(title_user_path) == 0);
#else
    CHECK(mkdir(title_user_path, 0700) == 0);
#endif
    CHECK_STATUS(registry_trial_rollback(store), RUNTIME_STATUS_IO_ERROR);
    FILE *retained_snapshot = fopen(title_rollback_path, "rb");
    CHECK(retained_snapshot && fclose(retained_snapshot) == 0);
#ifdef _WIN32
    CHECK(_rmdir(title_user_path) == 0);
#else
    CHECK(rmdir(title_user_path) == 0);
#endif
    CHECK(rename(obstructed_hive_backup, title_user_path) == 0);
    registry_store_release(store);
    CHECK_OK(registry_store_open_title(&title_paths, &store));
    CHECK_OK(registry_trial_rollback(store));
    machine = open_key(store, 0, title_machine_software);
    user = open_key(store, 0, title_user_software);
    expect_value(store, open_key(store, machine, "Branch\\Leaf"), name(""), REGISTRY_REG_BINARY,
                 original, sizeof(original));
    expect_value(store, user, name("Choice"), REGISTRY_REG_BINARY, original, sizeof(original));
    expect_missing_key(store, machine, "CreatedByTrial");
    expect_missing_value(store, user, "Retired");
    check_title_fixture(title_removed_path, removed);
    check_title_fixture(title_marker_path, "baseline-marker");
    CHECK(fopen(title_pending_path, "rb") == NULL && errno == ENOENT);
    CHECK(fopen(title_rollback_path, "rb") == NULL && errno == ENOENT);
    registry_store_release(store);

    CHECK_OK(registry_store_open_title(&title_paths, &store));
    user = open_key(store, 0, title_user_software);
    expect_value(store, user, name("Choice"), REGISTRY_REG_BINARY, original, sizeof(original));
    CHECK_OK(registry_trial_snapshot(store));
    CHECK_OK(registry_editor_set_value(store, user, name("Choice"), REGISTRY_REG_DWORD, edited, sizeof(edited)));
    CHECK_OK(registry_trial_commit(store));
    CHECK_OK(registry_trial_rollback(store));
    expect_value(store, user, name("Choice"), REGISTRY_REG_DWORD, edited, sizeof(edited));
    CHECK(fopen(title_rollback_path, "rb") == NULL && errno == ENOENT);

    write_title_fixture(title_rollback_path, "carafe-registry-pending\t1\r\n"
        "set\tHKCU\tSoftware\tChoice\t3\t00ff80\r\n"
        "set\tHKLM\tSoftware\tLegacy\t4\t01000000\n");
    CHECK_OK(registry_trial_rollback(store));
    machine = open_key(store, 0, title_machine_software);
    expect_value(store, user, name("Choice"), REGISTRY_REG_BINARY, original, sizeof(original));
    expect_value(store, machine, name("Legacy"), REGISTRY_REG_DWORD, edited, sizeof(edited));
    CHECK(fopen(title_rollback_path, "rb") == NULL && errno == ENOENT);
    registry_store_release(store);
    reset_title_fixtures();
}

static void test_trial_without_legacy_storage(void)
{
    reset_title_fixtures();
    static const char legacy_path[] = "registry-rollback.txt";
    static const char unavailable_child[] = "registry-rollback.txt/unavailable";
    static const char legacy_contents[] = "carafe-registry-pending\t1\nset\tHKCU\tSoftware\tChoice\t4\t00000000\n";
    static const unsigned char original[] = {7, 0, 0, 0}, edited[] = {9, 0, 0, 0};
    RegistryStore *store;
    write_title_fixture(legacy_path, legacy_contents);
    CHECK_OK(registry_store_open_title_with_legacy_rollback(&title_paths, legacy_path, &store));
    CHECK_OK(registry_trial_snapshot(store));
    check_title_fixture(title_rollback_path, legacy_contents);
    registry_store_release(store);
    clear_title_fixture(legacy_path);
    reset_title_fixtures();
#ifdef _WIN32
    CHECK(_mkdir(legacy_path) == 0);
#else
    CHECK(mkdir(legacy_path, 0700) == 0);
#endif
    write_title_fixture(unavailable_child, "unavailable");

    CHECK_OK(registry_store_open_title_with_legacy_rollback(&title_paths, legacy_path, &store));
    RegistryKey user = open_key(store, 0, title_user_software);
    CHECK_OK(registry_editor_set_value(store, user, name("Choice"), REGISTRY_REG_DWORD, original, sizeof(original)));
    CHECK_OK(registry_trial_snapshot(store));
    CHECK_OK(registry_editor_set_value(store, user, name("Choice"), REGISTRY_REG_DWORD, edited, sizeof(edited)));
    CHECK_OK(registry_trial_rollback(store));
    user = open_key(store, 0, title_user_software);
    expect_value(store, user, name("Choice"), REGISTRY_REG_DWORD, original, sizeof(original));
    CHECK(fopen(title_rollback_path, "rb") == NULL && errno == ENOENT);
    check_title_fixture(title_retired_rollback_path, "");
    registry_store_release(store);

    clear_title_fixture(unavailable_child);
#ifdef _WIN32
    CHECK(_rmdir(legacy_path) == 0);
#else
    CHECK(rmdir(legacy_path) == 0);
#endif
    write_title_fixture(legacy_path, legacy_contents);
    CHECK_OK(registry_store_open_title_with_legacy_rollback(&title_paths, legacy_path, &store));
    CHECK_OK(registry_trial_rollback(store));
    user = open_key(store, 0, title_user_software);
    expect_value(store, user, name("Choice"), REGISTRY_REG_DWORD, original, sizeof(original));
    CHECK_OK(registry_trial_snapshot(store));
    CHECK_OK(registry_editor_set_value(store, user, name("Choice"), REGISTRY_REG_DWORD, edited, sizeof(edited)));
    CHECK_OK(registry_trial_commit(store));
    registry_store_release(store);

    CHECK_OK(registry_store_open_title_with_legacy_rollback(&title_paths, legacy_path, &store));
    expect_value(store, open_key(store, 0, title_user_software), name("Choice"), REGISTRY_REG_DWORD,
                 edited, sizeof(edited));
    registry_store_release(store);
    clear_title_fixture(legacy_path);
    reset_title_fixtures();
}

int main(void)
{
    test_audio_driver_default();
    test_user_shell_folders_defaults();
    test_keys_and_names();
    test_value_enumeration();
    test_symbolic_links();
    test_hive_persistence();
    test_mount_unmount();
    test_server_and_guest_isolation();
    test_title_hive_migration();
    test_title_package();
    test_invalid_package_preserves_pending();
    test_editor_tombstones();
    test_trial_rollback();
    test_trial_without_legacy_storage();
    return EXIT_SUCCESS;
}
