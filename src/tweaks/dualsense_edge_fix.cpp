#include "dualsense_edge_fix.hpp"

#include "core/api_detour.hpp"
#include "core/config.hpp"
#include "core/hook_engine.hpp"
#include "core/logging.hpp"
#include "dualsense_edge_rewrite.hpp"
#include "runtime_control.hpp"
#include "tweak.hpp"

// clang-format off
#include <windows.h>
#include <hidsdi.h>
#include <hidpi.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <devpropdef.h>
#include <initguid.h>
#include <devpkey.h>
// clang-format on

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <format>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace jst::tweaks {

namespace {

using namespace dualsense;

using HidDGetAttributesFn = BOOLEAN(WINAPI*)(HANDLE, PHIDD_ATTRIBUTES);
using HidDGetProductStringFn = BOOLEAN(WINAPI*)(HANDLE, PVOID, ULONG);
using HidDGetFeatureFn = BOOLEAN(WINAPI*)(HANDLE, PVOID, ULONG);
using HidDGetPreparsedDataFn = BOOLEAN(WINAPI*)(HANDLE, PHIDP_PREPARSED_DATA*);
using HidDFreePreparsedDataFn = BOOLEAN(WINAPI*)(PHIDP_PREPARSED_DATA);
using HidPGetCapsFn = NTSTATUS(WINAPI*)(PHIDP_PREPARSED_DATA, PHIDP_CAPS);
using HidPGetValueCapsFn = NTSTATUS(
    WINAPI*)(HIDP_REPORT_TYPE, PHIDP_VALUE_CAPS, PUSHORT, PHIDP_PREPARSED_DATA);
using CloseHandleFn = BOOL(WINAPI*)(HANDLE);
using WriteFileFn = BOOL(WINAPI*)(HANDLE, LPCVOID, DWORD, LPDWORD, LPOVERLAPPED);
using WriteFileExFn = BOOL(
    WINAPI*)(HANDLE, LPCVOID, DWORD, LPOVERLAPPED, LPOVERLAPPED_COMPLETION_ROUTINE);
using GetRawInputDeviceInfoAFn = UINT(WINAPI*)(HANDLE, UINT, LPVOID, PUINT);
using GetRawInputDeviceInfoWFn = UINT(WINAPI*)(HANDLE, UINT, LPVOID, PUINT);
using SetupDiGetDeviceInterfaceDetailWFn = BOOL(WINAPI*)(HDEVINFO,
    PSP_DEVICE_INTERFACE_DATA,
    PSP_DEVICE_INTERFACE_DETAIL_DATA_W,
    DWORD,
    PDWORD,
    PSP_DEVINFO_DATA);
using SetupDiGetDeviceRegistryPropertyWFn = BOOL(
    WINAPI*)(HDEVINFO, PSP_DEVINFO_DATA, DWORD, PDWORD, PBYTE, DWORD, PDWORD);
using SetupDiGetDevicePropertyWFn = BOOL(WINAPI*)(HDEVINFO,
    PSP_DEVINFO_DATA,
    const DEVPROPKEY*,
    DEVPROPTYPE*,
    PBYTE,
    DWORD,
    PDWORD,
    DWORD);
using CMGetDeviceIdWFn = CONFIGRET(WINAPI*)(DEVINST, PWSTR, ULONG, ULONG);
using CreateFileWFn = HANDLE(
    WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using CreateFileAFn = HANDLE(
    WINAPI*)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);

enum class LogSite : uint8_t {
    HidAttributes = 0,
    HidProductString,
    HidFirmwareInfo,
    HidCaps,
    HidValueCaps,
    WriteFilePad,
    WriteFileExPad,
    RawInputInfoA,
    RawInputInfoW,
    RawInputNameA,
    RawInputNameW,
    SetupDiInterfaceDetailW,
    SetupDiRegistryIdW,
    SetupDiRegistryNameW,
    SetupDiDeviceIdW,
    SetupDiDeviceNameW,
    CfgMgrDeviceIdW,
    CreateFileW,
    CreateFileA,
    Count,
};

template <typename HandleT, size_t Capacity>
class AtomicHandleSet final {
public:
    AtomicHandleSet() = default;
    ~AtomicHandleSet() = default;

    AtomicHandleSet(const AtomicHandleSet&) = delete;
    AtomicHandleSet& operator=(const AtomicHandleSet&) = delete;

    // Lock-free insertion so concurrent ThreadSuspender callers (which invoke
    // CloseHandle while other threads are paused) can never deadlock on a lock.
    void Insert(HandleT value) noexcept {
        if (!IsValid(value)) {
            return;
        }
        for (;;) {
            size_t emptyIndex = Capacity;
            for (size_t i = 0; i < Capacity; ++i) {
                const HandleT existing = m_slots[i].load(std::memory_order_acquire);
                if (existing == value) {
                    return;
                }
                if (emptyIndex == Capacity && existing == nullptr) {
                    emptyIndex = i;
                }
            }
            if (emptyIndex == Capacity) {
                return;
            }
            // Increment before publishing the slot so Erase/Contains never
            // short-circuit on !HasAny() while the handle is visible.
            m_count.fetch_add(1, std::memory_order_acq_rel);
            HandleT expected = nullptr;
            if (m_slots[emptyIndex].compare_exchange_strong(expected,
                    value,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                return;
            }
            m_count.fetch_sub(1, std::memory_order_acq_rel);
        }
    }

    // Bounded wait-free single pass. Removes every matching slot so even an
    // unlikely concurrent duplicate Insert leaves no stale entry behind.
    void Erase(HandleT value) noexcept {
        if (!HasAny() || !IsValid(value)) {
            return;
        }
        for (size_t i = 0; i < Capacity; ++i) {
            if (m_slots[i].load(std::memory_order_acquire) != value) {
                continue;
            }
            HandleT expected = value;
            if (m_slots[i].compare_exchange_strong(expected,
                    nullptr,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                m_count.fetch_sub(1, std::memory_order_acq_rel);
            }
        }
    }

    [[nodiscard]] bool Contains(HandleT value) const noexcept {
        if (!HasAny() || !IsValid(value)) {
            return false;
        }
        for (size_t i = 0; i < Capacity; ++i) {
            if (m_slots[i].load(std::memory_order_acquire) == value) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] bool HasAny() const noexcept {
        return m_count.load(std::memory_order_acquire) != 0;
    }

    [[nodiscard]] size_t Count() const noexcept { return m_count.load(std::memory_order_acquire); }

    // CAS-based clear so concurrent Insert/Erase (for example after a bounded
    // shutdown drain timeout) cannot desynchronize or underflow m_count.
    void Clear() noexcept {
        for (size_t i = 0; i < Capacity; ++i) {
            HandleT current = m_slots[i].load(std::memory_order_acquire);
            while (current != nullptr) {
                if (m_slots[i].compare_exchange_weak(current,
                        nullptr,
                        std::memory_order_acq_rel,
                        std::memory_order_acquire)) {
                    m_count.fetch_sub(1, std::memory_order_acq_rel);
                    break;
                }
            }
        }
    }

private:
    static bool IsValid(HandleT value) noexcept {
        if constexpr (std::is_same_v<HandleT, HANDLE>) {
            return value != nullptr && value != INVALID_HANDLE_VALUE;
        } else {
            return value != nullptr;
        }
    }

    std::array<std::atomic<HandleT>, Capacity> m_slots{};
    std::atomic<size_t> m_count{0};
};

enum class WriteExSlotState : uint8_t {
    Free = 0,
    Initializing = 1,
    Ready = 2,
    Claiming = 3,
};

struct PendingWriteExSlot {
    std::array<uint8_t, kDualSenseEdgeUsbOutputReportLength> buffer{};
    std::atomic<LPOVERLAPPED> overlapped{nullptr};
    std::atomic<LPOVERLAPPED_COMPLETION_ROUTINE> originalRoutine{nullptr};
    std::atomic<WriteExSlotState> state{WriteExSlotState::Free};
};

struct HookRuntimeState {
    jst::core::ApiDetour closeHandle;
    jst::core::ApiDetour createFileW;
    jst::core::ApiDetour createFileA;
    jst::core::ApiDetour hidGetAttributes;
    jst::core::ApiDetour hidGetProductString;
    jst::core::ApiDetour hidGetFeature;
    jst::core::ApiDetour hidGetPreparsedData;
    jst::core::ApiDetour hidFreePreparsedData;
    jst::core::ApiDetour hidPGetCaps;
    jst::core::ApiDetour hidPGetValueCaps;
    jst::core::ApiDetour writeFile;
    jst::core::ApiDetour writeFileEx;
    jst::core::ApiDetour rawInputInfoA;
    jst::core::ApiDetour rawInputInfoW;
    jst::core::ApiDetour setupDiDetailW;
    jst::core::ApiDetour setupDiRegPropW;
    jst::core::ApiDetour setupDiDevPropW;
    jst::core::ApiDetour cmGetDeviceIdW;

    std::atomic<bool> canRewriteWidePaths{false};
    std::atomic<bool> canRewriteAnsiPaths{false};
    std::atomic<bool> canTrackHandles{false};
    std::atomic<bool> canTrackPreparsed{false};
    std::atomic<bool> canSpoofOutputCaps{false};
    std::atomic<bool> edgeDetected{false};
    std::array<std::atomic_flag, static_cast<size_t>(LogSite::Count)> loggedSites{};

    static constexpr size_t kMaxTrackedHandles = 64;
    static constexpr size_t kMaxTrackedPreparsed = 64;
    static constexpr size_t kAsyncPadSlots = 64;

    AtomicHandleSet<HANDLE, kMaxTrackedHandles> trackedHandles;
    AtomicHandleSet<PHIDP_PREPARSED_DATA, kMaxTrackedPreparsed> trackedPreparsed;

    std::array<std::array<uint8_t, kDualSenseEdgeUsbOutputReportLength>, kAsyncPadSlots>
        asyncPadRing{};
    std::atomic<size_t> asyncPadCursor{0};
    std::array<PendingWriteExSlot, kAsyncPadSlots> pendingWriteEx{};

    DevicePathMap pathMap;
};

HookRuntimeState g_state;

void TrackEdgeHandle(HANDLE handle) noexcept {
    if (!g_state.canTrackHandles.load(std::memory_order_acquire)) {
        return;
    }
    g_state.trackedHandles.Insert(handle);
}

void UntrackEdgeHandle(HANDLE handle) noexcept {
    g_state.trackedHandles.Erase(handle);
}

[[nodiscard]] bool IsTrackedEdgeHandle(HANDLE handle) noexcept {
    return g_state.trackedHandles.Contains(handle);
}

void TrackEdgePreparsed(PHIDP_PREPARSED_DATA ppd) noexcept {
    if (!g_state.canTrackPreparsed.load(std::memory_order_acquire)) {
        return;
    }
    g_state.trackedPreparsed.Insert(ppd);
}

void UntrackEdgePreparsed(PHIDP_PREPARSED_DATA ppd) noexcept {
    g_state.trackedPreparsed.Erase(ppd);
}

[[nodiscard]] bool IsTrackedEdgePreparsed(PHIDP_PREPARSED_DATA ppd) noexcept {
    return g_state.trackedPreparsed.Contains(ppd);
}

void MarkEdgeDetectedAndLogOnce(LogSite site, std::string_view message) noexcept {
    g_state.edgeDetected.store(true, std::memory_order_release);
    auto& flag = g_state.loggedSites[static_cast<size_t>(site)];
    if (!flag.test_and_set(std::memory_order_relaxed)) {
        try {
            JST_LOG_INFO("[DualSenseEdgeFix] {}", message);
        } catch (...) {
            // Diagnostics must never disrupt Windows API forwarding.
        }
    }
}

void ResetRuntimeStateFlags() noexcept {
    g_state.canRewriteWidePaths.store(false, std::memory_order_release);
    g_state.canRewriteAnsiPaths.store(false, std::memory_order_release);
    g_state.canTrackHandles.store(false, std::memory_order_release);
    g_state.canTrackPreparsed.store(false, std::memory_order_release);
    g_state.canSpoofOutputCaps.store(false, std::memory_order_release);
    g_state.edgeDetected.store(false, std::memory_order_release);
    g_state.trackedHandles.Clear();
    g_state.trackedPreparsed.Clear();
    g_state.asyncPadCursor.store(0, std::memory_order_relaxed);
    // Do not wipe pendingWriteEx slots here: an already-queued WriteFileEx APC
    // may still fire after teardown and must retain its original callback and
    // padded buffer until Hook_WriteFileExCompletion releases the slot.
    for (auto& flag : g_state.loggedSites) {
        flag.clear(std::memory_order_relaxed);
    }
}

template <typename CharT>
[[nodiscard]] std::span<CharT>
BoundedWideSpan(CharT* buffer, size_t capacityBytes, const DWORD* requiredSizeBytes) noexcept {
    size_t effectiveBytes = capacityBytes;
    if (requiredSizeBytes && *requiredSizeBytes > 0 && *requiredSizeBytes < effectiveBytes) {
        effectiveBytes = *requiredSizeBytes;
    }
    return std::span<CharT>(buffer, effectiveBytes / sizeof(CharT));
}

[[nodiscard]] PendingWriteExSlot* ReserveWriteExSlot() noexcept {
    for (auto& candidate : g_state.pendingWriteEx) {
        WriteExSlotState expected = WriteExSlotState::Free;
        if (candidate.state.compare_exchange_strong(expected,
                WriteExSlotState::Initializing,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            return &candidate;
        }
    }
    return nullptr;
}

void ReleaseClaimedWriteExSlot(PendingWriteExSlot& slot) noexcept {
    slot.overlapped.store(nullptr, std::memory_order_relaxed);
    slot.originalRoutine.store(nullptr, std::memory_order_relaxed);
    slot.state.store(WriteExSlotState::Free, std::memory_order_release);
}

void ReleaseFailedWriteExSlot(PendingWriteExSlot& slot) noexcept {
    // WriteFileEx does not queue an APC on failure; retry if another
    // completion momentarily transitioned this slot to Claiming while
    // re-verifying a stale overlapped pointer.
    for (;;) {
        WriteExSlotState expected = WriteExSlotState::Ready;
        if (slot.state.compare_exchange_strong(expected,
                WriteExSlotState::Claiming,
                std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            ReleaseClaimedWriteExSlot(slot);
            return;
        }
        if (expected != WriteExSlotState::Claiming) {
            return;
        }
        YieldProcessor();
    }
}

[[nodiscard]] std::optional<bool> QueryIsDualSenseEdgeHandle(HANDLE deviceObject) noexcept {
    const auto origAttrs = g_state.hidGetAttributes.Original<HidDGetAttributesFn>();
    if (!origAttrs) {
        return std::nullopt;
    }
    HIDD_ATTRIBUTES attrs{};
    attrs.Size = sizeof(attrs);
    if (!origAttrs(deviceObject, &attrs)) {
        return std::nullopt;
    }
    return IsDualSenseEdgeIds(attrs.VendorID, attrs.ProductID);
}

[[nodiscard]] bool ShouldPadOutputWrite(bool admitted,
    bool reentrant,
    HANDLE file,
    LPCVOID buffer,
    DWORD length) noexcept {
    return admitted && !reentrant && g_state.canTrackHandles.load(std::memory_order_acquire) &&
           buffer != nullptr && length == kDualSenseUsbOutputReportLength &&
           IsTrackedEdgeHandle(file) &&
           static_cast<const uint8_t*>(buffer)[0] == kDualSenseOutputReportId;
}

[[nodiscard]] std::array<uint8_t, kDualSenseEdgeUsbOutputReportLength>& PadIntoAsyncRing(
    std::span<const uint8_t> src) noexcept {
    const size_t slotIdx = g_state.asyncPadCursor.fetch_add(1, std::memory_order_relaxed) %
                           HookRuntimeState::kAsyncPadSlots;
    auto& slot = g_state.asyncPadRing[slotIdx];
    (void)PadDualSenseEdgeOutputReport(src, slot);
    return slot;
}

template <typename CharT>
void TryRewriteAndRecordDevicePath(CharT* rawChars,
    size_t maxChars,
    LogSite logSite,
    std::string_view message) noexcept {
    const auto trimmed = TruncateAtFirstNull(std::span<CharT>(rawChars, maxChars));
    if (trimmed.empty()) {
        return;
    }
    const std::basic_string_view<CharT> realView(trimmed.data(), trimmed.size());
    // Avoid heap allocation for unrelated HID/input devices.
    if (!ContainsDualSenseEdgeIds(realView)) {
        return;
    }
    try {
        std::basic_string<CharT> spoofed(realView);
        if (!RewriteDualSenseEdgePidInPlace(std::span<CharT>(spoofed.data(), spoofed.size()))) {
            return;
        }
        bool recorded = false;
        if constexpr (std::is_same_v<CharT, wchar_t>) {
            recorded = g_state.pathMap.RecordWide(spoofed, realView);
        } else {
            recorded = g_state.pathMap.RecordAnsi(spoofed, realView);
        }
        if (recorded) {
            std::memcpy(rawChars, spoofed.data(), trimmed.size() * sizeof(CharT));
            MarkEdgeDetectedAndLogOnce(logSite, message);
        }
    } catch (...) {
        // Leave the original device path untouched on allocation failure.
    }
}

void RewriteIdPropertyBuffer(std::span<wchar_t> chars,
    bool isMultiSz,
    bool isSingleString,
    LogSite logSite,
    std::string_view message) noexcept {
    bool modified = false;
    if (isMultiSz) {
        modified = RewriteDualSenseEdgePidMultiSzInPlace(chars);
    } else if (isSingleString) {
        modified = RewriteDualSenseEdgePidInPlace(TruncateAtFirstNull(chars));
    }
    if (modified) {
        MarkEdgeDetectedAndLogOnce(logSite, message);
    }
}

VOID WINAPI Hook_WriteFileExCompletion(DWORD errorCode,
    DWORD numberOfBytesTransfered,
    LPOVERLAPPED overlapped) {
    LPOVERLAPPED_COMPLETION_ROUTINE originalRoutine = nullptr;
    for (;;) {
        bool sawClaiming = false;
        for (auto& slot : g_state.pendingWriteEx) {
            const WriteExSlotState observedState = slot.state.load(std::memory_order_acquire);
            if (observedState == WriteExSlotState::Claiming) {
                sawClaiming = true;
                continue;
            }
            if (observedState != WriteExSlotState::Ready) {
                continue;
            }
            if (slot.overlapped.load(std::memory_order_relaxed) != overlapped) {
                continue;
            }
            WriteExSlotState expected = WriteExSlotState::Ready;
            if (!slot.state.compare_exchange_strong(expected,
                    WriteExSlotState::Claiming,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                if (expected == WriteExSlotState::Claiming) {
                    sawClaiming = true;
                }
                continue;
            }
            // Re-verify after claiming in case another completion freed and
            // reused this slot between the initial load and the CAS.
            if (slot.overlapped.load(std::memory_order_relaxed) != overlapped) {
                slot.state.store(WriteExSlotState::Ready, std::memory_order_release);
                continue;
            }
            originalRoutine = slot.originalRoutine.load(std::memory_order_relaxed);
            ReleaseClaimedWriteExSlot(slot);
            break;
        }
        if (originalRoutine || !sawClaiming) {
            break;
        }
        YieldProcessor();
    }
    if (originalRoutine) {
        const DWORD clamped =
            std::min<DWORD>(numberOfBytesTransfered, kDualSenseUsbOutputReportLength);
        originalRoutine(errorCode, clamped, overlapped);
    }
}

class LastErrorGuard final {
public:
    explicit LastErrorGuard(DWORD value) noexcept : m_value(value) {}

    ~LastErrorGuard() noexcept { SetLastError(m_value); }

    LastErrorGuard(const LastErrorGuard&) = delete;
    LastErrorGuard& operator=(const LastErrorGuard&) = delete;

private:
    DWORD m_value;
};

class ThreadLocalFlagGuard final {
public:
    explicit ThreadLocalFlagGuard(bool& flag) noexcept : m_flag(flag) { m_flag = true; }

    ~ThreadLocalFlagGuard() noexcept { m_flag = false; }

    ThreadLocalFlagGuard(const ThreadLocalFlagGuard&) = delete;
    ThreadLocalFlagGuard& operator=(const ThreadLocalFlagGuard&) = delete;

private:
    bool& m_flag;
};

template <typename QueryFn, typename TypeT>
[[nodiscard]] bool
QueryHardwareIdsContainsEdge(QueryFn&& query, TypeT multiSzType, TypeT stringType) noexcept {
    const auto matches = [&](TypeT dataType, const wchar_t* buf, size_t capacity, DWORD required) {
        const auto bounded = BoundedWideSpan(buf, capacity * sizeof(wchar_t), &required);
        if (dataType == multiSzType) {
            return ContainsDualSenseEdgeMultiSz(bounded);
        }
        if (dataType == stringType) {
            const auto trimmed = TruncateAtFirstNull(bounded);
            return ContainsDualSenseEdgeIds(std::wstring_view(trimmed.data(), trimmed.size()));
        }
        return false;
    };

    std::array<wchar_t, 512> stackBuf{};
    TypeT dataType{};
    DWORD required = 0;
    if (query(dataType,
            reinterpret_cast<PBYTE>(stackBuf.data()),
            static_cast<DWORD>(stackBuf.size() * sizeof(wchar_t)),
            required)) {
        return matches(dataType, stackBuf.data(), stackBuf.size(), required);
    }
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || required < sizeof(wchar_t) ||
        required > 16384) {
        return false;
    }
    try {
        std::vector<wchar_t> heapBuf((required + sizeof(wchar_t) - 1) / sizeof(wchar_t), L'\0');
        if (query(dataType,
                reinterpret_cast<PBYTE>(heapBuf.data()),
                static_cast<DWORD>(heapBuf.size() * sizeof(wchar_t)),
                required)) {
            return matches(dataType, heapBuf.data(), heapBuf.size(), required);
        }
    } catch (...) {
        return false;
    }
    return false;
}

[[nodiscard]] bool IsDeviceDualSenseEdge(HDEVINFO devInfoSet,
    PSP_DEVINFO_DATA devInfoData) noexcept {
    if (!devInfoSet || !devInfoData) {
        return false;
    }

    if (const auto origReg =
            g_state.setupDiRegPropW.Original<SetupDiGetDeviceRegistryPropertyWFn>()) {
        if (QueryHardwareIdsContainsEdge(
                [&](DWORD& dataType, PBYTE buf, DWORD size, DWORD& required) {
                    return origReg(devInfoSet,
                               devInfoData,
                               SPDRP_HARDWAREID,
                               &dataType,
                               buf,
                               size,
                               &required) != FALSE;
                },
                static_cast<DWORD>(REG_MULTI_SZ),
                static_cast<DWORD>(REG_SZ))) {
            return true;
        }
    }

    if (const auto origDev = g_state.setupDiDevPropW.Original<SetupDiGetDevicePropertyWFn>()) {
        if (QueryHardwareIdsContainsEdge(
                [&](DEVPROPTYPE& propType, PBYTE buf, DWORD size, DWORD& required) {
                    return origDev(devInfoSet,
                               devInfoData,
                               &DEVPKEY_Device_HardwareIds,
                               &propType,
                               buf,
                               size,
                               &required,
                               0) != FALSE;
                },
                static_cast<DEVPROPTYPE>(DEVPROP_TYPE_STRING_LIST),
                static_cast<DEVPROPTYPE>(DEVPROP_TYPE_STRING))) {
            return true;
        }
    }

    return false;
}

void RewriteProductNamePropertyBuffer(HDEVINFO devInfoSet,
    PSP_DEVINFO_DATA devInfoData,
    std::span<wchar_t> chars,
    PDWORD requiredSize,
    LogSite logSite,
    std::string_view message) noexcept {
    if (!IsDeviceDualSenseEdge(devInfoSet, devInfoData)) {
        return;
    }
    const size_t newLen = RewriteDualSenseEdgeProductNameInPlace(chars);
    if (newLen != 0) {
        if (requiredSize) {
            *requiredSize = static_cast<DWORD>((newLen + 1) * sizeof(wchar_t));
        }
        MarkEdgeDetectedAndLogOnce(logSite, message);
    }
}

BOOLEAN WINAPI Hook_HidD_GetAttributes(HANDLE deviceObject, PHIDD_ATTRIBUTES attributes) {
    jst::core::ApiDetour::CallScope scope(g_state.hidGetAttributes);
    const auto original = g_state.hidGetAttributes.Original<HidDGetAttributesFn>();
    if (!original) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }

    const BOOLEAN ok = original(deviceObject, attributes);
    if (!scope.Admitted() || !ok || !attributes) {
        return ok;
    }

    const LastErrorGuard errorGuard(GetLastError());
    if (IsDualSenseEdgeIds(attributes->VendorID, attributes->ProductID)) {
        TrackEdgeHandle(deviceObject);
        attributes->ProductID = kDualSenseProductId;
        MarkEdgeDetectedAndLogOnce(LogSite::HidAttributes,
            "Spoofed DualSense Edge (0x054C:0x0DF2 -> 0x054C:0x0CE6) via HidD_GetAttributes.");
    } else {
        UntrackEdgeHandle(deviceObject);
    }
    return ok;
}

BOOLEAN WINAPI Hook_HidD_GetPreparsedData(HANDLE deviceObject,
    PHIDP_PREPARSED_DATA* preparsedData) {
    jst::core::ApiDetour::CallScope scope(g_state.hidGetPreparsedData);
    const auto original = g_state.hidGetPreparsedData.Original<HidDGetPreparsedDataFn>();
    if (!original) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    const BOOLEAN ok = original(deviceObject, preparsedData);
    if (!scope.Admitted() || !ok || !preparsedData || !*preparsedData ||
        !g_state.canTrackPreparsed.load(std::memory_order_acquire)) {
        return ok;
    }
    const LastErrorGuard errorGuard(GetLastError());
    if (const auto isEdge = QueryIsDualSenseEdgeHandle(deviceObject)) {
        if (*isEdge) {
            TrackEdgeHandle(deviceObject);
            TrackEdgePreparsed(*preparsedData);
        } else {
            UntrackEdgeHandle(deviceObject);
            UntrackEdgePreparsed(*preparsedData);
        }
        return ok;
    }
    if (IsTrackedEdgeHandle(deviceObject)) {
        TrackEdgePreparsed(*preparsedData);
    }
    return ok;
}

BOOLEAN WINAPI Hook_HidD_FreePreparsedData(PHIDP_PREPARSED_DATA preparsedData) {
    jst::core::ApiDetour::CallScope scope(g_state.hidFreePreparsedData);
    const auto original = g_state.hidFreePreparsedData.Original<HidDFreePreparsedDataFn>();
    if (!original) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    if (scope.Admitted()) {
        UntrackEdgePreparsed(preparsedData);
    }
    return original(preparsedData);
}

NTSTATUS WINAPI Hook_HidP_GetCaps(PHIDP_PREPARSED_DATA preparsedData, PHIDP_CAPS capabilities) {
    jst::core::ApiDetour::CallScope scope(g_state.hidPGetCaps);
    const auto original = g_state.hidPGetCaps.Original<HidPGetCapsFn>();
    if (!original) {
        return HIDP_STATUS_INVALID_PREPARSED_DATA;
    }
    const NTSTATUS status = original(preparsedData, capabilities);
    if (!scope.Admitted() || status != HIDP_STATUS_SUCCESS || !capabilities ||
        !g_state.canSpoofOutputCaps.load(std::memory_order_acquire) ||
        !IsTrackedEdgePreparsed(preparsedData)) {
        return status;
    }
    const LastErrorGuard errorGuard(GetLastError());
    if (RewriteDualSenseEdgeCapsOutputLength(capabilities->OutputReportByteLength)) {
        MarkEdgeDetectedAndLogOnce(LogSite::HidCaps,
            "Spoofed DualSense Edge OutputReportByteLength (64 -> 48) via HidP_GetCaps.");
    }
    return status;
}

NTSTATUS WINAPI Hook_HidP_GetValueCaps(HIDP_REPORT_TYPE reportType,
    PHIDP_VALUE_CAPS valueCaps,
    PUSHORT valueCapsLength,
    PHIDP_PREPARSED_DATA preparsedData) {
    jst::core::ApiDetour::CallScope scope(g_state.hidPGetValueCaps);
    const auto original = g_state.hidPGetValueCaps.Original<HidPGetValueCapsFn>();
    if (!original) {
        return HIDP_STATUS_INVALID_PREPARSED_DATA;
    }
    const NTSTATUS status = original(reportType, valueCaps, valueCapsLength, preparsedData);
    if (!scope.Admitted() || status != HIDP_STATUS_SUCCESS || !valueCaps || !valueCapsLength ||
        reportType != HidP_Output || !g_state.canSpoofOutputCaps.load(std::memory_order_acquire) ||
        !IsTrackedEdgePreparsed(preparsedData)) {
        return status;
    }
    const LastErrorGuard errorGuard(GetLastError());
    bool modified = false;
    for (USHORT i = 0; i < *valueCapsLength; ++i) {
        if (RewriteDualSenseEdgeOutputValueCap(valueCaps[i].ReportID,
                valueCaps[i].BitSize,
                valueCaps[i].ReportCount)) {
            modified = true;
        }
    }
    if (modified) {
        MarkEdgeDetectedAndLogOnce(LogSite::HidValueCaps,
            "Spoofed DualSense Edge Output ValueCap 0x02 ReportCount (63 -> 47) via "
            "HidP_GetValueCaps.");
    }
    return status;
}

BOOL WINAPI Hook_CloseHandle(HANDLE handle) {
    jst::core::ApiDetour::CallScope scope(g_state.closeHandle);
    const auto original = g_state.closeHandle.Original<CloseHandleFn>();
    if (!original) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    if (scope.Admitted()) {
        UntrackEdgeHandle(handle);
    }
    return original(handle);
}

BOOLEAN WINAPI Hook_HidD_GetFeature(HANDLE deviceObject, PVOID buffer, ULONG bufferLength) {
    jst::core::ApiDetour::CallScope scope(g_state.hidGetFeature);
    const auto original = g_state.hidGetFeature.Original<HidDGetFeatureFn>();
    if (!original) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }
    const BOOLEAN ok = original(deviceObject, buffer, bufferLength);
    if (!scope.Admitted() || !ok || !buffer || bufferLength < kMinFirmwareInfoLength ||
        static_cast<const uint8_t*>(buffer)[0] != kFirmwareInfoReportId) {
        return ok;
    }
    const LastErrorGuard errorGuard(GetLastError());
    bool isEdge = IsTrackedEdgeHandle(deviceObject);
    if (!isEdge && QueryIsDualSenseEdgeHandle(deviceObject) == true) {
        TrackEdgeHandle(deviceObject);
        isEdge = true;
    }
    if (isEdge && RewriteDualSenseEdgeFirmwareInfoInPlace(
                      std::span<uint8_t>(static_cast<uint8_t*>(buffer), bufferLength))) {
        MarkEdgeDetectedAndLogOnce(LogSite::HidFirmwareInfo,
            "Spoofed DualSense Edge firmware info via HidD_GetFeature(0x20).");
    }
    return ok;
}

BOOL WINAPI Hook_WriteFile(HANDLE file,
    LPCVOID buffer,
    DWORD numberOfBytesToWrite,
    LPDWORD numberOfBytesWritten,
    LPOVERLAPPED overlapped) {
    thread_local bool t_inWriteFile = false;
    jst::core::ApiDetour::CallScope scope(g_state.writeFile);
    const auto original = g_state.writeFile.Original<WriteFileFn>();
    if (!original) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }

    // Check IsTrackedEdgeHandle before dereferencing buffer[0] so invalid
    // caller pointers on unrelated 48-byte writes still hit Win32 validation.
    if (!ShouldPadOutputWrite(scope.Admitted(),
            t_inWriteFile,
            file,
            buffer,
            numberOfBytesToWrite)) {
        return original(file, buffer, numberOfBytesToWrite, numberOfBytesWritten, overlapped);
    }

    ThreadLocalFlagGuard guard(t_inWriteFile);
    const std::span<const uint8_t> src(static_cast<const uint8_t*>(buffer),
        kDualSenseUsbOutputReportLength);
    std::array<uint8_t, kDualSenseEdgeUsbOutputReportLength> syncPadded{};
    const uint8_t* writeBuf = nullptr;
    if (!overlapped) {
        (void)PadDualSenseEdgeOutputReport(src, syncPadded);
        writeBuf = syncPadded.data();
    } else {
        writeBuf = PadIntoAsyncRing(src).data();
    }
    DWORD localWritten = 0;
    // Use localWritten for synchronous completion paths so callers never observe
    // 64 before clamping; leave kernel-managed OVERLAPPED::InternalHigh untouched.
    const BOOL ok = original(file,
        writeBuf,
        kDualSenseEdgeUsbOutputReportLength,
        (!overlapped || numberOfBytesWritten) ? &localWritten : nullptr,
        overlapped);
    const DWORD savedError = GetLastError();
    if (numberOfBytesWritten && (!overlapped || ok)) {
        *numberOfBytesWritten = std::min<DWORD>(localWritten, kDualSenseUsbOutputReportLength);
    }
    const LastErrorGuard errorGuard(savedError);
    if (ok || (overlapped && savedError == ERROR_IO_PENDING)) {
        MarkEdgeDetectedAndLogOnce(LogSite::WriteFilePad,
            "Padded DualSense Edge Output Report 0x02 (48 -> 64 bytes) via WriteFile.");
    }
    return ok;
}

BOOL WINAPI Hook_WriteFileEx(HANDLE file,
    LPCVOID buffer,
    DWORD numberOfBytesToWrite,
    LPOVERLAPPED overlapped,
    LPOVERLAPPED_COMPLETION_ROUTINE completionRoutine) {
    thread_local bool t_inWriteFileEx = false;
    jst::core::ApiDetour::CallScope scope(g_state.writeFileEx);
    const auto original = g_state.writeFileEx.Original<WriteFileExFn>();
    if (!original) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }

    // Check IsTrackedEdgeHandle before dereferencing buffer[0] so invalid
    // caller pointers on unrelated 48-byte writes still hit Win32 validation.
    if (!ShouldPadOutputWrite(scope.Admitted(),
            t_inWriteFileEx,
            file,
            buffer,
            numberOfBytesToWrite)) {
        return original(file, buffer, numberOfBytesToWrite, overlapped, completionRoutine);
    }

    ThreadLocalFlagGuard guard(t_inWriteFileEx);
    const std::span<const uint8_t> src(static_cast<const uint8_t*>(buffer),
        kDualSenseUsbOutputReportLength);
    BOOL ok = FALSE;
    DWORD savedError = ERROR_SUCCESS;
    PendingWriteExSlot* reservedSlot =
        (overlapped && completionRoutine) ? ReserveWriteExSlot() : nullptr;

    if (reservedSlot) {
        (void)PadDualSenseEdgeOutputReport(src, reservedSlot->buffer);
        reservedSlot->overlapped.store(overlapped, std::memory_order_relaxed);
        reservedSlot->originalRoutine.store(completionRoutine, std::memory_order_relaxed);
        reservedSlot->state.store(WriteExSlotState::Ready, std::memory_order_release);
        ok = original(file,
            reservedSlot->buffer.data(),
            static_cast<DWORD>(reservedSlot->buffer.size()),
            overlapped,
            &Hook_WriteFileExCompletion);
        savedError = GetLastError();
        if (!ok) {
            ReleaseFailedWriteExSlot(*reservedSlot);
        }
    } else {
        auto& slot = PadIntoAsyncRing(src);
        ok = original(file,
            slot.data(),
            static_cast<DWORD>(slot.size()),
            overlapped,
            completionRoutine);
        savedError = GetLastError();
    }
    const LastErrorGuard errorGuard(savedError);
    if (ok) {
        MarkEdgeDetectedAndLogOnce(LogSite::WriteFileExPad,
            "Padded DualSense Edge Output Report 0x02 (48 -> 64 bytes) via WriteFileEx.");
    }
    return ok;
}

BOOLEAN WINAPI Hook_HidD_GetProductString(HANDLE deviceObject, PVOID buffer, ULONG bufferLength) {
    jst::core::ApiDetour::CallScope scope(g_state.hidGetProductString);
    const auto original = g_state.hidGetProductString.Original<HidDGetProductStringFn>();
    if (!original) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }

    const BOOLEAN ok = original(deviceObject, buffer, bufferLength);
    if (!scope.Admitted() || !ok || !buffer || bufferLength < sizeof(wchar_t)) {
        return ok;
    }

    const LastErrorGuard errorGuard(GetLastError());
    if (QueryIsDualSenseEdgeHandle(deviceObject) != true) {
        return ok;
    }

    std::span<wchar_t> chars(static_cast<wchar_t*>(buffer), bufferLength / sizeof(wchar_t));
    if (RewriteDualSenseEdgeProductNameInPlace(chars) != 0) {
        MarkEdgeDetectedAndLogOnce(LogSite::HidProductString,
            "Spoofed DualSense Edge product string via HidD_GetProductString.");
    }
    return ok;
}

template <typename CharT, typename OriginalFn>
UINT HandleRawInputDeviceInfo(jst::core::ApiDetour& detour,
    HANDLE hDevice,
    UINT uiCommand,
    LPVOID pData,
    PUINT pcbSize,
    bool canRewritePaths,
    LogSite infoSite,
    LogSite nameSite,
    std::string_view infoMessage,
    std::string_view nameMessage) {
    jst::core::ApiDetour::CallScope scope(detour);
    const auto original = detour.Original<OriginalFn>();
    if (!original) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return static_cast<UINT>(-1);
    }

    const UINT result = original(hDevice, uiCommand, pData, pcbSize);
    if (!scope.Admitted() || !pData || !pcbSize || result == static_cast<UINT>(-1) || result == 0) {
        return result;
    }

    const LastErrorGuard errorGuard(GetLastError());
    constexpr size_t kMinHidInfoSize = offsetof(RID_DEVICE_INFO, hid) + sizeof(RID_DEVICE_INFO_HID);
    if (uiCommand == RIDI_DEVICEINFO && *pcbSize >= kMinHidInfoSize && result >= kMinHidInfoSize) {
        auto* info = static_cast<RID_DEVICE_INFO*>(pData);
        if (info->dwType == RIM_TYPEHID &&
            IsDualSenseEdgeIds(info->hid.dwVendorId, info->hid.dwProductId)) {
            info->hid.dwProductId = kDualSenseProductId;
            MarkEdgeDetectedAndLogOnce(infoSite, infoMessage);
        }
        return result;
    }

    if (uiCommand == RIDI_DEVICENAME && canRewritePaths) {
        TryRewriteAndRecordDevicePath(static_cast<CharT*>(pData),
            std::min<size_t>(result, *pcbSize),
            nameSite,
            nameMessage);
    }
    return result;
}

UINT WINAPI Hook_GetRawInputDeviceInfoA(HANDLE hDevice,
    UINT uiCommand,
    LPVOID pData,
    PUINT pcbSize) {
    return HandleRawInputDeviceInfo<char, GetRawInputDeviceInfoAFn>(g_state.rawInputInfoA,
        hDevice,
        uiCommand,
        pData,
        pcbSize,
        g_state.canRewriteAnsiPaths.load(std::memory_order_acquire),
        LogSite::RawInputInfoA,
        LogSite::RawInputNameA,
        "Spoofed DualSense Edge via GetRawInputDeviceInfoA(RIDI_DEVICEINFO).",
        "Mapped DualSense Edge device path via GetRawInputDeviceInfoA(RIDI_DEVICENAME).");
}

UINT WINAPI Hook_GetRawInputDeviceInfoW(HANDLE hDevice,
    UINT uiCommand,
    LPVOID pData,
    PUINT pcbSize) {
    return HandleRawInputDeviceInfo<wchar_t, GetRawInputDeviceInfoWFn>(g_state.rawInputInfoW,
        hDevice,
        uiCommand,
        pData,
        pcbSize,
        g_state.canRewriteWidePaths.load(std::memory_order_acquire),
        LogSite::RawInputInfoW,
        LogSite::RawInputNameW,
        "Spoofed DualSense Edge via GetRawInputDeviceInfoW(RIDI_DEVICEINFO).",
        "Mapped DualSense Edge device path via GetRawInputDeviceInfoW(RIDI_DEVICENAME).");
}

BOOL WINAPI Hook_SetupDiGetDeviceInterfaceDetailW(HDEVINFO deviceInfoSet,
    PSP_DEVICE_INTERFACE_DATA deviceInterfaceData,
    PSP_DEVICE_INTERFACE_DETAIL_DATA_W deviceInterfaceDetailData,
    DWORD deviceInterfaceDetailDataSize,
    PDWORD requiredSize,
    PSP_DEVINFO_DATA deviceInfoData) {
    jst::core::ApiDetour::CallScope scope(g_state.setupDiDetailW);
    const auto original = g_state.setupDiDetailW.Original<SetupDiGetDeviceInterfaceDetailWFn>();
    if (!original) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }

    const BOOL ok = original(deviceInfoSet,
        deviceInterfaceData,
        deviceInterfaceDetailData,
        deviceInterfaceDetailDataSize,
        requiredSize,
        deviceInfoData);
    constexpr DWORD kPathOffset = offsetof(SP_DEVICE_INTERFACE_DETAIL_DATA_W, DevicePath);
    if (!scope.Admitted() || !ok || !deviceInterfaceDetailData ||
        deviceInterfaceDetailDataSize <= kPathOffset ||
        !g_state.canRewriteWidePaths.load(std::memory_order_acquire)) {
        return ok;
    }

    const LastErrorGuard errorGuard(GetLastError());
    const size_t maxChars = (deviceInterfaceDetailDataSize - kPathOffset) / sizeof(wchar_t);
    TryRewriteAndRecordDevicePath(deviceInterfaceDetailData->DevicePath,
        maxChars,
        LogSite::SetupDiInterfaceDetailW,
        "Mapped DualSense Edge device path via SetupDiGetDeviceInterfaceDetailW.");
    return ok;
}

