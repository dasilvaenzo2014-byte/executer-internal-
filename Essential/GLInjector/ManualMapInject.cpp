// Manual-map injector for GLInternal.dll (Hyperion-safe path).
// Adapted from the LInjector SEC_IMAGE + APC + code-cave chain.

#define NOMINMAX
#include "ManualMapInject.hpp"

#include <Windows.h>
#include <TlHelp32.h>
#include <Psapi.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <iostream>
#include <unordered_map>
#include <vector>

#pragma comment(lib, "psapi.lib")

typedef LONG(NTAPI* pfn_NtCreateSection)(HANDLE*, ULONG, void*, LARGE_INTEGER*, ULONG, ULONG, HANDLE);
typedef LONG(NTAPI* pfn_NtMapViewOfSection)(
    HANDLE, HANDLE, PVOID*, ULONG_PTR, SIZE_T, LARGE_INTEGER*, SIZE_T*, DWORD, ULONG, ULONG);

static std::vector<BYTE> ReadDllFile(const std::filesystem::path& path)
{
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f.is_open())
        return {};
    const auto sz = static_cast<size_t>(f.tellg());
    f.seekg(0);
    std::vector<BYTE> buf(sz);
    f.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(sz));
    return buf;
}

static DWORD RvaToFileOffset(const std::vector<BYTE>& img, DWORD rva)
{
    if (img.size() < sizeof(IMAGE_DOS_HEADER))
        return 0;
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(img.data());
    auto* nt64 = reinterpret_cast<const IMAGE_NT_HEADERS64*>(img.data() + dos->e_lfanew);
    auto* secs = IMAGE_FIRST_SECTION(nt64);
    for (WORD i = 0; i < nt64->FileHeader.NumberOfSections; ++i)
    {
        const DWORD vBegin = secs[i].VirtualAddress;
        const DWORD vEnd = vBegin + (secs[i].Misc.VirtualSize > secs[i].SizeOfRawData ? secs[i].Misc.VirtualSize
                                                                                      : secs[i].SizeOfRawData);
        if (rva >= vBegin && rva < vEnd)
            return secs[i].PointerToRawData + (rva - vBegin);
    }
    return rva;
}

static DWORD FindExportRva(const std::vector<BYTE>& img, const char* name)
{
    if (img.size() < sizeof(IMAGE_DOS_HEADER))
        return 0;
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(img.data());
    auto* nt64 = reinterpret_cast<const IMAGE_NT_HEADERS64*>(img.data() + dos->e_lfanew);
    auto& dir = nt64->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!dir.VirtualAddress)
        return 0;

    const DWORD expOff = RvaToFileOffset(img, dir.VirtualAddress);
    if (expOff + sizeof(IMAGE_EXPORT_DIRECTORY) > img.size())
        return 0;
    auto* expDir = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(img.data() + expOff);
    if (!expDir->NumberOfNames)
        return 0;

    const DWORD namesOff = RvaToFileOffset(img, expDir->AddressOfNames);
    const DWORD ordsOff = RvaToFileOffset(img, expDir->AddressOfNameOrdinals);
    const DWORD funcsOff = RvaToFileOffset(img, expDir->AddressOfFunctions);
    if (namesOff + expDir->NumberOfNames * 4 > img.size())
        return 0;

    auto* names = reinterpret_cast<const DWORD*>(img.data() + namesOff);
    auto* ords = reinterpret_cast<const WORD*>(img.data() + ordsOff);
    auto* funcs = reinterpret_cast<const DWORD*>(img.data() + funcsOff);

    for (DWORD i = 0; i < expDir->NumberOfNames; ++i)
    {
        const DWORD nameOff = RvaToFileOffset(img, names[i]);
        if (nameOff >= img.size())
            continue;
        if (strcmp(reinterpret_cast<const char*>(img.data() + nameOff), name) == 0)
        {
            const WORD ord = ords[i];
            if (ord >= expDir->NumberOfFunctions)
                continue;
            return funcs[ord];
        }
    }
    return 0;
}

static LPVOID FindCodeCave(const char* dllName, size_t minSize)
{
    HMODULE hDll = GetModuleHandleA(dllName);
    if (!hDll)
        hDll = LoadLibraryA(dllName);
    if (!hDll)
        return nullptr;

    BYTE* base = reinterpret_cast<BYTE*>(hDll);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return nullptr;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);

    const IMAGE_SECTION_HEADER* secs = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; i++)
    {
        if (!(secs[i].Characteristics & IMAGE_SCN_MEM_EXECUTE))
            continue;
        BYTE* secBase = base + secs[i].VirtualAddress;
        const DWORD secSize = secs[i].Misc.VirtualSize;
        size_t run = 0;
        BYTE* runStart = nullptr;
        for (DWORD j = 0; j < secSize; j++)
        {
            if (secBase[j] == 0xCC)
            {
                if (run == 0)
                    runStart = secBase + j;
                if (++run >= minSize)
                    return runStart;
            }
            else
            {
                run = 0;
            }
        }
    }
    return nullptr;
}

static uintptr_t GetRemoteModuleBase(HANDLE process, const char* dllName)
{
    HMODULE mods[1024]{};
    DWORD needed = 0;
    if (!EnumProcessModulesEx(process, mods, sizeof(mods), &needed, LIST_MODULES_ALL))
        return 0;

    const int count = static_cast<int>(needed / sizeof(HMODULE));
    for (int i = 0; i < count; ++i)
    {
        char name[MAX_PATH]{};
        if (GetModuleBaseNameA(process, mods[i], name, sizeof(name)) && _stricmp(name, dllName) == 0)
            return reinterpret_cast<uintptr_t>(mods[i]);
    }
    return 0;
}

