#ifndef CARAFE_WIN32_INTEGRATION_TEST_FILES_H
#define CARAFE_WIN32_INTEGRATION_TEST_FILES_H

#include "win32_test.h"
#include <wchar.h>

static void create_test_directory(wchar_t directory[MAX_PATH])
{
    wchar_t temporary[MAX_PATH];
    DWORD length = GetTempPathW(MAX_PATH, temporary);
    CHECK(length > 0 && length < MAX_PATH);
    CHECK(GetTempFileNameW(temporary, L"crt", 0, directory));
    CHECK(DeleteFileW(directory));
    CHECK(CreateDirectoryW(directory, NULL));
}

static void join_test_path(wchar_t path[MAX_PATH], const wchar_t *directory, const wchar_t *name)
{
    int length = swprintf(path, MAX_PATH, L"%ls\\%ls", directory, name);
    CHECK(length > 0 && length < MAX_PATH);
}

static void write_test_file(const wchar_t *path, const char *contents, DWORD size)
{
    HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    CHECK(file != INVALID_HANDLE_VALUE);
    if (size != 0) {
        DWORD written;
        CHECK(WriteFile(file, contents, size, &written, NULL) && written == size);
    }
    CHECK(CloseHandle(file));
}

#endif