BOOL WINAPI Hook_SetupDiGetDeviceRegistryPropertyW(HDEVINFO deviceInfoSet,
    PSP_DEVINFO_DATA deviceInfoData,
    DWORD property,
    PDWORD propertyRegDataType,
    PBYTE propertyBuffer,
    DWORD propertyBufferSize,
    PDWORD requiredSize) {
    jst::core::ApiDetour::CallScope scope(g_state.setupDiRegPropW);
    const auto original = g_state.setupDiRegPropW.Original<SetupDiGetDeviceRegistryPropertyWFn>();
    if (!original) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }

    const BOOL ok = original(deviceInfoSet,
        deviceInfoData,
        property,
        propertyRegDataType,
        propertyBuffer,
        propertyBufferSize,
        requiredSize);
    if (!scope.Admitted() || !ok || !propertyBuffer || propertyBufferSize < sizeof(wchar_t)) {
        return ok;
    }

    const LastErrorGuard errorGuard(GetLastError());
    const std::span<wchar_t> chars = BoundedWideSpan(reinterpret_cast<wchar_t*>(propertyBuffer),
        propertyBufferSize,
        requiredSize);
    if (property == SPDRP_HARDWAREID || property == SPDRP_COMPATIBLEIDS) {
        RewriteIdPropertyBuffer(chars,
            !propertyRegDataType || *propertyRegDataType == REG_MULTI_SZ,
            propertyRegDataType && *propertyRegDataType == REG_SZ,
            LogSite::SetupDiRegistryIdW,
            "Spoofed DualSense Edge hardware ID via SetupDiGetDeviceRegistryPropertyW.");
        return ok;
    }

    if ((property == SPDRP_DEVICEDESC || property == SPDRP_FRIENDLYNAME) &&
        (!propertyRegDataType || *propertyRegDataType == REG_SZ)) {
        RewriteProductNamePropertyBuffer(deviceInfoSet,
            deviceInfoData,
            chars,
            requiredSize,
            LogSite::SetupDiRegistryNameW,
            "Spoofed DualSense Edge name via SetupDiGetDeviceRegistryPropertyW.");
    }
    return ok;
}

