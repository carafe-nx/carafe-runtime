#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "runtime.h"
#include "memory.h"
#include "processes.h"
#include "synchronization.h"
#include "windowing.h"

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
        exit(EXIT_FAILURE); \
    } \
} while (0)
#define OK(expression) CHECK((expression) == RUNTIME_STATUS_OK)

struct GuestProcess {
    uint32_t process_id;
};

static GuestProcessRecord process_record;

RuntimeStatus processes_guest_process_query(RuntimeContext *context, uint32_t caller_id,
                                            ServerHandle handle, GuestProcessRecord *out_record)
{
    CHECK(context && handle == GUEST_CURRENT_PROCESS_HANDLE && caller_id == process_record.process_id);
    *out_record = process_record;
    return RUNTIME_STATUS_OK;
}

enum {
    FIRST_THREAD = 11,
    SECOND_THREAD = 22,
    THIRD_THREAD = 33,
    TEST_MESSAGE = 0x0401,
    TEXT_FORMAT = 1,
    TEST_HOOK = 3
};

static const WindowingRectangle full_bounds = { 0, 0, 100, 100 };

static RuntimeContext *start_runtime(void)
{
    static const RuntimeModule logging = { .name = "logging" };
    static const RuntimeModule graphics = { .name = "graphics" };
    static const RuntimeModule processes = { .name = "processes" };
    RuntimeContext *context;
    OK(runtime_create(&context));
    OK(runtime_register_module(context, &logging));
    OK(runtime_register_module(context, &synchronization_module));
    OK(runtime_register_module(context, &graphics));
    OK(runtime_register_module(context, &processes));
    OK(runtime_register_module(context, &carafe_module_memory));
    OK(runtime_register_module(context, &windowing_module));
    OK(runtime_initialize(context));
    return context;
}

static void bind_guest_with_parent(RuntimeContext *context, GuestProcess *guest, const GuestProcess *parent)
{
    OK(runtime_notify_process_created(context, guest));
    process_record = (GuestProcessRecord){
        .process_id = guest->process_id, .parent_process_id = parent ? parent->process_id : 0
    };
    OK(windowing_bind_process(context, guest, guest->process_id));
}

static void bind_guest(RuntimeContext *context, GuestProcess *guest)
{
    bind_guest_with_parent(context, guest, NULL);
}

static WindowingHandle create_window(RuntimeContext *context, GuestProcess *process, uint32_t thread,
                                     WindowingHandle parent, WindowingRectangle bounds)
{
    WindowingHandle window;
    WindowingCreateWindow create = { thread, parent, bounds, true };
    OK(windowing_create_window(context, process, &create, &window));
    return window;
}

