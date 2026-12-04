#include "win32_test_files.h"

static const char source_contents[] = "source bytes";
static const char destination_contents[] = "different destination bytes";

static void check_contents(const wchar_t *path, const char *expected, size_t size)
{
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    CHECK(file != INVALID_HANDLE_VALUE);
    char contents[sizeof(destination_contents) + 1];
    DWORD length;
    CHECK(size < sizeof(contents));
    CHECK(ReadFile(file, contents, sizeof(contents), &length, NULL));
    CHECK(length == size && memcmp(contents, expected, size) == 0);
    CHECK(CloseHandle(file));
}

static void reject_self_copy(const wchar_t *source, const wchar_t *alias)
{
    CHECK(!CopyFileW(source, alias, FALSE));
    check_contents(source, source_contents, sizeof(source_contents));
    check_contents(alias, source_contents, sizeof(source_contents));
}

int wmain(void)
{
    wchar_t directory[MAX_PATH], source[MAX_PATH], destination[MAX_PATH], alias[MAX_PATH];
    create_test_directory(directory);
    join_test_path(source, directory, L"Source.sav");
    join_test_path(destination, directory, L"DeSTination.sav");
    join_test_path(alias, directory, L".\\sOURCE.SAV");
    write_test_file(source, source_contents, sizeof(source_contents));
    write_test_file(destination, destination_contents, sizeof(destination_contents));

    CHECK(!CopyFileW(source, destination, TRUE));
    check_contents(destination, destination_contents, sizeof(destination_contents));
    CHECK(CopyFileW(source, destination, FALSE));
    check_contents(destination, source_contents, sizeof(source_contents));
    reject_self_copy(source, source);
    reject_self_copy(source, alias);

    CHECK(DeleteFileW(destination));
    CHECK(DeleteFileW(source));
    CHECK(RemoveDirectoryW(directory));
    puts("copy identity: distinct files copy and same-file aliases preserve contents");
    return 0;
}
