#include <stddef.h>

#include "audio_engine.h"

static const char *const audio_dependencies[] = {"synchronization", NULL};

static int initialize_audio(RuntimeContext *runtime)
{
    return audio_engine_initialize(runtime);
}

const RuntimeModule audio_module = {
    .name = "audio",
    .dependencies = audio_dependencies,
    .initialize = initialize_audio,
    .on_process_exited = audio_engine_process_exited,
    .shutdown = audio_engine_shutdown
};

CARAFE_REGISTER_MODULE(audio_module);
