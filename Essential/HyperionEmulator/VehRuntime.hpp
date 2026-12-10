#pragma once
// VehRuntime — fault-driven on-demand page decryptor.
// Mirrors the VEH + translator described in Emulate-Hyperion (Krypt).
// Key derivation for the actual payload is <unknown> without the original
// emulator binary's cleartext .text; a user-supplied DecryptPageFn is called
// per page instead so the caller can inject the real key schedule.
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <cstdint>
#include <atomic>
#include <functional>

namespace HyperionEmulator {

// Called by the translator for each faulting page.
// base = page-aligned start of the page to decrypt (writable mapping).
// size = page size (usually 0x1000).
// pageIdx = ordinal of this page within the managed range.
// Return true on success; false causes the VEH to pass the exception.
using DecryptPageFn = std::function<bool(uint8_t* base, size_t size, uint32_t pageIdx)>;

struct PageRange {
    uint64_t lo;   // inclusive
    uint64_t hi;   // exclusive
};

class VehRuntime {
public:
    static constexpr uint32_t kMaxManagedRanges = 32;

    // Count of pointer slots to rebase per page (from guide: 1126).
    // <unknown, may vary per build — override with SetRebaseCount() before Install()>
    static constexpr uint32_t kDefaultRebaseCount = 1126;

    // Obfuscation constant used in the rebase loop ( += K / += base / -= K ).
    // Net effect is *ptr += base; the K wrapper hides it from static analysis.
    static constexpr int64_t kRebaseK = 2129516248LL; // from guide

    static void SetRebaseCount(uint32_t n) { s_rebaseCount = n; }
    static void SetDecryptFn(DecryptPageFn fn) { s_decryptFn = std::move(fn); }

    // Parse `moduleBase`/`moduleSize` as a PE32+.
    // Register every IMAGE_SCN_CNT_CODE section as a managed range.
    // Install the VEH. Returns false on parse or VEH failure.
    static bool Install(void* moduleBase);

    static void Uninstall();

    // Returns the decrypted (now executable) address corresponding to faultAddr,
    // or 0 if not in a managed range.
    static uint64_t TranslatePage(uint64_t faultAddr);

    static bool InManagedRange(uint64_t addr) noexcept;

private:
    static PageRange     s_ranges[kMaxManagedRanges];
    static uint32_t      s_rangeCount;
    static PVOID         s_vehHandle;
    static void*         s_moduleBase;
    static uint32_t      s_rebaseCount;
    static DecryptPageFn s_decryptFn;

    // Spinlock: 0 = free, 1 = held.
    static std::atomic<int32_t> s_lock;

    static void AcquireSpinlock() noexcept;
    static void ReleaseSpinlock() noexcept;

    static bool ParsePeSections(void* base);

    static LONG NTAPI VehWrapper(EXCEPTION_POINTERS* ep);
    // Returns 1 to continue execution, 0 to pass.
    static int HandleFault(EXCEPTION_POINTERS* ep);
};

} // namespace HyperionEmulator
