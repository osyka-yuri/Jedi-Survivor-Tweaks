// ImGui rendering helpers for RuntimeControl widgets.
// Compiled into `ReleaseAddon|x64` only (ExcludedFromBuild for Release/Debug).

#include "control_renderer.hpp"
#include "tweaks/runtime_control.hpp"
#include "tweaks/slider_utils.hpp"

#include <reshade/imgui_compat.hpp>
#include <reshade/reshade.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

namespace jst::overlay {

namespace {

constexpr float kTooltipWrapInFontUnits = 35.0f;
constexpr float kLabelColumnRatio = 0.45f;
constexpr float kLabelColumnMin = 100.0f;
constexpr float kLabelColumnMax = 200.0f;
constexpr float kLabelColumnGapPx = 12.0f;
constexpr float kControlRightPad = 10.0f;
constexpr float kControlMinWidth = 30.0f;
constexpr size_t kCheckboxLabelStackBytes = 128;

bool CheckboxSv(std::string_view label, bool* value) {
    if (label.empty()) {
        return ImGui::Checkbox("", value);
    }
    if (label.size() < kCheckboxLabelStackBytes) {
        std::array<char, kCheckboxLabelStackBytes> buffer{};
        std::copy_n(label.data(), label.size(), buffer.data());
        buffer[label.size()] = '\0';
        return ImGui::Checkbox(buffer.data(), value);
    }
    const std::string owned(label);
    return ImGui::Checkbox(owned.c_str(), value);
}

void AlignSliderLabel(jst::tweaks::SliderFloatControl& c, float labelWidth) {
    ImGui::AlignTextToFramePadding();
    TextSv(c.label);
    ShowTooltipIfAny(c.tooltip);

    ImGui::SameLine(0.0f, 0.0f);
    const float labelEndX = ImGui::GetCursorPosX();
    const float columnX = ImGui::GetCursorStartPos().x + labelWidth;
    ImGui::SetCursorPosX(std::max(columnX, labelEndX + kLabelColumnGapPx));
}

[[nodiscard]] jst::tweaks::RuntimeEditResult
RenderSliderFloatControl(jst::tweaks::SliderFloatControl& c, float labelWidth) {
    AlignSliderLabel(c, labelWidth);

    const float avail = ImGui::GetContentRegionAvail().x;
    const float controlW = std::max(avail - kControlRightPad, kControlMinWidth);
    ImGui::PushItemWidth(controlW);

    const float persisted = c.current;
    const ImGuiSliderFlags sliderFlags = jst::tweaks::HasSliderStep(c.spec.step)
                                             ? ImGuiSliderFlags_NoRoundToFormat
                                             : ImGuiSliderFlags_None;
    ImGui::SliderFloat("##slider",
        &c.current,
        c.spec.min,
        c.spec.max,
        jst::tweaks::SliderDisplayFormat(c.spec.step),
        sliderFlags);
    ImGui::PopItemWidth();

    jst::tweaks::RuntimeEditResult result;
    if (ImGui::IsItemActive() || ImGui::IsItemEdited() || ImGui::IsItemDeactivatedAfterEdit()) {
        result = jst::tweaks::TryCommitSliderEdit(c, c.current, persisted);
    } else {
        jst::tweaks::RestoreSliderBaseline(c, persisted);
    }

    ShowTooltipIfAny(c.tooltip);
    return result;
}

} // namespace

void TextSv(std::string_view text) {
    const char* begin = text.empty() ? "" : text.data();
    ImGui::TextUnformatted(begin, begin + text.size());
}

void TextDisabledSv(std::string_view text) {
    const char* data = text.empty() ? "" : text.data();
    ImGui::TextDisabled("%.*s", static_cast<int>(text.size()), data);
}

void ShowTooltipIfAny(std::string_view text) {
    if (text.empty() || !ImGui::IsItemHovered(0))
        return;
    ImGui::BeginTooltip();
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * kTooltipWrapInFontUnits);
    TextSv(text);
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
}

float ComputeLabelWidth(const std::vector<jst::tweaks::RuntimeControl>& controls) {
    const float responsive = std::clamp(ImGui::GetContentRegionAvail().x * kLabelColumnRatio,
        kLabelColumnMin,
        kLabelColumnMax);

    float widestSliderLabel = 0.0f;
    for (const auto& ctrl : controls) {
        std::visit(
            [&widestSliderLabel](const auto& c) {
                using T = std::decay_t<decltype(c)>;
                if constexpr (std::is_same_v<T, jst::tweaks::SliderFloatControl>) {
                    if (c.label.empty())
                        return;
                    const ImVec2 sz = ImGui::CalcTextSize(c.label.data(),
                        c.label.data() + c.label.size(),
                        false,
                        -1.0f);
                    widestSliderLabel = std::max(widestSliderLabel, sz.x);
                }
            },
            ctrl);
    }
    return std::max(responsive, widestSliderLabel + kLabelColumnGapPx);
}

jst::tweaks::RuntimeEditResult RenderControl(jst::tweaks::RuntimeControl& control,
    float labelWidth) {
    return std::visit(
        [labelWidth](auto& c) -> jst::tweaks::RuntimeEditResult {
            using T = std::decay_t<decltype(c)>;
            if constexpr (std::is_same_v<T, jst::tweaks::SliderFloatControl>) {
                return RenderSliderFloatControl(c, labelWidth);
            } else if constexpr (std::is_same_v<T, jst::tweaks::CheckboxControl>) {
                const bool previous = c.current;
                const bool changed = CheckboxSv(c.label, &c.current);
                auto result = changed ? c.apply(c.current) : jst::tweaks::RuntimeEditResult{};
                if (changed && !result.ShouldPersist()) {
                    c.current = previous;
                }
                ShowTooltipIfAny(c.tooltip);
                return result;
            } else {
                TextDisabledSv(c.label);
                return {};
            }
        },
        control);
}

} // namespace jst::overlay
