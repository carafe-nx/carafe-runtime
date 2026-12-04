#include "win32_test.h"

enum {
    KIBIBYTE = 1024,
    MEBIBYTE = 1024 * KIBIBYTE,
    BACKING_BOUNDARY = 2 * MEBIBYTE,
    SECTION_BYTES = 16 * MEBIBYTE,
    ALIAS_BYTES = 8 * MEBIBYTE,
    ALIAS_OFFSET = 4 * MEBIBYTE,
    SENTINEL_BYTES = 512,
    REPEAT_COUNT = 8
};

static const char file_payload[] = "file-backed section";

static void check_zero_pages(const unsigned char *view, SIZE_T size, SIZE_T page_size)
{
    for (SIZE_T offset = 0; offset < size; offset += page_size) {
        CHECK(view[offset] == 0);
    }
    CHECK(view[size - 1] == 0);
}

static void test_anonymous_allocation(SIZE_T page_size)
{
    unsigned char *region = VirtualAlloc(NULL, SECTION_BYTES, MEM_RESERVE, PAGE_NOACCESS);
    CHECK(region);
    unsigned char *boundary = region + BACKING_BOUNDARY - page_size;
    SIZE_T size = 2 * page_size;
    CHECK(VirtualAlloc(boundary, size, MEM_COMMIT, PAGE_READWRITE) == boundary);
    check_zero_pages(boundary, size, page_size);
    memset(boundary, 0x37, size);
    CHECK(VirtualFree(boundary, size, MEM_DECOMMIT));
    CHECK(VirtualAlloc(boundary, size, MEM_COMMIT, PAGE_READWRITE) == boundary);
    check_zero_pages(boundary, size, page_size);
    CHECK(VirtualFree(region, 0, MEM_RELEASE));
}

static void test_section_aliases(SIZE_T page_size)
{
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                        0, SECTION_BYTES, NULL);
    CHECK(section);
    unsigned char *first = MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, ALIAS_BYTES);
    CHECK(first);
    unsigned char *second = MapViewOfFile(section, FILE_MAP_WRITE, 0, ALIAS_OFFSET, ALIAS_BYTES);
    CHECK(second);
    check_zero_pages(second, ALIAS_BYTES, page_size);

    SIZE_T offset = BACKING_BOUNDARY - SENTINEL_BYTES / 2;
    unsigned char sentinel[SENTINEL_BYTES];
    memset(sentinel, 0x53, sizeof(sentinel));
    memcpy(first + ALIAS_OFFSET + offset, sentinel, sizeof(sentinel));
    CHECK(memcmp(second + offset, sentinel, sizeof(sentinel)) == 0);

    CHECK(MapViewOfFileEx(section, FILE_MAP_WRITE, 0, 0, ALIAS_BYTES, first) == NULL);
    CHECK(memcmp(second + offset, sentinel, sizeof(sentinel)) == 0);
    CHECK(UnmapViewOfFile(first));
    CHECK(MapViewOfFileEx(section, FILE_MAP_WRITE, 0, 0, ALIAS_BYTES, first) == first);
    CHECK(CloseHandle(section));
    CHECK(memcmp(first + ALIAS_OFFSET + offset, sentinel, sizeof(sentinel)) == 0);
    CHECK(UnmapViewOfFile(first));
    CHECK(memcmp(second + offset, sentinel, sizeof(sentinel)) == 0);
    CHECK(UnmapViewOfFile(second));
}

static void test_file_backing(void)
{
    wchar_t temporary[MAX_PATH], path[MAX_PATH];
    DWORD length = GetTempPathW(MAX_PATH, temporary);
    CHECK(length > 0 && length < MAX_PATH);
    CHECK(GetTempFileNameW(temporary, L"csm", 0, path));

    HANDLE file = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    CHECK(file != INVALID_HANDLE_VALUE);
    HANDLE section = CreateFileMappingW(file, NULL, PAGE_READWRITE, 0, BACKING_BOUNDARY, NULL);
    CHECK(section);
    char *writer = MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, 0);
    const char *reader = MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0);
    CHECK(writer && reader);
    CHECK(CloseHandle(file));
    CHECK(CloseHandle(section));

    memcpy(writer, file_payload, sizeof(file_payload));
    CHECK(FlushViewOfFile(writer, sizeof(file_payload)));
    CHECK(UnmapViewOfFile(writer));
    CHECK(memcmp(reader, file_payload, sizeof(file_payload)) == 0);
    CHECK(UnmapViewOfFile(reader));

    file = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, NULL,
                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    CHECK(file != INVALID_HANDLE_VALUE);
    CHECK(FlushFileBuffers(file));
    char contents[sizeof(file_payload)];
    DWORD bytes_read;
    CHECK(ReadFile(file, contents, sizeof(contents), &bytes_read, NULL));
    CHECK(bytes_read == sizeof(contents) && memcmp(contents, file_payload, sizeof(contents)) == 0);
    CHECK(CloseHandle(file));
    CHECK(DeleteFileW(path));
}

int wmain(void)
{
    SYSTEM_INFO system;
    GetSystemInfo(&system);
    CHECK(system.dwPageSize != 0 && BACKING_BOUNDARY % system.dwPageSize == 0);
    for (unsigned int attempt = 0; attempt < REPEAT_COUNT; ++attempt) {
        test_anonymous_allocation(system.dwPageSize);
        test_section_aliases(system.dwPageSize);
    }
    test_file_backing();
    puts("section memory: anonymous commit, shared views, rollback and file backing ok");
    return 0;
}
