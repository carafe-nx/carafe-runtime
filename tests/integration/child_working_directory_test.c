#include "win32_test_files.h"

enum ChildDirectoryResult {
    CHILD_DIRECTORY_UNEXPECTED = 2,
    CHILD_DIRECTORY_OPEN_FAILED,
    CHILD_DIRECTORY_CONTENT_MISMATCH,
    CHILD_DIRECTORY_CLOSE_FAILED,
    CHILD_DIRECTORY_WAIT_FAILED,
    CHILD_DIRECTORY_EXIT_QUERY_FAILED,
    CHILD_DIRECTORY_MARKER_DELETE_FAILED,
    CHILD_DIRECTORY_REMOVE_FAILED
};

static int check_child_directory(const wchar_t *expected)
{
    wchar_t current[MAX_PATH];
    DWORD length = GetCurrentDirectoryW(MAX_PATH, current);
    if (!length || length >= MAX_PATH || lstrcmpiW(current, expected))
        return CHILD_DIRECTORY_UNEXPECTED;

    HANDLE marker = CreateFileW(L"working-directory.dat", GENERIC_READ, FILE_SHARE_READ,
                                NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (marker == INVALID_HANDLE_VALUE)
        return CHILD_DIRECTORY_OPEN_FAILED;
    char content;
    DWORD read;
    BOOL matches = ReadFile(marker, &content, sizeof(content), &read, NULL) && read == sizeof(content) && content == 'c';
    if (!CloseHandle(marker))
        return CHILD_DIRECTORY_CLOSE_FAILED;
    return matches ? 0 : CHILD_DIRECTORY_CONTENT_MISMATCH;
}

int wmain(int argc, wchar_t **argv)
{
    enum { CHILD_WAIT_MILLISECONDS = 10000, COMMAND_CAPACITY = 3 * MAX_PATH };
    if (argc == 3 && !wcscmp(argv[1], L"child"))
        return check_child_directory(argv[2]);
    CHECK(argc == 1);

    wchar_t directory[MAX_PATH], marker[MAX_PATH], executable[MAX_PATH], command[COMMAND_CAPACITY];
    create_test_directory(directory);
    join_test_path(marker, directory, L"working-directory.dat");
    write_test_file(marker, "c", 1);
    DWORD executable_length = GetModuleFileNameW(NULL, executable, MAX_PATH);
    CHECK(executable_length > 0 && executable_length < MAX_PATH);
    int command_length = swprintf(command, COMMAND_CAPACITY, L"\"%ls\" child \"%ls\"", executable, directory);
    CHECK(command_length > 0 && command_length < COMMAND_CAPACITY);

    STARTUPINFOW startup = {.cb = sizeof(startup)};
    PROCESS_INFORMATION process;
    CHECK(CreateProcessW(executable, command, NULL, NULL, FALSE, CREATE_NO_WINDOW,
                         NULL, directory, &startup, &process));
    CHECK(CloseHandle(process.hThread));
    DWORD exit_code;
    if (WaitForSingleObject(process.hProcess, CHILD_WAIT_MILLISECONDS) != WAIT_OBJECT_0)
        return CHILD_DIRECTORY_WAIT_FAILED;
    if (!GetExitCodeProcess(process.hProcess, &exit_code))
        return CHILD_DIRECTORY_EXIT_QUERY_FAILED;
    CHECK(CloseHandle(process.hProcess));
    if (exit_code)
        return (int)exit_code;
    if (!DeleteFileW(marker))
        return CHILD_DIRECTORY_MARKER_DELETE_FAILED;
    if (!RemoveDirectoryW(directory))
        return CHILD_DIRECTORY_REMOVE_FAILED;
    puts("child working directory: explicit path without a final separator");
    return 0;
}
