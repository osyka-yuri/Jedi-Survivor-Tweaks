#include "dualsense_edge_rewrite.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace jst::tweaks::dualsense {

namespace {

template <typename CharT>
[[nodiscard]] constexpr bool IsAsciiUpper(CharT ch) noexcept {
    return ch >= static_cast<CharT>('A') && ch <= static_cast<CharT>('Z');
}

template <typename CharT>
[[nodiscard]] constexpr CharT ToLowerAscii(CharT ch) noexcept {
    return IsAsciiUpper(ch) ? static_cast<CharT>(ch + ('a' - 'A')) : ch;
}

template <typename CharT>
[[nodiscard]] constexpr bool IsAsciiAlphaNum(CharT ch) noexcept {
    return (ch >= static_cast<CharT>('0') && ch <= static_cast<CharT>('9')) ||
           (ch >= static_cast<CharT>('a') && ch <= static_cast<CharT>('z')) ||
           (ch >= static_cast<CharT>('A') && ch <= static_cast<CharT>('Z'));
}

template <typename CharT>
[[nodiscard]] constexpr bool EqualsIgnoreCaseAt(std::span<const CharT> text,
    size_t offset,
    std::string_view lowerNeedle) noexcept {
    if (offset + lowerNeedle.size() > text.size()) {
        return false;
    }
    for (size_t i = 0; i < lowerNeedle.size(); ++i) {
        if (ToLowerAscii(text[offset + i]) != static_cast<CharT>(lowerNeedle[i])) {
            return false;
        }
    }
    return true;
}

template <typename CharT>
[[nodiscard]] constexpr bool
IsTokenBounded(std::span<const CharT> text, size_t offset, size_t length) noexcept {
    if (offset > 0 && IsAsciiAlphaNum(text[offset - 1])) {
        return false;
    }
    const size_t end = offset + length;
    if (end < text.size() && IsAsciiAlphaNum(text[end])) {
        return false;
    }
    return true;
}

constexpr std::array<std::string_view, 3> kSonyVidTokens{
    "vid_054c",
    "vid&054c",
    "vid&0002054c",
};

constexpr std::array<std::string_view, 2> kEdgePidTokens{
    "pid_0df2",
    "pid&0df2",
};

template <typename CharT, size_t N>
[[nodiscard]] std::optional<std::pair<size_t, size_t>> FindBoundedToken(std::span<const CharT> text,
    size_t start,
    char firstCharLower,
    const std::array<std::string_view, N>& tokens) noexcept {
    for (size_t i = start; i < text.size(); ++i) {
        if (ToLowerAscii(text[i]) != static_cast<CharT>(firstCharLower)) {
            continue;
        }
        for (const std::string_view token : tokens) {
            if (EqualsIgnoreCaseAt(text, i, token) && IsTokenBounded(text, i, token.size())) {
                return std::pair{i, token.size()};
            }
        }
    }
    return std::nullopt;
}

template <typename CharT>
[[nodiscard]] bool HasSonyVidToken(std::span<const CharT> text) noexcept {
    return FindBoundedToken(text, 0, 'v', kSonyVidTokens).has_value();
}

template <typename CharT>
[[nodiscard]] bool ContainsDualSenseEdgeIdsImpl(std::span<const CharT> text) noexcept {
    return HasSonyVidToken(text) && FindBoundedToken(text, 0, 'p', kEdgePidTokens).has_value();
}

template <typename CharT>
[[nodiscard]] bool RewritePidSegmentImpl(std::span<CharT> text) noexcept {
    static_assert(kEdgePidTokens[0].size() == 8 && kEdgePidTokens[1].size() == 8);
    const std::span<const CharT> ro(text.data(), text.size());
    if (!HasSonyVidToken(ro)) {
        return false;
    }

    bool changed = false;
    size_t pos = 0;
    while (const auto match = FindBoundedToken(ro, pos, 'p', kEdgePidTokens)) {
        const auto [offset, length] = *match;
        // Preserve letter case: 0DF2 -> 0CE6, 0df2 -> 0ce6.
        text[offset + 5] =
            IsAsciiUpper(text[offset + 5]) ? static_cast<CharT>('C') : static_cast<CharT>('c');
        text[offset + 6] =
            IsAsciiUpper(text[offset + 6]) ? static_cast<CharT>('E') : static_cast<CharT>('e');
        text[offset + 7] = static_cast<CharT>('6');
        changed = true;
        pos = offset + length;
    }
    return changed;
}

template <typename CharT, typename Fn>
void ForEachMultiSzSegment(std::span<CharT> buffer, Fn&& fn) noexcept {
    size_t pos = 0;
    while (pos < buffer.size()) {
        size_t end = pos;
        while (end < buffer.size() && buffer[end] != CharT{0}) {
            ++end;
        }
        if (end == pos) {
            break;
        }
        if (!fn(buffer.subspan(pos, end - pos))) {
            break;
        }
        pos = end + 1;
    }
}

template <typename CharT>
[[nodiscard]] bool ContainsLowerAsciiSubstring(std::basic_string_view<CharT> text,
    std::string_view lowerNeedle) noexcept {
    if (lowerNeedle.empty() || text.size() < lowerNeedle.size()) {
        return false;
    }
    const std::span<const CharT> view(text.data(), text.size());
    for (size_t i = 0; i + lowerNeedle.size() <= view.size(); ++i) {
        if (EqualsIgnoreCaseAt(view, i, lowerNeedle)) {
            return true;
        }
    }
    return false;
}

template <typename CharT>
[[nodiscard]] bool MayBeSpoofedPathImpl(std::basic_string_view<CharT> path) noexcept {
    if (path.size() < 16) {
        return false;
    }
    const std::span<const CharT> view(path.data(), path.size());
    if (!EqualsIgnoreCaseAt(view, 0, "\\\\?\\") && !EqualsIgnoreCaseAt(view, 0, "\\??\\")) {
        return false;
    }
    return ContainsLowerAsciiSubstring(path, "054c") && ContainsLowerAsciiSubstring(path, "0ce6");
}

template <typename CharT>
[[nodiscard]] std::basic_string<CharT> NormalizePathKeyImpl(std::basic_string_view<CharT> path) {
    std::basic_string<CharT> lowered;
    lowered.reserve(path.size());
    for (const CharT ch : path) {
        lowered.push_back(ToLowerAscii(ch));
    }
    return lowered;
}

template <typename DstCharT, typename SrcCharT>
[[nodiscard]] std::optional<std::basic_string<DstCharT>> TryConvertAscii(
    std::basic_string_view<SrcCharT> src) {
    std::basic_string<DstCharT> out;
    out.reserve(src.size());
    for (const SrcCharT ch : src) {
        if (static_cast<std::make_unsigned_t<SrcCharT>>(ch) > 0x7Fu) {
            return std::nullopt;
        }
        out.push_back(static_cast<DstCharT>(ch));
    }
    return out;
}

template <typename MapT, typename StringViewT>
[[nodiscard]] bool
RecordMapping(MapT& map, std::atomic<bool>& hasEntries, StringViewT spoofed, StringViewT real) {
    auto key = NormalizePathKeyImpl(spoofed);
    if (auto it = map.find(key); it != map.end()) {
        it->second.assign(real);
        return true;
    }
    if (map.size() >= DevicePathMap::kMaxEntriesPerEncoding) {
        return false;
    }
    map.emplace(std::move(key), real);
    hasEntries.store(true, std::memory_order_release);
    return true;
}

template <typename PrimaryMapT, typename AltMapT, typename StringViewT>
[[nodiscard]] std::optional<typename PrimaryMapT::mapped_type> LookupMapping(std::mutex& mutex,
    const PrimaryMapT& primary,
    const AltMapT& alt,
    StringViewT spoofed) {
    using PrimaryCharT = typename StringViewT::value_type;
    using AltCharT = typename AltMapT::key_type::value_type;
    auto key = NormalizePathKeyImpl(spoofed);
    std::lock_guard lock(mutex);
    if (auto it = primary.find(key); it != primary.end()) {
        return it->second;
    }
    if (!alt.empty()) {
        if (const auto altKey =
                TryConvertAscii<AltCharT>(std::basic_string_view<PrimaryCharT>(key))) {
            if (auto it = alt.find(*altKey); it != alt.end()) {
                return TryConvertAscii<PrimaryCharT>(std::basic_string_view<AltCharT>(it->second));
            }
        }
    }
    return std::nullopt;
}

[[nodiscard]] constexpr uint32_t Crc32UpdateByte(uint32_t crc, uint8_t value) noexcept {
    crc ^= value;
    for (int bit = 0; bit < 8; ++bit) {
        const uint32_t mask = 0u - (crc & 1u);
        crc = (crc >> 1) ^ (0xEDB88320u & mask);
    }
    return crc;
}

[[nodiscard]] uint32_t ComputeBtFeatureReportCrc32(std::span<const uint8_t> payload) noexcept {
    constexpr uint8_t kPlayStationFeatureCrcSeed = 0xA3;
    uint32_t crc = 0xFFFFFFFFu;
    crc = Crc32UpdateByte(crc, kPlayStationFeatureCrcSeed);
    for (const uint8_t byte : payload) {
        crc = Crc32UpdateByte(crc, byte);
    }
    return ~crc;
}

} // namespace

