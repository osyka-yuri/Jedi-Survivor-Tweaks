#include "core/memory_scanner.hpp"
#include "core/pe_utils.hpp"
#include "test_check.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <span>
#include <string>
#include <vector>

namespace {

// Lives in .rdata so whole-section scans cross ASan global redzones.
constexpr std::array<uint8_t, 32> kRdataSentinel{
    0x4A,
    0x53,
    0x54,
    0x91,
    0xA7,
    0xC3,
    0xE5,
    0x0B,
    0x2D,
    0x4F,
    0x61,
    0x83,
    0x95,
    0xB7,
    0xD9,
    0xFB,
    0x13,
    0x37,
    0x5B,
    0x7F,
    0x9E,
    0xBC,
    0xDA,
    0xF8,
    0x12,
    0x34,
    0x56,
    0x78,
    0x9A,
    0xBC,
    0xDE,
    0xF1,
};

struct WideSectionValue {
    std::array<uint8_t, 24> bytes{};
};

std::string MakeHexPattern(std::span<const uint8_t> bytes,
    bool wildcardFirstByte = false,
    bool wildcardMiddleByte = false) {
    std::string pattern;
    for (size_t i = 0; i < bytes.size(); ++i) {
        if (i != 0) {
            pattern.push_back(' ');
        }
        if ((wildcardFirstByte && i == 0) || (wildcardMiddleByte && i == bytes.size() / 2)) {
            pattern += "??";
        } else {
            pattern += std::format("{:02X}", bytes[i]);
        }
    }
    return pattern;
}

bool RegionMatchesBytes(uintptr_t address,
    std::span<const uint8_t> expected,
    bool wildcardFirstByte = false,
    bool wildcardMiddleByte = false) {
    std::vector<uint8_t> copy(expected.size());
#if JST_HAS_ASAN
    jst::core::utils::RawCopyBytes(copy.data(),
        reinterpret_cast<const uint8_t*>(address),
        expected.size());
#else
    std::memcpy(copy.data(), reinterpret_cast<const void*>(address), expected.size());
#endif
    for (size_t i = 0; i < expected.size(); ++i) {
        if ((wildcardFirstByte && i == 0) || (wildcardMiddleByte && i == expected.size() / 2)) {
            continue;
        }
        if (copy[i] != expected[i]) {
            return false;
        }
    }
    return true;
}

} // namespace

