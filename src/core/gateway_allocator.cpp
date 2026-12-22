#include "gateway_allocator.hpp"
#include "scoped_virtual_protect.hpp"

#include "hook_types.hpp"
#include "memory_scanner.hpp" // GetGameModuleInfo

#include <windows.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <format>
#include <limits>
#include <mutex>
#include <span>
#include <string_view>

namespace jst::core::detail {

using jst::core::MakeError;

namespace {

constexpr size_t kArenaSize = size_t{64} * 1024;
// A guarded returning-call gateway needs room for admission acquisition,
// detour invocation, activity release/wakeup, and the closed-gate bypass.
constexpr size_t kGatewaySize = 128;

struct GatewayArenaState {
    std::byte* base = nullptr;
    size_t used = 0;
    bool sealed = false;
    std::once_flag initializeOnce;
    std::mutex mutex;
};

GatewayArenaState g_state;

uintptr_t AlignDown(uintptr_t value, uintptr_t alignment) {
    return value - value % alignment;
}

bool EnsureInitialized() {
    bool ok = true;
    std::call_once(g_state.initializeOnce, [&] {
        auto module = GetGameModuleInfo();
        if (!module) {
            ok = false;
            return;
        }

        void* memory = TryAllocateNear(module->base, kArenaSize);
        if (!memory) {
            ok = false;
            return;
        }
        g_state.base = static_cast<std::byte*>(memory);
    });
    return ok && g_state.base != nullptr;
}

void WriteAbsoluteJumpImpl(std::span<std::byte> destination, uintptr_t target) {
    static constexpr std::array<std::byte, 6> opcode{
        std::byte{0xFF},
        std::byte{0x25},
        std::byte{0x00},
        std::byte{0x00},
        std::byte{0x00},
        std::byte{0x00},
    };
    std::copy(opcode.begin(), opcode.end(), destination.begin());
    std::memcpy(destination.data() + opcode.size(), &target, sizeof(target));
}

bool IsInRel32Range(uintptr_t originEnd, uintptr_t candidate) noexcept {
    const int64_t diff = static_cast<int64_t>(candidate) - static_cast<int64_t>(originEnd);
    return diff >= std::numeric_limits<int32_t>::min() &&
           diff <= std::numeric_limits<int32_t>::max();
}

} // anonymous namespace

// Public surface

void* TryAllocateNear(uintptr_t origin, size_t size) {
    if (size == 0) {
        return nullptr;
    }

    SYSTEM_INFO systemInfo{};
    GetSystemInfo(&systemInfo);

    constexpr uintptr_t kRelJumpSize = 5;
    const uintptr_t granularity = systemInfo.dwAllocationGranularity;
    const uintptr_t minimumAddress =
        reinterpret_cast<uintptr_t>(systemInfo.lpMinimumApplicationAddress);
    const uintptr_t maximumAddress =
        reinterpret_cast<uintptr_t>(systemInfo.lpMaximumApplicationAddress);
    if (granularity == 0 || maximumAddress < size || maximumAddress < kRelJumpSize ||
        origin < minimumAddress || origin > maximumAddress - kRelJumpSize) {
        return nullptr;
    }

    const uintptr_t alignedOrigin = AlignDown(origin, granularity);
    // Relative jumps patch at `origin` with a 5-byte `E9 rel32`, so verify
    // displacement from both `origin` and `origin + 5` stays in signed rel32.
    const uintptr_t originEnd = origin + kRelJumpSize;
    const uint64_t maximumDistance = static_cast<uint64_t>(std::numeric_limits<int32_t>::max());

    const auto tryAlloc = [&](uintptr_t candidate) -> void* {
        if (!IsInRel32Range(originEnd, candidate) || !IsInRel32Range(origin, candidate)) {
            return nullptr;
        }
        return VirtualAlloc(reinterpret_cast<void*>(candidate),
            size,
            MEM_COMMIT | MEM_RESERVE,
            PAGE_READWRITE);
    };

    for (uint64_t distance = 0; distance <= maximumDistance; distance += granularity) {
        if (alignedOrigin >= minimumAddress && distance <= alignedOrigin - minimumAddress) {
            if (void* memory = tryAlloc(alignedOrigin - static_cast<uintptr_t>(distance))) {
                return memory;
            }
        }

        if (distance != 0 && alignedOrigin <= maximumAddress - size &&
            distance <= maximumAddress - size - alignedOrigin) {
            if (void* memory = tryAlloc(alignedOrigin + static_cast<uintptr_t>(distance))) {
                return memory;
            }
        }

        if (maximumDistance - distance < granularity) {
            break;
        }
    }
    return nullptr;
}

GatewayAllocator& GatewayAllocator::Instance() {
    static GatewayAllocator instance;
    return instance;
}

std::expected<ExecutableMemory, HookError> GatewayAllocator::AllocateGateway(
    std::string_view site) {
    if (!EnsureInitialized()) {
        return std::unexpected(MakeError(HookErrorCode::AllocationFailure,
            site,
            "Failed to allocate a gateway arena within rel32 range of the game module"));
    }

    std::lock_guard lock(g_state.mutex);
    if (g_state.sealed) {
        return std::unexpected(MakeError(HookErrorCode::InvalidState,
            site,
            "Gateway arena is sealed; new hook sites cannot be registered"));
    }
    if (g_state.used + kGatewaySize > kArenaSize) {
        return std::unexpected(MakeError(HookErrorCode::TrampolineCapacityExceeded,
            site,
            std::format("Gateway arena exhausted ({}/{} bytes)", g_state.used, kArenaSize)));
    }

    auto* slice = g_state.base + g_state.used;
    g_state.used += kGatewaySize;
    return ExecutableMemory::FromArenaSlice(slice, kGatewaySize);
}

std::expected<void, HookError> GatewayAllocator::Seal() {
    std::lock_guard lock(g_state.mutex);
    if (g_state.sealed) {
        return {};
    }
    if (!g_state.base || g_state.used == 0) {
        return {};
    }

    ScopedVirtualProtect protection(g_state.base, g_state.used, PAGE_EXECUTE_READ);
    if (!protection.Active()) {
        return std::unexpected(MakeError(HookErrorCode::ProtectionFailure,
            {},
            std::format("Failed to seal gateway arena as RX (Win32 error {})", GetLastError())));
    }
    g_state.sealed = true;
    if (!protection.FlushInstructionCache()) {
        return std::unexpected(MakeError(HookErrorCode::CacheFlushFailure,
            {},
            std::format("Failed to flush gateway arena (Win32 error {})", GetLastError())));
    }
    protection.Dismiss();
    return {};
}

} // namespace jst::core::detail

namespace jst::core {

// Expose the absolute jump writer (declared in gateway_allocator.hpp).
void WriteAbsoluteJump(std::span<std::byte> destination, uintptr_t target) {
    detail::WriteAbsoluteJumpImpl(destination, target);
}

} // namespace jst::core