BOOL WINAPI Hook_SetupDiGetDevicePropertyW(HDEVINFO deviceInfoSet,
    PSP_DEVINFO_DATA deviceInfoData,
    const DEVPROPKEY* propertyKey,
    DEVPROPTYPE* propertyType,
    PBYTE propertyBuffer,
    DWORD propertyBufferSize,
    PDWORD requiredSize,
    DWORD flags) {
    jst::core::ApiDetour::CallScope scope(g_state.setupDiDevPropW);
    const auto original = g_state.setupDiDevPropW.Original<SetupDiGetDevicePropertyWFn>();
    if (!original) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return FALSE;
    }

    const BOOL ok = original(deviceInfoSet,
        deviceInfoData,
        propertyKey,
        propertyType,
        propertyBuffer,
        propertyBufferSize,
        requiredSize,
        flags);
    if (!scope.Admitted() || !ok || !propertyKey || !propertyType || !propertyBuffer ||
        propertyBufferSize < sizeof(wchar_t)) {
        return ok;
    }

    const LastErrorGuard errorGuard(GetLastError());
    const std::span<wchar_t> chars = BoundedWideSpan(reinterpret_cast<wchar_t*>(propertyBuffer),
        propertyBufferSize,
        requiredSize);

    if (IsEqualDevPropKey(*propertyKey, DEVPKEY_Device_HardwareIds) ||
        IsEqualDevPropKey(*propertyKey, DEVPKEY_Device_CompatibleIds) ||
        IsEqualDevPropKey(*propertyKey, DEVPKEY_Device_InstanceId)) {
        RewriteIdPropertyBuffer(chars,
            *propertyType == DEVPROP_TYPE_STRING_LIST,
            *propertyType == DEVPROP_TYPE_STRING,
            LogSite::SetupDiDeviceIdW,
            "Spoofed DualSense Edge property ID via SetupDiGetDevicePropertyW.");
        return ok;
    }

    if (*propertyType == DEVPROP_TYPE_STRING &&
        (IsEqualDevPropKey(*propertyKey, DEVPKEY_Device_DeviceDesc) ||
            IsEqualDevPropKey(*propertyKey, DEVPKEY_Device_FriendlyName) ||
            IsEqualDevPropKey(*propertyKey, DEVPKEY_NAME))) {
        RewriteProductNamePropertyBuffer(deviceInfoSet,
            deviceInfoData,
            chars,
            requiredSize,
            LogSite::SetupDiDeviceNameW,
            "Spoofed DualSense Edge property name via SetupDiGetDevicePropertyW.");
    }
    return ok;
}

