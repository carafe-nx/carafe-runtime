#ifndef CARAFE_MESSAGE_QUEUE_INTERNAL_H
#define CARAFE_MESSAGE_QUEUE_INTERNAL_H

#include "windowing_internal.h"

__attribute__((visibility("hidden")))
uint64_t windowing_queue_next_timer_deadline_locked(const WindowingThread *thread);
__attribute__((visibility("hidden")))
void windowing_queue_drop_timers_locked(WindowingThread *thread, WindowingHandle handle);
__attribute__((visibility("hidden")))
bool windowing_queue_take_timer_locked(WindowingThread *thread, const WindowingMessageFilter *filter,
                                       WindowingMessage *out_message);
__attribute__((visibility("hidden")))
RuntimeStatus windowing_queue_target_thread_locked(WindowingGuest *guest, uint32_t thread_id,
                                                   WindowingHandle handle, WindowingThread **out_thread);

#endif
