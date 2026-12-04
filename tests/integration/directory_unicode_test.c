#define WIN32_NO_STATUS
#include "win32_test_files.h"
#undef WIN32_NO_STATUS

#include <stddef.h>
#include <ntstatus.h>
#include <winternl.h>

enum { BUFFER_BYTES = 1024, GUARD_BYTE = 0xab };

typedef NTSTATUS (NTAPI *QueryDirectory)(HANDLE, HANDLE, PIO_APC_ROUTINE, PVOID,
                                        PIO_STATUS_BLOCK, PVOID, ULONG,
                                        FILE_INFORMATION_CLASS, BOOLEAN, PUNICODE_STRING, BOOLEAN);

typedef union DirectoryReply {
    FILE_NAMES_INFORMATION names;
    FILE_BOTH_DIR_INFORMATION both;
    unsigned char bytes[BUFFER_BYTES];
} DirectoryReply;

static const wchar_t cyrillic_name[] = L"\u041c\u0410\u042f\u041a.sav";
static const wchar_t cyrillic_mask[] = L"\u043c\u0430\u044f\u043a.SAV";
static const wchar_t accented_name[] = L"\u00e9\u0419.sav";
static const wchar_t accented_mask[] = L"\u00c9\u0439.SAV";
static const wchar_t supplementary_name[] = L"\U0001f600.sav";
static const wchar_t plain_name[] = L"test.sav";
static const wchar_t *const fixture_names[] = {
    cyrillic_name, accented_name, supplementary_name, plain_name
};

static NTSTATUS query(QueryDirectory query_directory, HANDLE handle, const wchar_t *pattern,
                      BOOLEAN restart, FILE_INFORMATION_CLASS information_class,
                      DirectoryReply *reply, ULONG size, IO_STATUS_BLOCK *io)
{
    UNICODE_STRING mask;
    if (pattern) {
        mask.Length = (USHORT)(wcslen(pattern) * sizeof(*pattern));
        mask.MaximumLength = mask.Length + sizeof(*pattern);
        mask.Buffer = (wchar_t *)pattern;
    }
    memset(reply->bytes, GUARD_BYTE, sizeof(reply->bytes));
    *io = (IO_STATUS_BLOCK){0};
    NTSTATUS status = query_directory(handle, NULL, NULL, NULL, io, reply, size,
                                      information_class, TRUE, pattern ? &mask : NULL, restart);
    CHECK(size < sizeof(reply->bytes) && reply->bytes[size] == GUARD_BYTE);
    return status;
}

