#pragma once
// Module stomping — map our emulator PE over a legitimate Windows DLL
// in a clean host process so Hyperion's integrity scan sees file-backed pages.
//
// Method: NtCreateSection(SEC_IMAGE) on the victim DLL file, then
// NtMapViewOfSection into self, overwrite the mapped view with our PE bytes,
// then map again into the target process (or use the already-stomped mapping).
// Requires the victim DLL to be >= the emulator's image size.
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <filesystem>
#include <string>
#include <vector>

namespace HyperionEmulator {
namespace ModuleStomp {

struct StompResult {
    HANDLE  targetProcess = nullptr; // handle to the host process (owned)
    void*   remoteBase    = nullptr; // base address of the stomped mapping in target
    bool    ok            = false;
    DWORD   lastError     = 0;
};

// Spawn a clean host process (imagePath e.g. L"C:\\Windows\\System32\\svchost.exe"
// or L"C:\\Windows\\explorer.exe") suspended, stomp a suitable loaded DLL in it
// with `payload` bytes, then resume. The stomped region will appear as the victim DLL.
// victimDll: short name e.g. L"winmm.dll" (must be >= payload.size() after alignment).
// Returns the process handle (caller owns it) and the remote base.
StompResult StompIntoCleanHost(
    const std::wstring&    hostImagePath,
    const std::wstring&    victimDll,
    const std::vector<uint8_t>& payload);

// Simpler: stomp a DLL already loaded in an EXISTING process (target must have victimDll).
StompResult StompIntoProcess(
    HANDLE                      targetProcess,
    const std::wstring&         victimDll,
    const std::vector<uint8_t>& payload);

// Find the base address of a named module in a remote process.
void* FindRemoteModuleBase(HANDLE process, const wchar_t* moduleName);

// Find a victim DLL loaded in `process` that is >= minSize bytes in its mapped image.
// Prefers non-essential DLLs: winmm, version, mswsock, wintrust, cryptbase.
std::wstring FindVictimDll(HANDLE process, size_t minSize);

} // namespace ModuleStomp
} // namespace HyperionEmulator