bool IsDualSenseEdgeIds(uint32_t vendorId, uint32_t productId) noexcept {
    return vendorId == kSonyVendorId && productId == kDualSenseEdgeProductId;
}

bool RewriteDualSenseEdgePidInPlace(std::span<wchar_t> text) noexcept {
    return RewritePidSegmentImpl(text);
}

bool RewriteDualSenseEdgePidInPlace(std::span<char> text) noexcept {
    return RewritePidSegmentImpl(text);
}

bool RewriteDualSenseEdgePidMultiSzInPlace(std::span<wchar_t> buffer) noexcept {
    bool changed = false;
    ForEachMultiSzSegment(buffer, [&](std::span<wchar_t> segment) noexcept {
        if (RewritePidSegmentImpl(segment)) {
            changed = true;
        }
        return true;
    });
    return changed;
}

bool ContainsDualSenseEdgeIds(std::wstring_view text) noexcept {
    return ContainsDualSenseEdgeIdsImpl(std::span<const wchar_t>(text.data(), text.size()));
}

bool ContainsDualSenseEdgeIds(std::string_view text) noexcept {
    return ContainsDualSenseEdgeIdsImpl(std::span<const char>(text.data(), text.size()));
}

bool ContainsDualSenseEdgeMultiSz(std::span<const wchar_t> buffer) noexcept {
    bool found = false;
    ForEachMultiSzSegment(buffer, [&](std::span<const wchar_t> segment) noexcept {
        if (ContainsDualSenseEdgeIds(std::wstring_view(segment.data(), segment.size()))) {
            found = true;
            return false;
        }
        return true;
    });
    return found;
}

