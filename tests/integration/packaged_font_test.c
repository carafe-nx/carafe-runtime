#include "win32_test.h"

#include <wchar.h>

int wmain(void)
{
    static const WCHAR font_name[] = L"packaged-font.ttf";
    WCHAR path[MAX_PATH];
    DWORD length = GetModuleFileNameW(NULL, path, MAX_PATH);
    CHECK(length > 0 && length < MAX_PATH);
    WCHAR *separator = wcsrchr(path, L'\\');
    CHECK(separator != NULL);
    size_t directory_length = (size_t)(separator + 1 - path);
    CHECK(directory_length + sizeof(font_name) / sizeof(*font_name) <= MAX_PATH);
    memcpy(path + directory_length, font_name, sizeof(font_name));
    DWORD attributes = GetFileAttributesW(path);
    CHECK(attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY));
    CHECK(AddFontResourceExW(path, FR_PRIVATE, NULL) > 0);
    return 0;
}
