#ifndef CARAFE_WIN32_INTEGRATION_TEST_H
#define CARAFE_WIN32_INTEGRATION_TEST_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string.h>

static void check(BOOL condition, const char *expression, unsigned int line)
{
    if (!condition) {
        DWORD error = GetLastError();
        fprintf(stderr, "line %u: %s failed (Win32 error %lu)\n", line, expression, error);
        ExitProcess(1);
    }
}

#define CHECK(expression) check(!!(expression), #expression, __LINE__)

#endif
