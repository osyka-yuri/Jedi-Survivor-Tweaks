#include "core/api_detour.hpp"
#include "core/config.hpp"
#include "core/gateway_allocator.hpp"
#include "core/hook_engine.hpp"
#include "core/hook_types.hpp"
#include "core/thread_suspender.hpp"
#include "test_check.hpp"
#include "tweaks/dualsense_edge_fix.hpp"
#include "tweaks/dualsense_edge_rewrite.hpp"
#include "tweaks/runtime_control.hpp"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <future>
#include <limits>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace jst::tweaks::dualsense;

#pragma section(".jstapi", read, execute)
#pragma comment(linker, "/SECTION:.jstapi,ER")

// Standard x64 prologue with 6 integer arguments (4 in registers + 2 on stack)
// and a return value. Returning sum exercises register preservation and stack
// argument forwarding through the ApiDetour trampoline.
extern "C" __declspec(noinline) int __fastcall
MultiArgTarget(int a, int b, int c, int d, int e, int f) {
    volatile int bias = 7;
    return a + b + c + d + e + f + bias;
}

using MultiArgFn = int(__fastcall*)(int, int, int, int, int, int);

jst::core::ApiDetour g_multiArgDetour;
std::mutex g_blockMutex;
std::condition_variable g_blockCv;
bool g_shouldBlock = false;
bool g_entered = false;
bool g_release = false;
int g_multiArgCalls = 0;

struct WriteExCapture {
    static inline std::atomic<bool> fired{false};
    static inline std::atomic<DWORD> error{0xFFFFFFFFu};
    static inline std::atomic<DWORD> bytes{0};

    static VOID WINAPI OnComplete(DWORD err, DWORD transferred, LPOVERLAPPED) {
        error.store(err, std::memory_order_relaxed);
        bytes.store(transferred, std::memory_order_relaxed);
        fired.store(true, std::memory_order_release);
    }
};

int __fastcall MultiArgHook(int a, int b, int c, int d, int e, int f) {
    jst::core::ApiDetour::CallScope scope(g_multiArgDetour);
    const auto original = g_multiArgDetour.Original<MultiArgFn>();
    if (!scope.Admitted()) {
        return original(a, b, c, d, e, f);
    }
    ++g_multiArgCalls;
    {
        std::unique_lock lock(g_blockMutex);
        if (g_shouldBlock) {
            g_entered = true;
            g_blockCv.notify_all();
            g_blockCv.wait(lock, [] { return g_release; });
        }
    }
    return original(a, b, c, d, e, f) + 1000;
}

extern "C" __declspec(noinline) int __fastcall IndirectStubCallee(int x) {
    volatile int factor = 3;
    return x * factor;
}

using IndirectFn = int(__fastcall*)(int);
IndirectFn g_indirectCalleePtr = &IndirectStubCallee;

// Matches user32.dll!GetRawInputDeviceInfoW: `48 FF 25 disp32` followed by CC padding.
alignas(16) __declspec(allocate(".jstapi")) std::array<std::byte, 16> kIndirectStubTarget{};
alignas(16) __declspec(allocate(".jstapi")) std::array<std::byte, 16> kChainedJmpTarget{};
alignas(16) __declspec(allocate(".jstapi")) std::array<std::byte, 16> kHotpatchTarget{};
alignas(16) __declspec(allocate(".jstapi")) std::array<std::byte, 16> kSelfJmpTarget{};
alignas(16) __declspec(allocate(".jstapi")) std::array<std::byte, 16> kShortNonE9Target{};
alignas(16) __declspec(allocate(".jstapi")) std::array<std::byte, 16> kOverlapHotpatchTarget{};
alignas(16) __declspec(allocate(".jstapi")) std::array<std::byte, 16> kModifiedPrologueTarget{};
alignas(16) __declspec(allocate(".jstapi")) std::array<std::byte, 16> kRelCallTarget{
    std::byte{0xE8},
    std::byte{0x00},
    std::byte{0x00},
    std::byte{0x00},
    std::byte{0x00},
    std::byte{0x90},
    std::byte{0x90},
    std::byte{0x90},
    std::byte{0x90},
    std::byte{0x90},
    std::byte{0x90},
    std::byte{0x90},
    std::byte{0x90},
    std::byte{0x90},
    std::byte{0x90},
    std::byte{0xC3},
};

jst::core::ApiDetour g_indirectDetour;
jst::core::ApiDetour g_chainedJmpDetour;
jst::core::ApiDetour g_hotpatchDetour;

template <jst::core::ApiDetour& Detour, int Delta>
int __fastcall AddOffsetHook(int x) {
    jst::core::ApiDetour::CallScope scope(Detour);
    const auto original = Detour.Original<IndirectFn>();
    return scope.Admitted() ? original(x) + Delta : original(x);
}

constexpr auto kIndirectHook = &AddOffsetHook<g_indirectDetour, 10>;
constexpr auto kChainedJmpHook = &AddOffsetHook<g_chainedJmpDetour, 20>;
constexpr auto kHotpatchHook = &AddOffsetHook<g_hotpatchDetour, 30>;

void SetBlockState(bool shouldBlock) {
    std::lock_guard lock(g_blockMutex);
    g_shouldBlock = shouldBlock;
    g_entered = false;
    g_release = false;
}

void WaitForBlockedEntry() {
    std::unique_lock lock(g_blockMutex);
    g_blockCv.wait(lock, [] { return g_entered; });
}

void ReleaseBlockedCall() {
    {
        std::lock_guard lock(g_blockMutex);
        g_release = true;
    }
    g_blockCv.notify_all();
}

template <typename Fn>
Fn ResolveExecutableFn(void* address) {
    const volatile uintptr_t raw = reinterpret_cast<uintptr_t>(address);
    return reinterpret_cast<Fn>(raw);
}

std::byte ReadCodeByte(const std::byte* address) {
    return *reinterpret_cast<volatile const std::byte*>(address);
}

template <size_t Size>
bool CodeEquals(const std::array<std::byte, Size>& code,
    const std::array<std::byte, Size>& expected) {
    for (size_t index = 0; index < Size; ++index) {
        if (ReadCodeByte(code.data() + index) != expected[index]) {
            return false;
        }
    }
    return true;
}

// MSVC Debug builds with /INCREMENTAL route function pointers through E9 ILT
// jump thunks; follow the thunk so tests hook the real function prologue.
uintptr_t SkipDebugJumpThunk(uintptr_t addr) {
    const auto* bytes = reinterpret_cast<const uint8_t*>(addr);
    if (bytes[0] == 0xE9) {
        int32_t disp = 0;
        std::memcpy(&disp, bytes + 1, sizeof(disp));
        return static_cast<uintptr_t>(static_cast<intptr_t>(addr + 5) + disp);
    }
    return addr;
}

template <size_t Size, typename FillFn>
void WriteCodePatch(std::array<std::byte, Size>& target, FillFn&& fill) {
    DWORD oldProtect = 0;
    VirtualProtect(target.data(), target.size(), PAGE_EXECUTE_READWRITE, &oldProtect);
    fill(target);
    DWORD ignored = 0;
    VirtualProtect(target.data(), target.size(), PAGE_EXECUTE_READ, &ignored);
    FlushInstructionCache(GetCurrentProcess(), target.data(), target.size());
}

void WriteRel32Jump(std::byte* site, uintptr_t dest) {
    site[0] = std::byte{0xE9};
    const int32_t disp = static_cast<int32_t>(
        static_cast<intptr_t>(dest) - static_cast<intptr_t>(reinterpret_cast<uintptr_t>(site + 5)));
    std::memcpy(site + 1, &disp, sizeof(disp));
}

