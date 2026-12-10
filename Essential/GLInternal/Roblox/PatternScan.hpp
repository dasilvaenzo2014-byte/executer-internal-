#pragma once

// Generic AOB (array-of-bytes) pattern scanner, used to resolve functions by their
// own code bytes instead of a hardcoded RVA that breaks on every Roblox recompile.
// A pattern survives far more rebuilds than a fixed offset: as long as the compiler
// doesn't completely restructure the function, the literal opcode/ModRM bytes stay
// the same even when relative displacements/immediates (addresses, constants) shift.

#include <Windows.h>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace Roblox
{
    // IDA-style pattern: space-separated hex byte pairs, with "?" or "??" as a
    // wildcard for any byte that is not safe to compare literally (a relative
    // displacement, an immediate, anything build-dependent).
    // Example: "48 8B 05 ? ? ? ? 48 85 C0 74" (a RIP-relative MOV followed by a test+jcc).
    struct PatternScanner
    {
        std::vector<uint8_t> bytes;
        std::vector<bool> mask; // true = must match this byte literally

        static std::optional<PatternScanner> Parse(const char* pattern)
        {
            if (!pattern)
                return std::nullopt;

            PatternScanner result;
            std::istringstream iss(pattern);
            std::string token;
            while (iss >> token)
            {
                if (token == "?" || token == "??")
                {
                    result.bytes.push_back(0);
                    result.mask.push_back(false);
                    continue;
                }

                if (token.size() != 2 ||
                    !isxdigit(static_cast<unsigned char>(token[0])) ||
                    !isxdigit(static_cast<unsigned char>(token[1])))
                {
                    return std::nullopt; // malformed pattern string
                }

                char* end = nullptr;
                const unsigned long v = strtoul(token.c_str(), &end, 16);
                if (!end || *end != '\0')
                    return std::nullopt;

                result.bytes.push_back(static_cast<uint8_t>(v));
                result.mask.push_back(true);
            }

            if (result.bytes.empty())
                return std::nullopt;

            return result;
        }

        bool MatchesAt(const uint8_t* data) const
        {
            for (size_t i = 0; i < bytes.size(); ++i)
            {
                if (mask[i] && data[i] != bytes[i])
                    return false;
            }
            return true;
        }
    };

    // Finds the first executable (IMAGE_SCN_MEM_EXECUTE) section of `module` and
    // returns its bounds. Returns false if the module handle/headers don't look
    // like a valid, currently-mapped PE image (defends against a stale/garbage
    // HMODULE rather than trusting it blindly).
    inline bool GetModuleCodeSection(HMODULE module, uintptr_t& start, size_t& size)
    {
        start = 0;
        size = 0;
        if (!module)
            return false;

        const auto base = reinterpret_cast<uintptr_t>(module);
        const auto dos = reinterpret_cast<PIMAGE_DOS_HEADER>(base);
        if (IsBadReadPtr(dos, sizeof(IMAGE_DOS_HEADER)) || dos->e_magic != IMAGE_DOS_SIGNATURE)
            return false;
        if (dos->e_lfanew < 0)
            return false;

        const auto nt = reinterpret_cast<PIMAGE_NT_HEADERS>(base + static_cast<uintptr_t>(dos->e_lfanew));
        if (IsBadReadPtr(nt, sizeof(IMAGE_NT_HEADERS)) || nt->Signature != IMAGE_NT_SIGNATURE)
            return false;

        auto section = IMAGE_FIRST_SECTION(nt);
        for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section)
        {
            if (IsBadReadPtr(section, sizeof(IMAGE_SECTION_HEADER)))
                break;
            if (section->Characteristics & IMAGE_SCN_MEM_EXECUTE)
            {
                start = base + section->VirtualAddress;
                size = section->Misc.VirtualSize;
                return true;
            }
        }
        return false;
    }

    // Scans [rangeStart, rangeStart + rangeSize) for the first match of `pattern`.
    // Returns 0 if the pattern is null/malformed, the range is empty, or nothing matched.
    inline uintptr_t FindPattern(const char* pattern, uintptr_t rangeStart, size_t rangeSize)
    {
        const auto parsed = PatternScanner::Parse(pattern);
        if (!parsed || rangeStart == 0 || rangeSize < parsed->bytes.size())
            return 0;

        const uint8_t* data = reinterpret_cast<const uint8_t*>(rangeStart);
        const size_t patLen = parsed->bytes.size();
        const size_t last = rangeSize - patLen;

        for (size_t i = 0; i <= last; ++i)
        {
            if (parsed->MatchesAt(data + i))
                return rangeStart + i;
        }
        return 0;
    }

    // Convenience wrapper: scans the executable section of `module` (the process's
    // own main module when null, which is what GLInternal cares about since it is
    // injected directly into the Roblox process and reads its own address space).
    inline uintptr_t FindPatternInModule(const char* pattern, HMODULE module = nullptr)
    {
        const HMODULE target = module ? module : GetModuleHandleA(nullptr);
        uintptr_t start = 0;
        size_t size = 0;
        if (!GetModuleCodeSection(target, start, size))
            return 0;
        return FindPattern(pattern, start, size);
    }
}