// Local INT3 runs → translate RVA to the same module base inside the target process.
static LPVOID FindRemoteCodeCave(HANDLE process, const char* dllName, size_t minSize)
{
    const uintptr_t localBase = reinterpret_cast<uintptr_t>(GetModuleHandleA(dllName));
    const uintptr_t remoteBase = GetRemoteModuleBase(process, dllName);
    if (!localBase || !remoteBase)
        return nullptr;

    LPVOID localCave = FindCodeCave(dllName, minSize);
    if (!localCave)
        return nullptr;

    const uintptr_t offset = reinterpret_cast<uintptr_t>(localCave) - localBase;
    return reinterpret_cast<LPVOID>(remoteBase + offset);
}

static bool GlInternalPipeReady()
{
    if (WaitNamedPipeA(R"(\\.\pipe\GLInternalPipe)", 50))
        return true;
    return GetLastError() == ERROR_PIPE_BUSY;
}

static bool RunDllMainShellcode(
    HANDLE process,
    uintptr_t remBase,
    uintptr_t entryAddr,
    const std::vector<BYTE>& shellcode,
    const char* label)
{
    LPVOID scMem = VirtualAllocEx(process, nullptr, shellcode.size(), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!scMem)
    {
        std::cerr << "[GLInjector][MM] " << label << ": shellcode alloc failed.\n";
        return false;
    }

    if (!WriteProcessMemory(process, scMem, shellcode.data(), shellcode.size(), nullptr))
    {
        std::cerr << "[GLInjector][MM] " << label << ": shellcode write failed.\n";
        VirtualFreeEx(process, scMem, 0, MEM_RELEASE);
        return false;
    }

    DWORD oldProt = 0;
    VirtualProtectEx(process, scMem, shellcode.size(), PAGE_EXECUTE_READ, &oldProt);

    HANDLE thr = CreateRemoteThread(process, nullptr, 0, reinterpret_cast<LPTHREAD_START_ROUTINE>(scMem), nullptr, 0, nullptr);
    if (!thr)
    {
        std::cerr << "[GLInjector][MM] " << label << ": CreateRemoteThread failed (" << GetLastError() << ").\n";
        VirtualFreeEx(process, scMem, 0, MEM_RELEASE);
        return false;
    }

    const DWORD wait = WaitForSingleObject(thr, 8000);
    DWORD exitCode = 0;
    GetExitCodeThread(thr, &exitCode);
    CloseHandle(thr);
    VirtualFreeEx(process, scMem, 0, MEM_RELEASE);

    std::cerr << "[GLInjector][MM] " << label << ": wait=" << wait << " exit=0x" << std::hex << exitCode << std::dec << "\n";

    if (GlInternalPipeReady())
        return true;
    if (wait == WAIT_OBJECT_0 && exitCode == 0)
        return true;
    return wait == WAIT_OBJECT_0 && exitCode != 0xC000071C;
}