bool MatchesPaddedReport(const std::vector<uint8_t>& fileBytes,
    std::span<const uint8_t, kDualSenseUsbOutputReportLength> payload) {
    return fileBytes.size() == kDualSenseEdgeUsbOutputReportLength &&
           std::ranges::equal(std::span(fileBytes).first(kDualSenseUsbOutputReportLength),
               payload) &&
           std::ranges::all_of(std::span(fileBytes).subspan(kDualSenseUsbOutputReportLength),
               [](uint8_t b) { return b == 0; });
}

void PrepareIndirectStub() {
    WriteCodePatch(kIndirectStubTarget, [](auto& code) {
        code.fill(std::byte{0xCC});
        code[0] = std::byte{0x48};
        code[1] = std::byte{0xFF};
        code[2] = std::byte{0x25};
        const intptr_t nextIp = reinterpret_cast<intptr_t>(code.data() + 7);
        const intptr_t targetPtrAddr = reinterpret_cast<intptr_t>(&g_indirectCalleePtr);
        const int32_t disp = static_cast<int32_t>(targetPtrAddr - nextIp);
        std::memcpy(code.data() + 3, &disp, sizeof(disp));
    });
}

void TestIdPredicates() {
    Check(IsDualSenseEdgeIds(0x054C, 0x0DF2), "Sony DualSense Edge IDs must match");
    Check(!IsDualSenseEdgeIds(0x054C, 0x0CE6), "Standard DualSense must not match Edge");
    Check(!IsDualSenseEdgeIds(0x054C, 0x09CC), "DualShock 4 must not match Edge");
    Check(!IsDualSenseEdgeIds(0x1234, 0x0DF2), "Non-Sony vendor with 0x0DF2 must not match Edge");
}

void TestPidRewriting() {
    // USB uppercase
    {
        std::wstring s = L"HID\\VID_054C&PID_0DF2&MI_03\\7&37D631D0&0&0000";
        Check(RewriteDualSenseEdgePidInPlace(s), "USB uppercase PID must rewrite");
        Check(s == L"HID\\VID_054C&PID_0CE6&MI_03\\7&37D631D0&0&0000",
            "USB uppercase PID must become 0CE6");
    }
    // USB lowercase interface path
    {
        std::wstring s = L"\\\\?\\hid#vid_054c&pid_0df2&mi_03#7&37d631d0&0&0000#{4d1e55b2-f16f-"
                         L"11cf-88cb-001111000030}";
        Check(RewriteDualSenseEdgePidInPlace(s), "USB lowercase path must rewrite");
        Check(s == L"\\\\?\\hid#vid_054c&pid_0ce6&mi_03#7&37d631d0&0&0000#{4d1e55b2-f16f-11cf-88cb-"
                   L"001111000030}",
            "USB lowercase path must preserve lowercase hex");
    }
    // Bluetooth HID path (VID&0002054C_PID&0DF2)
    {
        std::wstring s =
            L"HID\\{00001124-0000-1000-8000-00805F9B34FB}_VID&0002054C_PID&0DF2\\8&12345678&0&0000";
        Check(RewriteDualSenseEdgePidInPlace(s), "Bluetooth HID ID must rewrite");
        Check(s == L"HID\\{00001124-0000-1000-8000-00805F9B34FB}_VID&0002054C_PID&0CE6\\8&12345678&"
                   L"0&0000",
            "Bluetooth HID ID must rewrite PID&0DF2 -> PID&0CE6");
    }
    // Mixed case preservation
    {
        std::string s = "hid#Vid_054c&Pid_0dF2#inst";
        Check(RewriteDualSenseEdgePidInPlace(s), "ANSI mixed-case path must rewrite");
        Check(s == "hid#Vid_054c&Pid_0cE6#inst", "Mixed-case hex must preserve per-char case");
    }
    // Negative cases: non-Sony, already 0CE6, non-bounded hex/prefix
    {
        std::wstring nonSony = L"HID\\VID_1234&PID_0DF2&MI_03";
        Check(!RewriteDualSenseEdgePidInPlace(nonSony) &&
                  nonSony == L"HID\\VID_1234&PID_0DF2&MI_03",
            "Non-Sony PID_0DF2 must remain untouched");

        std::wstring standard = L"HID\\VID_054C&PID_0CE6&MI_03";
        Check(!RewriteDualSenseEdgePidInPlace(standard), "Standard DualSense must stay untouched");

        std::wstring longerPid = L"HID\\VID_054C&PID_0DF20&MI_03";
        Check(!RewriteDualSenseEdgePidInPlace(longerPid), "Longer hex PID must not match");

        std::wstring longerVid = L"HID\\VID_1054C&PID_0DF2&MI_03";
        Check(!RewriteDualSenseEdgePidInPlace(longerVid), "Longer hex VID must not match");

        std::wstring badPrefix = L"HID\\XVID_054C&PID_0DF2&MI_03";
        Check(!RewriteDualSenseEdgePidInPlace(badPrefix), "Alnum-prefixed VID must not match");

        std::wstring badPidSuffix = L"HID\\VID_054C&PID_0DF2G&MI_03";
        Check(!RewriteDualSenseEdgePidInPlace(badPidSuffix),
            "Non-hex alnum-suffixed PID must not match");

        std::wstring badVidSuffix = L"HID\\VID_054CX&PID_0DF2&MI_03";
        Check(!RewriteDualSenseEdgePidInPlace(badVidSuffix),
            "Non-hex alnum-suffixed VID must not match");
    }
    // Bounded non-NUL-terminated span
    {
        std::array<wchar_t, 20> buf{};
        const std::wstring_view src = L"VID_054C&PID_0DF2&AB";
        std::memcpy(buf.data(), src.data(), src.size() * sizeof(wchar_t));
        Check(RewriteDualSenseEdgePidInPlace(std::span<wchar_t>(buf.data(), 17)),
            "Non-NUL span must rewrite within bounds");
        Check(std::wstring_view(buf.data(), buf.size()) == L"VID_054C&PID_0CE6&AB",
            "Non-NUL span must not modify bytes outside PID");
    }
}

void TestMultiSzRewriting() {
    // Segment 0 is non-Sony, segment 1 is Sony Edge, trailing garbage after double-NUL must be ignored.
    static constexpr wchar_t kRaw[] = L"HID\\VID_1234&PID_0DF2\0"
                                      L"HID\\VID_054C&PID_0DF2&REV_0100&MI_03\0"
                                      L"\0"
                                      L"HID\\VID_054C&PID_0DF2&GARBAGE\0";
    static constexpr wchar_t kExpected[] = L"HID\\VID_1234&PID_0DF2\0"
                                           L"HID\\VID_054C&PID_0CE6&REV_0100&MI_03\0"
                                           L"\0"
                                           L"HID\\VID_054C&PID_0DF2&GARBAGE\0";
    static_assert(sizeof(kRaw) == sizeof(kExpected));
    constexpr size_t kCount = sizeof(kRaw) / sizeof(wchar_t);
    std::vector<wchar_t> buf(kRaw, kRaw + kCount);
    Check(ContainsDualSenseEdgeMultiSz(buf), "Multi-SZ must detect Sony Edge segment");
    Check(RewriteDualSenseEdgePidMultiSzInPlace(buf), "Multi-SZ must rewrite Sony Edge segment");

    std::vector<wchar_t> expected(kExpected, kExpected + kCount);
    Check(expected == buf, "Multi-SZ must rewrite only Sony Edge segment and stop at double-NUL");
}