CONFIGRET WINAPI Hook_CM_Get_Device_IDW(DEVINST devInst,
    PWSTR buffer,
    ULONG bufferLen,
    ULONG flags) {
    jst::core::ApiDetour::CallScope scope(g_state.cmGetDeviceIdW);
    const auto original = g_state.cmGetDeviceIdW.Original<CMGetDeviceIdWFn>();
    if (!original) {
        return CR_FAILURE;
    }

    const CONFIGRET result = original(devInst, buffer, bufferLen, flags);
    if (!scope.Admitted() || result != CR_SUCCESS || !buffer || bufferLen == 0) {
        return result;
    }

    const LastErrorGuard errorGuard(GetLastError());
    const std::span<wchar_t> chars = TruncateAtFirstNull(std::span<wchar_t>(buffer, bufferLen));
    if (RewriteDualSenseEdgePidInPlace(chars)) {
        MarkEdgeDetectedAndLogOnce(LogSite::CfgMgrDeviceIdW,
            "Spoofed DualSense Edge device instance ID via CM_Get_Device_IDW.");
    }
    return result;
}

template <typename CharT, typename OriginalFn>
HANDLE HandleCreateFile(jst::core::ApiDetour& detour,
    LogSite logSite,
    std::string_view logMessage,
    const CharT* fileName,
    DWORD desiredAccess,
    DWORD shareMode,
    LPSECURITY_ATTRIBUTES securityAttributes,
    DWORD creationDisposition,
    DWORD flagsAndAttributes,
    HANDLE templateFile) {
    thread_local bool t_inCreateFile = false;
    jst::core::ApiDetour::CallScope scope(detour);
    const auto original = detour.Original<OriginalFn>();
    if (!original) {
        SetLastError(ERROR_PROC_NOT_FOUND);
        return INVALID_HANDLE_VALUE;
    }
    if (!scope.Admitted() || t_inCreateFile || !fileName || !g_state.pathMap.HasAnyEntries() ||
        !MayBeSpoofedDevicePath(fileName)) {
        return original(fileName,
            desiredAccess,
            shareMode,
            securityAttributes,
            creationDisposition,
            flagsAndAttributes,
            templateFile);
    }

    ThreadLocalFlagGuard guard(t_inCreateFile);
    std::optional<std::basic_string<CharT>> realPath;
    try {
        if constexpr (std::is_same_v<CharT, wchar_t>) {
            realPath = g_state.pathMap.LookupWide(fileName);
        } else {
            realPath = g_state.pathMap.LookupAnsi(fileName);
        }
    } catch (...) {
        realPath = std::nullopt;
    }
    if (!realPath) {
        return original(fileName,
            desiredAccess,
            shareMode,
            securityAttributes,
            creationDisposition,
            flagsAndAttributes,
            templateFile);
    }

    const HANDLE handle = original(realPath->c_str(),
        desiredAccess,
        shareMode,
        securityAttributes,
        creationDisposition,
        flagsAndAttributes,
        templateFile);
    if (handle != INVALID_HANDLE_VALUE) {
        const LastErrorGuard errorGuard(GetLastError());
        TrackEdgeHandle(handle);
        MarkEdgeDetectedAndLogOnce(logSite, logMessage);
    }
    return handle;
}

