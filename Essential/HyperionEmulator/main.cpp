// GLHyperionEmulator — clean host process for Hyperion's native code.
// See Emulate-Hyperion (Krypt) for the reverse-engineered architecture.
//
// Usage:
//   GLHyperionEmulator.exe [--payload <path>] [--section <name>] [--entry-rva <hex>]
//                          [--victim <dllname>] [--silent] [--no-veh]
//
//   --payload  Path to the PE that contains Hyperion's encrypted payload.
//              Default: auto-detect RobloxPlayerBeta.exe in %LOCALAPPDATA%\Roblox.
//              Fallback: DumpWithDriver\dump.bin (pre-decrypted, use with --no-veh).
//
//   --section  Section name to treat as the payload code. Default: .boot
//              For RobloxPlayerBeta.exe use --section .text
//
//   --entry-rva  Hex RVA of Hyperion's entry point within the payload.
//               Default: 0xC50000 (from guide, specific to Volt/Cosmic emulator DLL).
//               <UNKNOWN for RobloxPlayerBeta.exe — must be measured from dump.bin>
//
//   --victim   DLL name to stomp in the host process. Default: auto-select.
//
//   --no-veh   Skip the fault-driven VEH mechanism (payload is already decrypted).
//              Use with dump.bin. The page-decryption key schedule is not known
//              without the original emulator binary's cleartext .text section.
//
//   --silent   Hide the console window.
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>
#include <cstdint>
#include <algorithm>
#include <thread>
#include <atomic>

#include "VehRuntime.hpp"
#include "ApiResolver.hpp"
#include "ModuleStomp.hpp"
#include "HyperionIpc.hpp"
#include "ChaCha20.hpp"

using namespace HyperionEmulator;

// ---- Helpers ----
static std::wstring FindRobloxInstall() {
    wchar_t localApp[MAX_PATH]{};
    if (!GetEnvironmentVariableW(L"LOCALAPPDATA", localApp, MAX_PATH)) return {};

    std::filesystem::path base(localApp);
    base /= L"Roblox\\Versions";

    if (!std::filesystem::exists(base)) return {};

    // Find the newest version folder containing RobloxPlayerBeta.exe.
    std::filesystem::path best;
    std::filesystem::file_time_type bestTime{};
    for (auto& entry : std::filesystem::directory_iterator(base)) {
        if (!entry.is_directory()) continue;
        auto candidate = entry.path() / L"RobloxPlayerBeta.exe";
        if (!std::filesystem::exists(candidate)) continue;
        auto t = std::filesystem::last_write_time(candidate);
        if (t > bestTime) { bestTime = t; best = candidate; }
    }
    return best.wstring();
}

static std::vector<uint8_t> ReadFile(const std::wstring& path) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return {};
    auto sz = static_cast<size_t>(f.tellg());
    f.seekg(0);
    std::vector<uint8_t> buf(sz);
    f.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(sz));
    return buf;
}