void TestProductNameRewriting() {
    {
        std::wstring s = L"DualSense Edge Wireless Controller";
        const size_t newLen =
            RewriteDualSenseEdgeProductNameInPlace(std::span<wchar_t>(s.data(), s.size() + 1));
        Check(newLen == std::wstring_view(L"DualSense Wireless Controller").size(),
            "Product name shrink must return new length without NUL");
        Check(std::wstring_view(s.c_str()) == L"DualSense Wireless Controller",
            "Product name must strip Edge");
    }
    {
        std::wstring s = L"\u0414\u0438\u043d\u0430\u043c\u0438\u043a\u0438 (DualSense Edge "
                         L"Wireless Controller)";
        const size_t newLen =
            RewriteDualSenseEdgeProductNameInPlace(std::span<wchar_t>(s.data(), s.size() + 1));
        Check(newLen != 0 && std::wstring_view(s.c_str()) ==
                                 L"\u0414\u0438\u043d\u0430\u043c\u0438\u043a"
                                 L"\u0438 (DualSense Wireless Controller)",
            "Localized audio friendly name must preserve Unicode prefix");
    }
    {
        std::wstring s = L"DualSense Wireless Controller";
        Check(RewriteDualSenseEdgeProductNameInPlace(std::span<wchar_t>(s.data(), s.size() + 1)) ==
                  0,
            "Standard DualSense product name must be untouched");
    }
    {
        std::wstring s = L"dualsense edge";
        const size_t newLen =
            RewriteDualSenseEdgeProductNameInPlace(std::span<wchar_t>(s.data(), s.size()));
        Check(newLen == 9 && std::wstring_view(s.data(), newLen) == L"dualsense" && s[9] == L'\0',
            "Non-NUL buffer must shrink and zero trailing code units");
    }
    {
        std::wstring s = L"DualSense Edge / dualsense edge";
        const size_t newLen =
            RewriteDualSenseEdgeProductNameInPlace(std::span<wchar_t>(s.data(), s.size() + 1));
        Check(newLen == std::wstring_view(L"DualSense / dualsense").size() &&
                  std::wstring_view(s.c_str()) == L"DualSense / dualsense",
            "Multiple occurrences must all shrink preserving per-occurrence case");
    }
}

void TestFirmwareInfoRewriting() {
    // Real DualSense Edge (0x0DF2) Feature Report 0x20 payload.
    const std::array<uint8_t, 64> rawEdge{
        0x20,
        0x53,
        0x65,
        0x70,
        0x20,
        0x31,
        0x39,
        0x20,
        0x32,
        0x30,
        0x32,
        0x35,
        0x31,
        0x30,
        0x3A,
        0x31,
        0x34,
        0x3A,
        0x33,
        0x30,
        0x03,
        0x00,
        0x44,
        0x00,
        0x16,
        0x02,
        0x00,
        0x01,
        0x8B,
        0x00,
        0x00,
        0x01,
        0x51,
        0xC8,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x17,
        0x02,
        0x00,
        0x00,
        0x14,
        0x00,
        0x00,
        0x00,
        0x0A,
        0x00,
        0x02,
        0x00,
        0x06,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
    };
    std::array<uint8_t, 64> edge = rawEdge;
    Check(RewriteDualSenseEdgeFirmwareInfoInPlace(edge),
        "DualSense Edge Feature 0x20 must rewrite");
    Check(edge[20] == 0x02 && edge[21] == 0x00 && edge[22] == 0x04 && edge[23] == 0x00 &&
              edge[24] == 0x13 && edge[25] == 0x04 && edge[26] == 0x00 && edge[27] == 0x00 &&
              edge[28] == 0x2A && edge[29] == 0x00 && edge[30] == 0x10 && edge[31] == 0x01 &&
              edge[44] == 0x30 && edge[45] == 0x06,
        "DualSense Edge Feature 0x20 must adopt standard DualSense identity fields");
    Check(edge[60] == 0 && edge[61] == 0 && edge[62] == 0 && edge[63] == 0,
        "USB Feature 0x20 must keep zero trailing CRC bytes");

    // Bluetooth Feature Report 0x20 carries IEEE CRC-32 (seed 0xA3) at bytes [60..63].
    // Golden vectors independently computed for rawEdge and its rewritten identity fields.
    constexpr uint32_t kOrigBtCrc = 0xF86F23F9u;
    constexpr uint32_t kExpectedBtCrc = 0x8A836512u;
    std::array<uint8_t, 64> btEdge = rawEdge;
    std::memcpy(btEdge.data() + 60, &kOrigBtCrc, sizeof(kOrigBtCrc));
    Check(RewriteDualSenseEdgeFirmwareInfoInPlace(btEdge),
        "Bluetooth DualSense Edge Feature 0x20 must rewrite");
    uint32_t actualBtCrc = 0;
    std::memcpy(&actualBtCrc, btEdge.data() + 60, sizeof(actualBtCrc));
    Check(actualBtCrc == kExpectedBtCrc, "Bluetooth Feature 0x20 must recompute trailing CRC-32");

    // Standard DualSense (0x0CE6) Feature Report 0x20 must stay untouched.
    std::array<uint8_t, 64> standard{
        0x20,
        0x4A,
        0x75,
        0x6C,
        0x20,
        0x20,
        0x34,
        0x20,
        0x32,
        0x30,
        0x32,
        0x35,
        0x31,
        0x30,
        0x3A,
        0x31,
        0x30,
        0x3A,
        0x33,
        0x32,
        0x02,
        0x00,
        0x04,
        0x00,
        0x13,
        0x04,
        0x00,
        0x00,
        0x2A,
        0x00,
        0x10,
        0x01,
        0xC0,
        0x1A,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x30,
        0x06,
        0x00,
        0x00,
        0x2A,
        0x00,
        0x01,
        0x00,
        0x0A,
        0x00,
        0x02,
        0x00,
        0x06,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
    };
    const auto savedStandard = standard;
    Check(!RewriteDualSenseEdgeFirmwareInfoInPlace(standard) && standard == savedStandard,
        "Standard DualSense Feature 0x20 must stay untouched");

    // Short buffer and non-0x20 report must be rejected.
    Check(!RewriteDualSenseEdgeFirmwareInfoInPlace(std::span<uint8_t>(edge.data(), 45)),
        "Truncated Feature 0x20 must not rewrite");
    std::array<uint8_t, 64> wrongId = edge;
    wrongId[0] = 0x05;
    wrongId[22] = 0x44;
    wrongId[23] = 0x00;
    Check(!RewriteDualSenseEdgeFirmwareInfoInPlace(wrongId),
        "Non-0x20 feature report must not rewrite");
}

void TestOutputReportHelpers() {
    uint16_t outLen = 64;
    Check(RewriteDualSenseEdgeCapsOutputLength(outLen) && outLen == 48,
        "Edge OutputReportByteLength 64 must rewrite to 48");
    Check(!RewriteDualSenseEdgeCapsOutputLength(outLen) && outLen == 48,
        "Standard OutputReportByteLength 48 must remain untouched");
    uint16_t btLen = 78;
    Check(!RewriteDualSenseEdgeCapsOutputLength(btLen) && btLen == 78,
        "Bluetooth OutputReportByteLength 78 must remain untouched");

    uint16_t reportCount = 63;
    Check(RewriteDualSenseEdgeOutputValueCap(0x02, 8, reportCount) && reportCount == 47,
        "Edge Output Report 0x02 value cap must shrink 63 -> 47");
    Check(!RewriteDualSenseEdgeOutputValueCap(0x02, 8, reportCount) && reportCount == 47,
        "Standard Output Report 0x02 value cap 47 must remain untouched");
    uint16_t featCount = 63;
    Check(!RewriteDualSenseEdgeOutputValueCap(0x20, 8, featCount) && featCount == 63,
        "Non-0x02 value cap must remain untouched");

    std::array<uint8_t, 48> src{};
    src[0] = 0x02;
    src[1] = 0x0D;
    src[11] = 0x26;
    src[47] = 0xFF;
    std::array<uint8_t, 64> dst{};
    dst.fill(0xAA);
    Check(PadDualSenseEdgeOutputReport(src, dst), "48-byte report 0x02 must pad to 64 bytes");
    for (size_t i = 0; i < 48; ++i) {
        Check(dst[i] == src[i], "Padded output report must preserve payload bytes");
    }
    for (size_t i = 48; i < 64; ++i) {
        Check(dst[i] == 0x00, "Padded output report must zero trailing reserved bytes");
    }
    src[0] = 0x00;
    Check(!PadDualSenseEdgeOutputReport(src, dst), "Non-0x02 report must not pad");
    Check(!PadDualSenseEdgeOutputReport(std::span<const uint8_t>(src.data(), 47), dst),
        "Short report must not pad");
}

