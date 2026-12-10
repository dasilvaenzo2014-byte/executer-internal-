#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <intrin.h>
#include "VehRuntime.hpp"

namespace HyperionEmulator {

// --- Static storage ---
PageRange                VehRuntime::s_ranges[kMaxManagedRanges] = {};
uint32_t                 VehRuntime::s_rangeCount = 0;
PVOID                    VehRuntime::s_vehHandle  = nullptr;
void*                    VehRuntime::s_moduleBase = nullptr;
uint32_t                 VehRuntime::s_rebaseCount = kDefaultRebaseCount;
DecryptPageFn            VehRuntime::s_decryptFn;
std::atomic<int32_t>     VehRuntime::s_lock{ 0 };

// --- Spinlock ---
void VehRuntime::AcquireSpinlock() noexcept {
    while (true) {
        int32_t expected = 0;
        if (s_lock.compare_exchange_weak(expected, 1,
                std::memory_order_acquire,
                std::memory_order_relaxed))
            return;
        _mm_pause();
    }
}

void VehRuntime::ReleaseSpinlock() noexcept {
    s_lock.store(0, std::memory_order_release);
}

// --- PE section parser ---
bool VehRuntime::ParsePeSections(void* base) {
    auto* dos = static_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return false;

    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(
        static_cast<uint8_t*>(base) + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return false;
    if (nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64)
        return false;
    if (nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
        return false;

    uint64_t modBase = reinterpret_cast<uint64_t>(base);

    auto* secs = IMAGE_FIRST_SECTION(nt);
    for (uint16_t i = 0; i < nt->FileHeader.NumberOfSections && s_rangeCount < kMaxManagedRanges; ++i) {
        // Only register code sections as managed (excludes encrypted .data).
        if (secs[i].Characteristics & IMAGE_SCN_CNT_CODE) {
            s_ranges[s_rangeCount].lo = modBase + secs[i].VirtualAddress;
            s_ranges[s_rangeCount].hi = s_ranges[s_rangeCount].lo
                                      + secs[i].Misc.VirtualSize;
            ++s_rangeCount;
        }
    }
    return s_rangeCount > 0;
}

// --- Public Install/Uninstall ---
bool VehRuntime::Install(void* moduleBase) {
    s_moduleBase  = moduleBase;
    s_rangeCount  = 0;

    if (!ParsePeSections(moduleBase))
        return false;

    s_vehHandle = AddVectoredExceptionHandler(1 /*FirstHandler*/, VehWrapper);
    return s_vehHandle != nullptr;
}

void VehRuntime::Uninstall() {
    if (s_vehHandle) {
        RemoveVectoredExceptionHandler(s_vehHandle);
        s_vehHandle = nullptr;
    }
}

// --- Range check ---
bool VehRuntime::InManagedRange(uint64_t addr) noexcept {
    for (uint32_t i = 0; i < s_rangeCount; ++i)
        if (addr >= s_ranges[i].lo && addr < s_ranges[i].hi)
            return true;
    return false;
}

// --- Translator ---
// Called from the VEH. Spinlock, decrypt the faulting page, rebase pointers,
// return cleartext address.
uint64_t VehRuntime::TranslatePage(uint64_t faultAddr) {
    if (!InManagedRange(faultAddr))
        return 0;

    AcquireSpinlock();

    uint64_t base       = reinterpret_cast<uint64_t>(s_moduleBase);
    uint64_t pageAligned = faultAddr & ~static_cast<uint64_t>(0xFFF);
    uint32_t pageIdx    = static_cast<uint32_t>((pageAligned - base) / 0x1000);

    // Make the page writable so we can decrypt in-place.
    DWORD oldProt = 0;
    bool ok = !!VirtualProtect(reinterpret_cast<void*>(pageAligned),
                               0x1000, PAGE_READWRITE, &oldProt);

    if (ok && s_decryptFn) {
        ok = s_decryptFn(reinterpret_cast<uint8_t*>(pageAligned), 0x1000, pageIdx);
    }

    if (ok) {
        // Rebase loop — net effect: *ptr += moduleBase.
        // The += K / -= K wrapper is from the original emulator; kept for authenticity
        // but simplified here (optimizer will remove the no-op K pairs anyway).
        uint64_t* tbl = reinterpret_cast<uint64_t*>(pageAligned);
        for (uint32_t i = 0; i < s_rebaseCount; ++i) {
            tbl[i] += static_cast<uint64_t>(kRebaseK);
            tbl[i] += base;
            tbl[i] -= static_cast<uint64_t>(kRebaseK);
        }

        // Restore as executable.
        DWORD dummy = 0;
        VirtualProtect(reinterpret_cast<void*>(pageAligned), 0x1000, PAGE_EXECUTE_READ, &dummy);
    } else {
        // Failed — restore original protection and return 0 (VEH will pass).
        if (oldProt) {
            DWORD dummy = 0;
            VirtualProtect(reinterpret_cast<void*>(pageAligned), 0x1000, oldProt, &dummy);
        }
        ReleaseSpinlock();
        return 0;
    }

    ReleaseSpinlock();
    return pageAligned; // RIP will be patched to this page; actual instruction within it.
}

// --- VEH handler ---
// Filters: STATUS_ACCESS_VIOLATION (0xC0000005), execute fault (ExceptionInformation[0] == 8),
// RIP == fault address, address inside a managed range.
int VehRuntime::HandleFault(EXCEPTION_POINTERS* ep) {
    if (!ep || !ep->ExceptionRecord || !ep->ContextRecord)
        return 0;

    EXCEPTION_RECORD* er  = ep->ExceptionRecord;
    CONTEXT*          ctx = ep->ContextRecord;

    if (er->ExceptionCode != 0xC0000005u)              return 0;
    if (er->NumberParameters < 2)                       return 0;
    if (er->ExceptionInformation[0] != 8)               return 0; // execute fault

    uint64_t faultAddr = static_cast<uint64_t>(
        reinterpret_cast<uintptr_t>(er->ExceptionAddress));

    if (ctx->Rip != faultAddr)                          return 0;
    if (er->ExceptionInformation[1] != faultAddr)       return 0;
    if (!InManagedRange(faultAddr))                     return 0;

    uint64_t clearAddr = TranslatePage(faultAddr);
    if (!clearAddr)
        return 0;

    // Patch RIP to the cleartext page (same offset within the page).
    ctx->Rip = clearAddr | (faultAddr & 0xFFF);
    return 1; // EXCEPTION_CONTINUE_EXECUTION
}

LONG NTAPI VehRuntime::VehWrapper(EXCEPTION_POINTERS* ep) {
    return HandleFault(ep)
        ? EXCEPTION_CONTINUE_EXECUTION   // -1
        : EXCEPTION_CONTINUE_SEARCH;     //  0
}

} // namespace HyperionEmulator
