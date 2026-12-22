#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <flat_map>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace jst::tweaks::dualsense {

inline constexpr uint16_t kSonyVendorId = 0x054C;
inline constexpr uint16_t kDualSenseProductId = 0x0CE6;
inline constexpr uint16_t kDualSenseEdgeProductId = 0x0DF2;
inline constexpr uint8_t kDualSenseOutputReportId = 0x02;
inline constexpr uint8_t kFirmwareInfoReportId = 0x20;
inline constexpr size_t kMinFirmwareInfoLength = 46;
inline constexpr uint16_t kDualSenseUsbOutputReportLength = 48;
inline constexpr uint16_t kDualSenseEdgeUsbOutputReportLength = 64;
inline constexpr uint16_t kDualSenseUsbOutputReportCount = 47;
inline constexpr uint16_t kDualSenseEdgeUsbOutputReportCount = 63;

[[nodiscard]] bool IsDualSenseEdgeIds(uint32_t vendorId, uint32_t productId) noexcept;

template <typename CharT>
[[nodiscard]] constexpr std::span<CharT> TruncateAtFirstNull(std::span<CharT> buffer) noexcept {
    size_t len = 0;
    while (len < buffer.size() && buffer[len] != CharT{0}) {
        ++len;
    }
    return buffer.first(len);
}

// Exact-length, case-preserving PID rewrite (`PID_0DF2` -> `PID_0CE6` and
// `PID&0DF2` -> `PID&0CE6`) gated on a bounded Sony VID token (`VID_054C`,
// `VID&054C`, or `VID&0002054C`) in the same segment.
[[nodiscard]] bool RewriteDualSenseEdgePidInPlace(std::span<wchar_t> text) noexcept;
[[nodiscard]] bool RewriteDualSenseEdgePidInPlace(std::span<char> text) noexcept;

// Rewrites each NUL-delimited segment of a REG_MULTI_SZ / STRING_LIST buffer
// independently and stops at the terminating double-NUL or end of buffer.
[[nodiscard]] bool RewriteDualSenseEdgePidMultiSzInPlace(std::span<wchar_t> buffer) noexcept;

[[nodiscard]] bool ContainsDualSenseEdgeIds(std::wstring_view text) noexcept;
[[nodiscard]] bool ContainsDualSenseEdgeIds(std::string_view text) noexcept;
[[nodiscard]] bool ContainsDualSenseEdgeMultiSz(std::span<const wchar_t> buffer) noexcept;

// Replaces ASCII case-insensitive "DualSense Edge" with "DualSense" inside a
// bounded UTF-16 buffer (shrinking in place and keeping NUL termination).
// Returns the new length in code units (excluding NUL) when modified, else 0.
[[nodiscard]] size_t RewriteDualSenseEdgeProductNameInPlace(std::span<wchar_t> buffer) noexcept;

// Rewrites DualSense Edge firmware/hardware identity fields inside HID Feature
// Report 0x20 (sw_series 0x0044) to standard DualSense (0x0CE6) values.
// When a 64-byte report carries a valid Bluetooth feature-report CRC-32
// (seed 0xA3 at bytes [60..63]), recomputes the CRC-32 after rewriting.
// Returns true when modified.
[[nodiscard]] bool RewriteDualSenseEdgeFirmwareInfoInPlace(std::span<uint8_t> report) noexcept;

// Normalizes DualSense Edge HIDP_CAPS.OutputReportByteLength (64 -> 48) and
// Output Report 0x02 ValueCap ReportCount (63 -> 47) to match standard DualSense.
[[nodiscard]] bool RewriteDualSenseEdgeCapsOutputLength(uint16_t& outputReportByteLength) noexcept;
[[nodiscard]] bool RewriteDualSenseEdgeOutputValueCap(uint8_t reportId,
    uint16_t bitSize,
    uint16_t& reportCount) noexcept;

// Zero-pads a 48-byte DualSense USB Output Report 0x02 to the 64-byte length
// required by DualSense Edge's USB HID report descriptor on Windows.
[[nodiscard]] bool PadDualSenseEdgeOutputReport(std::span<const uint8_t> src,
    std::span<uint8_t, kDualSenseEdgeUsbOutputReportLength> dst) noexcept;

// Zero-allocation fast-path predicates for CreateFileW/CreateFileA hooks.
[[nodiscard]] bool MayBeSpoofedDevicePath(std::wstring_view path) noexcept;
[[nodiscard]] bool MayBeSpoofedDevicePath(std::string_view path) noexcept;

// Thread-safe bounded reverse-mapping from spoofed device path (case-folded)
// back to the real OS device path so CreateFile can still open the hardware.
class DevicePathMap final {
public:
    static constexpr size_t kMaxEntriesPerEncoding = 64;

    DevicePathMap() = default;
    ~DevicePathMap() = default;

    DevicePathMap(const DevicePathMap&) = delete;
    DevicePathMap& operator=(const DevicePathMap&) = delete;

    [[nodiscard]] bool HasAnyEntries() const noexcept {
        return m_hasEntries.load(std::memory_order_acquire);
    }

    // Returns false if inserting a new entry would exceed kMaxEntriesPerEncoding.
    [[nodiscard]] bool RecordWide(std::wstring_view spoofed, std::wstring_view real);
    [[nodiscard]] bool RecordAnsi(std::string_view spoofed, std::string_view real);

    [[nodiscard]] std::optional<std::wstring> LookupWide(std::wstring_view spoofed) const;
    [[nodiscard]] std::optional<std::string> LookupAnsi(std::string_view spoofed) const;

    void Clear();

private:
    mutable std::mutex m_mutex;
    std::flat_map<std::wstring, std::wstring, std::less<>> m_wide;
    std::flat_map<std::string, std::string, std::less<>> m_ansi;
    std::atomic<bool> m_hasEntries{false};
};

} // namespace jst::tweaks::dualsense
