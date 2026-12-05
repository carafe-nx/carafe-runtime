#include "win32_test.h"

#include <wchar.h>

static void check_packaged_contents(const WCHAR *pattern)
{
    WIN32_FIND_DATAW entry;
    HANDLE scan = FindFirstFileW(pattern, &entry);
    CHECK(scan != INVALID_HANDLE_VALUE);
    BOOL found = FALSE;
    do {
        if (!wcscmp(entry.cFileName, L"marker.txt")) {
            found = TRUE;
            break;
        }
    } while (FindNextFileW(scan, &entry));
    CHECK(FindClose(scan));
    CHECK(found);
}

static void check_case_insensitive_file(const WCHAR *directory)
{
    WCHAR path[MAX_PATH];
    CHECK(swprintf(path, MAX_PATH, L"%lsPACKAGED-DIRECTORY\\MARKER.TXT", directory) > 0);
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, NULL);
    CHECK(file != INVALID_HANDLE_VALUE);
    BYTE first_byte;
    DWORD bytes_read;
    CHECK(ReadFile(file, &first_byte, sizeof(first_byte), &bytes_read, NULL));
    CHECK(bytes_read == sizeof(first_byte));
    CHECK(CloseHandle(file));
}

int wmain(void)
{
    static const WCHAR directory_name[] = L"packaged-directory";
    WCHAR directory[MAX_PATH], pattern[MAX_PATH];
    DWORD length = GetModuleFileNameW(NULL, directory, MAX_PATH);
    CHECK(length > 0 && length < MAX_PATH);
    WCHAR *separator = wcsrchr(directory, L'\\');
    CHECK(separator != NULL);
    size_t base_length = (size_t)(separator + 1 - directory);
    directory[base_length] = L'\0';
    check_case_insensitive_file(directory);
    CHECK(base_length + sizeof(directory_name) / sizeof(*directory_name) + 2 <= MAX_PATH);
    memcpy(directory + base_length, directory_name, sizeof(directory_name));
    CHECK(swprintf(pattern, MAX_PATH, L"%ls\\*", directory) > 0);

    check_packaged_contents(pattern);
    BOOL created = CreateDirectoryW(directory, NULL);
    CHECK(!created && GetLastError() == ERROR_ALREADY_EXISTS);
    check_packaged_contents(pattern);
    return 0;
}
