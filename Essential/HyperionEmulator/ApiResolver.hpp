#pragma once
// API resolution via hash — mirrors Hyperion's import system (Emulate-Hyperion guide).
//
// Two hash systems:
//   1. FNV-1a 64 — payload imports: [iat_ptr][hash_export][ordinal][flag]
//   2. MurmurHash custom — runtime APIs, per-resolver seed
//
// Dispatch table is XOR-obfuscated: stored_ptr ^ kDispatchXorKey = real ptr.
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <cstdint>
#include <string_view>

namespace HyperionEmulator {
namespace ApiResolver {

// ---- Constants (from guide) ----
static constexpr uint64_t kFnv1aOffset       = 0xCBF29CE484222325ULL;
static constexpr uint64_t kFnv1aPrime        = 0x100000001B3ULL;
static constexpr uint64_t kDispatchXorKey    = 0x087FDF1F9A2C609DULL;
static constexpr uint64_t kMurmurM           = 0xC6A4A7935BD1E995ULL;
static constexpr uint64_t kMurmurGamma       = 0x94D049BB133111EBULL;

// ---- FNV-1a 64 ----
[[nodiscard]] inline uint64_t Fnv1a64(const char* name) noexcept {
    uint64_t h = kFnv1aOffset;
    for (const uint8_t* p = reinterpret_cast<const uint8_t*>(name); *p; ++p) {
        h ^= *p;
        h *= kFnv1aPrime;
    }
    return h;
}

// ---- Custom MurmurHash (per-resolver seed, ASCII lowercased) ----
// From guide: M=kMurmurM, gamma=kMurmurGamma, ROL64 by 13.
[[nodiscard]] inline uint64_t MurmurCustom(const char* name, uint64_t seed) noexcept {
    uint64_t h = seed;
    for (const uint8_t* p = reinterpret_cast<const uint8_t*>(name); *p; ++p) {
        uint8_t b = *p;
        if (b >= 'A' && b <= 'Z') b += 32u; // lowercase ASCII

        // ROL64(h, 13)
        uint64_t rol = (h << 13) | (h >> 51);
        uint64_t t   = static_cast<uint64_t>(b) ^ rol;
        t  *= kMurmurM;
        t  ^= t >> 27;
        h   = kMurmurGamma * t;
        h  ^= h >> 31;
    }
    return h;
}

// ---- XOR dispatch table ----
[[nodiscard]] inline uint64_t DeobfuscateDispatch(uint64_t storedVal) noexcept {
    return storedVal ^ kDispatchXorKey;
}

inline void ObfuscateDispatch(uint64_t* slot, uint64_t realPtr) noexcept {
    *slot = realPtr ^ kDispatchXorKey;
}

// ---- PEB walk: resolve export by FNV-1a hash ----
// Walks InLoadOrderModuleList; for each module hashes each export name.
// Returns the real function pointer, or nullptr.
void* ResolveByFnv1a(uint64_t targetHash) noexcept;

// Resolve by MurmurHash + per-resolver seed.
void* ResolveByMurmur(uint64_t targetHash, uint64_t seed) noexcept;

// ---- Payload IAT import descriptor ----
struct ImportEntry {
    uint64_t* iatSlot;    // address of the slot to fill (obfuscated after fill)
    uint64_t  nameHash;   // FNV-1a of the export name
    uint32_t  ordinal;    // used if flag != 0
    uint32_t  flag;       // 0 = by name, != 0 = by ordinal
};

// Fill IAT for `count` entries. Each slot is XOR-stored after resolution.
// Returns number of entries successfully resolved.
uint32_t BuildIat(ImportEntry* entries, uint32_t count) noexcept;

} // namespace ApiResolver
} // namespace HyperionEmulator
