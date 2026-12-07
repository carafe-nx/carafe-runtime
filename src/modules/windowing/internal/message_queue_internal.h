#ifndef CARAFE_MESSAGE_QUEUE_INTERNAL_H
#define CARAFE_MESSAGE_QUEUE_INTERNAL_H

#include "windowing_internal.h"

enum { WINDOWING_QUEUE_LIMIT = 4096 };

struct WindowingQueuedMessage {
    WindowingQueuedMessage *next;
    WindowingMessage message;
    WindowingSend *send;
};

__attribute__((visibility("hidden")))
uint64_t windowing_queue_next_timer_deadline_locked(const WindowingThread *thread, uint64_t after_ms);
__attribute__((visibility("hidden")))
bool windowing_queue_code_matches(const WindowingMessageFilter *filter, uint32_t code);
__attribute__((visibility("hidden")))
void windowing_queue_drop_timers_locked(WindowingThread *thread, WindowingHandle handle);
__attribute__((visibility("hidden")))
bool windowing_queue_take_timer_locked(WindowingThread *thread, const WindowingMessageFilter *filter,
                                       WindowingMessage *out_message);
__attribute__((visibility("hidden")))
RuntimeStatus windowing_queue_target_thread_locked(WindowingGuest *guest, uint32_t thread_id,
                                                   WindowingHandle handle, WindowingThread **out_thread);
__attribute__((visibility("hidden")))
RuntimeStatus windowing_queue_enqueue_locked(WindowingThread *thread, WindowingMessageList *list,
                                             const WindowingMessage *messages, size_t count, WindowingSend *send);
__attribute__((visibility("hidden")))
void windowing_queue_remove_locked(WindowingThread *thread, WindowingMessageList *list,
                                   WindowingQueuedMessage **link);
__attribute__((visibility("hidden")))
bool windowing_queue_valid_message(const WindowingMessage *message);
__attribute__((visibility("hidden")))
void windowing_queue_cancel_sends_to_locked(WindowingThread *receiver, WindowingHandle handle);
__attribute__((visibility("hidden")))
void windowing_queue_discard_outgoing_sends_locked(WindowingThread *thread);
__attribute__((visibility("hidden")))
bool windowing_queue_has_send_result_locked(const WindowingThread *thread);
__attribute__((visibility("hidden")))
void windowing_queue_take_sent_locked(WindowingThread *thread, WindowingMessage *out_message);

#endif
