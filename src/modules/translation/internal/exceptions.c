#include "translation_internal.h"

enum {
    WOW64_TEB_CPU_AREA = 0x1488,
    WOW64_TEB_FEX_THREAD = 0x1500,
    WOW64_TEB_FEX_CONTROL = 0x1508,
    WOW64_CPU_MACHINE = 2,
    WOW64_CPU_CONTEXT = 4,
    WOW64_I386_EBP = 0xb4,
    WOW64_I386_ESP = 0xc4,
    FEX_THREAD_FRAME = 0,
    FEX_THREAD_SPAN = 0x10000,
    FEX_FRAME_RIP = 24,
    FEX_FRAME_GENERAL_REGISTERS = 32,
    FEX_REGISTER_ESP = 4,
    FEX_REGISTER_EBP = 5,
    FEX_CONTROL_IN_JIT = 1u << 0,
    FEX_CONTROL_CPU_AREA_DIRTY = 1u << 2
};

typedef struct Wow64TebPrefix {
    uint8_t reserved[0x1488];
    uint64_t cpu_area;
    uint8_t tls_slots[0x70];
    uint64_t fex_thread;
    uint32_t fex_control;
} Wow64TebPrefix;

typedef struct Wow64CpuAreaPrefix {
    uint16_t flags;
    uint16_t machine;
    uint8_t context_prefix[0xb4];
    uint32_t frame_pointer;
    uint8_t reserved[12];
    uint32_t stack_pointer;
} Wow64CpuAreaPrefix;

typedef struct FexThreadPrefix {
    uint64_t frame;
} FexThreadPrefix;

typedef struct FexFramePrefix {
    uint64_t header[3];
    uint64_t instruction_pointer;
    uint64_t registers[6];
} FexFramePrefix;

typedef struct FexTebSlots {
    uint64_t thread;
    uint32_t control;
    uint32_t reserved;
} FexTebSlots;

_Static_assert(offsetof(Wow64TebPrefix, cpu_area) == WOW64_TEB_CPU_AREA, "TEB CPU area offset");
_Static_assert(offsetof(Wow64TebPrefix, fex_thread) == WOW64_TEB_FEX_THREAD, "TEB FEX thread offset");
_Static_assert(offsetof(Wow64TebPrefix, fex_control) == WOW64_TEB_FEX_CONTROL, "TEB FEX control offset");
_Static_assert(offsetof(FexTebSlots, control) == WOW64_TEB_FEX_CONTROL - WOW64_TEB_FEX_THREAD,
               "FEX TLS slots layout");
_Static_assert(offsetof(Wow64CpuAreaPrefix, machine) == WOW64_CPU_MACHINE, "WoW64 CPU machine offset");
_Static_assert(offsetof(Wow64CpuAreaPrefix, context_prefix) == WOW64_CPU_CONTEXT, "WoW64 CPU context offset");
_Static_assert(offsetof(Wow64CpuAreaPrefix, frame_pointer) == WOW64_CPU_CONTEXT + WOW64_I386_EBP, "i386 EBP offset");
_Static_assert(offsetof(Wow64CpuAreaPrefix, stack_pointer) == WOW64_CPU_CONTEXT + WOW64_I386_ESP, "i386 ESP offset");
_Static_assert(offsetof(FexThreadPrefix, frame) == FEX_THREAD_FRAME, "FEX thread frame offset");
_Static_assert(offsetof(FexFramePrefix, instruction_pointer) == FEX_FRAME_RIP, "FEX RIP offset");
_Static_assert(offsetof(FexFramePrefix, registers) == FEX_FRAME_GENERAL_REGISTERS, "FEX GPR offset");
_Static_assert(offsetof(FexFramePrefix, registers[FEX_REGISTER_ESP]) == 64, "FEX ESP offset");
_Static_assert(offsetof(FexFramePrefix, registers[FEX_REGISTER_EBP]) == 72, "FEX EBP offset");
_Static_assert(sizeof(FexFramePrefix) == 80, "FEX frame prefix size");

typedef struct ThreadReader {
    TranslationReadMemory read;
    void *user_data;
} ThreadReader;

