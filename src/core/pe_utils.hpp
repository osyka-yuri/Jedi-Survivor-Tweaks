#pragma once

#include "pe_types.hpp"

#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <windows.h>

#if defined(__SANITIZE_ADDRESS__)
#    define JST_HAS_ASAN 1
#elif defined(__has_feature)
#    if __has_feature(address_sanitizer)
#        define JST_HAS_ASAN 1
#    else
#        define JST_HAS_ASAN 0
#    endif
#else
#    define JST_HAS_ASAN 0
#endif

#if JST_HAS_ASAN
#    if defined(__clang__)
#        define JST_NO_SANITIZE_ADDRESS __attribute__((noinline, no_sanitize("address")))
#    elif defined(_MSC_VER)
#        define JST_NO_SANITIZE_ADDRESS __declspec(noinline) __declspec(no_sanitize_address)
#    else
#        define JST_NO_SANITIZE_ADDRESS
#    endif
#else
#    define JST_NO_SANITIZE_ADDRESS
#endif

namespace jst::core::utils {

struct ModuleSection {
    uint8_t* base = nullptr;
    size_t size = 0;
};

// Validates if an address points to committed, readable memory.
[[nodiscard]] bool IsValidPointer(uintptr_t addr);

// Validates if an address is within executable memory.
[[nodiscard]] bool IsExecutablePointer(uintptr_t addr);

// Retrieves information about a specific section (e.g., ".text", ".rdata") within the game module.
[[nodiscard]] std::optional<ModuleSection> GetModuleSection(const ModuleInfo& modInfo,
    const char* sectionName);

// Helper functions for safe memory reads
[[nodiscard]] int32_t SafeReadInt32(uintptr_t addr);
[[nodiscard]] float SafeReadFloat(uintptr_t addr);
[[nodiscard]] uintptr_t SafeReadPointer(uintptr_t addr);

template <typename T>
requires(std::is_trivially_copyable_v<T>)
[[nodiscard]] inline T ReadUnaligned(const uint8_t* ptr) noexcept {
    std::array<uint8_t, sizeof(T)> bytes{};
    std::memcpy(bytes.data(), ptr, sizeof(T));
    return std::bit_cast<T>(bytes);
}

#if JST_HAS_ASAN
// Byte-wise scanners for raw PE sections that cross ASan global redzones.
void RawCopyBytes(uint8_t* dst, const uint8_t* src, size_t count) noexcept;
[[nodiscard]] const uint8_t* RawFindByte(const uint8_t* base, size_t size, uint8_t target) noexcept;
[[nodiscard]] const uint8_t*
RawFindUtf16(const uint8_t* base, size_t size, std::wstring_view needle) noexcept;
#endif

template <typename T>
requires(std::is_trivially_copyable_v<T>)
[[nodiscard]] inline T ReadRawSectionValue(const uint8_t* ptr) noexcept {
#if JST_HAS_ASAN
    std::array<uint8_t, sizeof(T)> bytes{};
    RawCopyBytes(bytes.data(), ptr, sizeof(T));
    return std::bit_cast<T>(bytes);
#else
    return ReadUnaligned<T>(ptr);
#endif
}

} // namespace jst::core::utils