void TestDevicePathMapAndPredicate() {
    Check(!MayBeSpoofedDevicePath(L"C:\\Games\\JediSurvivor\\data.pak"),
        "Regular disk path must fail fast path");
    Check(!MayBeSpoofedDevicePath("D:\\Steam\\steamapps\\file.bin"),
        "Regular ANSI disk path must fail fast path");
    Check(MayBeSpoofedDevicePath(L"\\\\?\\hid#vid_054c&pid_0ce6&mi_03#7&1234#{guid}"),
        "Device path with 054c and 0ce6 must pass fast path");
    Check(MayBeSpoofedDevicePath("\\??\\HID#VID&0002054C_PID&0CE6#inst#{guid}"),
        "NT device path with 054C and 0CE6 must pass fast path");

    DevicePathMap map;
    Check(!map.HasAnyEntries(), "Fresh map must be empty");

    Check(
        map.RecordWide(L"\\\\?\\hid#vid_054c&pid_0ce6#inst", L"\\\\?\\hid#vid_054c&pid_0df2#inst"),
        "Wide path insert must succeed");
    Check(map.HasAnyEntries(), "HasAnyEntries must flip true after wide insert");
    const auto found = map.LookupWide(L"\\\\?\\HID#VID_054C&PID_0CE6#INST");
    Check(found && *found == L"\\\\?\\hid#vid_054c&pid_0df2#inst",
        "Wide path lookup must be case-insensitive");

    Check(map.RecordAnsi("\\\\?\\hid#vid_054c&pid_0ce6#a", "\\\\?\\hid#vid_054c&pid_0df2#a"),
        "ANSI path insert must succeed");
    const auto foundA = map.LookupAnsi("\\\\?\\HID#VID_054C&PID_0CE6#A");
    Check(foundA && *foundA == "\\\\?\\hid#vid_054c&pid_0df2#a",
        "ANSI path lookup must be case-insensitive");
    Check(map.LookupWide(L"\\\\?\\HID#VID_054C&PID_0CE6#A") == L"\\\\?\\hid#vid_054c&pid_0df2#a",
        "Wide lookup must fall back to ASCII ANSI entry");
    Check(map.LookupAnsi("\\\\?\\HID#VID_054C&PID_0CE6#INST") ==
              "\\\\?\\hid#vid_054c&pid_0df2#inst",
        "ANSI lookup must fall back to ASCII wide entry");
    Check(!map.LookupWide(L"\\\\?\\hid#vid_054c&pid_0ce6#\u0414"),
        "Non-ASCII lookup must safely miss cross-encoding fallback");

    for (size_t i = 1; i < DevicePathMap::kMaxEntriesPerEncoding; ++i) {
        Check(map.RecordWide(L"\\\\?\\hid#vid_054c&pid_0ce6#" + std::to_wstring(i),
                  L"\\\\?\\hid#vid_054c&pid_0df2#" + std::to_wstring(i)),
            "Filling map up to cap must succeed");
    }
    Check(!map.RecordWide(L"\\\\?\\hid#vid_054c&pid_0ce6#overflow",
              L"\\\\?\\hid#vid_054c&pid_0df2#overflow"),
        "Map must refuse new entries past cap");
    // Updating an existing key still succeeds even when full.
    Check(map.RecordWide(L"\\\\?\\hid#vid_054c&pid_0ce6#inst", L"\\\\?\\hid#vid_054c&pid_0df2#new"),
        "Updating existing entry at cap must succeed");
    Check(map.LookupWide(L"\\\\?\\hid#vid_054c&pid_0ce6#inst") ==
              L"\\\\?\\hid#vid_054c&pid_0df2#new",
        "Updated entry must return latest real path");

    map.Clear();
    Check(!map.HasAnyEntries(), "Clear must reset fast-path flag");
    Check(!map.LookupWide(L"\\\\?\\hid#vid_054c&pid_0ce6#inst"), "Lookup after Clear must miss");
    Check(map.RecordAnsi("\\\\?\\hid#vid_054c&pid_0ce6#b", "\\\\?\\hid#vid_054c&pid_0df2#b") &&
              map.HasAnyEntries(),
        "HasAnyEntries must flip true after ANSI insert");
    map.Clear();
    Check(!map.HasAnyEntries(), "Clear must reset fast-path flag after ANSI insert");
}

void TestApiDetourMultiArgAndDrain() {
    g_multiArgCalls = 0;
    const uintptr_t targetAddr = SkipDebugJumpThunk(reinterpret_cast<uintptr_t>(&MultiArgTarget));
    const uintptr_t hookAddr = reinterpret_cast<uintptr_t>(&MultiArgHook);

    Check(MultiArgTarget(1, 2, 3, 4, 5, 6) == 28, "Baseline 6-arg target must return 28");

    auto installed = g_multiArgDetour.Install(targetAddr, hookAddr, "Test.MultiArg");
    Check(installed.has_value() && g_multiArgDetour.IsInstalled(), "ApiDetour must install");
    Check(MultiArgTarget(1, 2, 3, 4, 5, 6) == 1028 && g_multiArgCalls == 1,
        "ApiDetour must forward all 6 arguments and return modified result");

    // Verify admission close + wait-for-idle drain while a call is in flight.
    SetBlockState(true);
    std::thread inflight([] { (void)MultiArgTarget(1, 2, 3, 4, 5, 6); });
    WaitForBlockedEntry();
    g_multiArgDetour.CloseAdmissionForTests();
    std::promise<void> idleDone;
    auto idleFuture = idleDone.get_future();
    std::thread waiter([&] {
        g_multiArgDetour.WaitForIdleForTests();
        idleDone.set_value();
    });
    Check(idleFuture.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout,
        "WaitForIdle must block until admitted ApiDetour call exits");
    Check(MultiArgTarget(1, 2, 3, 4, 5, 6) == 28 && g_multiArgCalls == 2,
        "Closed ApiDetour must bypass straight to Original without entering hook logic");
    ReleaseBlockedCall();
    inflight.join();
    waiter.join();
    Check(idleFuture.wait_for(std::chrono::seconds(2)) == std::future_status::ready &&
              g_multiArgDetour.ActiveCountForTests() == 0,
        "ApiDetour must drain cleanly to zero active calls");
    SetBlockState(false);

    Check(g_multiArgDetour.Uninstall().has_value() && !g_multiArgDetour.IsInstalled(),
        "ApiDetour uninstall must succeed");
    Check(MultiArgTarget(1, 2, 3, 4, 5, 6) == 28,
        "Uninstalled target must restore baseline result");
    Check(g_multiArgDetour.Uninstall().has_value(), "Repeated uninstall must be idempotent");

    // Reinstalling the same site reuses its retained trampoline.
    Check(g_multiArgDetour.Install(targetAddr, hookAddr, "Test.MultiArg").has_value(),
        "Reinstall on same site must succeed");
    Check(MultiArgTarget(1, 2, 3, 4, 5, 6) == 1028, "Reinstalled ApiDetour must intercept again");
    Check(g_multiArgDetour.Uninstall().has_value(), "Second uninstall must succeed");

    // Bounded Uninstall timeout must return an error without blocking forever,
    // reject reinstall while draining, and succeed once the blocked call exits.
    Check(g_multiArgDetour.Install(targetAddr, hookAddr, "Test.MultiArg").has_value(),
        "Timeout-drain reinstall must succeed");
    SetBlockState(true);
    std::thread timeoutInflight([] { (void)MultiArgTarget(1, 2, 3, 4, 5, 6); });
    WaitForBlockedEntry();
    auto timedOut = g_multiArgDetour.Uninstall(30);
    Check(!timedOut && timedOut.error().message.find("Timed out") != std::string::npos,
        "Bounded Uninstall must time out while a detour call is blocked");
    auto whileDraining = g_multiArgDetour.Install(targetAddr, hookAddr, "Test.MultiArg");
    Check(!whileDraining && whileDraining.error().code == jst::core::HookErrorCode::InvalidState,
        "Reinstall must fail closed while previous calls are still draining");
    ReleaseBlockedCall();
    timeoutInflight.join();
    Check(g_multiArgDetour.Uninstall(2000).has_value() && !g_multiArgDetour.IsInstalled(),
        "Retrying Uninstall after drain must clear pending drain cleanly");
    SetBlockState(false);

    // Retargeting a retained ApiDetour or changing its detour must fail closed.
    const uintptr_t otherTarget = reinterpret_cast<uintptr_t>(&IndirectStubCallee);
    auto retarget = g_multiArgDetour.Install(otherTarget, hookAddr, "Test.Retarget");
    Check(!retarget && retarget.error().code == jst::core::HookErrorCode::InvalidState,
        "Retargeting retained ApiDetour must fail closed");
    auto changedDetour = g_multiArgDetour.Install(targetAddr,
        reinterpret_cast<uintptr_t>(kIndirectHook),
        "Test.ChangedDetour");
    Check(!changedDetour && changedDetour.error().code == jst::core::HookErrorCode::InvalidState,
        "Changing detour on retained ApiDetour must fail closed");
}