static RuntimeStatus read_relative(ThreadReader reader, uint64_t base, size_t offset,
                                   void *destination, size_t size)
{
    if (!base || offset > UINT64_MAX - base || size - 1 > UINT64_MAX - base - offset)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    return reader.read(reader.user_data, base + offset, destination, size);
}

static int read_fex_frame(ThreadReader reader, uint64_t teb, TranslationWow64Registers *out_registers)
{
    FexTebSlots slots;
    if (read_relative(reader, teb, WOW64_TEB_FEX_THREAD, &slots, sizeof(slots)) != RUNTIME_STATUS_OK ||
        !slots.thread || (slots.control & (FEX_CONTROL_IN_JIT | FEX_CONTROL_CPU_AREA_DIRTY)))
        return 0;
    FexThreadPrefix thread;
    if (read_relative(reader, slots.thread, FEX_THREAD_FRAME, &thread, sizeof(thread)) != RUNTIME_STATUS_OK ||
        thread.frame <= slots.thread || thread.frame - slots.thread > FEX_THREAD_SPAN - sizeof(FexFramePrefix))
        return 0;
    FexFramePrefix frame;
    if (read_relative(reader, thread.frame, 0, &frame, sizeof(frame)) != RUNTIME_STATUS_OK)
        return 0;
    uint32_t control;
    if (read_relative(reader, teb, WOW64_TEB_FEX_CONTROL, &control, sizeof(control)) != RUNTIME_STATUS_OK ||
        control != slots.control)
        return 0;
    *out_registers = (TranslationWow64Registers){
        .instruction_pointer = (uint32_t)frame.instruction_pointer,
        .stack_pointer = (uint32_t)frame.registers[FEX_REGISTER_ESP],
        .frame_pointer = (uint32_t)frame.registers[FEX_REGISTER_EBP],
        .from_fex = 1
    };
    return 1;
}

static RuntimeStatus read_saved_registers(ThreadReader reader, uint64_t cpu_area,
                                          TranslationWow64Registers *out_registers)
{
    TranslationWow64Registers registers = {0};
    RuntimeStatus status = read_relative(reader, cpu_area, WOW64_CPU_CONTEXT + WOW64_I386_ESP,
                                          &registers.stack_pointer, sizeof(registers.stack_pointer));
    if (status != RUNTIME_STATUS_OK)
        return status;
    status = read_relative(reader, cpu_area, WOW64_CPU_CONTEXT + WOW64_I386_EBP,
                           &registers.frame_pointer, sizeof(registers.frame_pointer));
    if (status == RUNTIME_STATUS_OK)
        *out_registers = registers;
    return status;
}

RuntimeStatus translation_read_wow64_registers(TranslationReadMemory read, void *reader_data,
                                               uint64_t teb, TranslationWow64Registers *out_registers)
{
    if (!read || !teb || !out_registers)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    ThreadReader reader = {read, reader_data};
    uint64_t cpu_area;
    RuntimeStatus status = read_relative(reader, teb, WOW64_TEB_CPU_AREA, &cpu_area, sizeof(cpu_area));
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (!cpu_area)
        return RUNTIME_STATUS_NOT_FOUND;
    uint16_t machine;
    status = read_relative(reader, cpu_area, WOW64_CPU_MACHINE, &machine, sizeof(machine));
    if (status != RUNTIME_STATUS_OK)
        return status;
    if (machine != TRANSLATION_MACHINE_WOW64)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    if (read_fex_frame(reader, teb, out_registers))
        return RUNTIME_STATUS_OK;
    return read_saved_registers(reader, cpu_area, out_registers);
}

RuntimeStatus translation_handle_exception(RuntimeContext *runtime, GuestProcess *process, void *exception_context)
{
    if (!runtime || !exception_context)
        return RUNTIME_STATUS_INVALID_ARGUMENT;
    TranslationState *state = translation_active_state(runtime);
    if (!state || !state->operations.handle_exception)
        return RUNTIME_STATUS_NOT_SUPPORTED;
    return state->operations.handle_exception(state->bridge, process, exception_context);
}
