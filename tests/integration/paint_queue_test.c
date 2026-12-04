#include "win32_test.h"

enum { WINDOW_SIZE = 64, SECOND_WINDOW_LEFT = 128, THREAD_TIMEOUT_MS = 5000 };

static HWND create_window(int left)
{
    HWND window = CreateWindowExW(0, L"STATIC", L"Carafe paint queue", WS_POPUP,
                                  left, 0, WINDOW_SIZE, WINDOW_SIZE,
                                  NULL, NULL, GetModuleHandleW(NULL), NULL);
    CHECK(window);
    ShowWindow(window, SW_SHOWNOACTIVATE);
    CHECK(ValidateRect(window, NULL));
    return window;
}

static DWORD WINAPI observe_foreign_queue(void *unused)
{
    (void)unused;
    CHECK(GetQueueStatus(QS_PAINT) == 0);
    return 0;
}

static void check_foreign_queue(void)
{
    HANDLE thread = CreateThread(NULL, 0, observe_foreign_queue, NULL, 0, NULL);
    CHECK(thread);
    CHECK(WaitForSingleObject(thread, THREAD_TIMEOUT_MS) == WAIT_OBJECT_0);
    DWORD exit_code;
    CHECK(GetExitCodeThread(thread, &exit_code) && exit_code == 0);
    CHECK(CloseHandle(thread));
}

static BOOL has_paint_edge(void)
{
    DWORD status = GetQueueStatus(QS_PAINT);
    return (HIWORD(status) & QS_PAINT) && (LOWORD(status) & QS_PAINT);
}

int wmain(void)
{
    HWND first = create_window(0);
    HWND second = create_window(SECOND_WINDOW_LEFT);
    CHECK(ValidateRect(first, NULL));
    GetQueueStatus(QS_PAINT);
    CHECK(GetQueueStatus(QS_PAINT) == 0);

    CHECK(InvalidateRect(first, NULL, TRUE));
    CHECK(has_paint_edge());
    CHECK(InvalidateRect(second, NULL, TRUE));
    check_foreign_queue();

    MSG message;
    CHECK(PeekMessageW(&message, second, WM_PAINT, WM_PAINT, PM_NOREMOVE));
    CHECK(message.hwnd == second && message.message == WM_PAINT);
    DWORD current = GetQueueStatus(QS_PAINT);
    CHECK((HIWORD(current) & QS_PAINT) && !(LOWORD(current) & QS_PAINT));
    CHECK(ValidateRect(first, NULL));
    CHECK(ValidateRect(second, NULL));
    CHECK(!(HIWORD(GetQueueStatus(QS_PAINT)) & QS_PAINT));

    ShowWindow(second, SW_HIDE);
    CHECK(SetWindowPos(second, NULL, 0, 0, 0, 0,
                       SWP_SHOWWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE));
    CHECK(GetUpdateRect(second, NULL, FALSE));
    CHECK(has_paint_edge());
    CHECK(ValidateRect(second, NULL));
    CHECK(!(HIWORD(GetQueueStatus(QS_PAINT)) & QS_PAINT));
    CHECK(DestroyWindow(second));
    CHECK(DestroyWindow(first));
    puts("paint queue: fresh paint, owner isolation, peek, validation and show ok");
    return 0;
}
