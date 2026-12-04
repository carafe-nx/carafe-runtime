#include "wine_bridge_internal.h"

typedef struct UnixLibrary {
    const char *name;
    const TranslationUnixEntry *entries;
    const unsigned int *linked_count;
    size_t builtin_count;
} UnixLibrary;

#if defined(__ELF__)
extern const TranslationUnixEntry wine_nx_ws2_32_unix_funcs[] __attribute__((weak));
extern const unsigned int wine_nx_ws2_32_wow64_unix_count __attribute__((weak));
extern const TranslationUnixEntry wine_nx_ws2_32_wow64_unix_funcs[] __attribute__((weak));
extern const TranslationUnixEntry wine_nx_dnsapi_unix_funcs[] __attribute__((weak));
extern const unsigned int wine_nx_dnsapi_wow64_unix_count __attribute__((weak));
extern const TranslationUnixEntry wine_nx_dnsapi_wow64_unix_funcs[] __attribute__((weak));
extern const TranslationUnixEntry wine_nx_crypt32_unix_funcs[] __attribute__((weak));
extern const unsigned int wine_nx_crypt32_wow64_unix_count __attribute__((weak));
extern const TranslationUnixEntry wine_nx_crypt32_wow64_unix_funcs[] __attribute__((weak));
extern const TranslationUnixEntry wine_nx_opengl32_unix_funcs[] __attribute__((weak));
extern const unsigned int wine_nx_opengl32_wow64_unix_count __attribute__((weak));
extern const TranslationUnixEntry wine_nx_opengl32_wow64_unix_funcs[] __attribute__((weak));
extern const TranslationUnixEntry wine_nx_winevulkan_unix_funcs[] __attribute__((weak));
extern const unsigned int wine_nx_winevulkan_wow64_unix_count __attribute__((weak));
extern const TranslationUnixEntry wine_nx_winevulkan_wow64_unix_funcs[] __attribute__((weak));
extern const TranslationUnixEntry wine_nx_audio_unix_funcs[] __attribute__((weak));
extern const unsigned int wine_nx_audio_unix_count __attribute__((weak));
extern const TranslationUnixEntry wine_nx_audio_wow64_unix_funcs[] __attribute__((weak));
extern const unsigned int wine_nx_audio_wow64_unix_count __attribute__((weak));
extern const TranslationUnixEntry wine_nx_wma_unix_funcs[] __attribute__((weak));
extern const unsigned int wine_nx_wma_unix_count __attribute__((weak));
extern const TranslationUnixEntry wine_nx_winedmo_unix_funcs[] __attribute__((weak));
extern const unsigned int wine_nx_winedmo_unix_count __attribute__((weak));
extern const TranslationUnixEntry wine_nx_winedmo_wow64_unix_funcs[] __attribute__((weak));
extern const TranslationUnixEntry wine_nx_media_unix_funcs[] __attribute__((weak));
extern const unsigned int wine_nx_media_unix_count __attribute__((weak));
extern const TranslationUnixEntry wine_nx_media_wow64_unix_funcs[] __attribute__((weak));
extern const TranslationUnixEntry wine_nx_xinput_unix_funcs[] __attribute__((weak));
extern const unsigned int wine_nx_xinput_unix_count __attribute__((weak));
extern const TranslationUnixEntry wine_nx_xinput_wow64_unix_funcs[] __attribute__((weak));
extern const unsigned int wine_nx_xinput_wow64_unix_count __attribute__((weak));
#endif

