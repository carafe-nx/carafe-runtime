#ifndef CARAFE_AUDIO_ENGINE_H
#define CARAFE_AUDIO_ENGINE_H

#include "audio.h"

RuntimeStatus audio_engine_initialize(RuntimeContext *runtime);
void audio_engine_process_exited(RuntimeContext *runtime, GuestProcess *process);
void audio_engine_shutdown(RuntimeContext *runtime);

#endif