static WindowingHandle create_window_on_bus(RuntimeContext *context, GuestProcess *process)
{
    WindowingCreateWindow create = { FIRST_THREAD, 0, full_bounds, true };
    ServerRequest request = { WINDOWING_CREATE_WINDOW, &create, sizeof(create) };
    WindowingHandle window;
    ServerReply reply = { &window, sizeof(window), 0 };
    OK(server_bus_dispatch(runtime_server_bus(context), context, process, &request, &reply));
    CHECK(reply.size == sizeof(window));
    CHECK(window != SERVER_HANDLE_INVALID);
    request.size--;
    CHECK(server_bus_dispatch(runtime_server_bus(context), context, process, &request, &reply) ==
          RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK(reply.size == 0);
    return window;
}

static void test_default_desktop_inheritance(RuntimeContext *context)
{
    GuestProcess parent = { 601 }, child = { 602 };
    bind_guest(context, &parent);
    WindowingDesktopScope scope;
    OK(windowing_get_scope(context, &parent, 0, &scope));
    WindowingHandle desktop;
    OK(windowing_desktop(context, &parent, scope.station, "Default", false, &desktop));
    CHECK(desktop == scope.desktop);
    OK(windowing_desktop(context, &parent, scope.station, "Startup", true, &desktop));
    OK(windowing_select_desktop(context, &parent, 0, desktop));
    bind_guest_with_parent(context, &child, &parent);
    OK(runtime_notify_process_exited(context, &parent));

    WindowingDesktopScope inherited;
    OK(windowing_get_scope(context, &child, FIRST_THREAD, &inherited));
    CHECK(inherited.station == scope.station && inherited.desktop == desktop);
    OK(windowing_select_desktop(context, &child, FIRST_THREAD, desktop));
    WindowingHandle window = create_window_on_bus(context, &child);
    WindowingWindowInfo info;
    OK(windowing_get_window(context, &child, window, &info));
    CHECK(info.desktop == desktop);
    OK(runtime_notify_process_exited(context, &child));
}

static void test_desktop_locator(RuntimeContext *context)
{
    GuestProcess parent = { 611 }, child = { 612 }, other = { 613 };
    bind_guest(context, &parent);
    bind_guest_with_parent(context, &child, &parent);
    bind_guest(context, &other);
    WindowingDesktopScope scope;
    OK(windowing_get_scope(context, &parent, 0, &scope));
    WindowingDesktopLocator locator = {17, 256}, actual;
    CHECK(windowing_get_desktop_locator(context, &parent, scope.desktop, &actual) == RUNTIME_STATUS_NOT_FOUND);
    OK(windowing_set_desktop_locator(context, &parent, scope.desktop, locator));
    OK(windowing_set_desktop_locator(context, &child, scope.desktop, locator));
    CHECK(windowing_set_desktop_locator(context, &child, scope.desktop, (WindowingDesktopLocator){18, 512}) ==
          RUNTIME_STATUS_ALREADY_EXISTS);
    OK(windowing_get_desktop_locator(context, &child, scope.desktop, &actual));
    CHECK(actual.id == locator.id && actual.offset == locator.offset);
    CHECK(windowing_get_desktop_locator(context, &other, scope.desktop, &actual) == RUNTIME_STATUS_NOT_FOUND);
    OK(runtime_notify_process_exited(context, &other));
    OK(runtime_notify_process_exited(context, &child));
    OK(runtime_notify_process_exited(context, &parent));
}

static void test_guest_isolation(RuntimeContext *context)
{
    GuestProcess first = { 101 }, second = { 102 }, relaunched = { 101 };
    bind_guest(context, &first);
    WindowingDesktopScope first_scope;
    OK(windowing_get_scope(context, &first, FIRST_THREAD, &first_scope));
    CHECK(first_scope.station && first_scope.desktop && first_scope.station != first_scope.desktop);
    WindowingHandle default_station;
    OK(windowing_station(context, &first, "winsta0", false, &default_station));
    CHECK(default_station == first_scope.station);

    WindowingHandle first_window = create_window_on_bus(context, &first);
    WindowingHandle first_child = create_window(context, &first, FIRST_THREAD, first_window, full_bounds);
    WindowingHandle private_desktop;
    OK(windowing_desktop(context, &first, first_scope.station, "Private", true, &private_desktop));
    WindowingHandle same_desktop;
    CHECK(windowing_desktop(context, &first, first_scope.station, "private", true, &same_desktop) ==
          RUNTIME_STATUS_ALREADY_EXISTS);
    CHECK(same_desktop == private_desktop);
    OK(windowing_select_desktop(context, &first, SECOND_THREAD, private_desktop));
    WindowingDesktopScope alternate_scope;
    OK(windowing_get_scope(context, &first, SECOND_THREAD, &alternate_scope));
    CHECK(alternate_scope.desktop == private_desktop && alternate_scope.station == first_scope.station);
    WindowingCreateWindow bad_parent = { SECOND_THREAD, first_window, full_bounds, true };
    WindowingHandle unused;
    CHECK(windowing_create_window(context, &first, &bad_parent, &unused) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(windowing_select_desktop(context, &first, FIRST_THREAD, private_desktop) == RUNTIME_STATUS_BUSY);

    bind_guest(context, &second);
    WindowingDesktopScope second_scope;
    OK(windowing_get_scope(context, &second, FIRST_THREAD, &second_scope));
    CHECK(second_scope.station != first_scope.station && second_scope.desktop != first_scope.desktop);
    CHECK(windowing_desktop(context, &second, first_scope.station, "Private", false, &unused) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(windowing_select_desktop(context, &second, FIRST_THREAD, first_scope.desktop) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(windowing_destroy_window(context, &second, first_window) == RUNTIME_STATUS_NOT_FOUND);
    WindowingHandle second_window = create_window_on_bus(context, &second);
    WindowingMessage marker = { .window = second_window, .code = TEST_MESSAGE };
    OK(windowing_post_message(context, &second, FIRST_THREAD, &marker));
    OK(windowing_post_quit(context, &first, FIRST_THREAD, 55));

    OK(runtime_notify_process_exited(context, &first));
    WindowingWindowInfo info;
    CHECK(windowing_get_window(context, &first, first_child, &info) == RUNTIME_STATUS_NOT_FOUND);
    OK(windowing_get_window(context, &second, second_window, &info));
    CHECK(info.desktop == second_scope.desktop);
    WindowingMessageFilter filter = { .thread_id = FIRST_THREAD, .remove = true };
    OK(windowing_get_message(context, &second, &filter, &marker));
    CHECK(marker.window == second_window && marker.code == TEST_MESSAGE);

    bind_guest(context, &relaunched);
    WindowingDesktopScope fresh_scope;
    OK(windowing_get_scope(context, &relaunched, FIRST_THREAD, &fresh_scope));
    CHECK(fresh_scope.station != first_scope.station && fresh_scope.desktop != first_scope.desktop);
    CHECK(windowing_get_window(context, &relaunched, first_window, &info) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(windowing_get_message(context, &relaunched, &filter, &marker) == RUNTIME_STATUS_NOT_FOUND);
    WindowingHandle fresh_window = create_window_on_bus(context, &relaunched);
    CHECK(fresh_window != first_window && fresh_window != second_window && fresh_window != first_child);

    OK(runtime_notify_process_exited(context, &relaunched));
    OK(runtime_notify_process_exited(context, &second));
}

static void expect_wait(ServerObject *object, SynchronizationThread *thread, SynchronizationWaitReason expected)
{
    SynchronizationSelectRequest request = { .thread = thread, .objects = &object, .count = 1 };
    SynchronizationWaitResult result;
    OK(synchronization_select(&request, &result));
    CHECK(result.reason == expected);
}

static WindowingMessage take_message(RuntimeContext *context, GuestProcess *guest, uint32_t thread_id)
{
    WindowingMessageFilter filter = { .thread_id = thread_id, .remove = true };
    WindowingMessage message;
    OK(windowing_get_message(context, guest, &filter, &message));
    return message;
}

static void test_show_update_region(RuntimeContext *context)
{
    enum { VISIBLE_STYLE = 0x10000000 };
    GuestProcess guest = {202};
    bind_guest(context, &guest);
    WindowingRectangle bounds = {128, 0, 192, 64};
    WindowingHandle window = create_window(context, &guest, FIRST_THREAD, 0, bounds);
    WindowingHandle sibling = create_window(context, &guest, FIRST_THREAD, 0, full_bounds);
    WindowingWindowGeometry geometry = {bounds, bounds, bounds, bounds, WINDOWING_WINDOW_PAINT_SURFACE};
    WindowingHandle surface, target;
    WindowingRectangle rectangles[4];
    size_t region_bytes;
    WindowingPaint paint;
    SynchronizationThread *waiter;
    ServerObject *owner_queue, *foreign_queue;
    OK(synchronization_thread_create(synchronization_get_domain(context), &waiter));
    OK(windowing_get_queue_waitable(context, &guest, FIRST_THREAD, &owner_queue));
    OK(windowing_get_queue_waitable(context, &guest, SECOND_THREAD, &foreign_queue));
    OK(windowing_set_queue_mask(context, &guest, FIRST_THREAD, 0, WINDOWING_QUEUE_PAINT));
    OK(windowing_set_queue_mask(context, &guest, SECOND_THREAD, 0, WINDOWING_QUEUE_PAINT));
    OK(windowing_position_user_window(context, &guest, window, geometry, false, true, WINDOWING_STACK_UNCHANGED,
                                      0, &surface));
    expect_wait(owner_queue, waiter, SYNCHRONIZATION_TIMED_OUT);
    uint32_t style, extended_style;
    OK(windowing_user_window_styles(context, &guest, window, false, &style, &extended_style));
    CHECK(!(style & VISIBLE_STYLE));
    OK(windowing_position_user_window(context, &guest, window, geometry, true, false, WINDOWING_STACK_TOP,
                                      0, &surface));
    CHECK(surface == window);
    WindowingWindowInfo window_info;
    OK(windowing_get_window(context, &guest, window, &window_info));
    CHECK(window_info.next_sibling == sibling);
    OK(windowing_user_window_styles(context, &guest, window, false, &style, &extended_style));
    CHECK(style & VISIBLE_STYLE);
    expect_wait(owner_queue, waiter, SYNCHRONIZATION_SIGNALED);
    expect_wait(foreign_queue, waiter, SYNCHRONIZATION_TIMED_OUT);
    OK(windowing_query_paint(context, &guest, window, 0, 0, false, true,
                             rectangles, sizeof(rectangles), &region_bytes, &target, &paint));
    CHECK(target == window && paint.has_bounds && !paint.flags && region_bytes == sizeof(bounds));
    CHECK(!memcmp(&rectangles[0], &bounds, sizeof(bounds)));
    OK(windowing_query_paint(context, &guest, window, 0, WINDOWING_PAINT_BOUNDS, false, false, NULL, 0, &region_bytes,
                             &target, &paint));
    CHECK(target == window && paint.has_bounds && paint.flags == WINDOWING_PAINT_BOUNDS && !region_bytes);
    WindowingQueueStatus queue;
    OK(windowing_get_queue_status(context, &guest, SECOND_THREAD, 0, &queue));
    CHECK(!(queue.wake_bits & WINDOWING_QUEUE_PAINT));
    WindowingMessageFilter filter = {.thread_id = FIRST_THREAD, .window = window,
        .categories = WINDOWING_QUEUE_PAINT, .first_code = WINDOWING_WM_PAINT, .last_code = WINDOWING_WM_PAINT};
    WindowingMessage message;
    OK(windowing_get_message(context, &guest, &filter, &message));
    CHECK(message.window == window && message.code == WINDOWING_WM_PAINT);
    expect_wait(owner_queue, waiter, SYNCHRONIZATION_TIMED_OUT);
    filter.remove = true;
    OK(windowing_get_message(context, &guest, &filter, &message));
    CHECK(message.window == window && message.code == WINDOWING_WM_PAINT);
    WindowingRectangle partial = {16, 0, 48, 64};
    OK(windowing_redraw_client(context, &guest, window, 0, false, true, false, false, false, &partial, 1));
    CHECK(windowing_query_paint(context, &guest, window, 0, WINDOWING_PAINT_BOUNDS, false, true,
         rectangles, sizeof(rectangles[0]), &region_bytes, &target, &paint) == RUNTIME_STATUS_LIMIT_REACHED);
    CHECK(region_bytes == 2 * sizeof(rectangles[0]));
    OK(windowing_query_paint(context, &guest, window, 0, WINDOWING_PAINT_BOUNDS, false, true,
                             rectangles, sizeof(rectangles), &region_bytes, &target, &paint));
    CHECK(target == window && paint.has_bounds && paint.flags == WINDOWING_PAINT_BOUNDS);
    CHECK(region_bytes == 2 * sizeof(rectangles[0]));
    CHECK(rectangles[0].left == bounds.left && rectangles[0].right == bounds.left + partial.left);
    CHECK(rectangles[1].left == bounds.left + partial.right && rectangles[1].right == bounds.right);
    CHECK(windowing_get_message(context, &guest, &filter, &message) == RUNTIME_STATUS_NOT_FOUND);
    OK(windowing_get_queue_status(context, &guest, FIRST_THREAD, 0, &queue));
    CHECK(!(queue.wake_bits & WINDOWING_QUEUE_PAINT));

    OK(windowing_redraw_client(context, &guest, window, WINDOWING_PAINT_INTERNAL, false, false,
                               false, false, false, NULL, 0));
    OK(windowing_get_message(context, &guest, &filter, &message));
    CHECK(windowing_get_message(context, &guest, &filter, &message) == RUNTIME_STATUS_NOT_FOUND);
    OK(synchronization_thread_destroy(waiter));
    server_object_release(owner_queue);
    server_object_release(foreign_queue);
    OK(runtime_notify_process_exited(context, &guest));
}

static void test_queue_and_paint(RuntimeContext *context)
{
    GuestProcess guest = { 201 };
    bind_guest(context, &guest);
    WindowingHandle parent = create_window(context, &guest, FIRST_THREAD, 0, full_bounds);
    WindowingRectangle child_bounds = { 4, 4, 80, 80 };
    WindowingHandle child = create_window(context, &guest, FIRST_THREAD, parent, child_bounds);
    WindowingWindowInfo tree;
    OK(windowing_get_window(context, &guest, parent, &tree));
    CHECK(tree.first_child == child);
    OK(windowing_get_window(context, &guest, child, &tree));
    CHECK(tree.window.parent == parent);

    SynchronizationThread *waiting_thread;
    OK(synchronization_thread_create(synchronization_get_domain(context), &waiting_thread));
    ServerObject *waitable;
    OK(windowing_get_queue_waitable(context, &guest, FIRST_THREAD, &waitable));
    OK(windowing_set_queue_mask(context, &guest, FIRST_THREAD, 0, WINDOWING_QUEUE_PAINT));
    expect_wait(waitable, waiting_thread, SYNCHRONIZATION_TIMED_OUT);

    WindowingInvalidation invalidate = { .window = parent, .bounds = { -10, -5, 10, 10 },
        .flags = WINDOWING_PAINT_ERASE | WINDOWING_PAINT_CHILDREN };
    OK(windowing_invalidate(context, &guest, &invalidate));
    expect_wait(waitable, waiting_thread, SYNCHRONIZATION_SIGNALED);
    WindowingQueueStatus queue;
    OK(windowing_get_queue_status(context, &guest, FIRST_THREAD, WINDOWING_QUEUE_PAINT, &queue));
    CHECK(queue.wake_bits == WINDOWING_QUEUE_PAINT && queue.changed_bits == WINDOWING_QUEUE_PAINT);
    expect_wait(waitable, waiting_thread, SYNCHRONIZATION_TIMED_OUT);
    invalidate.bounds = (WindowingRectangle){ 20, 20, 50, 50 };
    invalidate.flags |= WINDOWING_PAINT_FRAME;
    OK(windowing_invalidate(context, &guest, &invalidate));
    expect_wait(waitable, waiting_thread, SYNCHRONIZATION_SIGNALED);
    WindowingMessageFilter peek = { .thread_id = FIRST_THREAD, .categories = WINDOWING_QUEUE_PAINT };
    WindowingMessage paint_message;
    OK(windowing_get_message(context, &guest, &peek, &paint_message));
    CHECK(paint_message.code == WINDOWING_WM_PAINT && paint_message.window == parent);
    expect_wait(waitable, waiting_thread, SYNCHRONIZATION_TIMED_OUT);
    OK(windowing_get_queue_status(context, &guest, FIRST_THREAD, 0, &queue));
    CHECK(queue.wake_bits == WINDOWING_QUEUE_PAINT && !queue.changed_bits);
    OK(windowing_invalidate(context, &guest, &invalidate));
    expect_wait(waitable, waiting_thread, SYNCHRONIZATION_SIGNALED);

    WindowingTimer timer = { .thread_id = FIRST_THREAD, .window = parent, .identifier = 7,
        .period_ms = 25, .callback = 123 };
    uint64_t timer_id;
    OK(windowing_set_timer(context, &guest, &timer, &timer_id));
    CHECK(timer_id == timer.identifier);
    OK(windowing_get_queue_status(context, &guest, FIRST_THREAD, 0, &queue));
    CHECK(queue.next_timer_ms == 25 && !(queue.wake_bits & WINDOWING_QUEUE_TIMER));
    OK(windowing_advance_timers(context, 60));

    WindowingMessage message = { .window = child, .parameter = 42, .code = TEST_MESSAGE };
    OK(windowing_post_message(context, &guest, FIRST_THREAD, &message));
    OK(windowing_post_quit(context, &guest, FIRST_THREAD, 12));
    OK(windowing_submit_key(context, &guest, child, &(WindowingKeyInput){ 'A', 30, true, false }));
    uint64_t token;
    OK(windowing_send_message(context, &guest, SECOND_THREAD, &message, &token));
    uint32_t expected = WINDOWING_QUEUE_SENT | WINDOWING_QUEUE_POSTED | WINDOWING_QUEUE_KEY |
                        WINDOWING_QUEUE_PAINT | WINDOWING_QUEUE_TIMER;
    OK(windowing_get_queue_status(context, &guest, FIRST_THREAD, WINDOWING_QUEUE_ALL, &queue));
    CHECK((queue.wake_bits & expected) == expected && (queue.changed_bits & expected) == expected);
    expect_wait(waitable, waiting_thread, SYNCHRONIZATION_TIMED_OUT);

    WindowingMessageFilter filter = { .thread_id = FIRST_THREAD, .categories = WINDOWING_QUEUE_TIMER,
        .first_code = WINDOWING_WM_TIMER, .last_code = WINDOWING_WM_TIMER };
    OK(windowing_get_message(context, &guest, &filter, &message));
    CHECK(message.category == WINDOWING_QUEUE_SENT && message.send_token == token);
    OK(windowing_reply_message(context, &guest, FIRST_THREAD, token, 99));
    OK(windowing_get_queue_status(context, &guest, SECOND_THREAD, 0, &queue));
    CHECK(queue.wake_bits == WINDOWING_QUEUE_SEND_RESULT);
    uint64_t result;
    OK(windowing_take_send_result(context, &guest, SECOND_THREAD, token, &result));
    CHECK(result == 99);
    message = take_message(context, &guest, FIRST_THREAD);
    CHECK(message.window == child && message.code == TEST_MESSAGE && message.category == WINDOWING_QUEUE_POSTED);
    message = take_message(context, &guest, FIRST_THREAD);
    CHECK(message.code == WINDOWING_WM_QUIT && message.parameter == 12);
    message = take_message(context, &guest, FIRST_THREAD);
    CHECK(message.code == WINDOWING_WM_KEYDOWN && message.category == WINDOWING_QUEUE_KEY && message.parameter == 'A');
    message = take_message(context, &guest, FIRST_THREAD);
    CHECK(message.window == parent && message.code == WINDOWING_WM_PAINT);
    message = take_message(context, &guest, FIRST_THREAD);
    CHECK(message.window == parent && message.code == WINDOWING_WM_PAINT);
    WindowingPaint paint;
    OK(windowing_take_paint(context, &guest, parent, &paint));
    CHECK(paint.has_bounds && paint.bounds.left == 0 && paint.bounds.top == 0 &&
          paint.bounds.right == 50 && paint.bounds.bottom == 50);
    CHECK(paint.flags == (WINDOWING_PAINT_ERASE | WINDOWING_PAINT_FRAME));
    message = take_message(context, &guest, FIRST_THREAD);
    CHECK(message.window == child && message.code == WINDOWING_WM_PAINT);
    OK(windowing_take_paint(context, &guest, child, &paint));
    CHECK(paint.has_bounds && paint.bounds.left == 4 && paint.bounds.top == 4 && paint.bounds.right == 50);
    message = take_message(context, &guest, FIRST_THREAD);
    CHECK(message.code == WINDOWING_WM_TIMER && message.parameter == timer_id && message.detail == 123);
    OK(windowing_get_queue_status(context, &guest, FIRST_THREAD, 0, &queue));
    CHECK(!queue.wake_bits && queue.next_timer_ms == 75);
    OK(windowing_kill_timer(context, &guest, FIRST_THREAD, parent, timer_id));
    OK(windowing_get_queue_status(context, &guest, FIRST_THREAD, 0, &queue));
    CHECK(queue.next_timer_ms == WINDOWING_NO_TIMER_DEADLINE);

    OK(windowing_position_window(context, &guest, parent, (WindowingRectangle){ 20, 10, 120, 110 }, true));
    OK(windowing_get_window(context, &guest, child, &tree));
    CHECK(tree.window.bounds.left == 24 && tree.window.bounds.top == 14);
    message = take_message(context, &guest, FIRST_THREAD);
    CHECK(message.window == parent && message.code == WINDOWING_WM_PAINT);
    OK(windowing_take_paint(context, &guest, parent, &paint));
    message = take_message(context, &guest, FIRST_THREAD);
    CHECK(message.window == child && message.code == WINDOWING_WM_PAINT);
    OK(windowing_take_paint(context, &guest, child, &paint));
    CHECK(paint.has_bounds && paint.bounds.left == 24 && paint.bounds.top == 14);

    OK(windowing_send_message(context, &guest, SECOND_THREAD,
                              &(WindowingMessage){ .window = child, .code = TEST_MESSAGE }, &token));
    WindowingHandle surviving_child = create_window(context, &guest, THIRD_THREAD, child, child_bounds);
    OK(windowing_exit_thread(context, &guest, FIRST_THREAD));
    CHECK(windowing_take_send_result(context, &guest, SECOND_THREAD, token, &result) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(windowing_get_window(context, &guest, child, &tree) == RUNTIME_STATUS_NOT_FOUND);
    OK(windowing_get_window(context, &guest, surviving_child, &tree));
    CHECK(!tree.window.parent);
    expect_wait(waitable, waiting_thread, SYNCHRONIZATION_SIGNALED);
    OK(synchronization_thread_destroy(waiting_thread));
    server_object_release(waitable);
    OK(runtime_notify_process_exited(context, &guest));
}

static void test_clipboard_and_hooks(RuntimeContext *context)
{
    GuestProcess owner = { 301 }, other = { 302 }, relaunched = { 301 };
    bind_guest(context, &owner);
    bind_guest(context, &other);
    WindowingHandle owner_window = create_window_on_bus(context, &owner);
    WindowingHandle other_window = create_window_on_bus(context, &other);
    const char text[] = "clipboard payload";
    char copy[sizeof(text)];
    size_t size;
    CHECK(windowing_set_clipboard(context, &owner, FIRST_THREAD, TEXT_FORMAT, text, sizeof(text)) ==
          RUNTIME_STATUS_PERMISSION_DENIED);
    OK(windowing_open_clipboard(context, &owner, FIRST_THREAD, owner_window));
    CHECK(windowing_open_clipboard(context, &owner, SECOND_THREAD, owner_window) == RUNTIME_STATUS_BUSY);
    OK(windowing_empty_clipboard(context, &owner, FIRST_THREAD));
    OK(windowing_set_clipboard(context, &owner, FIRST_THREAD, TEXT_FORMAT, text, sizeof(text)));
    CHECK(windowing_get_clipboard(context, &owner, FIRST_THREAD, TEXT_FORMAT, NULL, 0, &size) ==
          RUNTIME_STATUS_LIMIT_REACHED);
    CHECK(size == sizeof(text));
    OK(windowing_get_clipboard(context, &owner, FIRST_THREAD, TEXT_FORMAT, copy, sizeof(copy), &size));
    CHECK(memcmp(text, copy, size) == 0);

    OK(windowing_open_clipboard(context, &other, FIRST_THREAD, other_window));
    CHECK(windowing_get_clipboard(context, &other, FIRST_THREAD, TEXT_FORMAT, copy, sizeof(copy), &size) ==
          RUNTIME_STATUS_NOT_FOUND);
    OK(windowing_empty_clipboard(context, &other, FIRST_THREAD));
    OK(windowing_set_clipboard(context, &other, FIRST_THREAD, TEXT_FORMAT, text, sizeof(text)));
    OK(windowing_close_clipboard(context, &other, FIRST_THREAD));

    WindowingHook hook = { .thread_id = FIRST_THREAD, .type = TEST_HOOK, .callback = 501 };
    WindowingHandle current;
    uint32_t first, second;
    OK(windowing_install_hook(context, &owner, &hook, NULL, 0, &first));
    hook.thread_id = SECOND_THREAD;
    hook.target_thread_id = FIRST_THREAD;
    hook.callback = 502;
    OK(windowing_install_hook(context, &owner, &hook, NULL, 0, &second));
    const WindowingHookQuery begin = {.thread_id = FIRST_THREAD, .type = TEST_HOOK, .begin = true};
    WindowingHookResult selected;
    OK(windowing_query_hook(context, &owner, &begin, &selected, NULL, 0));
    CHECK(selected.handle == second && selected.hook.callback == 502);
    const WindowingHookQuery next = {.thread_id = FIRST_THREAD, .handle = second, .next = true};
    OK(windowing_query_hook(context, &owner, &next, &selected, NULL, 0));
    CHECK(selected.handle == first && selected.hook.callback == 501);
    OK(windowing_query_hook(context, &other, &begin, &selected, NULL, 0));
    CHECK(!selected.handle);

    OK(windowing_destroy_window(context, &owner, owner_window));
    OK(windowing_clipboard_owner(context, &owner, &current));
    CHECK(!current);
    OK(windowing_open_clipboard(context, &owner, FIRST_THREAD, 0));
    OK(windowing_get_clipboard(context, &owner, FIRST_THREAD, TEXT_FORMAT, copy, sizeof(copy), &size));
    CHECK(memcmp(text, copy, size) == 0);
    OK(runtime_notify_process_exited(context, &owner));
    OK(windowing_clipboard_owner(context, &other, &current));
    CHECK(current == other_window);

    bind_guest(context, &relaunched);
    OK(windowing_open_clipboard(context, &relaunched, FIRST_THREAD, 0));
    CHECK(windowing_get_clipboard(context, &relaunched, FIRST_THREAD, TEXT_FORMAT, copy, sizeof(copy), &size) ==
          RUNTIME_STATUS_NOT_FOUND);
    OK(windowing_query_hook(context, &relaunched, &begin, &selected, NULL, 0));
    CHECK(!selected.handle);
    OK(runtime_notify_process_exited(context, &relaunched));
    OK(runtime_notify_process_exited(context, &other));
}

static void test_surface_selection(RuntimeContext *context)
{
    GuestProcess first = { 401 }, second = { 402 };
    bind_guest(context, &first);
    bind_guest(context, &second);
    WindowingHandle first_window = create_window_on_bus(context, &first);
    WindowingHandle second_window = create_window_on_bus(context, &second);
    WindowingSurface surface;
    CHECK(windowing_active_surface(context, &surface) == RUNTIME_STATUS_NOT_FOUND);
    uint64_t gdi, opengl, vulkan;
    OK(windowing_publish_surface(context, &first, first_window, WINDOWING_SURFACE_GDI, 1, &gdi));
    OK(windowing_publish_surface(context, &second, second_window, WINDOWING_SURFACE_OPENGL, 2, &opengl));
    OK(windowing_publish_surface(context, &second, second_window, WINDOWING_SURFACE_VULKAN, 3, &vulkan));
    CHECK(gdi < opengl && opengl < vulkan);
    OK(windowing_active_surface(context, &surface));
    CHECK(surface.window == second_window && surface.kind == WINDOWING_SURFACE_VULKAN && surface.token == 3);
    CHECK(windowing_withdraw_surface(context, &first, &surface) == RUNTIME_STATUS_NOT_FOUND);
    OK(windowing_withdraw_surface(context, &second, &surface));
    OK(windowing_active_surface(context, &surface));
    CHECK(surface.kind == WINDOWING_SURFACE_OPENGL);
    OK(windowing_position_window(context, &second, second_window, full_bounds, false));
    OK(windowing_active_surface(context, &surface));
    CHECK(surface.window == first_window && surface.kind == WINDOWING_SURFACE_GDI);
    OK(windowing_position_window(context, &second, second_window, full_bounds, true));
    OK(windowing_publish_surface(context, &first, first_window, WINDOWING_SURFACE_GDI, 1, &vulkan));
    CHECK(windowing_withdraw_surface(context, &first, &surface) == RUNTIME_STATUS_NOT_FOUND);
    OK(windowing_active_surface(context, &surface));
    CHECK(surface.window == first_window && surface.publication == vulkan);
    OK(runtime_notify_process_exited(context, &first));
    OK(windowing_active_surface(context, &surface));
    CHECK(surface.window == second_window && surface.kind == WINDOWING_SURFACE_OPENGL);
    OK(runtime_notify_process_exited(context, &second));
    CHECK(windowing_active_surface(context, &surface) == RUNTIME_STATUS_NOT_FOUND);
}

typedef struct InputObserverState {
    RuntimeContext *context;
    WindowingGamepad gamepad;
    WindowingOskState osk;
    unsigned int gamepad_updates, osk_updates;
} InputObserverState;

static void observe_gamepad(void *argument, const WindowingGamepad *pad)
{
    InputObserverState *observer = argument;
    WindowingGamepad current;
    OK(windowing_get_gamepad(observer->context, 0, &current));
    CHECK(current.packet == pad->packet);
    observer->gamepad = *pad;
    ++observer->gamepad_updates;
}

static void observe_osk(void *argument, const WindowingOskState *osk)
{
    InputObserverState *observer = argument;
    observer->osk = *osk;
    ++observer->osk_updates;
}

static void test_input(RuntimeContext *context)
{
    InputObserverState observer = { .context = context };
    WindowingInputObserver input_observer = {.gamepad_changed = observe_gamepad, .osk_changed = observe_osk,
                                              .context = &observer};
    OK(windowing_observe_input(context, &input_observer));
    WindowingSwitchPad pad = { .buttons = WINDOWING_SWITCH_B | WINDOWING_SWITCH_Y | WINDOWING_SWITCH_UP |
        WINDOWING_SWITCH_ZL | WINDOWING_SWITCH_MINUS | WINDOWING_SWITCH_STICK_RIGHT,
        .left_x = INT16_MIN, .right_y = 1234, .connected = true };
    OK(windowing_submit_pad(context, &pad));
    WindowingGamepad state;
    OK(windowing_get_gamepad(context, 0, &state));
    CHECK(state.connected && state.buttons == (WINDOWING_XINPUT_A | WINDOWING_XINPUT_X | WINDOWING_XINPUT_UP));
    CHECK(state.left_trigger == UINT8_MAX && state.right_trigger == 0 && state.left_x == INT16_MIN &&
          state.right_y == 1234);
    CHECK(observer.gamepad_updates == 1 && observer.gamepad.buttons == state.buttons);
    uint32_t packet = state.packet;
    OK(windowing_get_gamepad(context, 1, &state));
    CHECK(!state.connected);
    OK(windowing_submit_pad(context, &pad));
    CHECK(observer.gamepad_updates == 1);
    OK(windowing_set_osk(context, true));
    CHECK(observer.osk_updates == 1 && observer.osk.visible && observer.osk.generation == 1);
    CHECK(observer.gamepad_updates == 2 && observer.gamepad.connected && !observer.gamepad.buttons &&
          !observer.gamepad.left_trigger && !observer.gamepad.left_x && observer.gamepad.packet != packet);
    WindowingSwitchPad raw_pad;
    OK(windowing_get_switch_pad(context, &raw_pad));
    CHECK(raw_pad.connected && raw_pad.buttons == pad.buttons && raw_pad.left_x == pad.left_x);
    OK(windowing_set_osk(context, false));
    CHECK(observer.gamepad.buttons & WINDOWING_XINPUT_A);
    OK(windowing_set_keyboard_mouse_mode(context, true));
    CHECK(!observer.gamepad.connected);
    OK(windowing_observe_input(context, NULL));

    GuestProcess guest = { 501 };
    bind_guest(context, &guest);
    WindowingHandle target = create_window_on_bus(context, &guest);
    OK(windowing_submit_key(context, &guest, target, &(WindowingKeyInput){ 'B', 48, true, false }));
    WindowingInputState input;
    OK(windowing_get_input(context, &guest, FIRST_THREAD, &input));
    CHECK(input.keys_down[1] & (UINT64_C(1) << ('B' - 64)));
    OK(windowing_submit_mouse(context, &guest, target, &(WindowingMouseInput){ 8, 9, -120, 0, WINDOWING_MOUSE_LEFT }));
    OK(windowing_get_input(context, &guest, FIRST_THREAD, &input));
    CHECK(input.mouse_x == 8 && input.mouse_y == 9 && input.mouse_buttons == WINDOWING_MOUSE_LEFT);
    CHECK(take_message(context, &guest, FIRST_THREAD).code == WINDOWING_WM_KEYDOWN);
    CHECK(take_message(context, &guest, FIRST_THREAD).code == WINDOWING_WM_MOUSEMOVE);
    CHECK(take_message(context, &guest, FIRST_THREAD).code == WINDOWING_WM_LEFT_DOWN);
    CHECK(take_message(context, &guest, FIRST_THREAD).code == WINDOWING_WM_MOUSEWHEEL);
    OK(runtime_notify_process_exited(context, &guest));
}

static void test_raw_input_and_mouse_filters(RuntimeContext *context)
{
    enum { WM_NCMOUSEMOVE = 0x00a0, WM_NCLBUTTONDBLCLK = 0x00a3, WM_NCRBUTTONDBLCLK = 0x00a6,
           WM_LBUTTONDBLCLK = 0x0203, WM_RBUTTONDBLCLK = 0x0206 };
    GuestProcess guest = { 502 };
    bind_guest(context, &guest);
    WindowingUserWindowRequest request = {.thread_id = FIRST_THREAD};
    WindowingDesktopLocator locator;
    OK(windowing_register_class(context, &guest, &(WindowingClassRegistration){.atom = 41}, &request.atom, &locator));
    WindowingUserWindowResult window;
    OK(windowing_create_user_window(context, &guest, &request, &window));
    const WindowingRawInputRegistration registrations[WINDOWING_RAW_TYPE_COUNT] = {
        [WINDOWING_RAW_MOUSE] = {.device = 1, .target = window.handle, .input_sink = true}
    };
    OK(windowing_register_raw_input(context, &guest, registrations));
    const WindowingHardwareInput mouse = {.window = window.handle, .origin = WINDOWING_INPUT_HARDWARE,
        .flags = WINDOWING_MOUSE_MOVE | WINDOWING_MOUSE_LEFT_DOWN | WINDOWING_MOUSE_RIGHT_DOWN};
    WindowingCursorPosition position;
    OK(windowing_send_hardware_input(context, &guest, FIRST_THREAD, &mouse, &position));

    WindowingMessageFilter filter = {.thread_id = FIRST_THREAD, .categories = WINDOWING_QUEUE_INPUT,
                                     .acknowledge_input = true};
    WindowingMessage message;
    OK(windowing_get_message(context, &guest, &filter, &message));
    CHECK(message.code == WINDOWING_WM_INPUT && message.raw_size && message.input_id);
    uint32_t raw_id = message.input_id;
    filter.remove = true;
    OK(windowing_get_message(context, &guest, &filter, &message));
    CHECK(message.code == WINDOWING_WM_INPUT && message.input_id == raw_id);
    OK(windowing_get_message(context, &guest, &filter, &message));
    CHECK(message.code == WINDOWING_WM_MOUSEMOVE);
    uint32_t move_id = message.input_id;
    filter.first_code = filter.last_code = WM_NCMOUSEMOVE;
    OK(windowing_get_message(context, &guest, &filter, &message));
    CHECK(message.code == WINDOWING_WM_MOUSEMOVE && message.input_id == move_id);
    OK(windowing_accept_input(context, &guest, FIRST_THREAD, move_id));

    const struct { uint32_t down, client_double_click, nonclient_double_click; } buttons[] = {
        {WINDOWING_WM_RIGHT_DOWN, WM_RBUTTONDBLCLK, WM_NCRBUTTONDBLCLK},
        {WINDOWING_WM_LEFT_DOWN, WM_LBUTTONDBLCLK, WM_NCLBUTTONDBLCLK}
    };
    for (size_t index = 0; index < sizeof(buttons) / sizeof(*buttons); ++index) {
        filter.first_code = filter.last_code = buttons[index].client_double_click;
        OK(windowing_get_message(context, &guest, &filter, &message));
        CHECK(message.code == buttons[index].down);
        uint32_t button_id = message.input_id;
        filter.first_code = filter.last_code = buttons[index].nonclient_double_click;
        OK(windowing_get_message(context, &guest, &filter, &message));
        CHECK(message.code == buttons[index].down && message.input_id == button_id);
        OK(windowing_accept_input(context, &guest, FIRST_THREAD, button_id));
    }
    filter.first_code = filter.last_code = 0;
    CHECK(windowing_get_message(context, &guest, &filter, &message) == RUNTIME_STATUS_NOT_FOUND);
    OK(windowing_post_message(context, &guest, FIRST_THREAD, &(WindowingMessage){.code = WINDOWING_WM_LEFT_DOWN}));
    filter.categories = WINDOWING_QUEUE_POSTED;
    filter.first_code = filter.last_code = WM_LBUTTONDBLCLK;
    CHECK(windowing_get_message(context, &guest, &filter, &message) == RUNTIME_STATUS_NOT_FOUND);
    CHECK(take_message(context, &guest, FIRST_THREAD).code == WINDOWING_WM_LEFT_DOWN);
    OK(runtime_notify_process_exited(context, &guest));
}

static void test_hid_reports(RuntimeContext *context)
{
    const WindowingHidDescription *legacy = windowing_hid_description(WINDOWING_HID_LEGACY_GAMEPAD);
    const WindowingHidDescription *xbox = windowing_hid_description(WINDOWING_HID_XBOX_GAMEPAD);
    CHECK(legacy->input_size == 15 && xbox->input_size == 17);
    CHECK(legacy->descriptor_size && xbox->descriptor_size && legacy->vendor_id == xbox->vendor_id);
    OK(windowing_set_keyboard_mouse_mode(context, false));
    WindowingSwitchPad pad = {.connected = true, .left_x = INT16_MIN, .right_y = INT16_MAX,
        .buttons = WINDOWING_SWITCH_B | WINDOWING_SWITCH_ZL | WINDOWING_SWITCH_UP | WINDOWING_SWITCH_RIGHT};
    OK(windowing_submit_pad(context, &pad));
    uint64_t legacy_cursor, xbox_cursor;
    OK(windowing_hid_start_reader(context, &legacy_cursor));
    OK(windowing_hid_start_reader(context, &xbox_cursor));
    uint8_t report[17];
    OK(windowing_hid_read(context, WINDOWING_HID_LEGACY_GAMEPAD, &legacy_cursor, 32, report, sizeof(report)));
    CHECK(report[0] == 0 && report[1] == 0 && report[2] == 0 && report[7] == 0 && report[8] == 0 &&
          report[9] == 0x80 && report[10] == 0xff && report[11] == 1 && report[12] == 8);
    OK(windowing_hid_read(context, WINDOWING_HID_XBOX_GAMEPAD, &xbox_cursor, 32, report, sizeof(report)));
    CHECK(report[0] == 1 && report[1] == 0 && report[2] == 0x80 && report[7] == 0xff && report[8] == 0x7f &&
          report[9] == 0xff && report[10] == 0x7f && report[13] == 2 && report[14] == 1 && report[15] == 12);
    CHECK(windowing_hid_read(context, WINDOWING_HID_XBOX_GAMEPAD, &xbox_cursor, 32, report, sizeof(report)) ==
          RUNTIME_STATUS_BUSY);
    for (int16_t index = 1; index <= 3; ++index) {
        pad.left_x = index;
        OK(windowing_submit_pad(context, &pad));
    }
    OK(windowing_hid_read(context, WINDOWING_HID_XBOX_GAMEPAD, &xbox_cursor, 2, report, sizeof(report)));
    CHECK(report[1] == 2);
    OK(windowing_hid_read(context, WINDOWING_HID_LEGACY_GAMEPAD, &legacy_cursor, 32, report, sizeof(report)));
    CHECK(report[1] == 1 && report[2] == 0x80);
    OK(windowing_hid_read(context, WINDOWING_HID_XBOX_GAMEPAD, NULL, 0, report, sizeof(report)));
    CHECK(report[1] == 3);
    OK(windowing_set_keyboard_mouse_mode(context, true));
    CHECK(!windowing_hid_presented(context));
    OK(windowing_hid_read(context, WINDOWING_HID_XBOX_GAMEPAD, NULL, 0, report, sizeof(report)));
    CHECK(report[1] == 0 && report[13] == 0 && report[14] == 0);
    OK(windowing_set_keyboard_mouse_mode(context, false));
}

static void test_display_input(RuntimeContext *context)
{
    enum { POLL_NS = 20000000, WHEEL_DELTA = 120 };
    OK(windowing_set_keyboard_mouse_mode(context, true));
    WindowingDisplaySample sample = {.pad = {.connected = true}};
    OK(windowing_submit_display_sample(context, &sample));
    sample.pad.buttons = WINDOWING_SWITCH_A | WINDOWING_SWITCH_X | WINDOWING_SWITCH_R;
    sample.pad.right_x = INT16_MAX;
    sample.now_ns += POLL_NS;
    sample.wheel = WHEEL_DELTA;
    sample.horizontal_wheel = -WHEEL_DELTA;
    OK(windowing_submit_display_sample(context, &sample));
    sample.pad.buttons = 0;
    sample.pad.right_x = 0;
    sample.wheel = sample.horizontal_wheel = 0;
    sample.now_ns += POLL_NS;
    OK(windowing_submit_display_sample(context, &sample));
    WindowingDisplayInput input;
    OK(windowing_take_display_input(context, &input));
    CHECK(!input.buttons && input.pressed == WINDOWING_POINTER_LEFT && input.released == WINDOWING_POINTER_LEFT);
    CHECK(input.dx > 0 && !input.dy && input.moved && !input.placed);
    CHECK(input.wheel == WHEEL_DELTA && input.horizontal_wheel == -WHEEL_DELTA);
    CHECK(input.key_count == 4 && input.keys[0].code == 0x10 && input.keys[0].down);
    CHECK(input.keys[1].code == ' ' && input.keys[1].down);
    CHECK(input.keys[2].code == ' ' && !input.keys[2].down);
    CHECK(input.keys[3].code == 0x10 && !input.keys[3].down);
    OK(windowing_take_display_input(context, &input));
    CHECK(!input.key_count && !input.pressed && !input.released && !input.dx && !input.wheel);

    sample.pad.right_x = INT16_MAX;
    sample.now_ns += POLL_NS;
    OK(windowing_submit_display_sample(context, &sample));
    OK(windowing_pointer_set_position(context, 100, 200));
    OK(windowing_take_display_input(context, &input));
    CHECK(input.x > 100 && input.y == 200 && input.dx > 0);
    OK(windowing_pointer_follow(context, 5, 6));
    OK(windowing_take_display_input(context, &input));
    CHECK(input.x == 5 && input.y == 6 && !input.dx && !input.moved);
}

static void poll_touch(RuntimeContext *context, const WindowingDisplaySample *sample, WindowingDisplayInput *input)
{
    OK(windowing_submit_display_sample(context, sample));
    OK(windowing_take_display_input(context, input));
}

static void test_absolute_touch(RuntimeContext *context)
{
    WindowingDisplaySample sample = {.touching = true, .touch_x = 200, .touch_y = 150};
    OK(windowing_submit_display_sample(context, &sample));
    WindowingPointer pointer;
    OK(windowing_pointer_poll(context, &pointer));
    CHECK(pointer.x == 200 && pointer.y == 150 && pointer.moved && pointer.buttons == WINDOWING_POINTER_LEFT);
    WindowingDisplayInput input;
    OK(windowing_take_display_input(context, &input));
    CHECK(input.placed && input.x == 200 && input.y == 150 && !input.dx && !input.dy);
    CHECK(input.pressed == WINDOWING_POINTER_LEFT);
    sample.touching = false;
    poll_touch(context, &sample, &input);
    CHECK(input.released == WINDOWING_POINTER_LEFT);
    sample.touching = true;
    poll_touch(context, &sample, &input);
    CHECK(!input.placed && !input.moved && input.pressed == WINDOWING_POINTER_LEFT);
    sample.touching = false;
    poll_touch(context, &sample, &input);
    CHECK(!input.buttons && input.released == WINDOWING_POINTER_LEFT);

    OK(windowing_set_cursor_visible(context, false));
    OK(windowing_pointer_set_position(context, 640, 360));
    sample.touching = true;
    sample.touch_x = 320;
    sample.touch_y = 240;
    poll_touch(context, &sample, &input);
    CHECK(input.placed && input.moved && input.x == 320 && input.y == 240 && !input.dx && !input.dy);
    CHECK(input.buttons == WINDOWING_POINTER_LEFT && input.pressed == WINDOWING_POINTER_LEFT && !input.released);
    sample.touching = false;
    poll_touch(context, &sample, &input);
    CHECK(!input.buttons && !input.pressed && input.released == WINDOWING_POINTER_LEFT);
    OK(windowing_set_cursor_visible(context, true));
}

static void test_floating_keyboard(RuntimeContext *context)
{
    enum { DISPLAY_WIDTH = 1280, DISPLAY_HEIGHT = 720, KEY_RELEASE_NS = 50000000 };
    WindowingDisplaySample sample = {.pad = {.connected = true, .buttons = WINDOWING_SWITCH_MINUS |
                                             WINDOWING_SWITCH_STICK_RIGHT | WINDOWING_SWITCH_A}};
    OK(windowing_submit_display_sample(context, &sample));
    WindowingOskFrame frame;
    OK(windowing_osk_frame(context, DISPLAY_WIDTH, DISPLAY_HEIGHT, &frame));
    CHECK(frame.x > 0 && frame.y > 0 && frame.generation);
    size_t stride = ((size_t)frame.width + 3) * sizeof(uint32_t);
    size_t bytes = stride * frame.height;
    unsigned char *rgba = malloc(bytes), *bgra = malloc(bytes);
    CHECK(rgba && bgra);
    memset(rgba, 0x55, bytes);
    uint32_t generation = 0;
    CHECK(windowing_osk_copy(context, DISPLAY_WIDTH, DISPLAY_HEIGHT, rgba, (size_t)frame.width,
                              true, &generation) == RUNTIME_STATUS_INVALID_ARGUMENT);
    OK(windowing_osk_copy(context, DISPLAY_WIDTH, DISPLAY_HEIGHT, rgba, stride, true, &generation));
    CHECK(generation == frame.generation);
    OK(windowing_osk_copy(context, DISPLAY_WIDTH, DISPLAY_HEIGHT, bgra, stride, false, &generation));
    bool differs = false;
    for (uint32_t y = 0; y < frame.height; ++y) {
        size_t row = y * stride;
        CHECK(rgba[row + frame.width * sizeof(uint32_t)] == 0x55);
        for (size_t column = 0; column < frame.width * sizeof(uint32_t); column += sizeof(uint32_t)) {
            size_t pixel = row + column;
            CHECK(rgba[pixel] == bgra[pixel + 2] && rgba[pixel + 1] == bgra[pixel + 1]);
            CHECK(rgba[pixel + 2] == bgra[pixel] && rgba[pixel + 3] == bgra[pixel + 3]);
            differs |= rgba[pixel] != bgra[pixel];
        }
    }
    CHECK(differs);
    const size_t full_stride = ((size_t)DISPLAY_WIDTH + 1) * sizeof(uint32_t);
    uint32_t *overlay_pixels = malloc(full_stride * DISPLAY_HEIGHT);
    CHECK(overlay_pixels);
    memset(overlay_pixels, 0x55, full_stride * DISPLAY_HEIGHT);
    OK(windowing_osk_copy_blended(context, DISPLAY_WIDTH, DISPLAY_HEIGHT, overlay_pixels, full_stride,
                                  true, &generation));
    CHECK(generation == frame.generation && overlay_pixels[0] == 0);
    CHECK(overlay_pixels[DISPLAY_WIDTH] == UINT32_C(0x55555555));
    const size_t first_keyboard_pixel = (size_t)frame.y * (DISPLAY_WIDTH + 1) + (size_t)frame.x;
    CHECK((overlay_pixels[first_keyboard_pixel] >> 24) == 0xcc);
    free(overlay_pixels);
    free(rgba);
    free(bgra);

    WindowingDisplayInput input;
    OK(windowing_take_display_input(context, &input));
    CHECK(!input.key_count && !input.buttons);
    sample.now_ns = KEY_RELEASE_NS;
    sample.pad.buttons = 0;
    OK(windowing_submit_display_sample(context, &sample));
    sample.pad.buttons = WINDOWING_SWITCH_A;
    OK(windowing_submit_display_sample(context, &sample));
    OK(windowing_take_display_input(context, &input));
    CHECK(input.key_count == 1 && input.keys[0].code == 'G' && input.keys[0].down && !input.buttons);
    sample.now_ns += KEY_RELEASE_NS;
    sample.pad.buttons = WINDOWING_SWITCH_MINUS;
    OK(windowing_submit_display_sample(context, &sample));
    OK(windowing_take_display_input(context, &input));
    CHECK(input.key_count == 1 && input.keys[0].code == 'G' && !input.keys[0].down);
    CHECK(windowing_osk_frame(context, DISPLAY_WIDTH, DISPLAY_HEIGHT, &frame) == RUNTIME_STATUS_NOT_FOUND);
}

static void test_pointer_clamps_to_scaled_display(RuntimeContext *context)
{
    const WindowingRectangle picture = {160, 0, 1120, 720};
    WindowingDisplayInput input;
    OK(windowing_pointer_set_position(context, 0, 500));
    OK(windowing_take_display_input(context, &input));
    OK(windowing_set_display_cursor_bounds(context, &picture));
    OK(windowing_take_display_input(context, &input));
    CHECK(input.placed && input.moved && input.x == picture.left && input.y == 500);
    OK(windowing_pointer_follow(context, 1279, 900));
    OK(windowing_take_display_input(context, &input));
    CHECK(input.x == picture.right - 1 && input.y == picture.bottom - 1);
    OK(windowing_set_display_cursor_bounds(context, NULL));
    OK(windowing_pointer_set_position(context, 1279, 0));
    OK(windowing_take_display_input(context, &input));
    CHECK(input.x == 1279 && !input.y);
}

static void test_touch_hits_scaled_monitor(RuntimeContext *context)
{
    GuestProcess guest = {502};
    bind_guest(context, &guest);
    const WindowingMonitor monitor = {.raw = {160, 0, 1120, 720}, .virtual_bounds = {0, 0, 1024, 768},
                                       .dpi = {96, 1}, .raw_dpi = {96, 1}};
    uint64_t revision;
    OK(windowing_set_station_monitors(context, &guest, &monitor, sizeof(monitor), false, &revision));
    WindowingHandle target = create_window(context, &guest, FIRST_THREAD, 0, (WindowingRectangle){960, 600, 1024, 768});
    enum { RAW_X = 1090, RAW_Y = 650 };
    const WindowingHardwareInput press = {.origin = WINDOWING_INPUT_HARDWARE, .x = RAW_X, .y = RAW_Y,
        .flags = WINDOWING_MOUSE_MOVE | WINDOWING_MOUSE_ABSOLUTE | WINDOWING_MOUSE_LEFT_DOWN};
    WindowingCursorPosition position;
    OK(windowing_send_hardware_input(context, &guest, FIRST_THREAD, &press, &position));
    CHECK(position.x == RAW_X && position.y == RAW_Y);
    WindowingMessage move = take_message(context, &guest, FIRST_THREAD);
    CHECK(move.window == target && move.code == WINDOWING_WM_MOUSEMOVE && move.x == RAW_X && move.y == RAW_Y);
    WindowingMessage down = take_message(context, &guest, FIRST_THREAD);
    CHECK(down.window == target && down.code == WINDOWING_WM_LEFT_DOWN);
    OK(runtime_notify_process_exited(context, &guest));
}

static void test_cursor_frame_export(RuntimeContext *context)
{
    WindowingCursorFrame frame;
    CHECK(windowing_cursor_frame(NULL, &frame) == RUNTIME_STATUS_INVALID_ARGUMENT);
    CHECK(windowing_cursor_frame(context, NULL) == RUNTIME_STATUS_INVALID_ARGUMENT);

    OK(windowing_set_cursor_visible(context, false));
    CHECK(windowing_cursor_frame(context, &frame) == RUNTIME_STATUS_NOT_FOUND);

    OK(windowing_pointer_set_position(context, 321, 123));
    OK(windowing_set_cursor_visible(context, true));
    OK(windowing_cursor_frame(context, &frame));
    CHECK(frame.x == 321 && frame.y == 123);
    CHECK(frame.pixels[0] == UINT32_C(0xff000000));
    CHECK(frame.pixels[1] == 0);
    CHECK(frame.pixels[2 * WINDOWING_CURSOR_WIDTH + 1] == UINT32_C(0xffffffff));
    CHECK(frame.pixels[18 * WINDOWING_CURSOR_WIDTH + 7] == UINT32_C(0xff000000));
    CHECK(frame.pixels[18 * WINDOWING_CURSOR_WIDTH + 9] == 0);

    WindowingPadProfile profile = { .pointer_visible = 1 };
    OK(windowing_set_pad_profile(context, &profile));
    uint64_t generation = 0;
    OK(windowing_display_generation(context, &generation));
    OK(windowing_set_cursor_visible(context, false));
    uint64_t unchanged = 0;
    OK(windowing_display_generation(context, &unchanged));
    CHECK(unchanged == generation);
    bool shown = false;
    OK(windowing_cursor_shown(context, &shown));
    CHECK(shown);
    OK(windowing_cursor_frame(context, &frame));

    profile.pointer_visible = 2;
    OK(windowing_set_pad_profile(context, &profile));
    OK(windowing_display_generation(context, &generation));
    OK(windowing_set_cursor_visible(context, true));
    OK(windowing_display_generation(context, &unchanged));
    CHECK(unchanged == generation);
    OK(windowing_cursor_shown(context, &shown));
    CHECK(!shown);
    CHECK(windowing_cursor_frame(context, &frame) == RUNTIME_STATUS_NOT_FOUND);

    OK(windowing_set_pad_profile(context, NULL));
    OK(windowing_cursor_shown(context, &shown));
    CHECK(shown);
    OK(windowing_cursor_frame(context, &frame));
}

static bool capture_all_pad(void *context, WindowingSwitchPad *pad, uint64_t now_ns)
{
    (void)pad;
    (void)now_ns;
    return *(const bool *)context;
}

static void test_gyro_gamepad_and_capture(RuntimeContext *context)
{
    WindowingGamepad gamepad = {0};
    OK(windowing_get_gamepad(context, 0, &gamepad));
    uint32_t initial_packet = gamepad.packet;

    WindowingDisplaySample sample = {
        .pad = { .connected = true },
        .now_ns = 100000000,
        .gyro_vx = 0.25f,
        .gyro_vy = -0.10f,
        .gyro_active = true
    };
    OK(windowing_submit_display_sample(context, &sample));
    OK(windowing_get_gamepad(context, 0, &gamepad));
    CHECK(gamepad.connected);
    CHECK(gamepad.packet > initial_packet);
    CHECK(gamepad.right_x > 0 && gamepad.right_y > 0);
    uint32_t first_packet = gamepad.packet;

    sample.now_ns += 16000000;
    sample.gyro_vx = -0.25f;
    sample.gyro_vy = 0.10f;
    OK(windowing_submit_display_sample(context, &sample));
    OK(windowing_get_gamepad(context, 0, &gamepad));
    CHECK(gamepad.packet > first_packet);
    CHECK(gamepad.right_x < 0 && gamepad.right_y < 0);

    OK(windowing_set_osk(context, true));
    sample.now_ns += 16000000;
    OK(windowing_submit_display_sample(context, &sample));
    OK(windowing_get_gamepad(context, 0, &gamepad));
    CHECK(gamepad.connected && !gamepad.buttons && !gamepad.right_x && !gamepad.right_y);
    float gx = 0.0f, gy = 0.0f;
    CHECK(windowing_gyro_aim(context, &gx, &gy) == RUNTIME_STATUS_NOT_FOUND);

    OK(windowing_set_osk(context, false));
    sample.now_ns += 16000000;
    OK(windowing_submit_display_sample(context, &sample));
    OK(windowing_get_gamepad(context, 0, &gamepad));
    CHECK(gamepad.right_x < 0 && gamepad.right_y < 0);

    bool block_pad = true;
    OK(windowing_capture_pad(context, capture_all_pad, &block_pad));
    sample.now_ns += 16000000;
    OK(windowing_submit_display_sample(context, &sample));
    OK(windowing_get_gamepad(context, 0, &gamepad));
    CHECK(gamepad.connected && !gamepad.right_x && !gamepad.right_y);
    CHECK(windowing_gyro_aim(context, &gx, &gy) == RUNTIME_STATUS_NOT_FOUND);

    OK(windowing_capture_pad(context, NULL, NULL));
    sample.now_ns += 16000000;
    OK(windowing_submit_display_sample(context, &sample));
    OK(windowing_get_gamepad(context, 0, &gamepad));
    CHECK(gamepad.right_x < 0 && gamepad.right_y < 0);

    OK(windowing_set_keyboard_mouse_mode(context, true));
    sample.now_ns += 16000000;
    OK(windowing_submit_display_sample(context, &sample));
    OK(windowing_get_gamepad(context, 0, &gamepad));
    CHECK(!gamepad.connected && !gamepad.right_x && !gamepad.right_y);
    OK(windowing_gyro_aim(context, &gx, &gy));

    OK(windowing_set_keyboard_mouse_mode(context, false));
}

static void test_gyro_pointer_active_modes(void)
{
    WindowingPadProfile profile = { .gyro_mode = 0, .gyro_button = 0, .gyro_detached = false };
    CHECK(!windowing_gyro_pointer_active(&profile, false, WINDOWING_SWITCH_ZL, true));
    CHECK(!windowing_gyro_pointer_active(NULL, false, WINDOWING_SWITCH_ZL, true));

    profile.gyro_mode = 1;
    CHECK(windowing_gyro_pointer_active(&profile, false, 0, true));
    CHECK(!windowing_gyro_pointer_active(&profile, false, 0, false));
    CHECK(windowing_gyro_pointer_active(&profile, true, 0, true));

    profile.gyro_detached = true;
    CHECK(!windowing_gyro_pointer_active(&profile, true, 0, true));
    CHECK(windowing_gyro_pointer_active(&profile, false, 0, true));

    profile.gyro_mode = 2;
    profile.gyro_button = 0;
    CHECK(!windowing_gyro_pointer_active(&profile, false, 0, true));
    CHECK(windowing_gyro_pointer_active(&profile, false, WINDOWING_SWITCH_ZL, false));
    CHECK(!windowing_gyro_pointer_active(&profile, true, WINDOWING_SWITCH_ZL, true));

    profile.gyro_detached = false;
    profile.gyro_button = 3;
    CHECK(windowing_gyro_pointer_active(&profile, true, WINDOWING_SWITCH_R, false));
    CHECK(!windowing_gyro_pointer_active(&profile, true, WINDOWING_SWITCH_L, true));
}

static uint64_t read_shared_object_id(RuntimeContext *context, WindowingDesktopLocator locator)
{
    static const uint16_t session_name[] = u"\\KernelObjects\\__wine_session";
    MemoryMappedSection *mapping = NULL;
    OK(memory_mapping_open(context, (MemoryMappingName){session_name, sizeof(session_name) / sizeof(*session_name) - 1},
                           false, &mapping));
    void *data = NULL;
    OK(memory_mapping_server_view(mapping, &data));
    uint64_t id = 0;
    memcpy(&id, (const unsigned char *)data + locator.offset + sizeof(uint64_t), sizeof(id));
    memory_mapping_release(mapping);
    return id;
}

static void test_attach_thread_input_two_threads(RuntimeContext *context)
{
    GuestProcess guest = { 510 };
    bind_guest(context, &guest);
    enum { TID1 = 1101, TID2 = 1102 };
    WindowingDesktopLocator atom_locator;
    uint32_t atom = 0;
    OK(windowing_register_class(context, &guest, &(WindowingClassRegistration){.atom = 61}, &atom, &atom_locator));
    WindowingUserWindowResult win1 = {0}, win2 = {0};
    OK(windowing_create_user_window(context, &guest, &(WindowingUserWindowRequest){.thread_id = TID1, .atom = atom},
                                    &win1));
    OK(windowing_create_user_window(context, &guest, &(WindowingUserWindowRequest){.thread_id = TID2, .atom = atom},
                                    &win2));

    WindowingDesktopLocator loc1 = {0}, loc2 = {0};
    OK(windowing_input_locator(context, &guest, TID1, TID1, &loc1));
    OK(windowing_input_locator(context, &guest, TID2, TID2, &loc2));
    CHECK(loc1.id && loc2.id && loc1.id != loc2.id);
    CHECK(read_shared_object_id(context, loc1) == loc1.id);

    uint32_t prev = 0;
    CHECK(windowing_set_input_window(context, &guest, TID2, win1.handle, false, &prev) == RUNTIME_STATUS_PERMISSION_DENIED);

    OK(windowing_attach_thread_input(context, &guest, TID1, TID2, true));
    WindowingDesktopLocator merged1 = {0}, merged2 = {0};
    OK(windowing_input_locator(context, &guest, TID1, TID1, &merged1));
    OK(windowing_input_locator(context, &guest, TID2, TID2, &merged2));
    CHECK(merged1.id == loc2.id && merged2.id == loc2.id && merged1.offset == loc2.offset);
    CHECK(read_shared_object_id(context, loc1) == 0);

    OK(windowing_set_input_window(context, &guest, TID2, win1.handle, true, &prev));
    OK(windowing_set_input_window(context, &guest, TID2, win1.handle, false, &prev));
    WindowingCaptureChange capture = {0};
    OK(windowing_set_capture_window(context, &guest, TID2, win1.handle, false, false, &capture));
    CHECK(capture.window == win1.handle);

    OK(windowing_attach_thread_input(context, &guest, TID1, TID2, false));
    WindowingDesktopLocator split1 = {0}, split2 = {0};
    OK(windowing_input_locator(context, &guest, TID1, TID1, &split1));
    OK(windowing_input_locator(context, &guest, TID2, TID2, &split2));
    CHECK(split1.id && split2.id && split1.id != split2.id);
    CHECK(read_shared_object_id(context, split1) == split1.id);
    CHECK(windowing_set_input_window(context, &guest, TID2, win1.handle, false, &prev) == RUNTIME_STATUS_PERMISSION_DENIED);
    OK(runtime_notify_process_exited(context, &guest));
}

static void test_attach_thread_input_child_and_multiplicity(RuntimeContext *context)
{
    GuestProcess guest = { 511 };
    bind_guest(context, &guest);
    enum { TID1 = 1111, TID2 = 1112, TID3 = 1113, WS_CHILD = 0x40000000 };
    uint32_t desktop_top = 0, desktop_msg = 0;
    OK(windowing_get_desktop_windows(context, &guest, TID1, &desktop_top, &desktop_msg));
    WindowingDesktopLocator atom_locator;
    uint32_t atom = 0;
    OK(windowing_register_class(context, &guest, &(WindowingClassRegistration){.atom = 62}, &atom, &atom_locator));

    WindowingUserWindowResult parent1 = {0}, parent3 = {0};
    OK(windowing_create_user_window(context, &guest, &(WindowingUserWindowRequest){
        .thread_id = TID1, .parent = desktop_top, .atom = atom}, &parent1));
    OK(windowing_create_user_window(context, &guest, &(WindowingUserWindowRequest){
        .thread_id = TID2, .parent = desktop_top, .atom = atom}, &parent3));
    WindowingDesktopLocator loc1 = {0}, loc2 = {0};
    OK(windowing_input_locator(context, &guest, TID1, TID1, &loc1));
    OK(windowing_input_locator(context, &guest, TID2, TID2, &loc2));
    CHECK(loc1.id && loc2.id && loc1.id != loc2.id);

    WindowingUserWindowResult msg_win = {0};
    OK(windowing_create_user_window(context, &guest, &(WindowingUserWindowRequest){
        .thread_id = TID2, .parent = desktop_msg, .atom = atom}, &msg_win));
    OK(windowing_input_locator(context, &guest, TID2, TID2, &loc2));
    CHECK(loc1.id != loc2.id);

    WindowingUserWindowResult child1 = {0}, child2 = {0};
    OK(windowing_create_user_window(context, &guest, &(WindowingUserWindowRequest){
        .thread_id = TID2, .parent = parent1.handle, .style = WS_CHILD, .atom = atom}, &child1));
    OK(windowing_create_user_window(context, &guest, &(WindowingUserWindowRequest){
        .thread_id = TID2, .parent = parent1.handle, .style = WS_CHILD, .atom = atom}, &child2));
    OK(windowing_input_locator(context, &guest, TID2, TID2, &loc2));
    CHECK(loc2.id == loc1.id);

    WindowingHandle handle1 = 0, handle2 = 0;
    OK(windowing_user_lookup(context, &guest, child1.handle, &handle1));
    OK(windowing_destroy_window(context, &guest, handle1));
    OK(windowing_input_locator(context, &guest, TID2, TID2, &loc2));
    CHECK(loc2.id == loc1.id);

    OK(windowing_create_user_window(context, &guest, &(WindowingUserWindowRequest){
        .thread_id = TID3, .parent = desktop_top, .atom = atom}, &parent3));
    uint32_t old_parent = 0, full_parent = 0;
    OK(windowing_set_user_parent(context, &guest, child2.handle, parent3.handle, &old_parent, &full_parent));
    WindowingDesktopLocator loc3 = {0};
    OK(windowing_input_locator(context, &guest, TID3, TID3, &loc3));
    OK(windowing_input_locator(context, &guest, TID2, TID2, &loc2));
    CHECK(loc2.id == loc3.id && loc2.id != loc1.id);

    OK(windowing_user_lookup(context, &guest, child2.handle, &handle2));
    OK(windowing_destroy_window(context, &guest, handle2));
    OK(windowing_input_locator(context, &guest, TID2, TID2, &loc2));
    CHECK(loc2.id && loc2.id != loc3.id && loc2.id != loc1.id);
    OK(runtime_notify_process_exited(context, &guest));
}

static void test_attach_thread_input_three_thread_graph(RuntimeContext *context)
{
    GuestProcess guest = { 512 };
    bind_guest(context, &guest);
    enum { TID_A = 1121, TID_B = 1122, TID_C = 1123 };
    WindowingDesktopLocator atom_locator;
    uint32_t atom = 0;
    OK(windowing_register_class(context, &guest, &(WindowingClassRegistration){.atom = 63}, &atom, &atom_locator));
    WindowingUserWindowResult win_b = {0};
    OK(windowing_create_user_window(context, &guest, &(WindowingUserWindowRequest){.thread_id = TID_B, .atom = atom},
                                    &win_b));

    WindowingDesktopLocator loc_a = {0}, loc_b = {0}, loc_c = {0};
    OK(windowing_input_locator(context, &guest, TID_A, TID_A, &loc_a));
    OK(windowing_input_locator(context, &guest, TID_B, TID_B, &loc_b));
    OK(windowing_input_locator(context, &guest, TID_C, TID_C, &loc_c));

    OK(windowing_attach_thread_input(context, &guest, TID_B, TID_A, true));
    OK(windowing_attach_thread_input(context, &guest, TID_C, TID_B, true));
    OK(windowing_input_locator(context, &guest, TID_B, TID_B, &loc_b));
    OK(windowing_input_locator(context, &guest, TID_C, TID_C, &loc_c));
    CHECK(loc_b.id == loc_a.id && loc_c.id == loc_a.id);

    OK(windowing_attach_thread_input(context, &guest, TID_C, TID_B, false));
    WindowingDesktopLocator after_a = {0}, after_b = {0}, after_c = {0};
    OK(windowing_input_locator(context, &guest, TID_A, TID_A, &after_a));
    OK(windowing_input_locator(context, &guest, TID_B, TID_B, &after_b));
    OK(windowing_input_locator(context, &guest, TID_C, TID_C, &after_c));
    CHECK(after_a.id == loc_a.id && after_b.id == loc_a.id);
    CHECK(after_c.id && after_c.id != loc_a.id);
    CHECK(read_shared_object_id(context, after_c) == after_c.id);

    OK(windowing_attach_thread_input(context, &guest, TID_C, TID_B, true));
    uint32_t prev = 0;
    OK(windowing_set_input_window(context, &guest, TID_B, win_b.handle, false, &prev));
    OK(windowing_exit_thread(context, &guest, TID_A));
    CHECK(read_shared_object_id(context, loc_a) == 0);
    WindowingDesktopLocator live_b = {0}, live_c = {0};
    OK(windowing_input_locator(context, &guest, TID_B, TID_B, &live_b));
    OK(windowing_input_locator(context, &guest, TID_C, TID_C, &live_c));
    CHECK(live_b.id && live_b.id == live_c.id && live_b.id != loc_a.id);
    CHECK(read_shared_object_id(context, live_b) == live_b.id);
    OK(windowing_set_input_window(context, &guest, TID_C, win_b.handle, false, &prev));
    CHECK(prev == win_b.handle);
    OK(runtime_notify_process_exited(context, &guest));
}

static void test_attach_thread_input_star_root_exit(RuntimeContext *context)
{
    GuestProcess guest = { 513 };
    bind_guest(context, &guest);
    enum { TID_A = 1131, TID_B = 1132, TID_C = 1133 };
    WindowingDesktopLocator atom_locator;
    uint32_t atom = 0;
    OK(windowing_register_class(context, &guest, &(WindowingClassRegistration){.atom = 64}, &atom, &atom_locator));
    WindowingUserWindowResult win_b = {0};
    OK(windowing_create_user_window(context, &guest, &(WindowingUserWindowRequest){.thread_id = TID_B, .atom = atom},
                                    &win_b));

    OK(windowing_attach_thread_input(context, &guest, TID_B, TID_A, true));
    OK(windowing_attach_thread_input(context, &guest, TID_C, TID_A, true));
    uint32_t prev = 0;
    OK(windowing_set_input_window(context, &guest, TID_A, win_b.handle, false, &prev));

    OK(windowing_exit_thread(context, &guest, TID_A));
    WindowingDesktopLocator loc_b = {0}, loc_c = {0};
    OK(windowing_input_locator(context, &guest, TID_B, TID_B, &loc_b));
    OK(windowing_input_locator(context, &guest, TID_C, TID_C, &loc_c));
    CHECK(loc_b.id && loc_c.id && loc_b.id != loc_c.id);

    OK(windowing_set_input_window(context, &guest, TID_B, 0, false, &prev));
    CHECK(prev == win_b.handle);
    OK(windowing_set_input_window(context, &guest, TID_C, 0, false, &prev));
    CHECK(prev == 0);
    OK(runtime_notify_process_exited(context, &guest));
}

static void test_mouse_cross_thread_child_routing(RuntimeContext *context)
{
    GuestProcess guest = { 515 };
    bind_guest(context, &guest);
    enum {
        TID1 = 1201,
        TID2 = 1202,
        WS_CHILD = 0x40000000,
        WS_EX_LAYERED = 0x00080000,
        WS_EX_TRANSPARENT = 0x00000020
    };
    uint32_t desktop_top = 0, desktop_msg = 0;
    OK(windowing_get_desktop_windows(context, &guest, TID1, &desktop_top, &desktop_msg));
    WindowingDesktopLocator atom_locator;
    uint32_t atom = 0;
    OK(windowing_register_class(context, &guest, &(WindowingClassRegistration){.atom = 64}, &atom, &atom_locator));

    WindowingUserWindowResult top = {0};
    OK(windowing_create_user_window(context, &guest, &(WindowingUserWindowRequest){
        .thread_id = TID1, .parent = desktop_top, .atom = atom}, &top));
    WindowingHandle top_handle = 0, surface = 0;
    OK(windowing_user_lookup(context, &guest, top.handle, &top_handle));
    WindowingRectangle top_bounds = {0, 0, 400, 400};
    OK(windowing_position_user_window(context, &guest, top_handle,
        (WindowingWindowGeometry){top_bounds, top_bounds, top_bounds, top_bounds, WINDOWING_WINDOW_PAINT_SURFACE},
        true, false, WINDOWING_STACK_TOP, 0, &surface));
    uint32_t prev = 0;
    OK(windowing_set_input_window(context, &guest, TID1, top.handle, true, &prev));

    WindowingUserWindowResult same_child = {0};
    OK(windowing_create_user_window(context, &guest, &(WindowingUserWindowRequest){
        .thread_id = TID1, .parent = top.handle, .style = WS_CHILD, .atom = atom}, &same_child));
    WindowingHandle same_child_handle = 0;
    OK(windowing_user_lookup(context, &guest, same_child.handle, &same_child_handle));
    WindowingRectangle same_bounds = {10, 10, 90, 90};
    OK(windowing_position_user_window(context, &guest, same_child_handle,
        (WindowingWindowGeometry){same_bounds, same_bounds, same_bounds, same_bounds, 0},
        true, false, WINDOWING_STACK_TOP, 0, &surface));

    WindowingUserWindowResult foreign_child = {0};
    OK(windowing_create_user_window(context, &guest, &(WindowingUserWindowRequest){
        .thread_id = TID2, .parent = top.handle, .style = WS_CHILD, .atom = atom}, &foreign_child));
    WindowingHandle foreign_child_handle = 0;
    OK(windowing_user_lookup(context, &guest, foreign_child.handle, &foreign_child_handle));
    WindowingRectangle foreign_bounds = {110, 10, 250, 200};
    OK(windowing_position_user_window(context, &guest, foreign_child_handle,
        (WindowingWindowGeometry){foreign_bounds, foreign_bounds, foreign_bounds, foreign_bounds, 0},
        true, false, WINDOWING_STACK_TOP, 0, &surface));

    WindowingUserWindowResult grandchild = {0};
    OK(windowing_create_user_window(context, &guest, &(WindowingUserWindowRequest){
        .thread_id = TID2, .parent = foreign_child.handle, .style = WS_CHILD, .atom = atom}, &grandchild));
    WindowingHandle grandchild_handle = 0;
    OK(windowing_user_lookup(context, &guest, grandchild.handle, &grandchild_handle));
    WindowingRectangle grandchild_bounds = {20, 20, 100, 100};
    OK(windowing_position_user_window(context, &guest, grandchild_handle,
        (WindowingWindowGeometry){grandchild_bounds, grandchild_bounds, grandchild_bounds, grandchild_bounds, 0},
        true, false, WINDOWING_STACK_TOP, 0, &surface));

    WindowingUserWindowResult hidden_child = {0};
    OK(windowing_create_user_window(context, &guest, &(WindowingUserWindowRequest){
        .thread_id = TID2, .parent = top.handle, .style = WS_CHILD, .atom = atom}, &hidden_child));
    WindowingHandle hidden_child_handle = 0;
    OK(windowing_user_lookup(context, &guest, hidden_child.handle, &hidden_child_handle));
    WindowingRectangle hidden_bounds = {260, 10, 340, 90};
    OK(windowing_position_user_window(context, &guest, hidden_child_handle,
        (WindowingWindowGeometry){hidden_bounds, hidden_bounds, hidden_bounds, hidden_bounds, 0},
        false, true, WINDOWING_STACK_TOP, 0, &surface));

    WindowingUserWindowResult transparent_child = {0};
    OK(windowing_create_user_window(context, &guest, &(WindowingUserWindowRequest){
        .thread_id = TID2, .parent = top.handle, .style = WS_CHILD,
        .extended_style = WS_EX_LAYERED | WS_EX_TRANSPARENT, .atom = atom}, &transparent_child));
    WindowingHandle transparent_child_handle = 0;
    OK(windowing_user_lookup(context, &guest, transparent_child.handle, &transparent_child_handle));
    WindowingRectangle transparent_bounds = {260, 100, 340, 180};
    OK(windowing_position_user_window(context, &guest, transparent_child_handle,
        (WindowingWindowGeometry){transparent_bounds, transparent_bounds, transparent_bounds, transparent_bounds, 0},
        true, false, WINDOWING_STACK_TOP, 0, &surface));

    WindowingCursorPosition position;
    WindowingMessage message;
    WindowingMessageFilter tid1_input = {.thread_id = TID1, .categories = WINDOWING_QUEUE_INPUT, .remove = true};
    WindowingMessageFilter tid2_input = {.thread_id = TID2, .categories = WINDOWING_QUEUE_INPUT, .remove = true};

    const WindowingHardwareInput same_hit = {.origin = WINDOWING_INPUT_HARDWARE, .x = 50, .y = 50,
        .flags = WINDOWING_MOUSE_MOVE | WINDOWING_MOUSE_ABSOLUTE | WINDOWING_MOUSE_LEFT_DOWN};
    OK(windowing_send_hardware_input(context, &guest, TID1, &same_hit, &position));
    OK(windowing_get_message(context, &guest, &tid1_input, &message));
    CHECK(message.window == top_handle && message.code == WINDOWING_WM_MOUSEMOVE);
    OK(windowing_get_message(context, &guest, &tid1_input, &message));
    CHECK(message.window == top_handle && message.code == WINDOWING_WM_LEFT_DOWN);
    CHECK(windowing_get_message(context, &guest, &tid2_input, &message) == RUNTIME_STATUS_NOT_FOUND);

    const WindowingHardwareInput foreign_hit = {.origin = WINDOWING_INPUT_HARDWARE, .x = 150, .y = 50,
        .flags = WINDOWING_MOUSE_MOVE | WINDOWING_MOUSE_ABSOLUTE | WINDOWING_MOUSE_LEFT_UP};
    OK(windowing_send_hardware_input(context, &guest, TID1, &foreign_hit, &position));
    OK(windowing_get_message(context, &guest, &tid2_input, &message));
    CHECK(message.window == foreign_child_handle && message.code == WINDOWING_WM_MOUSEMOVE);
    OK(windowing_get_message(context, &guest, &tid2_input, &message));
    CHECK(message.window == foreign_child_handle && message.code == WINDOWING_WM_LEFT_UP);
    CHECK(windowing_get_message(context, &guest, &tid1_input, &message) == RUNTIME_STATUS_NOT_FOUND);

    const WindowingHardwareInput grandchild_hit = {.origin = WINDOWING_INPUT_HARDWARE, .x = 160, .y = 60,
        .flags = WINDOWING_MOUSE_MOVE | WINDOWING_MOUSE_ABSOLUTE};
    OK(windowing_send_hardware_input(context, &guest, TID1, &grandchild_hit, &position));
    OK(windowing_get_message(context, &guest, &tid2_input, &message));
    CHECK(message.window == foreign_child_handle && message.code == WINDOWING_WM_MOUSEMOVE);
    CHECK(windowing_get_message(context, &guest, &tid1_input, &message) == RUNTIME_STATUS_NOT_FOUND);

    const WindowingHardwareInput hidden_hit = {.origin = WINDOWING_INPUT_HARDWARE, .x = 300, .y = 50,
        .flags = WINDOWING_MOUSE_MOVE | WINDOWING_MOUSE_ABSOLUTE};
    OK(windowing_send_hardware_input(context, &guest, TID1, &hidden_hit, &position));
    OK(windowing_get_message(context, &guest, &tid1_input, &message));
    CHECK(message.window == top_handle && message.code == WINDOWING_WM_MOUSEMOVE);
    CHECK(windowing_get_message(context, &guest, &tid2_input, &message) == RUNTIME_STATUS_NOT_FOUND);

    const WindowingHardwareInput transparent_hit = {.origin = WINDOWING_INPUT_HARDWARE, .x = 300, .y = 140,
        .flags = WINDOWING_MOUSE_MOVE | WINDOWING_MOUSE_ABSOLUTE};
    OK(windowing_send_hardware_input(context, &guest, TID1, &transparent_hit, &position));
    OK(windowing_get_message(context, &guest, &tid1_input, &message));
    CHECK(message.window == top_handle && message.code == WINDOWING_WM_MOUSEMOVE);
    CHECK(windowing_get_message(context, &guest, &tid2_input, &message) == RUNTIME_STATUS_NOT_FOUND);

    WindowingCaptureChange capture = {0};
    OK(windowing_set_capture_window(context, &guest, TID1, top.handle, false, false, &capture));
    CHECK(capture.window == top.handle);
    const WindowingHardwareInput captured_hit = {.origin = WINDOWING_INPUT_HARDWARE, .x = 170, .y = 70,
        .flags = WINDOWING_MOUSE_MOVE | WINDOWING_MOUSE_ABSOLUTE};
    OK(windowing_send_hardware_input(context, &guest, TID1, &captured_hit, &position));
    OK(windowing_get_message(context, &guest, &tid1_input, &message));
    CHECK(message.window == top_handle && message.code == WINDOWING_WM_MOUSEMOVE);
    CHECK(windowing_get_message(context, &guest, &tid2_input, &message) == RUNTIME_STATUS_NOT_FOUND);
    OK(windowing_set_capture_window(context, &guest, TID1, 0, false, false, &capture));

    OK(runtime_notify_process_exited(context, &guest));
}

int main(void)
{
    RuntimeContext *context = start_runtime();
    test_default_desktop_inheritance(context);
    test_desktop_locator(context);
    test_guest_isolation(context);
    test_queue_and_paint(context);
    test_show_update_region(context);
    test_clipboard_and_hooks(context);
    test_surface_selection(context);
    test_input(context);
    test_raw_input_and_mouse_filters(context);
    test_hid_reports(context);
    test_absolute_touch(context);
    test_display_input(context);
    test_pointer_clamps_to_scaled_display(context);
    test_touch_hits_scaled_monitor(context);
    test_cursor_frame_export(context);
    test_gyro_pointer_active_modes();
    test_attach_thread_input_two_threads(context);
    test_attach_thread_input_child_and_multiplicity(context);
    test_attach_thread_input_three_thread_graph(context);
    test_attach_thread_input_star_root_exit(context);
    test_mouse_cross_thread_child_routing(context);
    OK(runtime_destroy(context));
    context = start_runtime();
    test_gyro_gamepad_and_capture(context);
    OK(runtime_destroy(context));
    context = start_runtime();
    test_floating_keyboard(context);
    OK(runtime_destroy(context));
    return EXIT_SUCCESS;
}