static const UnixLibrary wine_nx_static_unix_libs[] = {
    {"libarm64ecfex.dll", translation_fex_unix_table, NULL, TRANSLATION_FEX_UNIX_CALL_COUNT},
    {"libwow64fex.dll", translation_fex_unix_table, NULL, TRANSLATION_FEX_UNIX_CALL_COUNT},
#if defined(__ELF__)
    {"ws2_32.dll", wine_nx_ws2_32_unix_funcs, &wine_nx_ws2_32_wow64_unix_count, 0},
    {"dnsapi.dll", wine_nx_dnsapi_unix_funcs, &wine_nx_dnsapi_wow64_unix_count, 0},
    {"crypt32.dll", wine_nx_crypt32_unix_funcs, &wine_nx_crypt32_wow64_unix_count, 0},
    {"opengl32.dll", wine_nx_opengl32_unix_funcs, &wine_nx_opengl32_wow64_unix_count, 0},
    {"winevulkan.dll", wine_nx_winevulkan_unix_funcs, &wine_nx_winevulkan_wow64_unix_count, 0},
    {"winenxaudio.drv", wine_nx_audio_unix_funcs, &wine_nx_audio_unix_count, 0},
    {"wmadmod.dll", wine_nx_wma_unix_funcs, &wine_nx_wma_unix_count, 0},
    {"winedmo.dll", wine_nx_winedmo_unix_funcs, &wine_nx_winedmo_unix_count, 0},
    {"winegstreamer.dll", wine_nx_media_unix_funcs, &wine_nx_media_unix_count, 0},
    {"xinput1_1.dll", wine_nx_xinput_unix_funcs, &wine_nx_xinput_unix_count, 0},
    {"xinput1_3.dll", wine_nx_xinput_unix_funcs, &wine_nx_xinput_unix_count, 0},
    {"xinput1_4.dll", wine_nx_xinput_unix_funcs, &wine_nx_xinput_unix_count, 0},
    {"dinput.dll", wine_nx_xinput_unix_funcs, &wine_nx_xinput_unix_count, 0},
    {"dinput8.dll", wine_nx_xinput_unix_funcs, &wine_nx_xinput_unix_count, 0},
#else
    {"ws2_32.dll", NULL, NULL, 0},
    {"dnsapi.dll", NULL, NULL, 0},
    {"crypt32.dll", NULL, NULL, 0},
    {"opengl32.dll", NULL, NULL, 0},
    {"winevulkan.dll", NULL, NULL, 0},
    {"winenxaudio.drv", NULL, NULL, 0},
    {"wmadmod.dll", NULL, NULL, 0},
    {"winedmo.dll", NULL, NULL, 0},
    {"winegstreamer.dll", NULL, NULL, 0},
    {"xinput1_1.dll", NULL, NULL, 0},
    {"xinput1_3.dll", NULL, NULL, 0},
    {"xinput1_4.dll", NULL, NULL, 0},
    {"dinput.dll", NULL, NULL, 0},
    {"dinput8.dll", NULL, NULL, 0},
#endif
};

