#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <winternl.h>
#include "ApiResolver.hpp"

namespace HyperionEmulator {
namespace ApiResolver {

// ---- PEB walk helpers ----
// Walk InLoadOrderModuleList via NtCurrentTeb()->ProcessEnvironmentBlock->Ldr.
// Returns the DLL base and export directory for each loaded module.
struct ExportView {
    const char*               base;
    const IMAGE_EXPORT_DIRECTORY* exp;
    uint32_t                  rvaCount;
};

static bool GetExportView(void* moduleBase, ExportView& out) noexcept {
    if (!moduleBase) return false;
    auto* dos = static_cast<IMAGE_DOS_HEADER*>(moduleBase);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;

    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(
        static_cast<uint8_t*>(moduleBase) + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    const auto& expDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!expDir.VirtualAddress || !expDir.Size) return false;

    out.base     = static_cast<const char*>(moduleBase);
    out.exp      = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(out.base + expDir.VirtualAddress);
    out.rvaCount = out.exp->NumberOfNames;
    return true;
}

// Resolve an export by FNV-1a hash of its name.
static void* ResolveFromModule(void* moduleBase, uint64_t targetHash) noexcept {
    ExportView ev{};
    if (!GetExportView(moduleBase, ev)) return nullptr;

    const uint32_t* nameRvas     = reinterpret_cast<const uint32_t*>(ev.base + ev.exp->AddressOfNames);
    const uint16_t* nameOrdinals = reinterpret_cast<const uint16_t*>(ev.base + ev.exp->AddressOfNameOrdinals);
    const uint32_t* funcRvas     = reinterpret_cast<const uint32_t*>(ev.base + ev.exp->AddressOfFunctions);

    for (uint32_t i = 0; i < ev.rvaCount; ++i) {
        const char* name = ev.base + nameRvas[i];
        if (Fnv1a64(name) == targetHash) {
            uint16_t ord = nameOrdinals[i];
            return reinterpret_cast<void*>(
                reinterpret_cast<uintptr_t>(ev.base) + funcRvas[ord]);
        }
    }
    return nullptr;
}

// Resolve an export by MurmurHash + seed.
static void* ResolveFromModuleMurmur(void* moduleBase, uint64_t targetHash, uint64_t seed) noexcept {
    ExportView ev{};
    if (!GetExportView(moduleBase, ev)) return nullptr;

    const uint32_t* nameRvas     = reinterpret_cast<const uint32_t*>(ev.base + ev.exp->AddressOfNames);
    const uint16_t* nameOrdinals = reinterpret_cast<const uint16_t*>(ev.base + ev.exp->AddressOfNameOrdinals);
    const uint32_t* funcRvas     = reinterpret_cast<const uint32_t*>(ev.base + ev.exp->AddressOfFunctions);

    for (uint32_t i = 0; i < ev.rvaCount; ++i) {
        const char* name = ev.base + nameRvas[i];
        if (MurmurCustom(name, seed) == targetHash) {
            uint16_t ord = nameOrdinals[i];
            return reinterpret_cast<void*>(
                reinterpret_cast<uintptr_t>(ev.base) + funcRvas[ord]);
        }
    }
    return nullptr;
}

// Walk PEB InLoadOrderModuleList and visit each loaded DLL.
template<typename Fn>
static void WalkPeb(Fn&& visitor) noexcept {
#ifdef _WIN64
    PEB* peb = reinterpret_cast<PEB*>(__readgsqword(0x60));
#else
    PEB* peb = reinterpret_cast<PEB*>(__readfsdword(0x30));
#endif
    if (!peb || !peb->Ldr) return;

    LIST_ENTRY* head = &peb->Ldr->InLoadOrderModuleList;
    for (LIST_ENTRY* cur = head->Flink; cur != head; cur = cur->Flink) {
        auto* entry = CONTAINING_RECORD(cur, LDR_DATA_TABLE_ENTRY, InLoadOrderLinks);
        if (!entry->DllBase) continue;
        if (!visitor(entry->DllBase)) return; // visitor returns false to stop
    }
}

void* ResolveByFnv1a(uint64_t targetHash) noexcept {
    void* result = nullptr;
    WalkPeb([&](void* base) -> bool {
        result = ResolveFromModule(base, targetHash);
        return result == nullptr; // continue if not found
    });
    return result;
}

void* ResolveByMurmur(uint64_t targetHash, uint64_t seed) noexcept {
    void* result = nullptr;
    WalkPeb([&](void* base) -> bool {
        result = ResolveFromModuleMurmur(base, targetHash, seed);
        return result == nullptr;
    });
    return result;
}

uint32_t BuildIat(ImportEntry* entries, uint32_t count) noexcept {
    if (!entries || !count) return 0;

    uint32_t resolved = 0;
    for (uint32_t i = 0; i < count; ++i) {
        ImportEntry& e = entries[i];
        if (!e.iatSlot) continue;

        void* fn = nullptr;
        if (e.flag == 0) {
            fn = ResolveByFnv1a(e.nameHash);
        } else {
            // Ordinal resolution: walk PEB, match by ordinal directly.
            WalkPeb([&](void* base) -> bool {
                ExportView ev{};
                if (!GetExportView(base, ev)) return true;
                if (e.ordinal < ev.exp->Base) return true;
                uint32_t idx = e.ordinal - ev.exp->Base;
                if (idx >= ev.exp->NumberOfFunctions) return true;
                const uint32_t* funcRvas = reinterpret_cast<const uint32_t*>(
                    ev.base + ev.exp->AddressOfFunctions);
                fn = reinterpret_cast<void*>(
                    reinterpret_cast<uintptr_t>(ev.base) + funcRvas[idx]);
                return false; // stop
            });
        }

        if (fn) {
            ObfuscateDispatch(e.iatSlot, reinterpret_cast<uint64_t>(fn));
            ++resolved;
        }
    }
    return resolved;
}

} // namespace ApiResolver
} // namespace HyperionEmulator
