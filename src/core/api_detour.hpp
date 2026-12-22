#pragma once

#include "hook_types.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>

namespace jst::core {

// Inline x64 detour for arbitrary executable targets (including exported
// functions in system DLLs mapped outside rel32 range of the game module).
//
// Unlike HookEngine's guarded void-detour gateways, ApiDetour supports
// arbitrary Windows x64 signatures (including >4 arguments and return values).
// Each detour allocates its own near-target trampoline page so Install and
// Uninstall can run independently of the global process-lifetime arena.
//
// Once a target is successfully patched, the RX trampoline page is retained
// for process lifetime so threads that bypassed admission or were mid-call
// during Uninstall never jump into freed memory.
class ApiDetour final {
public:
    class CallScope final {
    public:
        explicit CallScope(ApiDetour& detour) noexcept
            : m_detour(detour),
              m_admitted(detour.TryEnter()) {}

        ~CallScope() noexcept {
            if (m_admitted) {
                m_detour.Exit();
            }
        }

        CallScope(const CallScope&) = delete;
        CallScope& operator=(const CallScope&) = delete;

        [[nodiscard]] bool Admitted() const noexcept { return m_admitted; }

    private:
        ApiDetour& m_detour;
        bool m_admitted = false;
    };

    static constexpr size_t kOriginalBytesCapacity = 32;

    ApiDetour() = default;
    // Call Uninstall(timeout) explicitly before teardown when bounded shutdown
    // is required; otherwise the destructor performs a blocking uninstall if
    // the detour is still installed or awaiting rollback.
    ~ApiDetour();

    ApiDetour(const ApiDetour&) = delete;
    ApiDetour& operator=(const ApiDetour&) = delete;
    ApiDetour(ApiDetour&&) = delete;
    ApiDetour& operator=(ApiDetour&&) = delete;

    [[nodiscard]] std::expected<void, HookError>
    Install(uintptr_t target, uintptr_t detour, std::string_view site);

    // Closes admission, restores the original prologue bytes, and waits for
    // every admitted detour invocation to exit (infinitely when waitTimeoutMs is
    // nullopt). Safe to call repeatedly. If the wait times out, admission stays
    // closed, the original prologue is already restored, and m_drainPending is
    // kept true so a later Uninstall() can finish draining without re-patching;
    // unloading the DLL while calls remain inside original() is unsafe.
    [[nodiscard]] std::expected<void, HookError> Uninstall(
        std::optional<uint32_t> waitTimeoutMs = std::nullopt);

    [[nodiscard]] bool IsInstalled() const noexcept {
        return m_installed.load(std::memory_order_acquire);
    }

    [[nodiscard]] uintptr_t OriginalAddress() const noexcept {
        return m_original.load(std::memory_order_acquire);
    }

    template <typename Fn>
    [[nodiscard]] Fn Original() const noexcept {
        const uintptr_t addr = OriginalAddress();
        return reinterpret_cast<Fn>(addr);
    }

    [[nodiscard]] uintptr_t TargetAddress() const noexcept { return m_target; }

#if defined(JST_UNIT_TESTS)
    void CloseAdmissionForTests() noexcept { CloseAdmission(); }

    void WaitForIdleForTests() const noexcept { (void)WaitForIdle(std::nullopt); }

    [[nodiscard]] uint32_t ActiveCountForTests() const noexcept;
#endif

private:
    // Bit 0 is admission; bits 1..31 hold active detour call count in units of 2.
    static constexpr uint32_t kAdmissionOpen = 1;
    static constexpr uint32_t kActiveIncrement = 2;
    static constexpr uint32_t kActiveMask = ~kAdmissionOpen;

    [[nodiscard]] std::atomic_ref<uint32_t> CallState() const noexcept {
        return std::atomic_ref<uint32_t>(m_callState);
    }

    [[nodiscard]] bool TryEnter() noexcept;
    void Exit() noexcept;
    void CloseAdmission() noexcept;
    [[nodiscard]] bool WaitForIdle(std::optional<uint32_t> timeoutMs) const noexcept;
    [[nodiscard]] uint32_t ActiveCount() const noexcept;

    std::string m_site;
    uintptr_t m_target = 0;
    uintptr_t m_detour = 0;
    std::optional<uintptr_t> m_chainedDestination;
    std::byte* m_trampoline = nullptr;
    size_t m_trampolineSize = 0;
    std::atomic<uintptr_t> m_original{0};
    std::array<std::byte, kOriginalBytesCapacity> m_originalBytes{};
    size_t m_overwriteLength = 0;
    std::atomic<bool> m_installed{false};
    bool m_needsRollback = false;
    bool m_drainPending = false;
    bool m_trampolineRetained = false;
    mutable uint32_t m_callState = 0;
};

} // namespace jst::core