static HANDLE open_directory(const wchar_t *path)
{
    HANDLE handle = CreateFileW(path, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    CHECK(handle != INVALID_HANDLE_VALUE);
    return handle;
}

static void check_name(const FILE_NAMES_INFORMATION *reply, const wchar_t *expected)
{
    size_t bytes = wcslen(expected) * sizeof(*expected);
    CHECK(reply->NextEntryOffset == 0 && reply->FileNameLength == bytes);
    CHECK(memcmp(reply->FileName, expected, bytes) == 0);
}

static void match_one(QueryDirectory query_directory, const wchar_t *path,
                      const wchar_t *pattern, const wchar_t *expected)
{
    HANDLE handle = open_directory(path);
    DirectoryReply reply;
    IO_STATUS_BLOCK io;
    CHECK(query(query_directory, handle, pattern, TRUE, FileNamesInformation,
                &reply, sizeof(reply.bytes) - 1, &io) == STATUS_SUCCESS);
    CHECK(io.Status == STATUS_SUCCESS);
    check_name(&reply.names, expected);
    CHECK(query(query_directory, handle, NULL, FALSE, FileNamesInformation,
                &reply, sizeof(reply.bytes) - 1, &io) == STATUS_NO_MORE_FILES);
    CHECK(query(query_directory, handle, NULL, TRUE, FileNamesInformation,
                &reply, sizeof(reply.bytes) - 1, &io) == STATUS_SUCCESS);
    check_name(&reply.names, expected);
    CHECK(CloseHandle(handle));
}

static void test_cursor(QueryDirectory query_directory, const wchar_t *path)
{
    HANDLE enumerator = open_directory(path);
    HANDLE missing = open_directory(path);
    DirectoryReply reply;
    IO_STATUS_BLOCK io;
    unsigned int seen = 0;
    for (size_t position = 0; position < ARRAYSIZE(fixture_names); ++position) {
        CHECK(query(query_directory, enumerator, position == 0 ? L"*.SAV" : NULL, position == 0,
                    FileNamesInformation, &reply, sizeof(reply.bytes) - 1, &io) == STATUS_SUCCESS);
        CHECK(io.Status == STATUS_SUCCESS && reply.names.NextEntryOffset == 0);
        size_t index = 0;
        while (index < ARRAYSIZE(fixture_names)) {
            size_t bytes = wcslen(fixture_names[index]) * sizeof(wchar_t);
            if (reply.names.FileNameLength == bytes && memcmp(reply.names.FileName, fixture_names[index], bytes) == 0) {
                break;
            }
            ++index;
        }
        CHECK(index < ARRAYSIZE(fixture_names) && !(seen & (1u << index)));
        seen |= 1u << index;
        if (position == 0) {
            CHECK(query(query_directory, missing, L"missing.sav", TRUE, FileNamesInformation,
                        &reply, sizeof(reply.bytes) - 1, &io) == STATUS_NO_SUCH_FILE);
        }
    }
    CHECK(query(query_directory, enumerator, NULL, FALSE, FileNamesInformation,
                &reply, sizeof(reply.bytes) - 1, &io) == STATUS_NO_MORE_FILES);
    CHECK(query(query_directory, missing, NULL, FALSE, FileNamesInformation,
                &reply, sizeof(reply.bytes) - 1, &io) == STATUS_NO_MORE_FILES);
    CHECK(CloseHandle(missing));
    CHECK(CloseHandle(enumerator));
}

static void test_short_reply(QueryDirectory query_directory, const wchar_t *path)
{
    HANDLE handle = open_directory(path);
    DirectoryReply reply;
    IO_STATUS_BLOCK io;
    ULONG size = offsetof(FILE_BOTH_DIR_INFORMATION, FileName) + 2 * sizeof(wchar_t);
    CHECK(query(query_directory, handle, cyrillic_mask, TRUE, FileBothDirectoryInformation,
                &reply, size, &io) == STATUS_BUFFER_OVERFLOW);
    CHECK(io.Status == STATUS_BUFFER_OVERFLOW && io.Information == size);
    CHECK(reply.both.FileNameLength == (sizeof(cyrillic_name) - sizeof(wchar_t)));
    CHECK(memcmp(reply.both.FileName, cyrillic_name, 2 * sizeof(wchar_t)) == 0);
    CHECK(CloseHandle(handle));
}

int wmain(void)
{
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    CHECK(ntdll);
    QueryDirectory query_directory = (QueryDirectory)GetProcAddress(ntdll, "NtQueryDirectoryFile");
    CHECK(query_directory);

    wchar_t directory[MAX_PATH], path[MAX_PATH];
    create_test_directory(directory);
    for (size_t index = 0; index < ARRAYSIZE(fixture_names); ++index) {
        join_test_path(path, directory, fixture_names[index]);
        write_test_file(path, NULL, 0);
    }
    match_one(query_directory, directory, cyrillic_mask, cyrillic_name);
    match_one(query_directory, directory, accented_mask, accented_name);
    match_one(query_directory, directory, supplementary_name, supplementary_name);
    test_cursor(query_directory, directory);
    test_short_reply(query_directory, directory);
    for (size_t index = 0; index < ARRAYSIZE(fixture_names); ++index) {
        join_test_path(path, directory, fixture_names[index]);
        CHECK(DeleteFileW(path));
    }
    CHECK(RemoveDirectoryW(directory));
    puts("directory Unicode: case folding, UTF-16 replies, independent cursors and restart ok");
    return 0;
}
