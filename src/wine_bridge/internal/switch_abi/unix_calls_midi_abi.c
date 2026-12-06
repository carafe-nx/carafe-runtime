#include "unix_calls_audio_internal.h"

typedef struct MidiMessageArguments {
    UINT device, message;
    UINT_PTR user, parameter_one, parameter_two;
    UINT *error;
    BOOL *notify;
} MidiMessageArguments;

typedef struct MidiMessageArguments32 {
    uint32_t device, message, user, parameter_one, parameter_two, error, notify;
} MidiMessageArguments32;

typedef struct AuxMessageArguments {
    UINT device, message;
    UINT_PTR user, parameter_one, parameter_two;
    UINT *error;
} AuxMessageArguments;

typedef struct AuxMessageArguments32 {
    uint32_t device, message, user, parameter_one, parameter_two, error;
} AuxMessageArguments32;

typedef struct MidiWaitArguments {
    BOOL *quit, *notify;
} MidiWaitArguments;

typedef struct MidiWaitArguments32 {
    uint32_t quit, notify;
} MidiWaitArguments32;

NTSTATUS midi_get_driver(void *arguments)
{
    if (!arguments)
        return STATUS_INVALID_PARAMETER;
    *(WCHAR *)arguments = 0;
    return STATUS_SUCCESS;
}

static NTSTATUS midi_initialize(UINT *error)
{
    if (!error)
        return STATUS_INVALID_PARAMETER;
    *error = MMSYSERR_NOERROR;
    return STATUS_SUCCESS;
}

NTSTATUS midi_init(void *arguments)
{
    return arguments ? midi_initialize(*(UINT **)arguments) : STATUS_INVALID_PARAMETER;
}

NTSTATUS midi_init32(void *arguments)
{
    return arguments ? midi_initialize(GUEST_POINTER(*(const uint32_t *)arguments)) : STATUS_INVALID_PARAMETER;
}

static NTSTATUS midi_message(UINT message, UINT supported_message, UINT *error, BOOL *notify)
{
    if (!error)
        return STATUS_INVALID_PARAMETER;
    *error = message == supported_message ? MMSYSERR_NOERROR : MMSYSERR_BADDEVICEID;
    if (notify)
        *notify = FALSE;
    return STATUS_SUCCESS;
}

NTSTATUS midi_out_message(void *arguments)
{
    const MidiMessageArguments *request = arguments;
    return request ? midi_message(request->message, MODM_GETNUMDEVS, request->error, request->notify) :
                     STATUS_INVALID_PARAMETER;
}

NTSTATUS midi_in_message(void *arguments)
{
    const MidiMessageArguments *request = arguments;
    return request ? midi_message(request->message, MIDM_GETNUMDEVS, request->error, request->notify) :
                     STATUS_INVALID_PARAMETER;
}

NTSTATUS midi_message32(void *arguments)
{
    const MidiMessageArguments32 *request = arguments;
    if (!request)
        return STATUS_INVALID_PARAMETER;
    const UINT supported_message = request->message == MIDM_GETNUMDEVS ? MIDM_GETNUMDEVS : MODM_GETNUMDEVS;
    return midi_message(request->message, supported_message,
                        GUEST_POINTER(request->error), GUEST_POINTER(request->notify));
}

static NTSTATUS midi_end_wait(BOOL *quit, BOOL *notify)
{
    if (!quit)
        return STATUS_INVALID_PARAMETER;
    *quit = TRUE;
    if (notify)
        *notify = FALSE;
    return STATUS_SUCCESS;
}

NTSTATUS midi_wait(void *arguments)
{
    const MidiWaitArguments *request = arguments;
    return request ? midi_end_wait(request->quit, request->notify) : STATUS_INVALID_PARAMETER;
}

NTSTATUS midi_wait32(void *arguments)
{
    const MidiWaitArguments32 *request = arguments;
    return request ? midi_end_wait(GUEST_POINTER(request->quit), GUEST_POINTER(request->notify)) :
                     STATUS_INVALID_PARAMETER;
}

static NTSTATUS aux_message_result(UINT message, UINT *error)
{
    if (!error)
        return STATUS_INVALID_PARAMETER;
    *error = message == AUXDM_GETNUMDEVS || message == DRVM_INIT || message == DRVM_EXIT ?
             MMSYSERR_NOERROR : MMSYSERR_BADDEVICEID;
    return STATUS_SUCCESS;
}

NTSTATUS aux_message(void *arguments)
{
    const AuxMessageArguments *request = arguments;
    return request ? aux_message_result(request->message, request->error) : STATUS_INVALID_PARAMETER;
}

NTSTATUS aux_message32(void *arguments)
{
    const AuxMessageArguments32 *request = arguments;
    return request ? aux_message_result(request->message, GUEST_POINTER(request->error)) : STATUS_INVALID_PARAMETER;
}
