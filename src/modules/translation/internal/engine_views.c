#include "translation_internal.h"

RuntimeStatus translation_allocate_engine_view(TranslationState *state, const TranslationGuest *guest,
                                               TranslationFexEngineView *request)
{
    if (!request || !request->size || request->size > SIZE_MAX || request->address > UINTPTR_MAX ||
        request->commit > 1 || request->wide > 1)
        return RUNTIME_STATUS_INVALID_ARGUMENT;

    if (state->operations.allocate_engine_view)
        return state->operations.allocate_engine_view(state->bridge, request);

    TranslationGuest owner;
    RuntimeStatus status = translation_guest_owner(guest, &owner);
    if (status != RUNTIME_STATUS_OK)
        return status;
    GuestMemoryContext *memory_context;
    status = translation_guest_memory(state, owner.process, &memory_context);
    if (status != RUNTIME_STATUS_OK)
        return status;

    const MemoryPlacement placement = {.address = request->address};
    uint32_t flags = (request->commit ? MEMORY_ENGINE_COMMIT : 0) |
                     (request->wide ? MEMORY_ENGINE_WIDE : 0);
    MemoryView view;
    status = memory_allocate_engine_view(memory_context, &placement, (size_t)request->size, flags, &view);
    if (status == RUNTIME_STATUS_OK)
        request->address = view.address;
    return status;
}