HANDLE WINAPI Hook_CreateFileW(LPCWSTR fileName,
    DWORD desiredAccess,
    DWORD shareMode,
    LPSECURITY_ATTRIBUTES securityAttributes,
    DWORD creationDisposition,
    DWORD flagsAndAttributes,
    HANDLE templateFile) {
    return HandleCreateFile<wchar_t, CreateFileWFn>(g_state.createFileW,
        LogSite::CreateFileW,
        "Redirected CreateFileW for spoofed DualSense Edge path.",
        fileName,
        desiredAccess,
        shareMode,
        securityAttributes,
        creationDisposition,
        flagsAndAttributes,
        templateFile);
}

HANDLE WINAPI Hook_CreateFileA(LPCSTR fileName,
    DWORD desiredAccess,
    DWORD shareMode,
    LPSECURITY_ATTRIBUTES securityAttributes,
    DWORD creationDisposition,
    DWORD flagsAndAttributes,
    HANDLE templateFile) {
    return HandleCreateFile<char, CreateFileAFn>(g_state.createFileA,
        LogSite::CreateFileA,
        "Redirected CreateFileA for spoofed DualSense Edge path.",
        fileName,
        desiredAccess,
        shareMode,
        securityAttributes,
        creationDisposition,
        flagsAndAttributes,
        templateFile);
}

