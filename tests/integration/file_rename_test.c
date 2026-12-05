#include "win32_test_files.h"

static void check_file_marker(const wchar_t *path, char expected)
{
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    CHECK(file != INVALID_HANDLE_VALUE);
    char contents[2];
    DWORD length;
    CHECK(ReadFile(file, contents, sizeof(contents), &length, NULL));
    CHECK(length == 1 && contents[0] == expected);
    CHECK(CloseHandle(file));
}

int wmain(void)
{
    wchar_t directory[MAX_PATH], source[MAX_PATH], destination[MAX_PATH];
    create_test_directory(directory);
    join_test_path(source, directory, L"source.dat");
    join_test_path(destination, directory, L"destination.dat");

    write_test_file(source, "a", 1);
    CHECK(MoveFileExW(source, destination, MOVEFILE_REPLACE_EXISTING));
    CHECK(GetFileAttributesW(source) == INVALID_FILE_ATTRIBUTES);
    check_file_marker(destination, 'a');

    write_test_file(source, "b", 1);
    CHECK(!MoveFileExW(source, destination, 0));
    check_file_marker(source, 'b');
    check_file_marker(destination, 'a');

    CHECK(MoveFileExW(source, destination, MOVEFILE_REPLACE_EXISTING));
    CHECK(GetFileAttributesW(source) == INVALID_FILE_ATTRIBUTES);
    check_file_marker(destination, 'b');

    CHECK(DeleteFileW(destination));
    CHECK(RemoveDirectoryW(directory));
    puts("file rename: move, no-replace collision and replacement preserve contents");
    return 0;
}