size_t RewriteDualSenseEdgeProductNameInPlace(std::span<wchar_t> buffer) noexcept {
    constexpr std::string_view kNeedle = "dualsense edge";
    constexpr size_t kPrefixLen = 9; // "dualsense"
    static_assert(kNeedle.starts_with("dualsense") && kNeedle.size() > kPrefixLen);

    const size_t length = TruncateAtFirstNull(buffer).size();
    if (length < kNeedle.size()) {
        return 0;
    }

    const std::span<const wchar_t> ro(buffer.data(), length);
    bool changed = false;
    size_t readPos = 0;
    size_t writePos = 0;
    while (readPos < length) {
        if (readPos + kNeedle.size() <= length && EqualsIgnoreCaseAt(ro, readPos, kNeedle)) {
            for (size_t i = 0; i < kPrefixLen; ++i) {
                buffer[writePos++] = buffer[readPos + i];
            }
            readPos += kNeedle.size();
            changed = true;
            continue;
        }
        buffer[writePos++] = buffer[readPos++];
    }

    if (!changed) {
        return 0;
    }

    for (size_t i = writePos; i < length; ++i) {
        buffer[i] = L'\0';
    }
    return writePos;
}

bool RewriteDualSenseEdgeFirmwareInfoInPlace(std::span<uint8_t> report) noexcept {
    constexpr size_t kBtFirmwareInfoLength = 64;
    constexpr size_t kCrcPayloadLength = kBtFirmwareInfoLength - sizeof(uint32_t);
    if (report.size() < kMinFirmwareInfoLength || report[0] != kFirmwareInfoReportId) {
        return false;
    }
    // Check sw_series == 0x0044 (DualSense Edge) at bytes [22..23] before mutating.
    if (report[22] != 0x44 || report[23] != 0x00) {
        return false;
    }

    // Detect Bluetooth Feature Report 0x20 by matching its trailing IEEE CRC-32 (seed 0xA3).
    bool hasValidBtCrc = false;
    if (report.size() == kBtFirmwareInfoLength) {
        uint32_t storedCrc = 0;
        std::memcpy(&storedCrc, report.data() + kCrcPayloadLength, sizeof(storedCrc));
        hasValidBtCrc = storedCrc == ComputeBtFeatureReportCrc32(report.first(kCrcPayloadLength));
    }

    // Present standard DualSense (0x0CE6) firmware/hardware identity fields:
    // fw_type=0x0002, sw_series=0x0004, hardware_info=0x00000413,
    // firmware_version=0x0110002A, update_version=0x0630.
    report[20] = 0x02;
    report[21] = 0x00;
    report[22] = 0x04;
    report[23] = 0x00;
    report[24] = 0x13;
    report[25] = 0x04;
    report[26] = 0x00;
    report[27] = 0x00;
    report[28] = 0x2A;
    report[29] = 0x00;
    report[30] = 0x10;
    report[31] = 0x01;
    report[44] = 0x30;
    report[45] = 0x06;

    if (hasValidBtCrc) {
        const uint32_t updatedCrc = ComputeBtFeatureReportCrc32(report.first(kCrcPayloadLength));
        std::memcpy(report.data() + kCrcPayloadLength, &updatedCrc, sizeof(updatedCrc));
    }
    return true;
}