[[nodiscard]] HMODULE EnsureSystemModuleLoaded(const wchar_t* name) noexcept {
    if (HMODULE existing = GetModuleHandleW(name)) {
        return existing;
    }
    return LoadLibraryExW(name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
}

[[nodiscard]] std::expected<void, std::string> InstallProcHook(jst::core::ApiDetour& detour,
    FARPROC proc,
    uintptr_t hookFn,
    std::string_view site) {
    auto installed = detour.Install(reinterpret_cast<uintptr_t>(proc), hookFn, site);
    if (!installed) {
        return std::unexpected(installed.error().message);
    }
    return {};
}

[[nodiscard]] std::expected<void, std::string> InstallExportHook(jst::core::ApiDetour& detour,
    const wchar_t* moduleName,
    const char* exportName,
    uintptr_t hookFn,
    std::string_view site) {
    HMODULE module = EnsureSystemModuleLoaded(moduleName);
    if (!module) {
        return std::unexpected(
            std::format("failed to load system module (Win32 error {})", GetLastError()));
    }
    FARPROC proc = GetProcAddress(module, exportName);
    if (!proc) {
        return std::unexpected(
            std::format("export '{}' not found (Win32 error {})", exportName, GetLastError()));
    }
    return InstallProcHook(detour, proc, hookFn, site);
}

[[nodiscard]] std::expected<void, std::string> InstallKernelHook(jst::core::ApiDetour& detour,
    const char* exportName,
    uintptr_t hookFn,
    std::string_view site) {
    // Prefer kernelbase.dll when it exports the symbol so direct kernelbase
    // callers (CRT, WinRT, modern Win32) cannot bypass a kernel32-only hook.
    if (HMODULE kernelBase = EnsureSystemModuleLoaded(L"kernelbase.dll")) {
        if (FARPROC proc = GetProcAddress(kernelBase, exportName)) {
            return InstallProcHook(detour, proc, hookFn, site);
        }
    }
    JST_LOG_WARNING(
        "[DualSenseEdgeFix] '{}' not exported by kernelbase.dll; falling back to kernel32.dll.",
        exportName);
    return InstallExportHook(detour, L"kernel32.dll", exportName, hookFn, site);
}

struct HookDescriptor {
    jst::core::ApiDetour HookRuntimeState::* member;
    const wchar_t* module; // nullptr means kernelbase.dll with kernel32.dll fallback
    const char* exportName;
    uintptr_t hookFn;
    std::atomic<bool> HookRuntimeState::* enableFlag = nullptr;
    const char* missingNote = nullptr;
    bool required = false;
};

template <typename Fn>
[[nodiscard]] HookDescriptor MakeHook(jst::core::ApiDetour HookRuntimeState::* member,
    const wchar_t* module,
    const char* exportName,
    Fn fn,
    std::atomic<bool> HookRuntimeState::* enableFlag = nullptr,
    const char* missingNote = nullptr,
    bool required = false) noexcept {
    return HookDescriptor{
        .member = member,
        .module = module,
        .exportName = exportName,
        .hookFn = reinterpret_cast<uintptr_t>(fn),
        .enableFlag = enableFlag,
        .missingNote = missingNote,
        .required = required,
    };
}

// Single source of truth in install order; teardown runs in reverse so
// consumers and path producers disconnect before CreateFile/CloseHandle.
// FreePreparsedData precedes GetPreparsedData so preparsed tracking is active
// before any preparsed handle can be recorded.
[[nodiscard]] const std::array<HookDescriptor, 18>& GetHookTable() noexcept {
    static const std::array<HookDescriptor, 18> kHooks{{
        MakeHook(&HookRuntimeState::closeHandle,
            nullptr,
            "CloseHandle",
            &Hook_CloseHandle,
            &HookRuntimeState::canTrackHandles,
            "handle tracking and 48->64 padding disabled"),
        // Reverse-mappers install before any path-rewriting hook can publish spoofed paths.
        MakeHook(&HookRuntimeState::createFileW,
            nullptr,
            "CreateFileW",
            &Hook_CreateFileW,
            &HookRuntimeState::canRewriteWidePaths,
            "wide path rewriting disabled"),
        MakeHook(&HookRuntimeState::createFileA,
            nullptr,
            "CreateFileA",
            &Hook_CreateFileA,
            &HookRuntimeState::canRewriteAnsiPaths,
            "ANSI path rewriting disabled"),
        MakeHook(&HookRuntimeState::hidGetAttributes,
            L"hid.dll",
            "HidD_GetAttributes",
            &Hook_HidD_GetAttributes,
            nullptr,
            nullptr,
            true),
        MakeHook(&HookRuntimeState::hidGetProductString,
            L"hid.dll",
            "HidD_GetProductString",
            &Hook_HidD_GetProductString),
        MakeHook(&HookRuntimeState::hidGetFeature,
            L"hid.dll",
            "HidD_GetFeature",
            &Hook_HidD_GetFeature),
        MakeHook(&HookRuntimeState::hidFreePreparsedData,
            L"hid.dll",
            "HidD_FreePreparsedData",
            &Hook_HidD_FreePreparsedData,
            &HookRuntimeState::canTrackPreparsed,
            "preparsed tracking and output-cap spoofing disabled"),
        MakeHook(&HookRuntimeState::hidGetPreparsedData,
            L"hid.dll",
            "HidD_GetPreparsedData",
            &Hook_HidD_GetPreparsedData),
        MakeHook(&HookRuntimeState::hidPGetCaps, L"hid.dll", "HidP_GetCaps", &Hook_HidP_GetCaps),
        MakeHook(&HookRuntimeState::hidPGetValueCaps,
            L"hid.dll",
            "HidP_GetValueCaps",
            &Hook_HidP_GetValueCaps),
        MakeHook(&HookRuntimeState::rawInputInfoA,
            L"user32.dll",
            "GetRawInputDeviceInfoA",
            &Hook_GetRawInputDeviceInfoA),
        MakeHook(&HookRuntimeState::rawInputInfoW,
            L"user32.dll",
            "GetRawInputDeviceInfoW",
            &Hook_GetRawInputDeviceInfoW),
        MakeHook(&HookRuntimeState::setupDiDetailW,
            L"setupapi.dll",
            "SetupDiGetDeviceInterfaceDetailW",
            &Hook_SetupDiGetDeviceInterfaceDetailW),
        MakeHook(&HookRuntimeState::setupDiRegPropW,
            L"setupapi.dll",
            "SetupDiGetDeviceRegistryPropertyW",
            &Hook_SetupDiGetDeviceRegistryPropertyW),
        MakeHook(&HookRuntimeState::setupDiDevPropW,
            L"setupapi.dll",
            "SetupDiGetDevicePropertyW",
            &Hook_SetupDiGetDevicePropertyW),
        MakeHook(&HookRuntimeState::cmGetDeviceIdW,
            L"cfgmgr32.dll",
            "CM_Get_Device_IDW",
            &Hook_CM_Get_Device_IDW),
        MakeHook(&HookRuntimeState::writeFile,
            nullptr,
            "WriteFile",
            &Hook_WriteFile,
            nullptr,
            "WriteFile 48->64 padding and output-cap spoofing disabled"),
        MakeHook(&HookRuntimeState::writeFileEx,
            nullptr,
            "WriteFileEx",
            &Hook_WriteFileEx,
            nullptr,
            "WriteFileEx 48->64 padding and output-cap spoofing disabled"),
    }};
    return kHooks;
}

void UninstallAllHooks() noexcept {
    g_state.canRewriteWidePaths.store(false, std::memory_order_release);
    g_state.canRewriteAnsiPaths.store(false, std::memory_order_release);
    g_state.canSpoofOutputCaps.store(false, std::memory_order_release);

    // Bound total shutdown wait across global API hooks (WriteFile/CreateFile/
    // CloseHandle) so a thread blocked inside synchronous OS I/O cannot hang exit.
    constexpr ULONGLONG kTotalDrainBudgetMs = 2000;
    const ULONGLONG deadline = GetTickCount64() + kTotalDrainBudgetMs;
    for (const auto& spec : GetHookTable() | std::views::reverse) {
        try {
            const ULONGLONG now = GetTickCount64();
            const uint32_t remainingMs =
                now >= deadline ? 0u : static_cast<uint32_t>(deadline - now);
            if (auto removed = (g_state.*spec.member).Uninstall(remainingMs); !removed) {
                JST_LOG_ERROR("[DualSenseEdgeFix] Failed to uninstall hook: {}.",
                    removed.error().message);
            }
        } catch (...) {
            // Keep tearing down remaining detours.
        }
    }
    try {
        g_state.pathMap.Clear();
    } catch (...) {
    }
    ResetRuntimeStateFlags();
}

} // namespace