void TestApiDetourPrologueValidation() {
    // Relative call at offset 0 must fail closed without touching bytes.
    jst::core::ApiDetour relDetour;
    const auto origFirstByte = ReadCodeByte(kRelCallTarget.data());
    auto relRes = relDetour.Install(reinterpret_cast<uintptr_t>(kRelCallTarget.data()),
        reinterpret_cast<uintptr_t>(kIndirectHook),
        "Test.RelCall");
    Check(!relRes &&
              relRes.error().code == jst::core::HookErrorCode::UnsupportedRelativeControlFlow &&
              ReadCodeByte(kRelCallTarget.data()) == origFirstByte,
        "Relative call prologue must fail closed untouched");

    // Self-referencing E9 rel32 must fail closed without patching.
    {
        WriteCodePatch(kSelfJmpTarget, [](auto& code) {
            code.fill(std::byte{0xCC});
            code[0] = std::byte{0xE9};
            const int32_t selfDisp = -5;
            std::memcpy(code.data() + 1, &selfDisp, sizeof(selfDisp));
        });
        const auto savedSelf = kSelfJmpTarget;

        jst::core::ApiDetour selfDetour;
        auto selfRes = selfDetour.Install(reinterpret_cast<uintptr_t>(kSelfJmpTarget.data()),
            reinterpret_cast<uintptr_t>(kIndirectHook),
            "Test.SelfJmp");
        Check(!selfRes &&
                  selfRes.error().code ==
                      jst::core::HookErrorCode::UnsupportedRelativeControlFlow &&
                  CodeEquals(kSelfJmpTarget, savedSelf),
            "Self-referencing E9 rel32 must fail closed untouched");
    }

    // EB short jump targeting non-E9 code must fail closed without patching.
    {
        WriteCodePatch(kShortNonE9Target, [](auto& code) {
            code.fill(std::byte{0x90});
            code[5] = std::byte{0xEB};
            code[6] = std::byte{0xF9}; // jumps to +0 (NOP, not E9)
        });
        const auto savedShort = kShortNonE9Target;

        jst::core::ApiDetour shortDetour;
        auto shortRes =
            shortDetour.Install(reinterpret_cast<uintptr_t>(kShortNonE9Target.data() + 5),
                reinterpret_cast<uintptr_t>(kIndirectHook),
                "Test.ShortNonE9");
        Check(!shortRes &&
                  shortRes.error().code ==
                      jst::core::HookErrorCode::UnsupportedRelativeControlFlow &&
                  CodeEquals(kShortNonE9Target, savedShort),
            "EB short jump to non-E9 bytes must fail closed untouched");
    }

    // Overlapping EB short jump (`EB FB` jumping to target - 3) must fail closed
    // without touching the entry bytes or overlapping E9.
    {
        WriteCodePatch(kOverlapHotpatchTarget, [](auto& code) {
            code.fill(std::byte{0x90});
            code[2] = std::byte{0xE9};
            code[5] = std::byte{0xEB};
            code[6] = std::byte{0xFB}; // jumps to +2 (overlaps +5..+6)
        });
        const auto savedOverlap = kOverlapHotpatchTarget;

        jst::core::ApiDetour overlapDetour;
        auto overlapRes =
            overlapDetour.Install(reinterpret_cast<uintptr_t>(kOverlapHotpatchTarget.data() + 5),
                reinterpret_cast<uintptr_t>(kIndirectHook),
                "Test.OverlapHotpatch");
        Check(!overlapRes &&
                  overlapRes.error().code ==
                      jst::core::HookErrorCode::UnsupportedRelativeControlFlow &&
                  CodeEquals(kOverlapHotpatchTarget, savedOverlap),
            "Overlapping EB short jump must fail closed untouched");
    }

    // Changing a non-E9 prologue between Uninstall and reinstall must refuse
    // reusing the stale retained trampoline.
    {
        WriteCodePatch(kModifiedPrologueTarget, [](auto& code) {
            code.fill(std::byte{0x90});
            code[15] = std::byte{0xC3};
        });

        jst::core::ApiDetour modifiedDetour;
        Check(modifiedDetour
                  .Install(reinterpret_cast<uintptr_t>(kModifiedPrologueTarget.data()),
                      reinterpret_cast<uintptr_t>(kIndirectHook),
                      "Test.ModifiedPrologue")
                  .has_value(),
            "Initial install on synthetic NOP prologue must succeed");
        Check(modifiedDetour.Uninstall().has_value(),
            "Uninstall on synthetic NOP prologue must succeed");

        // Replace first 5 NOPs with `mov eax, 1` (B8 01 00 00 00).
        WriteCodePatch(kModifiedPrologueTarget, [](auto& code) {
            code[0] = std::byte{0xB8};
            code[1] = std::byte{0x01};
            code[2] = std::byte{0x00};
            code[3] = std::byte{0x00};
            code[4] = std::byte{0x00};
        });

        auto stalePrologue =
            modifiedDetour.Install(reinterpret_cast<uintptr_t>(kModifiedPrologueTarget.data()),
                reinterpret_cast<uintptr_t>(kIndirectHook),
                "Test.ModifiedPrologueChanged");
        Check(!stalePrologue &&
                  stalePrologue.error().code == jst::core::HookErrorCode::InvalidState,
            "Retained trampoline must refuse reinstall when non-E9 prologue bytes changed");
    }
}