bool RewriteDualSenseEdgeCapsOutputLength(uint16_t& outputReportByteLength) noexcept {
    if (outputReportByteLength != kDualSenseEdgeUsbOutputReportLength) {
        return false;
    }
    outputReportByteLength = kDualSenseUsbOutputReportLength;
    return true;
}

bool RewriteDualSenseEdgeOutputValueCap(uint8_t reportId,
    uint16_t bitSize,
    uint16_t& reportCount) noexcept {
    if (reportId != kDualSenseOutputReportId || bitSize != 8 ||
        reportCount != kDualSenseEdgeUsbOutputReportCount) {
        return false;
    }
    reportCount = kDualSenseUsbOutputReportCount;
    return true;
}

bool PadDualSenseEdgeOutputReport(std::span<const uint8_t> src,
    std::span<uint8_t, kDualSenseEdgeUsbOutputReportLength> dst) noexcept {
    if (src.size() != kDualSenseUsbOutputReportLength || src[0] != kDualSenseOutputReportId) {
        return false;
    }
    std::copy(src.begin(), src.end(), dst.begin());
    std::fill(dst.begin() + kDualSenseUsbOutputReportLength, dst.end(), uint8_t{0});
    return true;
}

bool MayBeSpoofedDevicePath(std::wstring_view path) noexcept {
    return MayBeSpoofedPathImpl(path);
}

bool MayBeSpoofedDevicePath(std::string_view path) noexcept {
    return MayBeSpoofedPathImpl(path);
}

bool DevicePathMap::RecordWide(std::wstring_view spoofed, std::wstring_view real) {
    std::lock_guard lock(m_mutex);
    return RecordMapping(m_wide, m_hasEntries, spoofed, real);
}

bool DevicePathMap::RecordAnsi(std::string_view spoofed, std::string_view real) {
    std::lock_guard lock(m_mutex);
    return RecordMapping(m_ansi, m_hasEntries, spoofed, real);
}

std::optional<std::wstring> DevicePathMap::LookupWide(std::wstring_view spoofed) const {
    if (!HasAnyEntries()) {
        return std::nullopt;
    }
    return LookupMapping(m_mutex, m_wide, m_ansi, spoofed);
}

std::optional<std::string> DevicePathMap::LookupAnsi(std::string_view spoofed) const {
    if (!HasAnyEntries()) {
        return std::nullopt;
    }
    return LookupMapping(m_mutex, m_ansi, m_wide, spoofed);
}

void DevicePathMap::Clear() {
    std::lock_guard lock(m_mutex);
    m_wide.clear();
    m_ansi.clear();
    m_hasEntries.store(false, std::memory_order_release);
}

} // namespace jst::tweaks::dualsense
