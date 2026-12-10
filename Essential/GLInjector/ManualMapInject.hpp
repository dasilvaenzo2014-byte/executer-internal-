#pragma once

#include <filesystem>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

// Hyperion blocks remote LoadLibraryA / unsigned modules in the PEB list.
// Manual-map: MEM_IMAGE (ntdll-backed) + APC / code-cave / shellcode → ModInit.
bool InjectManualMap(DWORD pid, const std::filesystem::path& dllPath);

// 2026-12-09: CreateRemoteThread-based LoadLibraryA is blocked outright (confirmed
// live: "not in module list", pipe never comes up, but Roblox does NOT crash --
// clean rejection, not a kill). The manual-map/ModInit hijack above DOES get code
// execution (confirmed: "entry returned OK") but Roblox is silently killed ~15-20s
// later with zero WER event and zero GLInternal.log output -- consistent with a
// periodic integrity scan flagging the unregistered SEC_IMAGE region, not a crash
// in our code. This combines what already works from each: hijacks an existing
// thread (same proven technique as the manual-map path, so no CreateRemoteThread
// call to be blocked) but the stub calls the REAL kernel32!LoadLibraryA with the
// DLL's path on disk, so the actual Windows loader does everything (TLS, security
// cookie, exception tables, module-list registration) -- the resulting module
// looks like any normally-loaded DLL instead of a floating unregistered mapping.
// No Roblox-specific offset needed: LoadLibraryA is resolved locally via
// GetProcAddress(kernel32.dll) since kernel32 sits at the same base in every
// process within the same boot session.
bool InjectHijackLoadLibrary(DWORD pid, const std::filesystem::path& dllPath);