void TestApiDetourChainingAndHotpatch() {
    // RIP-relative indirect jump stub (like user32.dll!GetRawInputDeviceInfoW).
    PrepareIndirectStub();
    const auto stubFn = ResolveExecutableFn<IndirectFn>(kIndirectStubTarget.data());
    Check(stubFn(5) == 15, "Baseline indirect jump stub must return 15");
    Check(g_indirectDetour
              .Install(reinterpret_cast<uintptr_t>(kIndirectStubTarget.data()),
                  reinterpret_cast<uintptr_t>(kIndirectHook),
                  "Test.IndirectStub")
              .has_value(),
        "ApiDetour must relocate RIP-relative indirect jump stub");
    Check(stubFn(5) == 25, "Hooked indirect jump stub must return 25");
    Check(g_indirectDetour.Uninstall().has_value(), "Indirect jump stub uninstall must succeed");
    Check(stubFn(5) == 15, "Restored indirect jump stub must return 15");

    // Pre-existing E9 rel32 hook (e.g., Steam Overlay's gameoverlayrenderer64.dll)
    // must chain cleanly and restore exact original bytes on uninstall.
    {
        const uintptr_t dest = SkipDebugJumpThunk(reinterpret_cast<uintptr_t>(&IndirectStubCallee));
        WriteCodePatch(kChainedJmpTarget, [&](auto& code) {
            code.fill(std::byte{0xCC});
            WriteRel32Jump(code.data(), dest);
        });
        const auto savedJmp = kChainedJmpTarget;

        const auto chainedFn = ResolveExecutableFn<IndirectFn>(kChainedJmpTarget.data());
        Check(chainedFn(4) == 12, "Baseline chained E9 stub must return 12");
        auto installedChain =
            g_chainedJmpDetour.Install(reinterpret_cast<uintptr_t>(kChainedJmpTarget.data()),
                reinterpret_cast<uintptr_t>(kChainedJmpHook),
                "Test.ChainedJmp");
        Check(installedChain.has_value(), "ApiDetour must chain over existing E9 rel32");
        Check(chainedFn(4) == 32, "Chained E9 detour must invoke original target and add 20");
        Check(g_chainedJmpDetour.Uninstall().has_value(), "Chained E9 uninstall must succeed");
        Check(CodeEquals(kChainedJmpTarget, savedJmp) && chainedFn(4) == 12,
            "Chained E9 uninstall must restore exact original E9 bytes");

        // Changing the underlying E9 destination must prevent reusing the stale trampoline.
        const uintptr_t otherDest =
            SkipDebugJumpThunk(reinterpret_cast<uintptr_t>(&MultiArgTarget));
        WriteCodePatch(kChainedJmpTarget,
            [&](auto& code) { WriteRel32Jump(code.data(), otherDest); });

        auto staleChain =
            g_chainedJmpDetour.Install(reinterpret_cast<uintptr_t>(kChainedJmpTarget.data()),
                reinterpret_cast<uintptr_t>(kChainedJmpHook),
                "Test.ChainedJmpChanged");
        Check(!staleChain && staleChain.error().code == jst::core::HookErrorCode::InvalidState,
            "Retained trampoline must refuse reinstall when chained E9 target changed");
    }

    // Hotpatchable entry (`EB F9` at +5 jumping to `E9 rel32` at +0) must patch
    // the E9 slack slot without modifying bytes past +5.
    {
        const uintptr_t dest = SkipDebugJumpThunk(reinterpret_cast<uintptr_t>(&IndirectStubCallee));
        WriteCodePatch(kHotpatchTarget, [&](auto& code) {
            code.fill(std::byte{0xCC});
            WriteRel32Jump(code.data(), dest);
            code[5] = std::byte{0xEB};
            code[6] = std::byte{0xF9};
        });
        const auto savedHotpatch = kHotpatchTarget;

        const auto hotpatchFn = ResolveExecutableFn<IndirectFn>(kHotpatchTarget.data() + 5);
        Check(hotpatchFn(4) == 12, "Baseline hotpatch stub must return 12");
        auto installedHot =
            g_hotpatchDetour.Install(reinterpret_cast<uintptr_t>(kHotpatchTarget.data() + 5),
                reinterpret_cast<uintptr_t>(kHotpatchHook),
                "Test.Hotpatch");
        Check(installedHot.has_value(), "ApiDetour must chain hotpatch EB F9 -> E9 rel32");
        Check(ReadCodeByte(kHotpatchTarget.data() + 5) == std::byte{0xEB} &&
                  ReadCodeByte(kHotpatchTarget.data() + 6) == std::byte{0xF9},
            "Hotpatch chaining must leave EB F9 entry untouched");
        Check(hotpatchFn(4) == 42, "Hotpatch chained detour must return 42");
        Check(g_hotpatchDetour.Uninstall().has_value(), "Hotpatch uninstall must succeed");
        Check(CodeEquals(kHotpatchTarget, savedHotpatch) && hotpatchFn(4) == 12,
            "Hotpatch uninstall must restore exact original bytes");
    }
}

void TestHandleTrackingAndCloseHandleStress() {
    // Full hook installation must enable handle, preparsed, and output-cap gates.
    Check(jst::tweaks::DualSenseEdgeFix::CanTrackHandlesForTests() &&
              jst::tweaks::DualSenseEdgeFix::CanTrackPreparsedForTests() &&
              jst::tweaks::DualSenseEdgeFix::CanSpoofOutputCapsForTests(),
        "All tracking and output-cap gates must be enabled when all hooks install");

    // Non-Edge 48-byte WriteFile with an unreadable pointer must fail cleanly
    // via Win32 instead of dereferencing buffer[0] inside the hook.
    DWORD written = 0;
    SetLastError(ERROR_SUCCESS);
    const BOOL writeOk = WriteFile(INVALID_HANDLE_VALUE,
        reinterpret_cast<LPCVOID>(uintptr_t{0x10}),
        kDualSenseUsbOutputReportLength,
        &written,
        nullptr);
    Check(!writeOk && GetLastError() == ERROR_INVALID_HANDLE,
        "Hooked WriteFile must not dereference buffer[0] for untracked handles");

    // Real CloseHandle must untrack tracked handles.
    HANDLE eventHandle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    Check(eventHandle != nullptr, "CreateEventW must succeed for handle tracking test");
    if (eventHandle) {
        jst::tweaks::DualSenseEdgeFix::TrackEdgeHandleForTests(eventHandle);
        Check(jst::tweaks::DualSenseEdgeFix::IsTrackedEdgeHandleForTests(eventHandle),
            "Tracked handle must be visible before CloseHandle");
        CloseHandle(eventHandle);
        Check(!jst::tweaks::DualSenseEdgeFix::IsTrackedEdgeHandleForTests(eventHandle),
            "CloseHandle hook must untrack closed handle");
    }

    // AtomicHandleSet duplicate suppression, capacity saturation, and CAS Clear.
    jst::tweaks::DualSenseEdgeFix::ClearTrackedHandlesForTests();
    Check(jst::tweaks::DualSenseEdgeFix::TrackedHandleCountForTests() == 0,
        "Handle set must be empty after Clear");
    HANDLE dup = reinterpret_cast<HANDLE>(uintptr_t{0x20000});
    jst::tweaks::DualSenseEdgeFix::TrackEdgeHandleForTests(dup);
    jst::tweaks::DualSenseEdgeFix::TrackEdgeHandleForTests(dup);
    Check(jst::tweaks::DualSenseEdgeFix::TrackedHandleCountForTests() == 1,
        "Duplicate handle insert must not increment count");
    for (size_t i = 1; i < 80; ++i) {
        jst::tweaks::DualSenseEdgeFix::TrackEdgeHandleForTests(
            reinterpret_cast<HANDLE>(uintptr_t{0x20000} + i * 4));
    }
    Check(jst::tweaks::DualSenseEdgeFix::TrackedHandleCountForTests() == 64,
        "Handle set must cap at 64 entries");
    jst::tweaks::DualSenseEdgeFix::ClearTrackedHandlesForTests();
    Check(jst::tweaks::DualSenseEdgeFix::TrackedHandleCountForTests() == 0 &&
              !jst::tweaks::DualSenseEdgeFix::IsTrackedEdgeHandleForTests(dup),
        "CAS Clear must empty handle set and zero count");

    // Stress ThreadSuspender + CloseHandle concurrently with handle tracking
    // to prove lock-free handle tracking never deadlocks.
    std::atomic<bool> stopStress{false};
    HANDLE stressDummy = reinterpret_cast<HANDLE>(uintptr_t{0x12340});
    std::thread stressWorker([&] {
        while (!stopStress.load(std::memory_order_acquire)) {
            jst::tweaks::DualSenseEdgeFix::TrackEdgeHandleForTests(stressDummy);
            (void)jst::tweaks::DualSenseEdgeFix::IsTrackedEdgeHandleForTests(stressDummy);
            jst::tweaks::DualSenseEdgeFix::UntrackEdgeHandleForTests(stressDummy);
        }
    });
    for (int i = 0; i < 16; ++i) {
        jst::core::ThreadSuspender suspender;
        HANDLE evt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (evt) {
            CloseHandle(evt);
        }
    }
    stopStress.store(true, std::memory_order_release);
    stressWorker.join();
}