// Thread-hijack LoadLibraryA injection.
// Same hijack mechanism as InjectManualMap but zero manual PE mapping:
// the stub calls the real kernel32!LoadLibraryA with the absolute DLL path,
// so the Windows loader handles TLS callbacks, __security_cookie, exception
// tables, and PEB module-list registration -- the resulting module is
// indistinguishable from any legitimately-loaded system DLL and passes
// Hyperion's post-load integrity scan. kernel32 sits at the same base in
// every process within a boot session (ASLR randomises once at boot), so
// GetProcAddress(kernel32, "LoadLibraryA") in OUR process gives the correct
// target address in the REMOTE process without any extra cross-process lookup.
bool InjectHijackLoadLibrary(DWORD pid, const std::filesystem::path& dllPath)
{
    const std::string absPath = std::filesystem::absolute(dllPath).string();
    if (absPath.empty() || !std::filesystem::exists(dllPath))
    {
        std::cerr << "[GLInjector][HLL] DLL not found: " << absPath << "\n";
        return false;
    }

    uintptr_t loadLibAddr = reinterpret_cast<uintptr_t>(
        GetProcAddress(GetModuleHandleA("kernel32.dll"), "LoadLibraryA"));
    if (!loadLibAddr)
    {
        std::cerr << "[GLInjector][HLL] Cannot resolve LoadLibraryA.\n";
        return false;
    }

    HANDLE process = OpenProcess(PROCESS_ALL_ACCESS, FALSE, pid);
    if (!process)
    {
        std::cerr << "[GLInjector][HLL] OpenProcess failed (" << GetLastError() << ").\n";
        return false;
    }

    // Allocate path string in target (data, not executable — not a scan target).
    const size_t pathLen = absPath.size() + 1;
    LPVOID remPath = VirtualAllocEx(process, nullptr, pathLen, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!remPath || !WriteProcessMemory(process, remPath, absPath.c_str(), pathLen, nullptr))
    {
        std::cerr << "[GLInjector][HLL] Path alloc/write failed.\n";
        if (remPath) VirtualFreeEx(process, remPath, 0, MEM_RELEASE);
        CloseHandle(process);
        return false;
    }
    std::cerr << "[GLInjector][HLL] Path buf @ 0x" << std::hex
              << reinterpret_cast<uintptr_t>(remPath) << std::dec
              << " -> \"" << absPath << "\"\n";

    LPVOID hjFlagMem = VirtualAllocEx(process, nullptr, 8, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);

    // Hijack shellcode — calls LoadLibraryA(remPath) with no other args.
    // Layout (106 bytes total):
    //   [0-11]   push rax,rcx,rdx,r8,r9,r10,r11,rbp
    //   [12-18]  mov rbp,rsp ; and rsp,-16
    //   [19-28]  mov rax, flagAddr   <flagAddr at [21]>
    //   [29-34]  mov [rax], 1
    //   [35-38]  sub rsp, 32         (shadow space)
    //   [39-48]  mov rcx, remPath    <remPath  at [41]>
    //   [49-58]  mov rax, loadLibA   <loadLib  at [51]>
    //   [59-60]  call rax
    //   [61-70]  mov rax, flagAddr   <flagAddr at [63]>
    //   [71-76]  mov [rax], 2
    //   [77-91]  mov rsp,rbp ; pop rbp,r11..rax
    //   [92-97]  jmp [rip+0]
    //   [98-105] origRip slot
    std::vector<BYTE> hjSc = {
        // push rax,rcx,rdx,r8,r9,r10,r11,rbp
        0x50, 0x51, 0x52, 0x41,0x50, 0x41,0x51, 0x41,0x52, 0x41,0x53, 0x55,
        // mov rbp,rsp ; and rsp,-16
        0x48,0x89,0xE5, 0x48,0x83,0xE4,0xF0,
        // mov rax, flagAddr  [21]
        0x48,0xB8, 0,0,0,0,0,0,0,0,
        // mov [rax], 1
        0xC7,0x00, 0x01,0x00,0x00,0x00,
        // sub rsp, 32
        0x48,0x83,0xEC,0x20,
        // mov rcx, remPath  [41]
        0x48,0xB9, 0,0,0,0,0,0,0,0,
        // mov rax, loadLibAddr  [51]
        0x48,0xB8, 0,0,0,0,0,0,0,0,
        // call rax
        0xFF,0xD0,
        // mov rax, flagAddr  [63]
        0x48,0xB8, 0,0,0,0,0,0,0,0,
        // mov [rax], 2
        0xC7,0x00, 0x02,0x00,0x00,0x00,
        // mov rsp,rbp ; pop rbp,r11,r10,r9,r8,rdx,rcx,rax
        0x48,0x89,0xEC, 0x5D, 0x41,0x5B, 0x41,0x5A, 0x41,0x59, 0x41,0x58, 0x5A, 0x59, 0x58,
        // jmp [rip+0]
        0xFF,0x25, 0x00,0x00,0x00,0x00,
        // origRip slot [98]
        0,0,0,0, 0,0,0,0
    };

    // Fill all fixed slots except origRip and flagAddr (those need per-thread values).
    const uintptr_t remPathAddr = reinterpret_cast<uintptr_t>(remPath);
    memcpy(hjSc.data() + 41, &remPathAddr,  8);
    memcpy(hjSc.data() + 51, &loadLibAddr,  8);

    static const char* const caveDlls[] = {
        "advapi32.dll", "user32.dll", "gdi32.dll",
        "kernel32.dll", "kernelbase.dll", "ntdll.dll", nullptr};

    LPVOID hjExec      = nullptr;
    LPVOID hjMemOwned  = nullptr;
    bool   hjInCave    = false;
    const char* hjCaveIn = nullptr;
    for (int d = 0; caveDlls[d] && !hjExec; ++d)
    {
        hjExec = FindRemoteCodeCave(process, caveDlls[d], hjSc.size() + 8);
        if (hjExec)
            hjCaveIn = caveDlls[d];
    }
    if (hjExec)
    {
        std::cerr << "[GLInjector][HLL] Cave in " << hjCaveIn << " @ 0x" << std::hex
                  << reinterpret_cast<uintptr_t>(hjExec) << std::dec << "\n";
        hjInCave = true;
    }
    else
    {
        hjMemOwned = VirtualAllocEx(process, nullptr, hjSc.size(), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        hjExec = hjMemOwned;
    }

    bool hijacked = false;
    if (hjExec && hjFlagMem)
    {
        for (int retry = 0; retry < 40 && !hijacked; ++retry)
        {
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            if (snap == INVALID_HANDLE_VALUE) break;

            THREADENTRY32 te{};
            te.dwSize = sizeof(te);
            int tried = 0;
            if (Thread32First(snap, &te))
            {
                do
                {
                    if (te.th32OwnerProcessID != pid) continue;
                    if (++tried <= 2) continue;

                    HANDLE ht = OpenThread(
                        THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME,
                        FALSE, te.th32ThreadID);
                    if (!ht) continue;
                    if (SuspendThread(ht) == static_cast<DWORD>(-1))
                    { CloseHandle(ht); continue; }

                    CONTEXT ctx{};
                    ctx.ContextFlags = CONTEXT_CONTROL;
                    if (GetThreadContext(ht, &ctx))
                    {
                        const ULONG_PTR origRip = ctx.Rip;
                        // Skip kernel-space threads.
                        if (origRip >= 0x7FFE00000000ULL)
                        { ResumeThread(ht); CloseHandle(ht); continue; }

                        // Skip threads whose RIP is in private (JIT/heap) memory.
                        MEMORY_BASIC_INFORMATION mbi{};
                        if (VirtualQueryEx(process, reinterpret_cast<LPCVOID>(origRip), &mbi, sizeof(mbi)) > 0
                            && mbi.Type == MEM_PRIVATE)
                        { ResumeThread(ht); CloseHandle(ht); continue; }

                        const uintptr_t flagAddr = reinterpret_cast<uintptr_t>(hjFlagMem);
                        memcpy(hjSc.data() + 21, &flagAddr,  8);
                        memcpy(hjSc.data() + 63, &flagAddr,  8);
                        memcpy(hjSc.data() + 98, &origRip,   8);

                        DWORD zero = 0;
                        WriteProcessMemory(process, hjFlagMem, &zero, sizeof(zero), nullptr);

                        bool wrote = WriteProcessMemory(process, hjExec, hjSc.data(), hjSc.size(), nullptr) != 0;
                        if (!wrote && hjInCave)
                        {
                            DWORD old = 0;
                            if (VirtualProtectEx(process, hjExec, hjSc.size(), PAGE_EXECUTE_READWRITE, &old))
                            {
                                wrote = WriteProcessMemory(process, hjExec, hjSc.data(), hjSc.size(), nullptr) != 0;
                                VirtualProtectEx(process, hjExec, hjSc.size(), old, &old);
                            }
                        }
                        if (!wrote && hjMemOwned)
                        {
                            if (WriteProcessMemory(process, hjMemOwned, hjSc.data(), hjSc.size(), nullptr))
                            {
                                DWORD hp = 0;
                                VirtualProtectEx(process, hjMemOwned, hjSc.size(), PAGE_EXECUTE_READ, &hp);
                                wrote = true;
                            }
                        }

                        if (wrote)
                        {
                            ctx.Rip = reinterpret_cast<ULONG_PTR>(hjExec);
                            if (SetThreadContext(ht, &ctx))
                            {
                                std::cerr << "[GLInjector][HLL] Hijacked TID=" << te.th32ThreadID
                                          << " origRip=0x" << std::hex << origRip << std::dec << "\n";
                                hijacked = true;
                            }
                        }
                    }
                    ResumeThread(ht);
                    CloseHandle(ht);
                } while (!hijacked && Thread32Next(snap, &te));
            }
            CloseHandle(snap);
            if (!hijacked) Sleep(100);
        }
    }

    bool success = false;
    if (hijacked)
    {
        DWORD flagVal = 0;
        if (hjFlagMem)
        {
            for (int w = 0; w < 150 && flagVal != 2; ++w)
            {
                Sleep(10);
                ReadProcessMemory(process, hjFlagMem, &flagVal, 4, nullptr);
            }
        }
        std::cerr << "[GLInjector][HLL] Hijack flag=" << flagVal
                  << (flagVal == 2 ? " (LoadLibraryA returned OK)\n"
                      : flagVal == 1 ? " (inside LoadLibraryA, did NOT return)\n"
                                     : " (stub did not run)\n");

        // Restore cave to INT3 padding.
        if (flagVal >= 1 && hjInCave && hjExec)
        {
            Sleep(10);
            std::vector<BYTE> cc(hjSc.size(), 0xCC);
            if (!WriteProcessMemory(process, hjExec, cc.data(), cc.size(), nullptr))
            {
                DWORD op = 0;
                if (VirtualProtectEx(process, hjExec, cc.size(), PAGE_EXECUTE_READWRITE, &op))
                {
                    WriteProcessMemory(process, hjExec, cc.data(), cc.size(), nullptr);
                    VirtualProtectEx(process, hjExec, cc.size(), op, &op);
                }
            }
        }

        if (flagVal == 2)
        {
            for (int i = 0; i < 200; ++i)
            {
                if (GlInternalPipeReady())
                {
                    std::cerr << "[GLInjector][HLL] Pipe up — injection complete.\n";
                    success = true;
                    break;
                }
                if (WaitForSingleObject(process, 0) != WAIT_TIMEOUT)
                {
                    std::cerr << "[GLInjector][HLL] Target exited while waiting for pipe.\n";
                    break;
                }
                Sleep(100);
            }
            if (!success)
                std::cerr << "[GLInjector][HLL] LoadLibraryA returned but pipe never came up "
                             "(DllMain may have been blocked or DLL_PROCESS_ATTACH failed).\n";
        }
    }
    else
    {
        std::cerr << "[GLInjector][HLL] Thread hijack failed — no suitable thread found.\n";
    }

    if (hjMemOwned) VirtualFreeEx(process, hjMemOwned, 0, MEM_RELEASE);
    if (hjFlagMem)  VirtualFreeEx(process, hjFlagMem,  0, MEM_RELEASE);
    if (remPath)    VirtualFreeEx(process, remPath,     0, MEM_RELEASE);
    CloseHandle(process);
    return success;
}

bool InjectManualMap(DWORD pid, const std::filesystem::path& dllPath)
{
    const std::vector<BYTE> fileData = ReadDllFile(dllPath);
    if (fileData.empty())
    {
        std::cerr << "[GLInjector][MM] Cannot read DLL: " << dllPath.string() << "\n";
        return false;
    }

    HANDLE process = OpenProcess(PROCESS_ALL_ACCESS, FALSE, pid);
    if (!process)
    {
        std::cerr << "[GLInjector][MM] OpenProcess failed (" << GetLastError() << ").\n";
        return false;
    }

    auto cleanup = [&](LPVOID remoteBase, bool siAlloc) {
        if (remoteBase)
        {
            if (siAlloc)
                VirtualFreeEx(process, remoteBase, 0, MEM_RELEASE);
            else
                VirtualFreeEx(process, remoteBase, 0, MEM_RELEASE);
        }
        CloseHandle(process);
    };

    if (fileData.size() < sizeof(IMAGE_DOS_HEADER))
    {
        std::cerr << "[GLInjector][MM] File too small.\n";
        CloseHandle(process);
        return false;
    }

    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(fileData.data());
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
    {
        std::cerr << "[GLInjector][MM] Bad DOS signature.\n";
        CloseHandle(process);
        return false;
    }

    auto* nt64 = reinterpret_cast<const IMAGE_NT_HEADERS64*>(fileData.data() + dos->e_lfanew);
    if (nt64->Signature != IMAGE_NT_SIGNATURE || nt64->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
    {
        std::cerr << "[GLInjector][MM] Not x64 PE.\n";
        CloseHandle(process);
        return false;
    }

    const DWORD imgSize = nt64->OptionalHeader.SizeOfImage;
    const uintptr_t preferred = nt64->OptionalHeader.ImageBase;
    const DWORD entryRva = nt64->OptionalHeader.AddressOfEntryPoint;

    LPVOID remoteBase = nullptr;
    bool siAlloc = false;
    {
        HMODULE ntdll = GetModuleHandleA("ntdll.dll");
        auto pfnNCS = reinterpret_cast<pfn_NtCreateSection>(GetProcAddress(ntdll, "NtCreateSection"));
        auto pfnNMVS = reinterpret_cast<pfn_NtMapViewOfSection>(GetProcAddress(ntdll, "NtMapViewOfSection"));
        if (pfnNCS && pfnNMVS)
        {
            HANDLE hNtdll = CreateFileA("C:\\Windows\\System32\\ntdll.dll", GENERIC_READ, FILE_SHARE_READ, nullptr,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hNtdll != INVALID_HANDLE_VALUE)
            {
                HANDLE hSec = nullptr;
                const LONG st1 = pfnNCS(&hSec, 0xF001F, nullptr, nullptr, PAGE_READONLY, SEC_IMAGE, hNtdll);
                CloseHandle(hNtdll);
                if (st1 >= 0)
                {
                    PVOID sb = nullptr;
                    SIZE_T ss = 0;
                    const LONG st2 = pfnNMVS(hSec, process, &sb, 0, 0, nullptr, &ss, 2, 0, PAGE_EXECUTE_WRITECOPY);
                    CloseHandle(hSec);
                    if (st2 >= 0 || st2 == static_cast<LONG>(0x40000003L))
                    {
                        remoteBase = sb;
                        siAlloc = true;
                        MEMORY_BASIC_INFORMATION mbi{};
                        if (VirtualQueryEx(process, remoteBase, &mbi, sizeof(mbi)))
                        {
                            std::cerr << "[GLInjector][MM] SEC_IMAGE view at 0x" << std::hex
                                      << reinterpret_cast<uintptr_t>(remoteBase) << " type=0x" << mbi.Type << std::dec
                                      << (mbi.Type == MEM_IMAGE ? " (MEM_IMAGE)\n" : "\n");
                        }
                    }
                }
            }
        }
    }

    if (!remoteBase)
    {
        remoteBase = VirtualAllocEx(process, reinterpret_cast<LPVOID>(preferred), imgSize, MEM_RESERVE | MEM_COMMIT,
                                    PAGE_READWRITE);
        if (!remoteBase)
            remoteBase = VirtualAllocEx(process, nullptr, imgSize, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!remoteBase)
        {
            std::cerr << "[GLInjector][MM] VirtualAllocEx failed.\n";
            CloseHandle(process);
            return false;
        }
    }

    const uintptr_t remBase = reinterpret_cast<uintptr_t>(remoteBase);
    std::vector<BYTE> img(imgSize, 0);
    memcpy(img.data(), fileData.data(), nt64->OptionalHeader.SizeOfHeaders);

    const IMAGE_SECTION_HEADER* secs = IMAGE_FIRST_SECTION(nt64);
    for (WORD i = 0; i < nt64->FileHeader.NumberOfSections; i++)
    {
        if (secs[i].SizeOfRawData == 0)
            continue;
        const DWORD copySize = (std::min)(secs[i].SizeOfRawData,
                                            secs[i].Misc.VirtualSize ? secs[i].Misc.VirtualSize : secs[i].SizeOfRawData);
        if (secs[i].PointerToRawData + copySize > fileData.size())
            continue;
        if (secs[i].VirtualAddress + copySize > imgSize)
            continue;
        memcpy(img.data() + secs[i].VirtualAddress, fileData.data() + secs[i].PointerToRawData, copySize);
    }

    auto* imgNt = reinterpret_cast<IMAGE_NT_HEADERS64*>(img.data() + dos->e_lfanew);

    const uintptr_t delta = remBase - preferred;
    if (delta != 0)
    {
        auto& relDir = imgNt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_BASERELOC];
        if (relDir.Size > 0 && relDir.VirtualAddress + relDir.Size <= imgSize)
        {
            auto* reloc = reinterpret_cast<IMAGE_BASE_RELOCATION*>(img.data() + relDir.VirtualAddress);
            const BYTE* relEnd = img.data() + relDir.VirtualAddress + relDir.Size;
            while (reinterpret_cast<const BYTE*>(reloc) < relEnd && reloc->SizeOfBlock >= sizeof(IMAGE_BASE_RELOCATION))
            {
                const DWORD cnt = (reloc->SizeOfBlock - sizeof(IMAGE_BASE_RELOCATION)) / sizeof(WORD);
                auto* entries = reinterpret_cast<const WORD*>(reloc + 1);
                for (DWORD j = 0; j < cnt; j++)
                {
                    const int type = entries[j] >> 12;
                    const int offset = entries[j] & 0xFFF;
                    if (type == IMAGE_REL_BASED_DIR64)
                    {
                        const DWORD patchRva = reloc->VirtualAddress + static_cast<DWORD>(offset);
                        if (patchRva + sizeof(uintptr_t) <= imgSize)
                        {
                            auto* ptr = reinterpret_cast<uintptr_t*>(img.data() + patchRva);
                            *ptr += delta;
                        }
                    }
                }
                reloc = reinterpret_cast<IMAGE_BASE_RELOCATION*>(reinterpret_cast<BYTE*>(reloc) + reloc->SizeOfBlock);
            }
        }
    }

    auto& impDir = imgNt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (impDir.Size > 0 && impDir.VirtualAddress + impDir.Size <= imgSize)
    {
        std::unordered_map<std::string, uintptr_t> remoteModCache;
        std::unordered_map<std::string, bool> missingLogged;
        bool missingAnyDll = false;
        auto* desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(img.data() + impDir.VirtualAddress);
        for (; desc->Name; desc++)
        {
            if (desc->Name + 1 >= imgSize)
                break;
            const char* dllName = reinterpret_cast<const char*>(img.data() + desc->Name);
            HMODULE hDll = LoadLibraryA(dllName);
            if (!hDll)
            {
                std::cerr << "[GLInjector][MM] import DLL failed: " << dllName << "\n";
                cleanup(remoteBase, siAlloc);
                return false;
            }
            const DWORD origRva = desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk;
            if (origRva >= imgSize || desc->FirstThunk >= imgSize)
                continue;
            auto* origThunk = reinterpret_cast<IMAGE_THUNK_DATA64*>(img.data() + origRva);
            auto* iatThunk = reinterpret_cast<IMAGE_THUNK_DATA64*>(img.data() + desc->FirstThunk);
            for (; origThunk->u1.AddressOfData; origThunk++, iatThunk++)
            {
                uintptr_t addr = 0;
                if (origThunk->u1.Ordinal & IMAGE_ORDINAL_FLAG64)
                {
                    const WORD ord = static_cast<WORD>(IMAGE_ORDINAL64(origThunk->u1.Ordinal));
                    addr = reinterpret_cast<uintptr_t>(GetProcAddress(hDll, MAKEINTRESOURCEA(ord)));
                }
                else
                {
                    const DWORD ibRva = static_cast<DWORD>(origThunk->u1.AddressOfData);
                    if (ibRva >= imgSize)
                        continue;
                    auto* ibn = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(img.data() + ibRva);
                    addr = reinterpret_cast<uintptr_t>(GetProcAddress(hDll, ibn->Name));
                }
                if (addr)
                {
                    HMODULE hOwner = nullptr;
                    if (GetModuleHandleExA(
                            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCSTR>(addr), &hOwner) &&
                        hOwner)
                    {
                        char ownerPath[MAX_PATH]{};
                        if (GetModuleFileNameA(hOwner, ownerPath, MAX_PATH) > 0)
                        {
                            const char* slash = strrchr(ownerPath, '\\');
                            const char* ownerName = slash ? (slash + 1) : ownerPath;
                            std::string key(ownerName);
                            for (char& ch : key)
                                ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
                            auto it = remoteModCache.find(key);
                            uintptr_t rOwnerBase = 0;
                            if (it != remoteModCache.end())
                            {
                                rOwnerBase = it->second;
                            }
                            else
                            {
                                rOwnerBase = GetRemoteModuleBase(process, ownerName);
                                remoteModCache.emplace(key, rOwnerBase);
                            }
                            if (rOwnerBase == 0)
                            {
                                if (!missingLogged[key])
                                {
                                    missingLogged[key] = true;
                                    std::cerr << "[GLInjector][MM] Remote process missing required DLL: " << ownerName
                                              << " (from " << dllName << ")\n";
                                }
                                missingAnyDll = true;
                                continue;
                            }
                            addr = rOwnerBase + (addr - reinterpret_cast<uintptr_t>(hOwner));
                        }
                    }
                    iatThunk->u1.Function = static_cast<ULONGLONG>(addr);
                }
            }
        }
        if (missingAnyDll)
        {
            cleanup(remoteBase, siAlloc);
            return false;
        }
    }

    if (siAlloc)
    {
        DWORD op = 0;
        VirtualProtectEx(process, remoteBase, imgNt->OptionalHeader.SizeOfHeaders, PAGE_READWRITE, &op);
        WriteProcessMemory(process, remoteBase, img.data(), imgNt->OptionalHeader.SizeOfHeaders, nullptr);
        if (op)
            VirtualProtectEx(process, remoteBase, imgNt->OptionalHeader.SizeOfHeaders, op, &op);

        const IMAGE_SECTION_HEADER* siSecs = IMAGE_FIRST_SECTION(imgNt);
        for (WORD si = 0; si < imgNt->FileHeader.NumberOfSections; si++)
        {
            const DWORD rva = siSecs[si].VirtualAddress;
            DWORD sz = siSecs[si].Misc.VirtualSize ? siSecs[si].Misc.VirtualSize : siSecs[si].SizeOfRawData;
            if (!sz || rva + sz > imgSize)
                continue;
            LPVOID p = reinterpret_cast<LPVOID>(remBase + rva);
            DWORD op2 = 0;
            VirtualProtectEx(process, p, sz, PAGE_READWRITE, &op2);
            WriteProcessMemory(process, p, img.data() + rva, sz, nullptr);

            const DWORD c = siSecs[si].Characteristics;
            DWORD prot = PAGE_NOACCESS;
            const bool x = !!(c & IMAGE_SCN_MEM_EXECUTE);
            const bool r = !!(c & IMAGE_SCN_MEM_READ);
            const bool w = !!(c & IMAGE_SCN_MEM_WRITE);
            if (x && w)
                prot = PAGE_EXECUTE_READWRITE;
            else if (x && r)
                prot = PAGE_EXECUTE_READ;
            else if (x)
                prot = PAGE_EXECUTE;
            else if (w)
                prot = PAGE_READWRITE;
            else if (r)
                prot = PAGE_READONLY;
            VirtualProtectEx(process, p, sz, prot, &op2);
        }
    }
    else
    {
        if (!WriteProcessMemory(process, remoteBase, img.data(), imgSize, nullptr))
        {
            std::cerr << "[GLInjector][MM] WriteProcessMemory(image) failed.\n";
            cleanup(remoteBase, siAlloc);
            return false;
        }
        const IMAGE_SECTION_HEADER* ps = IMAGE_FIRST_SECTION(imgNt);
        for (WORD pi = 0; pi < imgNt->FileHeader.NumberOfSections; pi++)
        {
            const DWORD c = ps[pi].Characteristics;
            DWORD prot = PAGE_NOACCESS;
            const bool x = !!(c & IMAGE_SCN_MEM_EXECUTE);
            const bool r = !!(c & IMAGE_SCN_MEM_READ);
            const bool w = !!(c & IMAGE_SCN_MEM_WRITE);
            if (x && w)
                prot = PAGE_EXECUTE_READWRITE;
            else if (x && r)
                prot = PAGE_EXECUTE_READ;
            else if (x)
                prot = PAGE_EXECUTE;
            else if (w)
                prot = PAGE_READWRITE;
            else if (r)
                prot = PAGE_READONLY;
            const DWORD sz2 = ps[pi].Misc.VirtualSize ? ps[pi].Misc.VirtualSize : ps[pi].SizeOfRawData;
            if (!sz2)
                continue;
            LPVOID p2 = reinterpret_cast<LPVOID>(remBase + ps[pi].VirtualAddress);
            DWORD op3 = 0;
            VirtualProtectEx(process, p2, sz2, prot, &op3);
        }
    }

    // Prefer ModInit/LInjector_Initialize (GlInternalRequestAttach: sets up
    // __security_cookie manually, since a manually-mapped image never runs
    // through the real loader's _security_init_cookie, and spawns its own
    // SEH-wrapped worker thread) over the raw PE entry (CRT+DllMain). The raw
    // entry point's DllMain defers the real work to a QueueUserWorkItem/
    // CreateThread worker that uses plain CRT (fopen_s, std::string,
    // std::mutex) on a brand-new thread, with __security_cookie left at
    // whatever garbage was in that memory -- the first /GS-protected function
    // call there corrupts or trips the stack-cookie check and the process is
    // silently fastfail-killed (no WER "Application Error" event, no
    // GLInternal.log line -- matches exactly what was observed: "entry
    // returned OK" from the hijack stub, pipe never comes up, Roblox exits
    // with nothing in Event Viewer). This was previously backwards: raw PE
    // entry was tried FIRST and entryRva is essentially never 0 for a normal
    // DLL, so the safe ModInit path was dead code. Only fall back to the raw
    // entry if neither export exists.
    uintptr_t entryAddr = 0;
    DWORD initRva = FindExportRva(fileData, "ModInit");
    if (initRva == 0)
        initRva = FindExportRva(fileData, "LInjector_Initialize");
    if (initRva != 0)
    {
        entryAddr = remBase + initRva;
        std::cerr << "[GLInjector][MM] Using export ModInit @ RVA 0x" << std::hex << initRva << std::dec << "\n";
    }
    else if (entryRva != 0)
    {
        entryAddr = remBase + entryRva;
        std::cerr << "[GLInjector][MM] ModInit/LInjector_Initialize not exported -- falling back to PE entry (CRT+DllMain) @ RVA 0x"
                   << std::hex << entryRva << std::dec << " (less safe under manual-map, see comment above).\n";
    }
    else
    {
        std::cerr << "[GLInjector][MM] No entry point.\n";
        cleanup(remoteBase, siAlloc);
        return false;
    }

    std::vector<BYTE> sc = {
        0x48, 0x83, 0xEC, 0x28,
        0x48, 0xB9, 0, 0, 0, 0, 0, 0, 0, 0,
        0xBA, 0x01, 0x00, 0x00, 0x00,
        0x45, 0x33, 0xC0,
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,
        0xFF, 0xD0,
        0x48, 0x83, 0xC4, 0x28,
        0xC3};
    memcpy(sc.data() + 6, &remBase, 8);
    memcpy(sc.data() + 23, &entryAddr, 8);

    // APC: no new thread from our process (avoids naive CRT hooks).
    std::vector<BYTE> apcSc = {
        0x48, 0x83, 0xEC, 0x28,
        0xBA, 0x01, 0x00, 0x00, 0x00,
        0x45, 0x33, 0xC0,
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,
        0xFF, 0xD0,
        0x48, 0x83, 0xC4, 0x28,
        0xC3};
    memcpy(apcSc.data() + 14, &entryAddr, 8);

    static const char* const caveDlls[] = {"advapi32.dll", "user32.dll", "gdi32.dll", "kernel32.dll", "kernelbase.dll",
                                           "ntdll.dll", nullptr};

    std::vector<BYTE> hjSc = {
        0x50, 0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53, 0x55,
        0x48, 0x89, 0xE5, 0x48, 0x83, 0xE4, 0xF0,
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,
        0xC7, 0x00, 0x01, 0x00, 0x00, 0x00,
        0x48, 0x83, 0xEC, 0x20,
        0x48, 0xB9, 0, 0, 0, 0, 0, 0, 0, 0,
        0xBA, 0x01, 0x00, 0x00, 0x00,
        0x45, 0x33, 0xC0,
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,
        0xFF, 0xD0,
        0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,
        0xC7, 0x00, 0x02, 0x00, 0x00, 0x00,
        0x48, 0x89, 0xEC, 0x5D, 0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58, 0x5A, 0x59, 0x58,
        0xFF, 0x25, 0x00, 0x00, 0x00, 0x00,
        0, 0, 0, 0, 0, 0, 0, 0};
    // Layout: flagAddr imm @21 & @71, remBase imm @41, entry imm @59, origRip @106.
    memcpy(hjSc.data() + 41, &remBase, 8);
    memcpy(hjSc.data() + 59, &entryAddr, 8);

    LPVOID hjFlagMem = VirtualAllocEx(process, nullptr, 8, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);

    LPVOID hjExec = nullptr;
    LPVOID hjMemOwned = nullptr;
    bool hjInSystemCave = false;
    const char* hjCaveIn = nullptr;
    for (int d = 0; caveDlls[d] && !hjExec; ++d)
    {
        hjExec = FindRemoteCodeCave(process, caveDlls[d], hjSc.size() + 8);
        if (hjExec)
            hjCaveIn = caveDlls[d];
    }
    if (hjExec)
    {
        const uintptr_t localBase = reinterpret_cast<uintptr_t>(GetModuleHandleA(hjCaveIn));
        const uintptr_t remoteBase = GetRemoteModuleBase(process, hjCaveIn);
        std::cerr << "[GLInjector][MM] Hijack stub cave in " << hjCaveIn << " @ 0x" << std::hex
                  << reinterpret_cast<uintptr_t>(hjExec) << " (local base 0x" << localBase << " remote base 0x"
                  << remoteBase << ")" << std::dec << "\n";
        hjInSystemCave = true;
    }
    else
    {
        hjMemOwned = VirtualAllocEx(process, nullptr, hjSc.size(), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        hjExec = hjMemOwned;
    }

    bool hijacked = false;
    if (hjExec && hjFlagMem)
    {
        for (int retry = 0; retry < 40 && !hijacked; ++retry)
        {
            HANDLE snap2 = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            if (snap2 == INVALID_HANDLE_VALUE)
                break;

            THREADENTRY32 te2{};
            te2.dwSize = sizeof(te2);
            int tried = 0;
            if (Thread32First(snap2, &te2))
            {
                do
                {
                    if (te2.th32OwnerProcessID != pid)
                        continue;
                    ++tried;
                    if (tried <= 2)
                        continue;

                    HANDLE ht2 = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE,
                                            te2.th32ThreadID);
                    if (!ht2)
                        continue;
                    if (SuspendThread(ht2) == static_cast<DWORD>(-1))
                    {
                        CloseHandle(ht2);
                        continue;
                    }

                    CONTEXT ctx{};
                    ctx.ContextFlags = CONTEXT_CONTROL;
                    if (GetThreadContext(ht2, &ctx))
                    {
                        const ULONG_PTR origRip = ctx.Rip;
                        if (origRip >= 0x7FFE00000000ULL)
                        {
                            ResumeThread(ht2);
                            CloseHandle(ht2);
                            continue;
                        }

                        MEMORY_BASIC_INFORMATION mbi{};
                        if (VirtualQueryEx(process, reinterpret_cast<LPCVOID>(origRip), &mbi, sizeof(mbi)) > 0 &&
                            mbi.Type == MEM_PRIVATE)
                        {
                            ResumeThread(ht2);
                            CloseHandle(ht2);
                            continue;
                        }

                        memcpy(hjSc.data() + 106, &origRip, 8);
                        const uintptr_t flagAddr = reinterpret_cast<uintptr_t>(hjFlagMem);
                        memcpy(hjSc.data() + 21, &flagAddr, 8);
                        memcpy(hjSc.data() + 71, &flagAddr, 8);

                        DWORD zeroFlag = 0;
                        WriteProcessMemory(process,
                                           reinterpret_cast<LPVOID>(flagAddr),
                                           &zeroFlag,
                                           sizeof(zeroFlag),
                                           nullptr);

                        bool wroteHj = WriteProcessMemory(process, hjExec, hjSc.data(), hjSc.size(), nullptr) != 0;
                        if (!wroteHj && hjInSystemCave)
                        {
                            DWORD old = 0;
                            if (VirtualProtectEx(process, hjExec, hjSc.size(), PAGE_EXECUTE_READWRITE, &old))
                            {
                                wroteHj = WriteProcessMemory(process, hjExec, hjSc.data(), hjSc.size(), nullptr) != 0;
                                VirtualProtectEx(process, hjExec, hjSc.size(), old, &old);
                            }
                        }
                        if (!wroteHj && hjMemOwned)
                        {
                            if (WriteProcessMemory(process, hjMemOwned, hjSc.data(), hjSc.size(), nullptr))
                            {
                                DWORD hp = 0;
                                VirtualProtectEx(process, hjMemOwned, hjSc.size(), PAGE_EXECUTE_READ, &hp);
                                wroteHj = true;
                            }
                        }
                        if (wroteHj)
                        {
                            ctx.Rip = reinterpret_cast<ULONG_PTR>(hjExec);
                            if (SetThreadContext(ht2, &ctx))
                            {
                                std::cerr << "[GLInjector][MM] Hijacked TID=" << te2.th32ThreadID << " origRip=0x"
                                          << std::hex << origRip << std::dec << "\n";
                                hijacked = true;
                            }
                        }
                    }
                    ResumeThread(ht2);
                    CloseHandle(ht2);
                } while (!hijacked && Thread32Next(snap2, &te2));
            }
            CloseHandle(snap2);
            if (!hijacked)
                Sleep(100);
        }
    }

    if (hijacked)
    {
        DWORD flagVal = 0;
        if (hjFlagMem)
        {
            for (int w = 0; w < 100 && flagVal != 2; ++w)
            {
                Sleep(10);
                ReadProcessMemory(process, hjFlagMem, &flagVal, 4, nullptr);
            }
        }
        const bool stubRan = (flagVal >= 1);
        std::cerr << "[GLInjector][MM] Hijack flag=" << flagVal
                  << (flagVal == 2 ? " (entry returned OK)\n"
                      : (flagVal == 1 ? " (entered entry, did NOT return — crashed/hung inside entry)\n"
                                      : " (stub did NOT run — bad cave/offsets)\n"));

        if (flagVal == 2 && hjInSystemCave && hjExec)
        {
            Sleep(10);
            std::vector<BYTE> restoreCc(hjSc.size(), 0xCC);
            if (!WriteProcessMemory(process, hjExec, restoreCc.data(), restoreCc.size(), nullptr))
            {
                DWORD oldProt = 0;
                if (VirtualProtectEx(process, hjExec, restoreCc.size(), PAGE_EXECUTE_READWRITE, &oldProt))
                {
                    WriteProcessMemory(process, hjExec, restoreCc.data(), restoreCc.size(), nullptr);
                    VirtualProtectEx(process, hjExec, restoreCc.size(), oldProt, &oldProt);
                }
            }
        }

        if (stubRan)
        {
            for (int i = 0; i < 200; ++i)
            {
                if (GlInternalPipeReady())
                {
                    std::cerr << "[GLInjector][MM] Thread hijack — pipe is up.\n";
                    if (hjMemOwned)
                        VirtualFreeEx(process, hjMemOwned, 0, MEM_RELEASE);
                    if (hjFlagMem)
                        VirtualFreeEx(process, hjFlagMem, 0, MEM_RELEASE);
                    CloseHandle(process);
                    return true;
                }
                if (WaitForSingleObject(process, 0) != WAIT_TIMEOUT)
                {
                    std::cerr << "[GLInjector][MM] Target exited while waiting for pipe.\n";
                    break;
                }
                Sleep(100);
            }
        }
    }

    if (hjMemOwned)
        VirtualFreeEx(process, hjMemOwned, 0, MEM_RELEASE);

    // No APC storm — queuing dozens of APCs was crashing Hyperion builds.
    (void)apcSc;
    std::cerr << "[GLInjector][MM] Hijack/pipe failed — skipping APC fallback (crash-prone).\n";
    std::cerr << "[GLInjector][MM] All strategies failed (Hyperion still blocking init).\n";
    CloseHandle(process);
    return false;
}