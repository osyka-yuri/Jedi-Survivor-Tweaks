#pragma once

#include "tweak.hpp"

#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace jst::tweaks {

// Enables native DualSense Edge (0x054C:0x0DF2) support by presenting the
// controller to the game as a standard DualSense (0x054C:0x0CE6) across
// Windows HID, RawInput, SetupAPI, and CfgMgr32 queries.
//
// Launch-gated and opt-in so disabled installations do not touch system DLL
// prologues. Does not depend on game-build RVAs or CVars.
class DualSenseEdgeFix final : public ITweak {
public:
    DualSenseEdgeFix() = default;
    ~DualSenseEdgeFix() override = default;

    DualSenseEdgeFix(const DualSenseEdgeFix&) = delete;
    DualSenseEdgeFix& operator=(const DualSenseEdgeFix&) = delete;

    [[nodiscard]] std::string_view Name() const noexcept override { return "DualSenseEdgeFix"; }

    [[nodiscard]] std::string_view Description() const noexcept override {
        return "Enables native DualSense Edge support without Steam Input. "
               "Use USB for adaptive triggers and haptics.";
    }

    [[nodiscard]] bool IsEnabledByDefault() const noexcept override { return false; }

    [[nodiscard]] TweakActivationMode ActivationMode() const noexcept override {
        return TweakActivationMode::LaunchGated;
    }

    [[nodiscard]] std::expected<TweakActivation, std::string> Configure(
        const jst::core::Config& config) override;
    [[nodiscard]] std::expected<void, std::string> Prepare(jst::core::HookEngine& hooks) override;
    void Shutdown() override;

    [[nodiscard]] std::vector<RuntimeControl> GetRuntimeControls() override;
    [[nodiscard]] RuntimeControlResetResult ResetRuntimeControls(
        jst::core::Config& config) override;
    [[nodiscard]] std::optional<TweakRuntimeStatus> RuntimeStatus() const override;

#if defined(JST_UNIT_TESTS)
    static void TrackEdgeHandleForTests(void* handle) noexcept;
    static void UntrackEdgeHandleForTests(void* handle) noexcept;
    static void ClearTrackedHandlesForTests() noexcept;
    [[nodiscard]] static size_t TrackedHandleCountForTests() noexcept;
    [[nodiscard]] static bool IsTrackedEdgeHandleForTests(void* handle) noexcept;
    [[nodiscard]] static bool CanSpoofOutputCapsForTests() noexcept;
    [[nodiscard]] static bool CanTrackHandlesForTests() noexcept;
    [[nodiscard]] static bool CanTrackPreparsedForTests() noexcept;
#endif

private:
    bool m_overlayEnabledPref = false;
    bool m_active = false;
    size_t m_installedCount = 0;
    size_t m_totalCount = 0;
};

} // namespace jst::tweaks