void TestMemoryScanner() {
    using namespace jst::core;

    const auto mod = GetGameModuleInfo();
    Check(mod.has_value() && mod->base != 0 && mod->size != 0,
        "module info resolves for memory scanner tests");
    if (!mod || mod->base == 0 || mod->size == 0) {
        return;
    }

    const auto rdata = utils::GetModuleSection(*mod, ".rdata");
    Check(rdata.has_value() && rdata->base != nullptr && rdata->size >= kRdataSentinel.size(),
        ".rdata section resolves for memory scanner tests");
    if (!rdata || rdata->base == nullptr || rdata->size < kRdataSentinel.size()) {
        return;
    }

    const auto rdataHead = utils::ReadRawSectionValue<WideSectionValue>(rdata->base);
    Check(RegionMatchesBytes(reinterpret_cast<uintptr_t>(rdata->base), rdataHead.bytes),
        "ReadRawSectionValue matches raw .rdata bytes");
    const auto sentinelRead = utils::ReadRawSectionValue<WideSectionValue>(kRdataSentinel.data());
    Check(std::memcmp(sentinelRead.bytes.data(),
              kRdataSentinel.data(),
              sentinelRead.bytes.size()) == 0,
        "ReadRawSectionValue copies 24-byte values without corruption");

    const std::span<const std::byte> rdataRegion(reinterpret_cast<const std::byte*>(rdata->base),
        rdata->size);

    const std::string wildcardPattern = MakeHexPattern(kRdataSentinel, true, true);
    const auto wildcardMatch = FindPattern(rdataRegion, wildcardPattern);
    Check(wildcardMatch.has_value() &&
              RegionMatchesBytes(*wildcardMatch, kRdataSentinel, true, true),
        "FindPattern matches a 32-byte wildcard pattern across .rdata");

    std::vector<uint8_t> exactBytes(kRdataSentinel.begin(), kRdataSentinel.end());
    const auto bytesMatch = FindBytes(rdataRegion, exactBytes);
    Check(bytesMatch.has_value() && RegionMatchesBytes(*bytesMatch, kRdataSentinel),
        "FindBytes matches a 32-byte exact sequence across .rdata");

    const auto parsedExact = ParsePattern(MakeHexPattern(kRdataSentinel));
    const auto parsedWildcard = ParsePattern(wildcardPattern);
    const auto parsedMissing =
        ParsePattern("FE ED FA CE 13 37 C0 DE 01 23 45 67 89 AB CD EF DE AD BE EF 42 42 42 42");
    Check(parsedExact.has_value() && parsedWildcard.has_value() && parsedMissing.has_value(),
        "batch test patterns parse cleanly");
    if (parsedExact && parsedWildcard && parsedMissing) {
        const std::array batchPatterns{*parsedExact, *parsedWildcard, *parsedMissing};
        const auto batchResults = FindPatternsBatch(batchPatterns, rdataRegion);
        Check(batchResults.size() == 3, "FindPatternsBatch returns one slot per pattern");
        if (batchResults.size() == 3) {
            const auto& exactMatch = batchResults[0];
            const auto& batchWildcardMatch = batchResults[1];
            const auto& missingMatch = batchResults[2];
            Check(exactMatch.has_value() && RegionMatchesBytes(*exactMatch, kRdataSentinel) &&
                      batchWildcardMatch.has_value() &&
                      RegionMatchesBytes(*batchWildcardMatch, kRdataSentinel, true, true) &&
                      !missingMatch.has_value(),
                "FindPatternsBatch scans all .rdata chunks cleanly including misses");
        }
    }

    {
        std::vector<std::byte> chunkBuffer(4096 + 64, std::byte{0xCC});
        constexpr size_t kBoundaryStart = 4090;
        constexpr size_t kLen = 20;
        for (size_t i = 0; i < kLen; ++i) {
            chunkBuffer[kBoundaryStart + i] = static_cast<std::byte>(0x20 + i);
        }
        const auto boundaryPattern =
            ParsePattern("?? ?? ?? ?? ?? ?? ?? ?? 28 29 2A 2B 2C 2D 2E 2F 30 31 32 33");
        Check(boundaryPattern.has_value(), "chunk-boundary pattern parses cleanly");
        if (boundaryPattern) {
            const std::array patterns{*boundaryPattern};
            const auto results = FindPatternsBatch(patterns, chunkBuffer);
            const uintptr_t expected =
                reinterpret_cast<uintptr_t>(chunkBuffer.data() + kBoundaryStart);
            Check(results.size() == 1 && results[0] == expected,
                "FindPatternsBatch finds wildcard pattern spanning the 4096-byte chunk boundary");
        }
    }

    {
        constexpr size_t kLongLen = 140;
        std::vector<std::byte> longBuffer(256, std::byte{0x11});
        constexpr size_t kMatchOffset = 32;
        std::vector<uint8_t> longNeedle(kLongLen, 0x11);
        longNeedle[kLongLen - 1] = 0x7E;
        longBuffer[kMatchOffset + kLongLen - 1] = std::byte{0x7E};
        const auto longMatch = FindBytes(longBuffer, longNeedle);
        const uintptr_t expected = reinterpret_cast<uintptr_t>(longBuffer.data() + kMatchOffset);
        Check(longMatch == expected,
            "FindBytes matches >128-byte sequence after decoy anchor hits");
    }

    {
        // Mixed-length batch: a longer absent pattern and an oversized pattern must not
        // hide a shorter pattern ending exactly at the end of the region.
        std::vector<std::byte> tailBuffer(32, std::byte{0x90});
        tailBuffer[28] = std::byte{0xAA};
        tailBuffer[29] = std::byte{0xBB};
        tailBuffer[30] = std::byte{0xCC};
        tailBuffer[31] = std::byte{0xDD};

        const auto shortTail = ParsePattern("?? BB CC DD");
        const auto longerMissing = ParsePattern("11 22 33 44 55 66 77 88 99 AA BB CC");
        const auto oversized = ParsePattern(MakeHexPattern(std::vector<uint8_t>(40, 0x55)));
        ParsedPattern emptyManual;
        Check(shortTail.has_value() && longerMissing.has_value() && oversized.has_value(),
            "mixed-length batch patterns parse cleanly");
        if (shortTail && longerMissing && oversized) {
            const std::array patterns{*shortTail, *longerMissing, *oversized, emptyManual};
            const auto results = FindPatternsBatch(patterns, tailBuffer);
            const uintptr_t expected = reinterpret_cast<uintptr_t>(tailBuffer.data() + 28);
            Check(results.size() == 4 && results[0] == expected && !results[1].has_value() &&
                      !results[2].has_value() && !results[3].has_value(),
                "FindPatternsBatch matches a shorter wildcard tail pattern in a mixed-length "
                "batch");
        }
    }

    {
        std::array<std::byte, 4> smallRegion{
            std::byte{0x01},
            std::byte{0x02},
            std::byte{0x03},
            std::byte{0x04},
        };
        const std::span<const std::byte> emptyRegion;

        const auto fittingWildcard = ParsePattern("?? ?? ?? ??");
        const auto oversizedWildcard = ParsePattern("?? ?? ?? ?? ??");
        Check(fittingWildcard.has_value() && oversizedWildcard.has_value(),
            "all-wildcard boundary patterns parse cleanly");
        if (fittingWildcard && oversizedWildcard) {
            ParsedPattern mismatchedMask;
            mismatchedMask.bytes = {0x01, 0x02};
            mismatchedMask.mask = {true};
            mismatchedMask.firstAnchorOffset = 0;
            mismatchedMask.firstAnchorByte = 0x01;

            const std::array patterns{*fittingWildcard, *oversizedWildcard, mismatchedMask};
            const auto smallResults = FindPatternsBatch(patterns, smallRegion);
            const auto emptyResults = FindPatternsBatch(patterns, emptyRegion);
            Check(smallResults.size() == 3 &&
                      smallResults[0] == reinterpret_cast<uintptr_t>(smallRegion.data()) &&
                      !smallResults[1].has_value() && !smallResults[2].has_value(),
                "FindPatternsBatch enforces region bounds for all-wildcard patterns and rejects "
                "mismatched masks");
            Check(emptyResults.size() == 3 && !emptyResults[0].has_value() &&
                      !emptyResults[1].has_value() && !emptyResults[2].has_value(),
                "FindPatternsBatch returns no matches on an empty region");
        }

        Check(!FindPattern(smallRegion, "?? ?? ?? ?? ??").has_value(),
            "FindPattern rejects oversized all-wildcard patterns");
        Check(FindPattern(smallRegion, "?? ?? ?? ??") ==
                  reinterpret_cast<uintptr_t>(smallRegion.data()),
            "FindPattern matches fitting all-wildcard patterns at region start");
        Check(!FindPattern(smallRegion, "").has_value() &&
                  !FindPattern(smallRegion, "ZZ").has_value(),
            "FindPattern rejects empty and invalid patterns");
    }

#if JST_HAS_ASAN
    {
        constexpr std::array<uint8_t, 5> kRawBytes{0x10, 0x20, 0x30, 0x40, 0x50};
        Check(utils::RawFindByte(kRawBytes.data(), kRawBytes.size(), 0x30) ==
                      kRawBytes.data() + 2 &&
                  utils::RawFindByte(kRawBytes.data(), kRawBytes.size(), 0x99) == nullptr,
            "RawFindByte finds present bytes and returns null on misses");

        constexpr wchar_t kUtf16Haystack[] = L"r.Streaming.PoolSize";
        const auto* haystackBytes = reinterpret_cast<const uint8_t*>(kUtf16Haystack);
        const size_t haystackSize = sizeof(kUtf16Haystack);
        Check(utils::RawFindUtf16(haystackBytes, haystackSize, L"r.Streaming.PoolSize") ==
                      haystackBytes &&
                  utils::RawFindUtf16(haystackBytes, haystackSize, L"r.Streaming") == nullptr &&
                  utils::RawFindUtf16(haystackBytes, haystackSize, L"") == nullptr &&
                  utils::RawFindUtf16(haystackBytes, haystackSize - 2, L"r.Streaming.PoolSize") ==
                      nullptr,
            "RawFindUtf16 enforces exact null termination, empty needles, and section bounds");
    }
#endif
}