void TestWriteFilePadding() {
    struct TempFileGuard final {
        std::wstring path;
        HANDLE handle = INVALID_HANDLE_VALUE;

        TempFileGuard() = default;
        TempFileGuard(const TempFileGuard&) = delete;
        TempFileGuard& operator=(const TempFileGuard&) = delete;

        TempFileGuard(TempFileGuard&& other) noexcept
            : path(std::move(other.path)),
              handle(std::exchange(other.handle, INVALID_HANDLE_VALUE)) {}

        TempFileGuard& operator=(TempFileGuard&& other) noexcept {
            if (this != &other) {
                Close();
                if (!path.empty()) {
                    DeleteFileW(path.c_str());
                }
                path = std::move(other.path);
                handle = std::exchange(other.handle, INVALID_HANDLE_VALUE);
            }
            return *this;
        }

        void Close() noexcept {
            if (handle != INVALID_HANDLE_VALUE) {
                CloseHandle(handle);
                handle = INVALID_HANDLE_VALUE;
            }
        }

        ~TempFileGuard() noexcept {
            Close();
            if (!path.empty()) {
                DeleteFileW(path.c_str());
            }
        }
    };

    wchar_t tempDir[MAX_PATH]{};
    const DWORD dirLen = GetTempPathW(MAX_PATH, tempDir);
    Check(dirLen > 0 && dirLen < MAX_PATH, "GetTempPathW must succeed");

    const auto makeTempPath = [&](std::wstring_view tag) {
        return std::format(L"{}jst_dse_test_{}_{}_{}.bin",
            tempDir,
            GetCurrentProcessId(),
            GetTickCount64(),
            tag);
    };

    const auto readAllBytes = [](const std::wstring& path) {
        std::vector<uint8_t> data;
        HANDLE reader = CreateFileW(path.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (reader == INVALID_HANDLE_VALUE) {
            return data;
        }
        LARGE_INTEGER size{};
        if (GetFileSizeEx(reader, &size) && size.QuadPart > 0 && size.QuadPart <= 1024) {
            data.resize(static_cast<size_t>(size.QuadPart));
            DWORD read = 0;
            if (!ReadFile(reader, data.data(), static_cast<DWORD>(data.size()), &read, nullptr)) {
                data.clear();
            } else {
                data.resize(read);
            }
        }
        CloseHandle(reader);
        return data;
    };

    const auto openTrackedTempFile = [&](std::wstring_view tag, DWORD flags) {
        TempFileGuard file;
        file.path = makeTempPath(tag);
        file.handle = CreateFileW(file.path.c_str(),
            GENERIC_WRITE,
            FILE_SHARE_READ,
            nullptr,
            CREATE_ALWAYS,
            flags,
            nullptr);
        if (file.handle != INVALID_HANDLE_VALUE) {
            jst::tweaks::DualSenseEdgeFix::TrackEdgeHandleForTests(file.handle);
        }
        return file;
    };

    std::array<uint8_t, kDualSenseUsbOutputReportLength> report02{};
    report02[0] = kDualSenseOutputReportId;
    report02[1] = 0x0D;
    report02[11] = 0x26;
    report02[47] = 0xEE;

    // Sync WriteFile on tracked handle with report 0x02 pads to 64 and clamps to 48.
    {
        TempFileGuard syncFile = openTrackedTempFile(L"sync02", FILE_ATTRIBUTE_NORMAL);
        Check(syncFile.handle != INVALID_HANDLE_VALUE, "Temp sync file must open");
        if (syncFile.handle != INVALID_HANDLE_VALUE) {
            DWORD bytesWritten = 0;
            const BOOL ok = WriteFile(syncFile.handle,
                report02.data(),
                static_cast<DWORD>(report02.size()),
                &bytesWritten,
                nullptr);
            syncFile.Close();
            Check(ok && bytesWritten == kDualSenseUsbOutputReportLength,
                "Tracked sync WriteFile(0x02) must succeed and report 48 bytes");
            Check(MatchesPaddedReport(readAllBytes(syncFile.path), report02),
                "Padded sync WriteFile(0x02) must write 48 payload bytes + 16 zeros");
        }
    }

    // Overlapped WriteFile on tracked handle pads to 64 bytes cleanly.
    {
        TempFileGuard ovFile = openTrackedTempFile(L"ov02", FILE_FLAG_OVERLAPPED);
        if (ovFile.handle != INVALID_HANDLE_VALUE) {
            HANDLE evt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            Check(evt != nullptr, "CreateEventW must succeed for overlapped WriteFile test");
            if (evt) {
                OVERLAPPED ov{};
                ov.hEvent = evt;
                DWORD syncWritten = 0;
                const BOOL ok = WriteFile(ovFile.handle,
                    report02.data(),
                    static_cast<DWORD>(report02.size()),
                    &syncWritten,
                    &ov);
                const DWORD ovErr = GetLastError();
                Check(ok || ovErr == ERROR_IO_PENDING,
                    "Tracked overlapped WriteFile(0x02) must succeed or pend");
                if (ok && syncWritten != 0) {
                    Check(syncWritten == kDualSenseUsbOutputReportLength,
                        "Synchronous overlapped WriteFile(0x02) count must clamp to 48");
                }
                if (!ok && ovErr == ERROR_IO_PENDING) {
                    DWORD transferred = 0;
                    Check(GetOverlappedResult(ovFile.handle, &ov, &transferred, TRUE) != FALSE,
                        "Overlapped WriteFile(0x02) must complete cleanly");
                }
                CloseHandle(evt);
                ovFile.Close();
                Check(MatchesPaddedReport(readAllBytes(ovFile.path), report02),
                    "Padded overlapped WriteFile(0x02) must write 48 payload bytes + 16 zeros");
            }
        }
    }

    // Sync WriteFile on tracked handle with non-0x02 48-byte buffer must stay 48 bytes.
    {
        TempFileGuard rawFile = openTrackedTempFile(L"syncRaw", FILE_ATTRIBUTE_NORMAL);
        if (rawFile.handle != INVALID_HANDLE_VALUE) {
            auto nonReport = report02;
            nonReport[0] = 0x05;
            DWORD bytesWritten = 0;
            const BOOL ok = WriteFile(rawFile.handle,
                nonReport.data(),
                static_cast<DWORD>(nonReport.size()),
                &bytesWritten,
                nullptr);
            rawFile.Close();
            Check(ok && bytesWritten == kDualSenseUsbOutputReportLength &&
                      readAllBytes(rawFile.path).size() == kDualSenseUsbOutputReportLength,
                "Non-0x02 WriteFile on tracked handle must not pad");
        }
    }

    // WriteFileEx on tracked handle pads to 64 and invokes completion clamped to 48.
    {
        WriteExCapture::fired.store(false, std::memory_order_release);
        WriteExCapture::error.store(0xFFFFFFFFu, std::memory_order_release);
        WriteExCapture::bytes.store(0, std::memory_order_release);

        TempFileGuard asyncFile = openTrackedTempFile(L"async02", FILE_FLAG_OVERLAPPED);
        if (asyncFile.handle != INVALID_HANDLE_VALUE) {
            OVERLAPPED ov{};
            const BOOL ok = WriteFileEx(asyncFile.handle,
                report02.data(),
                static_cast<DWORD>(report02.size()),
                &ov,
                &WriteExCapture::OnComplete);
            Check(ok, "Tracked WriteFileEx(0x02) must succeed");
            const ULONGLONG waitDeadline = GetTickCount64() + 2000;
            while (ok && !WriteExCapture::fired.load(std::memory_order_acquire) &&
                   GetTickCount64() < waitDeadline) {
                SleepEx(100, TRUE);
            }
            asyncFile.Close();
            Check(WriteExCapture::fired.load(std::memory_order_acquire) &&
                      WriteExCapture::error.load(std::memory_order_relaxed) == 0 &&
                      WriteExCapture::bytes.load(std::memory_order_relaxed) ==
                          kDualSenseUsbOutputReportLength,
                "WriteFileEx completion must fire with error 0 and bytes clamped to 48");
            Check(MatchesPaddedReport(readAllBytes(asyncFile.path), report02),
                "Tracked WriteFileEx(0x02) must write 48 payload bytes + 16 zeros");
        }
    }
}

// Runs config/control checks and, while live system-DLL hooks are active,
// exercises handle tracking and WriteFile/WriteFileEx padding.
void TestConfigControlsAndLiveHooks() {
    jst::core::Config config;
    jst::tweaks::DualSenseEdgeFix tweak;
    Check(!tweak.IsEnabledByDefault(), "DualSenseEdgeFix must be opt-in by default");
    Check(tweak.ActivationMode() == jst::tweaks::TweakActivationMode::LaunchGated,
        "DualSenseEdgeFix must be launch-gated");

    auto configured = tweak.Configure(config);
    Check(configured && !configured->enabled, "Unset config must leave DualSenseEdgeFix disabled");
    auto status = tweak.RuntimeStatus();
    Check(status && status->state == jst::tweaks::TweakRuntimeState::Inactive,
        "Disabled DualSenseEdgeFix must report Inactive");

    auto controls = tweak.GetRuntimeControls();
    Check(controls.size() == 1, "DualSenseEdgeFix must expose one Load on launch control");
    if (auto* checkbox = std::get_if<jst::tweaks::CheckboxControl>(&controls.front())) {
        Check(!checkbox->current && !checkbox->defaultValue, "Checkbox default must be false");
        checkbox->current = true;
        const auto edit = checkbox->apply(checkbox->current);
        Check(edit.ShouldPersist(), "Toggling Load on launch must persist");
        jst::tweaks::PersistControl(controls.front(), config);
        Check(config.GetBool("DualSenseEdgeFix", "Enabled", false),
            "Persisted config must enable DualSenseEdgeFix");
    } else {
        Check(false, "Expected CheckboxControl for DualSenseEdgeFix");
    }

    Check(tweak.ResetRuntimeControls(config) == jst::tweaks::RuntimeControlResetResult::Changed &&
              !config.GetBool("DualSenseEdgeFix", "Enabled", true),
        "ResetRuntimeControls must restore default false");
    Check(tweak.ResetRuntimeControls(config) == jst::tweaks::RuntimeControlResetResult::Unchanged,
        "Second ResetRuntimeControls must be Unchanged");

    // Verify real system-DLL export hook installation and clean teardown.
    config.SetBool("DualSenseEdgeFix", "Enabled", true);
    auto enabledCfg = tweak.Configure(config);
    Check(enabledCfg && enabledCfg->enabled, "Enabled config must activate DualSenseEdgeFix");
    jst::core::HookEngine dummyHooks;
    auto prepared = tweak.Prepare(dummyHooks);
    Check(prepared.has_value(),
        prepared ? "DualSenseEdgeFix::Prepare must install system API hooks"
                 : "DualSenseEdgeFix::Prepare failed: " + prepared.error());
    if (!prepared) {
        return;
    }

    const auto activeStatus = tweak.RuntimeStatus();
    Check(activeStatus && activeStatus->state == jst::tweaks::TweakRuntimeState::Applied &&
              activeStatus->message.find("API hooks active") != std::string::npos,
        "Active DualSenseEdgeFix must report installed hook count");

    // Exercise CreateFileW fast path while hooked and ensure Win32 error semantics hold.
    SetLastError(ERROR_SUCCESS);
    const HANDLE h = CreateFileW(L"Z:\\__jst_nonexistent_test_file__.bin",
        GENERIC_READ,
        FILE_SHARE_READ,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    const DWORD err = GetLastError();
    Check(h == INVALID_HANDLE_VALUE && (err == ERROR_PATH_NOT_FOUND || err == ERROR_FILE_NOT_FOUND),
        "Hooked CreateFileW must preserve Win32 error codes on regular paths");

    TestHandleTrackingAndCloseHandleStress();
    TestWriteFilePadding();

    HANDLE shutdownSentinel = reinterpret_cast<HANDLE>(uintptr_t{0x24680});
    jst::tweaks::DualSenseEdgeFix::TrackEdgeHandleForTests(shutdownSentinel);
    Check(jst::tweaks::DualSenseEdgeFix::IsTrackedEdgeHandleForTests(shutdownSentinel),
        "Sentinel handle must be tracked before Shutdown");

    tweak.Shutdown();
    Check(!jst::tweaks::DualSenseEdgeFix::CanTrackHandlesForTests() &&
              !jst::tweaks::DualSenseEdgeFix::CanTrackPreparsedForTests() &&
              !jst::tweaks::DualSenseEdgeFix::CanSpoofOutputCapsForTests() &&
              !jst::tweaks::DualSenseEdgeFix::IsTrackedEdgeHandleForTests(shutdownSentinel),
        "Shutdown must clear all safety gates and tracked handles");
    const auto afterShutdown = tweak.RuntimeStatus();
    Check(afterShutdown && afterShutdown->state == jst::tweaks::TweakRuntimeState::Inactive,
        "Shutdown must deactivate DualSenseEdgeFix");
}

void TestTryAllocateNearEdges() {
    const uintptr_t selfAddr = SkipDebugJumpThunk(reinterpret_cast<uintptr_t>(&MultiArgTarget));
    Check(jst::core::detail::TryAllocateNear(selfAddr, 0) == nullptr,
        "TryAllocateNear must reject zero size");
    Check(jst::core::detail::TryAllocateNear(0, 4096) == nullptr,
        "TryAllocateNear must reject origin below minimum user address");
    Check(jst::core::detail::TryAllocateNear(std::numeric_limits<uintptr_t>::max(), 4096) ==
              nullptr,
        "TryAllocateNear must reject origin above maximum user address");

    void* page = jst::core::detail::TryAllocateNear(selfAddr, 4096);
    Check(page != nullptr, "TryAllocateNear must allocate a page near executable code");
    if (page) {
        const uintptr_t addr = reinterpret_cast<uintptr_t>(page);
        const int64_t diffStart = static_cast<int64_t>(addr) - static_cast<int64_t>(selfAddr);
        const int64_t diffEnd = static_cast<int64_t>(addr) - static_cast<int64_t>(selfAddr + 5);
        Check(diffStart >= std::numeric_limits<int32_t>::min() &&
                  diffStart <= std::numeric_limits<int32_t>::max() &&
                  diffEnd >= std::numeric_limits<int32_t>::min() &&
                  diffEnd <= std::numeric_limits<int32_t>::max(),
            "TryAllocateNear result must lie within signed rel32 range of origin and origin+5");
        VirtualFree(page, 0, MEM_RELEASE);
    }
}

} // namespace

void TestDualSenseEdge() {
    TestIdPredicates();
    TestPidRewriting();
    TestMultiSzRewriting();
    TestProductNameRewriting();
    TestFirmwareInfoRewriting();
    TestOutputReportHelpers();
    TestDevicePathMapAndPredicate();
    TestTryAllocateNearEdges();
    TestApiDetourMultiArgAndDrain();
    TestApiDetourPrologueValidation();
    TestApiDetourChainingAndHotpatch();
    TestConfigControlsAndLiveHooks();
}
