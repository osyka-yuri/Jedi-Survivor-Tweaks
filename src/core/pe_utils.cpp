#include "pe_utils.hpp"
#include "pe_types.hpp"

#include <cstdint>
#include <cstring>
#include <excpt.h>
#include <optional>

namespace jst::core::utils {

bool IsValidPointer(uintptr_t addr) {
    if (addr < 0x10000)
        return false;
    if (addr > 0x00007FFFFFFFFFFF)
        return false;
    if (addr & 3)
        return false;

    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof(mbi)) == sizeof(mbi)) {
        return mbi.State == MEM_COMMIT;
    }
    return false;
}

bool IsExecutablePointer(uintptr_t addr) {
    if (addr < 0x10000)
        return false;
    if (addr > 0x00007FFFFFFFFFFF)
        return false;
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof(mbi)) != sizeof(mbi))
        return false;
    if (mbi.State != MEM_COMMIT)
        return false;
    constexpr DWORD execMask =
        PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    return (mbi.Protect & execMask) != 0;
}

std::optional<ModuleSection> GetModuleSection(const ModuleInfo& modInfo, const char* sectionName) {
    if (modInfo.base == 0)
        return std::nullopt;

    PIMAGE_DOS_HEADER dos = reinterpret_cast<PIMAGE_DOS_HEADER>(modInfo.base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return std::nullopt;

    PIMAGE_NT_HEADERS nt = reinterpret_cast<PIMAGE_NT_HEADERS>(modInfo.base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return std::nullopt;

    PIMAGE_SECTION_HEADER sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        char secName[9] = {};
        std::memcpy(secName, sec->Name, 8);
        if (std::strcmp(secName, sectionName) == 0) {
            return ModuleSection{reinterpret_cast<uint8_t*>(modInfo.base + sec->VirtualAddress),
                sec->Misc.VirtualSize};
        }
    }
    return std::nullopt;
}

int32_t SafeReadInt32(uintptr_t addr) {
    __try {
        return *reinterpret_cast<int32_t*>(addr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

float SafeReadFloat(uintptr_t addr) {
    __try {
        return *reinterpret_cast<float*>(addr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0.0f;
    }
}

uintptr_t SafeReadPointer(uintptr_t addr) {
    __try {
        return *reinterpret_cast<uintptr_t*>(addr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

#if JST_HAS_ASAN
JST_NO_SANITIZE_ADDRESS
void RawCopyBytes(uint8_t* dst, const uint8_t* src, size_t count) noexcept {
    // volatile prevents MSVC /O2 from lowering this loop into ASan-intercepted memcpy.
    const volatile uint8_t* rawSrc = src;
    for (size_t index = 0; index < count; ++index) {
        dst[index] = rawSrc[index];
    }
}

JST_NO_SANITIZE_ADDRESS
const uint8_t* RawFindByte(const uint8_t* base, size_t size, uint8_t target) noexcept {
    const volatile uint8_t* rawBase = base;
    for (size_t index = 0; index < size; ++index) {
        if (rawBase[index] == target) {
            return base + index;
        }
    }
    return nullptr;
}

JST_NO_SANITIZE_ADDRESS
const uint8_t* RawFindUtf16(const uint8_t* base, size_t size, std::wstring_view needle) noexcept {
    if (needle.empty() || size < sizeof(wchar_t) ||
        needle.size() > (size - sizeof(wchar_t)) / sizeof(wchar_t)) {
        return nullptr;
    }

    // volatile prevents MSVC /O2 from lowering byte loops into ASan-intercepted helpers.
    const volatile uint8_t* rawBase = base;
    const size_t needleLen = needle.size();
    const wchar_t* const needleData = needle.data();
    const size_t bytes = needleLen * sizeof(wchar_t);
    const size_t maxChars = (size - bytes - sizeof(wchar_t)) / sizeof(wchar_t) + 1;

    const auto firstUnit = static_cast<uint16_t>(needleData[0]);
    const auto firstLo = static_cast<uint8_t>(firstUnit);
    const auto firstHi = static_cast<uint8_t>(firstUnit >> 8);
    for (size_t index = 0; index < maxChars; ++index) {
        const volatile uint8_t* candidate = rawBase + index * sizeof(wchar_t);
        if (candidate[0] != firstLo || candidate[1] != firstHi) {
            continue;
        }
        bool match = true;
        for (size_t offset = 1; offset < needleLen; ++offset) {
            const auto expected = static_cast<uint16_t>(needleData[offset]);
            const volatile uint8_t* charPtr = candidate + offset * sizeof(wchar_t);
            if (charPtr[0] != static_cast<uint8_t>(expected) ||
                charPtr[1] != static_cast<uint8_t>(expected >> 8)) {
                match = false;
                break;
            }
        }
        if (match && candidate[bytes] == 0 && candidate[bytes + 1] == 0) {
            return base + index * sizeof(wchar_t);
        }
    }
    return nullptr;
}
#endif

} // namespace jst::core::utils