static const UnixLibrary wine_nx_static_wow64_unix_libs[] = {
#if defined(__ELF__)
    {"ws2_32.dll", wine_nx_ws2_32_wow64_unix_funcs, &wine_nx_ws2_32_wow64_unix_count, 0},
    {"dnsapi.dll", wine_nx_dnsapi_wow64_unix_funcs, &wine_nx_dnsapi_wow64_unix_count, 0},
    {"crypt32.dll", wine_nx_crypt32_wow64_unix_funcs, &wine_nx_crypt32_wow64_unix_count, 0},
    {"opengl32.dll", wine_nx_opengl32_wow64_unix_funcs, &wine_nx_opengl32_wow64_unix_count, 0},
    {"winevulkan.dll", wine_nx_winevulkan_wow64_unix_funcs, &wine_nx_winevulkan_wow64_unix_count, 0},
    {"winenxaudio.drv", wine_nx_audio_wow64_unix_funcs, &wine_nx_audio_wow64_unix_count, 0},
    {"wmadmod.dll", wine_nx_wma_unix_funcs, &wine_nx_wma_unix_count, 0},
    {"winedmo.dll", wine_nx_winedmo_wow64_unix_funcs, &wine_nx_winedmo_unix_count, 0},
    {"winegstreamer.dll", wine_nx_media_wow64_unix_funcs, &wine_nx_media_unix_count, 0},
    {"xinput1_1.dll", wine_nx_xinput_wow64_unix_funcs, &wine_nx_xinput_wow64_unix_count, 0},
    {"xinput1_3.dll", wine_nx_xinput_wow64_unix_funcs, &wine_nx_xinput_wow64_unix_count, 0},
    {"xinput1_4.dll", wine_nx_xinput_wow64_unix_funcs, &wine_nx_xinput_wow64_unix_count, 0},
    {"dinput.dll", wine_nx_xinput_wow64_unix_funcs, &wine_nx_xinput_wow64_unix_count, 0},
    {"dinput8.dll", wine_nx_xinput_wow64_unix_funcs, &wine_nx_xinput_wow64_unix_count, 0},
    {"xinput1_2.dll", wine_nx_xinput_wow64_unix_funcs, &wine_nx_xinput_wow64_unix_count, 0},
#else
    {"ws2_32.dll", NULL, NULL, 0},
    {"dnsapi.dll", NULL, NULL, 0},
    {"crypt32.dll", NULL, NULL, 0},
    {"opengl32.dll", NULL, NULL, 0},
    {"winevulkan.dll", NULL, NULL, 0},
    {"winenxaudio.drv", NULL, NULL, 0},
    {"wmadmod.dll", NULL, NULL, 0},
    {"winedmo.dll", NULL, NULL, 0},
    {"winegstreamer.dll", NULL, NULL, 0},
    {"xinput1_1.dll", NULL, NULL, 0},
    {"xinput1_3.dll", NULL, NULL, 0},
    {"xinput1_4.dll", NULL, NULL, 0},
    {"dinput.dll", NULL, NULL, 0},
    {"dinput8.dll", NULL, NULL, 0},
    {"xinput1_2.dll", NULL, NULL, 0},
#endif
};

static unsigned char ascii_lower(unsigned char value)
{
    return value >= 'A' && value <= 'Z' ? (unsigned char)(value + 'a' - 'A') : value;
}

static bool dll_name_matches(const char *candidate, const char *key)
{
    while (*candidate && ascii_lower((unsigned char)*candidate) == (unsigned char)*key) {
        ++candidate;
        ++key;
    }
    return !*candidate && !*key;
}

RuntimeStatus wine_bridge_lookup_unix_library(const char *dll_name, bool wow64, WineBridgeUnixTable *out_table)
{
    if (!dll_name || !out_table)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    *out_table = (WineBridgeUnixTable){0};
    const UnixLibrary *libraries = wow64 ? wine_nx_static_wow64_unix_libs : wine_nx_static_unix_libs;
    size_t count = wow64 ? sizeof(wine_nx_static_wow64_unix_libs) / sizeof(*libraries) :
                           sizeof(wine_nx_static_unix_libs) / sizeof(*libraries);
    for (size_t index = 0; index < count; ++index) {
        const UnixLibrary *library = &libraries[index];
        if (!dll_name_matches(dll_name, library->name))
            continue;
        size_t entry_count = library->linked_count ? *library->linked_count : library->builtin_count;
        if (!library->entries || !entry_count)
            return RUNTIME_STATUS_NOT_SUPPORTED;
        *out_table = (WineBridgeUnixTable){.entries = library->entries, .count = entry_count};
        return RUNTIME_STATUS_OK;
    }
    return RUNTIME_STATUS_NOT_FOUND;
}

WineBridgeNtStatus wine_bridge_call_unix_library(const WineBridgeUnixTable *table, uint32_t slot, void *arguments)
{
    if (!table || !table->entries)
        return WINE_BRIDGE_STATUS_INVALID_PARAMETER;
    if (slot >= table->count || !table->entries[slot])
        return WINE_BRIDGE_STATUS_INVALID_SYSTEM_SERVICE;
    return (WineBridgeNtStatus)table->entries[slot](arguments);
}
