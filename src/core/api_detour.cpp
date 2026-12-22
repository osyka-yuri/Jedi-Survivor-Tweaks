#include "api_detour.hpp"

#include "gateway_allocator.hpp"
#include "instruction_relocator.hpp"
#include "logging.hpp"
#include "scoped_virtual_protect.hpp"
#include "thread_suspender.hpp"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <format>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace jst::core {

namespace {

constexpr size_t kRelativeJumpSize = 5;
constexpr size_t kAbsoluteJumpSize = 14;
constexpr size_t kTrampolinePageSize = 4096;
constexpr int kMaxSuspendAttempts = 8;

struct ResolvedPatchTarget {
    uintptr_t patchTarget = 0;
    std::optional<uintptr_t> chainedDestination;
    std::array<std::byte, ApiDetour::kOriginalBytesCapacity> originalBytes{};
    size_t overwriteLength = 0;
};

enum class WriteStage : uint8_t {
    Ok = 0,
    InvalidState,
    BusyWindow,
    Protect,
    Flush,
};

struct RawWriteStatus {
    WriteStage stage = WriteStage::InvalidState;
    DWORD win32Error = 0;

    [[nodiscard]] bool Ok() const noexcept { return stage == WriteStage::Ok; }
};

[[nodiscard]] bool IsExecutableProtect(DWORD protect) noexcept {
    constexpr DWORD kExecMask =
        PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return (protect & kExecMask) != 0 && (protect & (PAGE_GUARD | PAGE_NOACCESS)) == 0;
}

[[nodiscard]] bool
AnyThreadInsideWindow(const std::vector<HANDLE>& threads, uintptr_t start, size_t length) noexcept {
    const uintptr_t end = start + length;
    for (HANDLE thread : threads) {
        alignas(16) CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_CONTROL;
        if (!GetThreadContext(thread, &ctx)) {
            continue;
        }
        // Offset 0 is safe (instruction boundary for E9 or restored prologue).
        if (ctx.Rip > start && ctx.Rip < end) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] RawWriteStatus WriteTargetBytesNoAlloc(uintptr_t target,
    std::span<const std::byte> bytes) noexcept {
    if (target == 0 || bytes.empty()) {
        return RawWriteStatus{.stage = WriteStage::InvalidState};
    }

    ScopedVirtualProtect protection(reinterpret_cast<void*>(target),
        bytes.size(),
        PAGE_EXECUTE_READWRITE);
    if (!protection.Active()) {
        return RawWriteStatus{.stage = WriteStage::Protect, .win32Error = GetLastError()};
    }

    std::memcpy(reinterpret_cast<void*>(target), bytes.data(), bytes.size());

    if (!protection.FlushInstructionCache()) {
        return RawWriteStatus{.stage = WriteStage::Flush, .win32Error = GetLastError()};
    }
    return RawWriteStatus{.stage = WriteStage::Ok};
}

[[nodiscard]] HookError FormatWriteStatusError(std::string_view site,
    const RawWriteStatus& status) {
    switch (status.stage) {
    case WriteStage::BusyWindow:
        return MakeError(HookErrorCode::InvalidState,
            site,
            "A thread remained inside the target patch window");
    case WriteStage::Protect:
        return MakeError(HookErrorCode::ProtectionFailure,
            site,
            std::format("Failed to make target writable (Win32 error {})", status.win32Error));
    case WriteStage::Flush:
        return MakeError(HookErrorCode::CacheFlushFailure,
            site,
            std::format("Failed to flush target instructions (Win32 error {})", status.win32Error));
    default:
        return MakeError(HookErrorCode::InvalidState, site, "Invalid detour patch state");
    }
}

template <typename Fn>
[[nodiscard]] RawWriteStatus
WithSuspendedClearWindow(uintptr_t target, size_t overwriteLength, Fn&& fn) noexcept {
    for (int attempt = 0; attempt < kMaxSuspendAttempts; ++attempt) {
        {
            // Keep ThreadSuspender strictly around allocation-free context
            // checks and splice writes. GetThreadContext also synchronizes
            // suspension.
            ThreadSuspender suspender(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT);
            if (!AnyThreadInsideWindow(suspender.Threads(), target, overwriteLength)) {
                return fn();
            }
        }
        if (attempt + 1 < kMaxSuspendAttempts) {
            SwitchToThread();
        }
    }
    return RawWriteStatus{.stage = WriteStage::BusyWindow};
}

struct PatchRegion {
    uintptr_t target = 0;
    uintptr_t regionEnd = 0;
};

// Follows a hotpatchable `jmp short rel8` entry (typically `EB F9` -> `E9 rel32`
// in the 5-byte slack space preceding the function) when its target is a
// non-overlapping committed executable `E9 rel32`.
[[nodiscard]] std::optional<PatchRegion> TryFollowHotpatchJump(uintptr_t target,
    uintptr_t regionEnd) noexcept {
    const auto* entryBytes = reinterpret_cast<const uint8_t*>(target);
    if (regionEnd - target < 2 || entryBytes[0] != 0xEB) {
        return std::nullopt;
    }

    const intptr_t rawShortTarget =
        static_cast<intptr_t>(target + 2) + static_cast<int8_t>(entryBytes[1]);
    if (rawShortTarget <= 0) {
        return std::nullopt;
    }

    const uintptr_t shortTarget = static_cast<uintptr_t>(rawShortTarget);
    const bool nonOverlapping = shortTarget <= target ? (target - shortTarget >= kRelativeJumpSize)
                                                      : (shortTarget - target >= 2);
    if (!nonOverlapping) {
        return std::nullopt;
    }

    MEMORY_BASIC_INFORMATION shortInfo{};
    if (VirtualQuery(reinterpret_cast<const void*>(shortTarget), &shortInfo, sizeof(shortInfo)) !=
            sizeof(shortInfo) ||
        shortInfo.State != MEM_COMMIT || !IsExecutableProtect(shortInfo.Protect)) {
        return std::nullopt;
    }

    const uintptr_t shortEnd =
        reinterpret_cast<uintptr_t>(shortInfo.BaseAddress) + shortInfo.RegionSize;
    if (shortEnd <= shortTarget || shortEnd - shortTarget < kRelativeJumpSize ||
        *reinterpret_cast<const uint8_t*>(shortTarget) != 0xE9) {
        return std::nullopt;
    }
    return PatchRegion{.target = shortTarget, .regionEnd = shortEnd};
}

[[nodiscard]] std::expected<ResolvedPatchTarget, HookError> ResolvePatchTarget(uintptr_t target,
    std::string_view site) {
    MEMORY_BASIC_INFORMATION memInfo{};
    if (VirtualQuery(reinterpret_cast<const void*>(target), &memInfo, sizeof(memInfo)) !=
            sizeof(memInfo) ||
        memInfo.State != MEM_COMMIT || !IsExecutableProtect(memInfo.Protect)) {
        return std::unexpected(MakeError(HookErrorCode::ProtectionFailure,
            site,
            std::format("Target 0x{:X} is not in committed executable memory", target)));
    }

    const uintptr_t regionEnd =
        reinterpret_cast<uintptr_t>(memInfo.BaseAddress) + memInfo.RegionSize;
    if (regionEnd <= target) {
        return std::unexpected(
            MakeError(HookErrorCode::InvalidState, site, "Invalid target memory region bounds"));
    }

    // Handle pre-existing relative jump hooks (e.g., Steam Overlay's
    // gameoverlayrenderer64.dll hooking hid.dll exports before bootstrap).
    const PatchRegion patch =
        TryFollowHotpatchJump(target, regionEnd).value_or(PatchRegion{target, regionEnd});
    ResolvedPatchTarget result{.patchTarget = patch.target};
    const auto* patchBytes = reinterpret_cast<const uint8_t*>(result.patchTarget);
    if (patch.regionEnd - result.patchTarget >= kRelativeJumpSize && patchBytes[0] == 0xE9) {
        int32_t rel32 = 0;
        std::memcpy(&rel32, patchBytes + 1, sizeof(rel32));
        const intptr_t rawDestination =
            static_cast<intptr_t>(result.patchTarget + kRelativeJumpSize) + rel32;
        if (rawDestination <= 0) {
            return std::unexpected(
                MakeError(HookErrorCode::InvalidState, site, "Invalid chained jmp rel32 target"));
        }
        const uintptr_t destination = static_cast<uintptr_t>(rawDestination);
        if (destination == result.patchTarget || destination == target) {
            return std::unexpected(MakeError(HookErrorCode::UnsupportedRelativeControlFlow,
                site,
                "Refusing to chain a self-referencing jmp rel32"));
        }
        result.chainedDestination = destination;
        result.overwriteLength = kRelativeJumpSize;
    } else {
        const size_t available =
            std::min<size_t>(ApiDetour::kOriginalBytesCapacity, regionEnd - target);
        auto measured = detail::MeasureInstructionWindow(
            std::span<const std::byte>(reinterpret_cast<const std::byte*>(target), available),
            kRelativeJumpSize,
            site);
        if (!measured) {
            return std::unexpected(std::move(measured).error());
        }
        if (*measured > ApiDetour::kOriginalBytesCapacity) {
            return std::unexpected(MakeError(HookErrorCode::InsufficientPatchWindow,
                site,
                std::format("Overwrite window {} exceeds the {}-byte limit",
                    *measured,
                    ApiDetour::kOriginalBytesCapacity)));
        }
        result.overwriteLength = *measured;
    }

    std::memcpy(result.originalBytes.data(),
        reinterpret_cast<const void*>(result.patchTarget),
        result.overwriteLength);
    return result;
}

[[nodiscard]] std::expected<uintptr_t, HookError> BuildAndSealTrampoline(
    std::span<std::byte> trampolineSpan,
    uintptr_t detour,
    const ResolvedPatchTarget& resolved,
    std::string_view site) {
    constexpr size_t kOriginalOffset = kAbsoluteJumpSize;
    const size_t requiredBodySize = resolved.chainedDestination
                                        ? kAbsoluteJumpSize
                                        : resolved.overwriteLength + kAbsoluteJumpSize;
    if (kOriginalOffset + requiredBodySize > trampolineSpan.size()) {
        return std::unexpected(MakeError(HookErrorCode::TrampolineCapacityExceeded,
            site,
            "Trampoline buffer is too small for detour and original continuation"));
    }

    const uintptr_t originalAddr =
        reinterpret_cast<uintptr_t>(trampolineSpan.data()) + kOriginalOffset;
    std::memset(trampolineSpan.data(), 0xCC, trampolineSpan.size());
    WriteAbsoluteJump(trampolineSpan.first(kAbsoluteJumpSize), detour);

    if (resolved.chainedDestination) {
        WriteAbsoluteJump(trampolineSpan.subspan(kOriginalOffset, kAbsoluteJumpSize),
            *resolved.chainedDestination);
    } else {
        auto relocated = detail::RelocateInstructions(
            std::span<const std::byte>(resolved.originalBytes.data(), resolved.overwriteLength),
            resolved.patchTarget,
            originalAddr,
            trampolineSpan.size() - kOriginalOffset - kAbsoluteJumpSize,
            site);
        if (!relocated) {
            return std::unexpected(std::move(relocated).error());
        }
        std::copy(relocated->begin(),
            relocated->end(),
            trampolineSpan.subspan(kOriginalOffset).begin());
        WriteAbsoluteJump(
            trampolineSpan.subspan(kOriginalOffset + relocated->size(), kAbsoluteJumpSize),
            resolved.patchTarget + resolved.overwriteLength);
    }

    DWORD oldProtect = 0;
    if (!VirtualProtect(trampolineSpan.data(),
            trampolineSpan.size(),
            PAGE_EXECUTE_READ,
            &oldProtect)) {
        const DWORD err = GetLastError();
        return std::unexpected(MakeError(HookErrorCode::ProtectionFailure,
            site,
            std::format("Failed to seal trampoline RX (Win32 error {})", err)));
    }
    if (!FlushInstructionCache(GetCurrentProcess(), trampolineSpan.data(), trampolineSpan.size())) {
        const DWORD err = GetLastError();
        return std::unexpected(MakeError(HookErrorCode::CacheFlushFailure,
            site,
            std::format("Failed to flush trampoline cache (Win32 error {})", err)));
    }
    return originalAddr;
}

} // namespace

ApiDetour::~ApiDetour() {
    if (m_installed.load(std::memory_order_acquire) || m_needsRollback) {
        try {
            (void)Uninstall();
        } catch (const std::exception& error) {
            ReportSuppressedException("ApiDetour::~ApiDetour", error.what());
        } catch (...) {
            ReportSuppressedException("ApiDetour::~ApiDetour", nullptr);
        }
    }
    if (m_trampoline && !m_trampolineRetained) {
        VirtualFree(m_trampoline, 0, MEM_RELEASE);
        m_trampoline = nullptr;
    }
}

bool ApiDetour::TryEnter() noexcept {
    auto state = CallState();
    uint32_t observed = state.load(std::memory_order_acquire);
    while ((observed & kAdmissionOpen) != 0) {
        if (state.compare_exchange_weak(observed,
                observed + kActiveIncrement,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            return true;
        }
    }
    return false;
}

void ApiDetour::Exit() noexcept {
    const uint32_t remaining =
        CallState().fetch_sub(kActiveIncrement, std::memory_order_acq_rel) - kActiveIncrement;
    if (remaining == 0) {
        WakeByAddressAll(&m_callState);
    }
}

void ApiDetour::CloseAdmission() noexcept {
    CallState().fetch_and(kActiveMask, std::memory_order_acq_rel);
}

bool ApiDetour::WaitForIdle(std::optional<uint32_t> timeoutMs) const noexcept {
    const auto state = CallState();
    const bool hasDeadline = timeoutMs.has_value();
    const ULONGLONG deadline = hasDeadline ? GetTickCount64() + *timeoutMs : 0;

    for (uint32_t observed = state.load(std::memory_order_acquire); (observed & kActiveMask) != 0;
        observed = state.load(std::memory_order_acquire)) {
        DWORD waitMs = INFINITE;
        if (hasDeadline) {
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline) {
                return false;
            }
            waitMs = static_cast<DWORD>(std::min<ULONGLONG>(deadline - now, INFINITE - 1));
        }
        (void)WaitOnAddress(&m_callState, &observed, sizeof(observed), waitMs);
    }
    return true;
}

uint32_t ApiDetour::ActiveCount() const noexcept {
    return (CallState().load(std::memory_order_acquire) & kActiveMask) / kActiveIncrement;
}

#if defined(JST_UNIT_TESTS)
uint32_t ApiDetour::ActiveCountForTests() const noexcept {
    return ActiveCount();
}
#endif

std::expected<void, HookError>
ApiDetour::Install(uintptr_t target, uintptr_t detour, std::string_view site) {
    if (m_drainPending) {
        return std::unexpected(MakeError(HookErrorCode::InvalidState,
            site,
            "Cannot reinstall ApiDetour while previous calls are still draining"));
    }
    if (m_needsRollback) {
        return std::unexpected(MakeError(HookErrorCode::InvalidState,
            site,
            "Cannot reinstall ApiDetour while rollback is pending"));
    }
    if (m_installed.load(std::memory_order_acquire)) {
        return {};
    }
    if (target == 0 || detour == 0) {
        return std::unexpected(
            MakeError(HookErrorCode::InvalidState, site, "Target and detour must be non-zero"));
    }

    auto resolved = ResolvePatchTarget(target, site);
    if (!resolved) {
        return std::unexpected(std::move(resolved).error());
    }

    // Reuse an already-retained trampoline only when reinstalling the same
    // site, chained destination, and original prologue bytes (so a changed
    // E9 chain or modified non-E9 prologue never executes stale instructions).
    std::byte* trampoline = m_trampoline;
    size_t trampolineSize = m_trampolineSize;
    bool allocatedHere = false;
    if (trampoline) {
        const bool sameOriginalBytes = m_overwriteLength == resolved->overwriteLength &&
                                       std::memcmp(resolved->originalBytes.data(),
                                           m_originalBytes.data(),
                                           resolved->overwriteLength) == 0;
        if (m_target != resolved->patchTarget || m_detour != detour ||
            m_chainedDestination != resolved->chainedDestination || !sameOriginalBytes) {
            return std::unexpected(MakeError(HookErrorCode::InvalidState,
                site,
                "Cannot retarget or reuse an ApiDetour whose target bytes changed"));
        }
    } else {
        void* memory = detail::TryAllocateNear(resolved->patchTarget, kTrampolinePageSize);
        if (!memory) {
            return std::unexpected(MakeError(HookErrorCode::AllocationFailure,
                site,
                std::format("Failed to allocate trampoline near 0x{:X}", resolved->patchTarget)));
        }
        trampoline = static_cast<std::byte*>(memory);
        trampolineSize = kTrampolinePageSize;
        allocatedHere = true;
    }

    struct TrampolineGuard final {
        std::byte* memory = nullptr;
        bool active = false;

        ~TrampolineGuard() noexcept {
            if (active && memory) {
                VirtualFree(memory, 0, MEM_RELEASE);
            }
        }
    };

    TrampolineGuard trampolineGuard{.memory = trampoline, .active = allocatedHere};

    const uintptr_t trampolineAddr = reinterpret_cast<uintptr_t>(trampoline);
    auto dispToGateway =
        detail::CalculateRel32(resolved->patchTarget + kRelativeJumpSize, trampolineAddr, site);
    if (!dispToGateway) {
        return std::unexpected(std::move(dispToGateway).error());
    }

    uintptr_t builtOriginalAddr = 0;
    if (allocatedHere) {
        auto built = BuildAndSealTrampoline(std::span<std::byte>(trampoline, trampolineSize),
            detour,
            *resolved,
            site);
        if (!built) {
            return std::unexpected(std::move(built).error());
        }
        builtOriginalAddr = *built;
    }

    // Reserve site storage before patching so committing metadata afterwards cannot throw.
    std::string siteCopy(site);
    if (allocatedHere) {
        m_original.store(builtOriginalAddr, std::memory_order_release);
    }

    std::array<std::byte, kOriginalBytesCapacity> patch{};
    std::fill_n(patch.begin(), resolved->overwriteLength, std::byte{0x90});
    patch[0] = std::byte{0xE9};
    const int32_t rel32 = *dispToGateway;
    std::memcpy(patch.data() + 1, &rel32, sizeof(rel32));

    RawWriteStatus rollbackStatus{.stage = WriteStage::Ok};
    bool rollbackAttempted = false;
    const RawWriteStatus writeStatus =
        WithSuspendedClearWindow(resolved->patchTarget, resolved->overwriteLength, [&]() noexcept {
            // Open admission only after suspension succeeded and no thread sits
            // inside the patch window so late threads cannot observe it early.
            CallState().store(kAdmissionOpen, std::memory_order_release);
            const RawWriteStatus status = WriteTargetBytesNoAlloc(resolved->patchTarget,
                std::span<const std::byte>(patch.data(), resolved->overwriteLength));
            if (!status.Ok()) {
                // Only roll back if bytes could have been written (Flush stage).
                // InvalidState and Protect fail before memcpy runs.
                if (status.stage == WriteStage::Flush) {
                    rollbackAttempted = true;
                    rollbackStatus = WriteTargetBytesNoAlloc(resolved->patchTarget,
                        std::span<const std::byte>(resolved->originalBytes.data(),
                            resolved->overwriteLength));
                }
                CloseAdmission();
            }
            return status;
        });

    const auto commitMetadata = [&]() noexcept {
        m_site = std::move(siteCopy);
        m_target = resolved->patchTarget;
        m_detour = detour;
        m_chainedDestination = resolved->chainedDestination;
        m_trampoline = trampoline;
        m_trampolineSize = trampolineSize;
        m_originalBytes = resolved->originalBytes;
        m_overwriteLength = resolved->overwriteLength;
        trampolineGuard.active = false;
        m_trampolineRetained = true;
    };

    if (!writeStatus.Ok()) {
        if (rollbackAttempted && !rollbackStatus.Ok()) {
            commitMetadata();
            m_needsRollback = true;
            return std::unexpected(FormatWriteStatusError(m_site, rollbackStatus));
        }
        if (allocatedHere) {
            m_original.store(0, std::memory_order_release);
        }
        return std::unexpected(FormatWriteStatusError(siteCopy, writeStatus));
    }

    commitMetadata();
    m_needsRollback = false;
    m_drainPending = false;
    m_installed.store(true, std::memory_order_release);
    return {};
}

std::expected<void, HookError> ApiDetour::Uninstall(std::optional<uint32_t> waitTimeoutMs) {
    if (!m_drainPending) {
        if (!m_installed.load(std::memory_order_acquire) && !m_needsRollback) {
            return {};
        }

        CloseAdmission();

        const RawWriteStatus restoreStatus =
            WithSuspendedClearWindow(m_target, m_overwriteLength, [&]() noexcept {
                return WriteTargetBytesNoAlloc(m_target,
                    std::span<const std::byte>(m_originalBytes.data(), m_overwriteLength));
            });

        if (!restoreStatus.Ok()) {
            // Admission is already closed; reflect that in m_installed and keep
            // m_needsRollback set so Install() fails closed and Uninstall() retries.
            m_installed.store(false, std::memory_order_release);
            m_needsRollback = true;
            return std::unexpected(FormatWriteStatusError(m_site, restoreStatus));
        }

        m_installed.store(false, std::memory_order_release);
        m_needsRollback = false;
        m_drainPending = true;
    }

    if (!WaitForIdle(waitTimeoutMs)) {
        return std::unexpected(MakeError(HookErrorCode::InvalidState,
            m_site,
            std::format("Timed out waiting for {} active detour call(s) to exit", ActiveCount())));
    }
    m_drainPending = false;
    return {};
}

} // namespace jst::core