std::expected<TweakActivation, std::string> DualSenseEdgeFix::Configure(
    const jst::core::Config& config) {
    m_overlayEnabledPref = config.GetBool(Name(), "Enabled", IsEnabledByDefault());
    m_active = false;
    m_installedCount = 0;
    m_totalCount = 0;
    return TweakActivation{.enabled = m_overlayEnabledPref};
}

std::expected<void, std::string> DualSenseEdgeFix::Prepare(
    [[maybe_unused]] jst::core::HookEngine& hooks) {
    ResetRuntimeStateFlags();
    g_state.pathMap.Clear();

    const auto& table = GetHookTable();
    m_totalCount = table.size();
    size_t installed = 0;

    for (const auto& spec : table) {
        const std::string site = std::format("DualSenseEdgeFix.{}", spec.exportName);
        auto& detour = g_state.*spec.member;
        auto ok = spec.module
                      ? InstallExportHook(detour, spec.module, spec.exportName, spec.hookFn, site)
                      : InstallKernelHook(detour, spec.exportName, spec.hookFn, site);
        if (ok) {
            if (spec.enableFlag) {
                (g_state.*spec.enableFlag).store(true, std::memory_order_release);
            }
            ++installed;
            continue;
        }
        if (spec.required) {
            UninstallAllHooks();
            return std::unexpected(
                std::format("Failed to hook {}: {}", spec.exportName, ok.error()));
        }
        const std::string note =
            spec.missingNote ? std::format(" ({})", spec.missingNote) : std::string{};
        JST_LOG_WARNING("[DualSenseEdgeFix] Optional hook {} unavailable{}: {}.",
            spec.exportName,
            note,
            ok.error());
    }

    const bool canSpoofOutputCaps =
        g_state.canTrackHandles.load(std::memory_order_acquire) &&
        g_state.canTrackPreparsed.load(std::memory_order_acquire) &&
        g_state.hidGetPreparsedData.IsInstalled() && g_state.hidPGetCaps.IsInstalled() &&
        g_state.hidPGetValueCaps.IsInstalled() && g_state.writeFile.IsInstalled() &&
        g_state.writeFileEx.IsInstalled();
    g_state.canSpoofOutputCaps.store(canSpoofOutputCaps, std::memory_order_release);
    if (!canSpoofOutputCaps) {
        JST_LOG_WARNING(
            "[DualSenseEdgeFix] Output-cap spoofing (64->48 / 63->47) disabled because handle "
            "tracking, preparsed tracking, HidD_GetPreparsedData, HidP_GetCaps, "
            "HidP_GetValueCaps, WriteFile, or WriteFileEx is unavailable.");
    }

    m_installedCount = installed;
    m_active = true;
    JST_LOG_INFO(
        "[DualSenseEdgeFix] Installed {}/{} API hooks (widePathRewrite={}, ansiPathRewrite={}, "
        "handleTrack={}, preparsedTrack={}, outputCapSpoof={}).",
        m_installedCount,
        m_totalCount,
        g_state.canRewriteWidePaths.load(std::memory_order_acquire) ? "on" : "off",
        g_state.canRewriteAnsiPaths.load(std::memory_order_acquire) ? "on" : "off",
        g_state.canTrackHandles.load(std::memory_order_acquire) ? "on" : "off",
        g_state.canTrackPreparsed.load(std::memory_order_acquire) ? "on" : "off",
        g_state.canSpoofOutputCaps.load(std::memory_order_acquire) ? "on" : "off");
    return {};
}