// Extract a named section from an in-memory PE.
// Returns {offset, size} into buf, or {0,0} on failure.
static std::pair<size_t, size_t> FindSection(const std::vector<uint8_t>& buf,
                                              const char* sectionName)
{
    if (buf.size() < sizeof(IMAGE_DOS_HEADER)) return {};
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(buf.data());
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return {};
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(buf.data() + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return {};

    auto* secs = IMAGE_FIRST_SECTION(nt);
    for (uint16_t i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        char name[9] = {};
        memcpy(name, secs[i].Name, 8);
        if (strcmp(name, sectionName) == 0) {
            size_t off  = secs[i].PointerToRawData;
            size_t size = secs[i].SizeOfRawData;
            if (off + size <= buf.size())
                return { off, size };
        }
    }
    return {};
}

// ---- Key derivation placeholder ----
// The ChaCha20 key for each page is derived by Hyperion's own setup function
// (cleartext in the original emulator's .text section, NOT in the dump).
// Without that function, we cannot decrypt the encrypted payload.
// If you have the original emulator DLL: disassemble sub_xxx (key setup),
// extract the 6 key immediates, implement ComputePageKey() below.
//
// For now, this returns false (encryption/decryption unavailable).
// Use --no-veh with the pre-decrypted dump.bin to bypass this.
static bool ComputePageKey(uint32_t pageIdx,
                            uint8_t  outKey[32],
                            uint8_t  outNonce[12]) noexcept
{
    // <UNKNOWN — needs live extraction from original emulator .text>
    // Sample structure to implement once key schedule is reversed:
    //
    // static const uint64_t kKeyImm0 = 0x????????????????ULL; // from guide step 5
    // static const uint64_t kKeyImm1 = 0x????????????????ULL;
    // ... (6 immediates from stack frame at [rbx+0x228..0x258])
    //
    // Build key from immediates + pageIdx as nonce counter.
    (void)pageIdx; (void)outKey; (void)outNonce;
    return false;
}

static std::atomic<bool> g_running{ true };

static BOOL WINAPI CtrlHandler(DWORD ctrl) {
    if (ctrl == CTRL_C_EVENT || ctrl == CTRL_CLOSE_EVENT) {
        g_running.store(false);
        return TRUE;
    }
    return FALSE;
}

// ---- Entry point ----
int wmain(int argc, wchar_t* argv[]) {
    std::wstring payloadPath;
    std::string  sectionName  = ".boot";
    uint64_t     entryRva     = 0xC50000; // <from guide — specific to Volt/Cosmic emulator>
    std::wstring victimDll;
    bool         silent       = false;
    bool         noVeh        = false;

    for (int i = 1; i < argc; ++i) {
        std::wstring arg(argv[i]);
        if      (arg == L"--silent")                      silent = true;
        else if (arg == L"--no-veh")                      noVeh  = true;
        else if (arg == L"--payload"  && i+1 < argc) payloadPath  = argv[++i];
        else if (arg == L"--victim"   && i+1 < argc) victimDll    = argv[++i];
        else if (arg == L"--section"  && i+1 < argc) {
            std::wstring ws(argv[++i]);
            sectionName.assign(ws.begin(), ws.end());
        }
        else if (arg == L"--entry-rva" && i+1 < argc) {
            entryRva = wcstoull(argv[++i], nullptr, 16);
        }
    }

    if (silent) {
        HWND con = GetConsoleWindow();
        if (con) ShowWindow(con, SW_HIDE);
    }

    SetConsoleCtrlHandler(CtrlHandler, TRUE);

    // ---- Locate payload ----
    if (payloadPath.empty()) {
        payloadPath = FindRobloxInstall();
        if (payloadPath.empty()) {
            std::wcerr << L"[HyperionEmulator] Cannot locate RobloxPlayerBeta.exe. "
                          L"Use --payload <path>.\n";
            return 1;
        }
        // RobloxPlayerBeta.exe has Hyperion code in .text; .boot may not exist.
        // <UNKNOWN entry RVA for RobloxPlayerBeta.exe — set --entry-rva from dump analysis>
        sectionName = ".text";
        std::wcout << L"[HyperionEmulator] Auto-detected Roblox: " << payloadPath << L"\n";
        std::wcout << L"[HyperionEmulator] WARNING: --entry-rva is 0x"
                   << std::hex << entryRva << std::dec
                   << L" (default from guide — may be WRONG for RobloxPlayerBeta.exe).\n"
                      L"  Measure the real Hyperion entry RVA from dump.bin using IDA/Ghidra\n"
                      L"  and pass it with --entry-rva.\n";
    }

    std::vector<uint8_t> pe = ReadFile(payloadPath);
    if (pe.empty()) {
        std::wcerr << L"[HyperionEmulator] Failed to read payload: " << payloadPath << L"\n";
        return 1;
    }
    std::wcout << L"[HyperionEmulator] Loaded payload: " << pe.size() << L" bytes.\n";

    // ---- Find section ----
    auto [secOff, secSize] = FindSection(pe, sectionName.c_str());
    if (secSize == 0 && sectionName != ".text") {
        std::wcerr << L"[HyperionEmulator] Section '"
                   << std::wstring(sectionName.begin(), sectionName.end())
                   << L"' not found in PE. Try --section .text.\n";
        return 1;
    }
    std::wcout << L"[HyperionEmulator] Section '"
               << std::wstring(sectionName.begin(), sectionName.end())
               << L"' at offset 0x" << std::hex << secOff
               << L", size 0x" << secSize << std::dec << L"\n";

    // ---- Allocate executable region for payload ----
    void* payloadMem = VirtualAlloc(nullptr, pe.size(),
                                    MEM_COMMIT | MEM_RESERVE,
                                    PAGE_READWRITE);
    if (!payloadMem) {
        std::wcerr << L"[HyperionEmulator] VirtualAlloc failed: " << GetLastError() << L"\n";
        return 1;
    }
    memcpy(payloadMem, pe.data(), pe.size());

    if (!noVeh) {
        // ---- Install VEH runtime ----
        // The decrypt callback: ComputePageKey → ChaCha20Crypt.
        VehRuntime::SetDecryptFn([](uint8_t* page, size_t size, uint32_t idx) -> bool {
            uint8_t key[32]{}, nonce[12]{};
            if (!ComputePageKey(idx, key, nonce)) {
                // Key derivation not implemented — skip decryption (page stays encrypted).
                // Pages will fault repeatedly until implemented. NOT a crash.
                return false;
            }
            ChaCha20Crypt(key, nonce, 0, page, size);
            return true;
        });

        if (!VehRuntime::Install(payloadMem)) {
            std::wcerr << L"[HyperionEmulator] VEH install failed.\n";
            VirtualFree(payloadMem, 0, MEM_RELEASE);
            return 1;
        }
        std::wcout << L"[HyperionEmulator] VEH runtime installed.\n";

        // Mark the payload section non-executable so the first access triggers the VEH.
        if (secSize > 0) {
            DWORD dummy = 0;
            VirtualProtect(static_cast<uint8_t*>(payloadMem) + secOff,
                           secSize, PAGE_NOACCESS, &dummy);
        }
    } else {
        // Pre-decrypted path (--no-veh): just make the section executable.
        if (secSize > 0) {
            DWORD dummy = 0;
            VirtualProtect(static_cast<uint8_t*>(payloadMem) + secOff,
                           secSize, PAGE_EXECUTE_READ, &dummy);
        }
        std::wcout << L"[HyperionEmulator] Pre-decrypted mode (no VEH).\n";
    }

    // ---- Generate token + write registry ----
    uint8_t token[16]{};
    if (!Ipc::GenerateToken(token)) {
        std::wcerr << L"[HyperionEmulator] Token generation failed.\n";
        VirtualFree(payloadMem, 0, MEM_RELEASE);
        return 1;
    }
    std::wstring pipeName = Ipc::MakePipeName(token);
    if (!Ipc::WriteRegistryConfig(pipeName, 16, token)) {
        std::wcerr << L"[HyperionEmulator] Failed to write registry config.\n";
    }
    std::wcout << L"[HyperionEmulator] Registry config written.\n";

    // ---- Start IPC server ----
    Ipc::PipeServer ipcServer;
    ipcServer.SetQueryHandler([](const std::vector<uint8_t>& q) -> std::vector<uint8_t> {
        // Hyperion relay: forward q to the native Hyperion instance and return response.
        // Currently returns a placeholder "clean" acknowledgment.
        // <TODO: wire up to Hyperion's actual network/IPC response functions>
        return { 0x01 }; // placeholder "clean" response
    });

    if (!ipcServer.Start(pipeName, token)) {
        std::wcerr << L"[HyperionEmulator] Pipe server start failed: " << GetLastError() << L"\n";
        Ipc::ClearRegistryConfig();
        VirtualFree(payloadMem, 0, MEM_RELEASE);
        return 1;
    }
    std::wcout << L"[HyperionEmulator] IPC server listening on: " << pipeName << L"\n";

    // ---- Trigger Hyperion entry point ----
    uint64_t entryAddr = reinterpret_cast<uint64_t>(payloadMem) + entryRva;
    if (entryRva != 0 && entryRva < pe.size()) {
        std::wcout << L"[HyperionEmulator] Triggering Hyperion entry at RVA 0x"
                   << std::hex << entryRva << std::dec
                   << L" (VA 0x" << std::hex << entryAddr << std::dec << L")...\n";

        // Spawn a thread to trigger the entry point.
        // The VEH will handle the first access fault and decrypt the page.
        HANDLE hEntry = CreateThread(nullptr, 0,
            [](LPVOID param) -> DWORD {
                // jmp to entry — the VEH fires, decrypts the page, resumes.
                auto fn = reinterpret_cast<DWORD(WINAPI*)(LPVOID)>(param);
                __try { fn(nullptr); }
                __except (EXCEPTION_EXECUTE_HANDLER) { /* absorb crash on wrong RVA */ }
                return 0;
            },
            reinterpret_cast<LPVOID>(entryAddr), 0, nullptr);

        if (hEntry) CloseHandle(hEntry);
        else std::wcerr << L"[HyperionEmulator] Warning: CreateThread for entry failed.\n";
    } else {
        std::wcout << L"[HyperionEmulator] entry-rva is 0 or out of range — Hyperion NOT started.\n"
                      L"  Set the correct --entry-rva to trigger execution.\n";
    }

    // ---- Main loop ----
    std::wcout << L"[HyperionEmulator] Running. Ctrl-C to exit.\n";
    while (g_running.load()) {
        Sleep(500);
    }

    // ---- Cleanup ----
    std::wcout << L"[HyperionEmulator] Shutting down...\n";
    ipcServer.Stop();
    Ipc::ClearRegistryConfig();
    VehRuntime::Uninstall();
    VirtualFree(payloadMem, 0, MEM_RELEASE);
    return 0;
}
