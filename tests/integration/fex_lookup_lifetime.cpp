#include <FEXCore/Config/Config.h>
#include <FEXCore/Core/Context.h>
#include <FEXCore/Core/HostFeatures.h>
#include <FEXCore/Core/SignalDelegator.h>
#include <FEXCore/HLE/SyscallHandler.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <sys/mman.h>

class LookupLifetimeSyscalls final : public FEXCore::HLE::SyscallHandler {
public:
    void HandleSyscall(FEXCore::Core::CpuStateFrame*) override { std::abort(); }

    FEXCore::HLE::ExecutableRangeInfo QueryGuestExecutableRange(FEXCore::Core::InternalThreadState*,
                                                               uint64_t) override {
        return {};
    }

    std::optional<FEXCore::ExecutableFileSectionInfo> LookupExecutableFileSection(
        FEXCore::Core::InternalThreadState*, uint64_t) override {
        return std::nullopt;
    }

    void MarkOvercommitRange(uint64_t start, uint64_t) override {
        if (reservation)
            std::abort();
        reservation = start;
    }

    void UnmarkOvercommitRange(uint64_t start, uint64_t) override {
        unsigned char residency;
        if (!reservation || start != reservation)
            std::abort();
        if (mincore(reinterpret_cast<void*>(start), 1, &residency)) {
            std::fputs("Lookup cache address was released before overcommit was unregistered\n", stderr);
            std::exit(1);
        }
        retired_reservation = reservation;
        reservation = 0;
    }

    uint64_t reservation = 0;
    uint64_t retired_reservation = 0;
};

int main() {
    FEXCore::Config::Initialize();
    FEXCore::Config::Load();
    FEXCore::Config::Set(FEXCore::Config::CONFIG_IS64BIT_MODE, "1");
    FEXCore::HostFeatures features{};
    features.DCacheLineLog2 = 4;
    features.HostType = FEXCore::HostFeatures::HostTypeEnum::Wow64;
    features.CPUMIDRs.assign(4, 0x411fd071);
    LookupLifetimeSyscalls syscalls;
    FEXCore::SignalDelegator signals;
    auto context = FEXCore::Context::Context::CreateNewContext(features);
    context->SetSignalDelegator(&signals);
    context->SetSyscallHandler(&syscalls);
    context->EnableExitOnHLT();
    if (!context->InitCore())
        return 2;
    auto* thread = context->CreateThread();
    context->DestroyThread(thread);
    unsigned char residency;
    if (!syscalls.retired_reservation || syscalls.reservation ||
        mincore(reinterpret_cast<void*>(syscalls.retired_reservation), 1, &residency) != -1 || errno != ENOMEM)
        return 2;
    std::puts("Lookup cache overcommit was unregistered before its address was released");
}