void DualSenseEdgeFix::Shutdown() {
    if (!m_active) {
        return;
    }
    UninstallAllHooks();
    m_active = false;
    m_installedCount = 0;
    m_totalCount = 0;
}

std::vector<RuntimeControl> DualSenseEdgeFix::GetRuntimeControls() {
    return {CheckboxControl{
        .label = "Load on launch",
        .current = m_overlayEnabledPref,
        .defaultValue = IsEnabledByDefault(),
        .apply =
            [this](bool value) {
                m_overlayEnabledPref = value;
                return AppliedEdit();
            },
        .persistence =
            ControlPersistence{
                .section = "DualSenseEdgeFix",
                .key = "Enabled",
            },
        .tooltip = "Persists [DualSenseEdgeFix] Enabled to the .ini. Takes effect on next game "
                   "launch. Connect via USB with Steam Input disabled for adaptive triggers and "
                   "haptics.",
    }};
}

RuntimeControlResetResult DualSenseEdgeFix::ResetRuntimeControls(jst::core::Config& config) {
    const bool defaultValue = IsEnabledByDefault();
    if (m_overlayEnabledPref == defaultValue) {
        return RuntimeControlResetResult::Unchanged;
    }
    m_overlayEnabledPref = defaultValue;
    config.SetBool(Name(), "Enabled", defaultValue);
    return RuntimeControlResetResult::Changed;
}

std::optional<TweakRuntimeStatus> DualSenseEdgeFix::RuntimeStatus() const {
    if (!m_active) {
        return TweakRuntimeStatus{.state = TweakRuntimeState::Inactive};
    }
    const bool detected = g_state.edgeDetected.load(std::memory_order_acquire);
    const std::string_view partial = m_installedCount == m_totalCount ? "" : " (partial; see log)";
    const std::string_view edge = detected ? " - DualSense Edge detected" : "";
    return TweakRuntimeStatus{
        .state = TweakRuntimeState::Applied,
        .message = std::format("{}/{} API hooks active{}{}",
            m_installedCount,
            m_totalCount,
            partial,
            edge),
    };
}

#if defined(JST_UNIT_TESTS)
void DualSenseEdgeFix::TrackEdgeHandleForTests(void* handle) noexcept {
    TrackEdgeHandle(static_cast<HANDLE>(handle));
}

void DualSenseEdgeFix::UntrackEdgeHandleForTests(void* handle) noexcept {
    UntrackEdgeHandle(static_cast<HANDLE>(handle));
}

void DualSenseEdgeFix::ClearTrackedHandlesForTests() noexcept {
    g_state.trackedHandles.Clear();
}

size_t DualSenseEdgeFix::TrackedHandleCountForTests() noexcept {
    return g_state.trackedHandles.Count();
}

bool DualSenseEdgeFix::IsTrackedEdgeHandleForTests(void* handle) noexcept {
    return IsTrackedEdgeHandle(static_cast<HANDLE>(handle));
}

bool DualSenseEdgeFix::CanSpoofOutputCapsForTests() noexcept {
    return g_state.canSpoofOutputCaps.load(std::memory_order_acquire);
}

bool DualSenseEdgeFix::CanTrackHandlesForTests() noexcept {
    return g_state.canTrackHandles.load(std::memory_order_acquire);
}

bool DualSenseEdgeFix::CanTrackPreparsedForTests() noexcept {
    return g_state.canTrackPreparsed.load(std::memory_order_acquire);
}
#endif

} // namespace jst::tweaks
