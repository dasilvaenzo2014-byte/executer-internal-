#include <Windows.h>
#include <TlHelp32.h>
#include <psapi.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>

#include "ManualMapInject.hpp"

#pragma comment(lib, "psapi.lib")

static bool IsProcessAlive(DWORD pid)
{
    if (!pid)
        return false;
    HANDLE proc = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!proc)
        return false;
    DWORD wait = WaitForSingleObject(proc, 0);
    CloseHandle(proc);
    return wait == WAIT_TIMEOUT;
}

static bool IsModuleLoaded(DWORD pid, const wchar_t* moduleName)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snap == INVALID_HANDLE_VALUE)
        return false;

    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    bool found = false;
    if (Module32FirstW(snap, &me))
    {
        do
        {
            if (_wcsicmp(me.szModule, moduleName) == 0)
            {
                found = true;
                break;
            }
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
    return found;
}

static bool IsProcessExecutableName(DWORD pid, const wchar_t* expectedName)
{
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc)
        return false;

    wchar_t path[MAX_PATH]{};
    DWORD len = MAX_PATH;
    bool match = false;
    if (QueryFullProcessImageNameW(proc, 0, path, &len))
    {
        std::filesystem::path p(path);
        match = (_wcsicmp(p.filename().c_str(), expectedName) == 0);
    }
    CloseHandle(proc);
    return match;
}

static DWORD FindProcessId(const wchar_t* processName)
{
    // Check 1: Roblox active game window (titled "Roblox" or class "WINDOWSCLIENT")
    HWND hwnd = FindWindowW(L"WINDOWSCLIENT", nullptr);
    if (!hwnd)
        hwnd = FindWindowW(nullptr, L"Roblox");

    if (hwnd && IsWindowVisible(hwnd))
    {
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid && IsProcessAlive(pid) && IsProcessExecutableName(pid, processName))
            return pid;
    }

    // Check 2: Process enumeration - find RobloxPlayerBeta.exe with significant memory (real game client, not the launcher)
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return 0;

    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);

    DWORD bestPid = 0;
    SIZE_T maxWorkingSet = 0;

    if (Process32FirstW(snap, &entry))
    {
        do
        {
            if (_wcsicmp(entry.szExeFile, processName) == 0)
            {
                DWORD pid = entry.th32ProcessID;
                if (!IsProcessAlive(pid))
                    continue;

                HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE, pid);
                if (proc)
                {
                    PROCESS_MEMORY_COUNTERS pmc{};
                    if (GetProcessMemoryInfo(proc, &pmc, sizeof(pmc)))
                    {
                        if (pmc.WorkingSetSize > maxWorkingSet)
                        {
                            maxWorkingSet = pmc.WorkingSetSize;
                            bestPid = pid;
                        }
                    }
                    CloseHandle(proc);
                }
                else if (!bestPid)
                {
                    bestPid = pid;
                }
            }
        } while (Process32NextW(snap, &entry));
    }

    CloseHandle(snap);
    return bestPid;
}

static bool InjectDll(DWORD pid, const std::string& dllPath)
{
    HANDLE process = OpenProcess(PROCESS_ALL_ACCESS, FALSE, pid);
    if (!process)
    {
        std::cerr << "[GLInjector] OpenProcess failed (error " << GetLastError() << "). Try running as Administrator.\n";
        return false;
    }

    void* remotePath = VirtualAllocEx(process, nullptr, dllPath.size() + 1, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remotePath)
    {
        std::cerr << "[GLInjector] VirtualAllocEx failed.\n";
        CloseHandle(process);
        return false;
    }

    if (!WriteProcessMemory(process, remotePath, dllPath.c_str(), dllPath.size() + 1, nullptr))
    {
        std::cerr << "[GLInjector] WriteProcessMemory failed.\n";
        VirtualFreeEx(process, remotePath, 0, MEM_RELEASE);
        CloseHandle(process);
        return false;
    }

    HMODULE kernel32 = GetModuleHandleA("kernel32.dll");
    FARPROC loadLib = kernel32 ? GetProcAddress(kernel32, "LoadLibraryA") : nullptr;
    if (!loadLib)
    {
        std::cerr << "[GLInjector] Failed to resolve LoadLibraryA.\n";
        VirtualFreeEx(process, remotePath, 0, MEM_RELEASE);
        CloseHandle(process);
        return false;
    }

    HANDLE remoteThread = CreateRemoteThread(process, nullptr, 0, reinterpret_cast<LPTHREAD_START_ROUTINE>(loadLib), remotePath, 0, nullptr);
    if (!remoteThread)
    {
        std::cerr << "[GLInjector] CreateRemoteThread failed (error " << GetLastError() << ").\n";
        VirtualFreeEx(process, remotePath, 0, MEM_RELEASE);
        CloseHandle(process);
        return false;
    }

    // Bounded wait: if the target's DllMain hangs (deadlock on a global lock,
    // blocked pipe I/O, etc.) an INFINITE wait here freezes the watcher
    // thread forever, silently stopping all future re-injection attempts
    // while the target process keeps running. 15s is generous for a DllMain.
    DWORD waitResult = WaitForSingleObject(remoteThread, 15000);
    if (waitResult != WAIT_OBJECT_0)
    {
        std::cerr << "[GLInjector] Remote LoadLibraryA thread did not finish in time (result "
                   << waitResult << ") — DllMain of the target DLL may be stuck. Aborting this injection attempt.\n";
        CloseHandle(remoteThread);
        // Do not VirtualFreeEx remotePath here: the remote thread may still
        // be running and reading from it, and freeing memory a live thread
        // can still touch would corrupt the target process further.
        CloseHandle(process);
        return false;
    }

    CloseHandle(remoteThread);
    VirtualFreeEx(process, remotePath, 0, MEM_RELEASE);
    CloseHandle(process);
    return true;
}

// Sentinel outError value for "the pipe accepted the bytes but GLInternal's ack
// byte was 0 (rejected) or never arrived" -- distinct from a real Win32 error
// code, which GetLastError() never returns (reserved codes start at 1).
static constexpr DWORD kAckRejected = 0xFFFFFFFFu;

static bool WriteExactBlocking(HANDLE pipe, const char* src, DWORD want, DWORD* outError)
{
    DWORD totalWritten = 0;
    while (totalWritten < want)
    {
        DWORD written = 0;
        if (!WriteFile(pipe, src + totalWritten, want - totalWritten, &written, nullptr) || written == 0)
        {
            if (outError)
                *outError = GetLastError();
            return false;
        }
        totalWritten += written;
    }
    return true;
}

// Wire protocol: [4-byte little-endian length][script bytes] -> [1 status byte].
// Matches GLInternal's dllmain.cpp OnPipeConnected; both ends must stay in sync.
static bool SendScriptToPipe(const std::string& script, DWORD* outError = nullptr)
{
    HANDLE pipe = INVALID_HANDLE_VALUE;
    DWORD lastErr = 0;
    for (int retry = 0; retry < 15; ++retry)
    {
        pipe = CreateFileA(
            "\\\\.\\pipe\\GLInternalPipe",
            GENERIC_READ | GENERIC_WRITE,
            0,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr
        );
        if (pipe != INVALID_HANDLE_VALUE)
            break;

        lastErr = GetLastError();
        if (lastErr == ERROR_PIPE_BUSY)
            WaitNamedPipeA("\\\\.\\pipe\\GLInternalPipe", 500);
        else
            Sleep(100);
    }

    if (pipe == INVALID_HANDLE_VALUE)
    {
        if (outError)
            *outError = lastErr;
        return false;
    }

    uint32_t len = static_cast<uint32_t>(script.size());
    char lenPrefix[4] = {
        static_cast<char>(len & 0xFF),
        static_cast<char>((len >> 8) & 0xFF),
        static_cast<char>((len >> 16) & 0xFF),
        static_cast<char>((len >> 24) & 0xFF)
    };

    bool ok = WriteExactBlocking(pipe, lenPrefix, 4, outError) &&
              WriteExactBlocking(pipe, script.data(), static_cast<DWORD>(script.size()), outError);

    uint8_t ack = 0x00;
    DWORD ackRead = 0;
    if (ok)
        ok = ReadFile(pipe, &ack, 1, &ackRead, nullptr) && ackRead == 1;

    if (ok && ack != 0x01)
    {
        ok = false;
        if (outError)
            *outError = kAckRejected;
    }
    else if (!ok && outError && *outError == 0)
    {
        *outError = GetLastError();
    }

    CloseHandle(pipe);
    return ok;
}

static void InstallAutoStart(const std::string& exePath)
{
    // Create a Task Scheduler task that runs GLInjector --silent at every logon
    // with highest privileges — no UAC prompt at subsequent logins.
    std::string cmd =
        "schtasks /create"
        " /tn \"GLInjector_AutoStart\""
        " /tr \"\\\"" + exePath + "\\\" --silent\""
        " /sc ONLOGON"
        " /rl HIGHEST"
        " /f";
    int rc = ::system(cmd.c_str());
    if (rc == 0)
        std::cout << "[GLInjector] Auto-start task installed. GLInjector will run silently at every login.\n";
    else
        std::cerr << "[GLInjector] schtasks failed (code " << rc << "). Run as Administrator.\n";
}

static void UninstallAutoStart()
{
    int rc = ::system("schtasks /delete /tn \"GLInjector_AutoStart\" /f");
    if (rc == 0)
        std::cout << "[GLInjector] Auto-start task removed.\n";
    else
        std::cerr << "[GLInjector] schtasks delete failed (code " << rc << ").\n";
}

int main(int argc, char* argv[])
{
    bool silent    = false;
    bool doInstall = false;
    bool doUninstall = false;
    bool forceLoadLibrary = false;

    for (int i = 1; i < argc; ++i)
    {
        if (std::string(argv[i]) == "--silent")    silent      = true;
        if (std::string(argv[i]) == "--install")   doInstall   = true;
        if (std::string(argv[i]) == "--uninstall") doUninstall = true;
        if (std::string(argv[i]) == "--loadlibrary") forceLoadLibrary = true;
        // Legacy flag from GLInterface options; manual-map is always used now.
        if (std::string(argv[i]) == "--usermode") { /* no-op */ }
    }

    char exePathBuf[MAX_PATH]{};
    GetModuleFileNameA(nullptr, exePathBuf, MAX_PATH);
    const std::string exePath(exePathBuf);

    if (doUninstall) { UninstallAutoStart(); return 0; }
    if (doInstall)   { InstallAutoStart(exePath); return 0; }

    if (silent)
    {
        // Hide the console window completely — background service mode.
        HWND con = GetConsoleWindow();
        if (con) ShowWindow(con, SW_HIDE);
    }
    else
    {
        SetConsoleTitleA("GLInternal Auto-Injector");
        std::cout << "=== GLInternal Auto-Injector (build 2026-12-08 hijack-first) ===\n";
        std::cout << "Tip: run with --install to auto-start at every Windows login.\n";
    }

    std::filesystem::path exeDir = std::filesystem::current_path();
    char modulePath[MAX_PATH]{};
    if (GetModuleFileNameA(nullptr, modulePath, MAX_PATH))
    {
        exeDir = std::filesystem::path(modulePath).parent_path();
    }

    std::filesystem::path dllPath = exeDir / "GLInternal.dll";
    if (!std::filesystem::exists(dllPath))
    {
        if (std::filesystem::exists(exeDir / "Build" / "GLInternal.dll"))
            dllPath = exeDir / "Build" / "GLInternal.dll";
        else if (std::filesystem::exists(exeDir.parent_path() / "Build" / "GLInternal.dll"))
            dllPath = exeDir.parent_path() / "Build" / "GLInternal.dll";
        else if (std::filesystem::exists(std::filesystem::current_path() / "Build" / "GLInternal.dll"))
            dllPath = std::filesystem::current_path() / "Build" / "GLInternal.dll";
        else if (std::filesystem::exists(std::filesystem::current_path() / "internal" / "Build" / "GLInternal.dll"))
            dllPath = std::filesystem::current_path() / "internal" / "Build" / "GLInternal.dll";
    }
    if (!std::filesystem::exists(dllPath))
    {
        std::cerr << "[GLInjector] Missing GLInternal.dll at: " << dllPath.string() << "\n";
        return 1;
    }

    std::atomic<bool> running{ true };
    std::atomic<DWORD> injectedPid{ 0 };
    DWORD injectFailPid = 0;
    DWORD injectFailCooldownUntil = 0;

    std::cout << "[GLInjector] Strategy: thread-hijack -> LoadLibraryA (primary), "
                 "manual-map (fallback). --loadlibrary = legacy CreateRemoteThread path.\n";

    std::cout << "[GLInjector] Auto-watch active. Waiting for RobloxPlayerBeta.exe...\n";

    std::thread watcher([&]()
    {
        while (running.load())
        {
            DWORD currentPid = injectedPid.load();
            if (currentPid && !IsProcessAlive(currentPid))
            {
                std::cout << "\n[GLInjector] Roblox closed. Waiting for next launch...\n> " << std::flush;
                injectedPid.store(0);
            }

            if (!injectedPid.load())
            {
                DWORD pid = FindProcessId(L"RobloxPlayerBeta.exe");
                if (pid)
                {
                    if (injectFailPid == pid && injectFailCooldownUntil != 0 && GetTickCount() < injectFailCooldownUntil)
                    {
                        Sleep(500);
                        continue;
                    }

                    std::cout << "\n[GLInjector] Detected Roblox PID: " << pid << ", waiting for game initialization...\n";
                    for (int w = 0; w < 40; ++w)
                    {
                        if (!IsProcessAlive(pid))
                            break;
                        if (IsModuleLoaded(pid, L"d3d11.dll"))
                            break;
                        Sleep(100);
                    }
                    if (IsProcessAlive(pid))
                    {
                        bool injected = false;
                        if (forceLoadLibrary)
                        {
                            // Legacy CreateRemoteThread path — blocked by Hyperion on current builds.
                            std::cout << "[GLInjector] Injecting via CreateRemoteThread+LoadLibraryA (--loadlibrary)...\n";
                            injected = InjectDll(pid, dllPath.string());
                        }
                        else
                        {
                            // Primary: thread-hijack → LoadLibraryA. The Windows loader registers the
                            // DLL normally so Hyperion's integrity scan sees file-backed pages, not
                            // anonymous RWX mappings. No CreateRemoteThread call so it's not blocked.
                            std::cout << "[GLInjector] Injecting GLInternal.dll (hijack → LoadLibraryA)...\n";
                            injected = InjectHijackLoadLibrary(pid, dllPath);
                            if (!injected)
                            {
                                // InjectHijackLoadLibrary's "success" is gated on the named pipe
                                // coming up within its own short window, not on the module actually
                                // loading. The real Windows loader can finish LoadLibraryA + DllMain
                                // (DLL_PROCESS_ATTACH) fine and just take longer than that window to
                                // reach CreateNamedPipeA (QueueUserWorkItem queued behind other
                                // thread-pool work, etc.) — that shows up here as a false failure.
                                // Falling back to manual-map in that case loads a SECOND, independent
                                // copy of GLInternal.dll into the same process on top of the first
                                // (still-initializing) one: two pipe servers, two Present hooks, two
                                // StepHook installs on the same vtable slot. That double-hook/double-
                                // init state is what was crashing right after "flag=2" in testing —
                                // confirmed by IsModuleLoaded before ever trying manual-map.
                                if (IsModuleLoaded(pid, L"GLInternal.dll"))
                                {
                                    std::cerr << "[GLInjector] HijackLoadLibrary's own pipe-wait timed out, "
                                                 "but GLInternal.dll is already loaded (loader path) — "
                                                 "NOT falling back to manual-map (would double-load). "
                                                 "Giving the already-loaded copy more time to bring up its pipe...\n";
                                    injected = true;
                                }
                                else
                                {
                                    std::cerr << "[GLInjector] HijackLoadLibrary failed — falling back to manual-map.\n";
                                    injected = InjectManualMap(pid, dllPath);
                                    if (!injected)
                                        std::cerr << "[GLInjector] Manual-map also failed.\n";
                                }
                            }
                        }

                        if (injected && IsProcessAlive(pid))
                        {
                            bool umLoaded = false;
                            for (int m = 0; m < 30; ++m)
                            {
                                if (IsModuleLoaded(pid, L"GLInternal.dll"))
                                { umLoaded = true; break; }
                                if (!IsProcessAlive(pid)) break;
                                Sleep(100);
                            }
                            if (umLoaded)
                                std::cout << "[GLInjector] GLInternal.dll in module list (loader path).\n";
                            else
                                std::cout << "[GLInjector] GLInternal.dll not in module list (manual-map path).\n";
                        }

                        if (injected)
                        {
                            std::cout << "[GLInjector] Waiting for pipe connection...\n" << std::flush;
                            bool pipeReady = false;
                            for (int i = 0; i < 300; ++i)
                            {
                                if (WaitNamedPipeA("\\\\.\\pipe\\GLInternalPipe", 200) || GetLastError() == ERROR_PIPE_BUSY)
                                {
                                    pipeReady = true;
                                    break;
                                }
                                if (!IsProcessAlive(pid))
                                {
                                    std::cerr << "[GLInjector] Roblox closed or crashed during initialization.\n";
                                    break;
                                }
                                Sleep(100);
                            }

                            if (pipeReady)
                            {
                                injectFailPid = 0;
                                injectFailCooldownUntil = 0;
                                injectedPid.store(pid);
                                std::cout << "[GLInjector] Injected and ready! Type Luau code (or 'file <path>'), 'exit' to quit.\n> " << std::flush;
                            }
                            else
                            {
                                if (IsProcessAlive(pid))
                                {
                                    injectFailPid = pid;
                                    injectFailCooldownUntil = GetTickCount() + 60000;
                                    std::cerr << "[GLInjector] Pipe timeout — cooldown 60s (do not spam inject; "
                                                 "stale GLInjector.exe in Build\\ also causes crashes).\n> "
                                              << std::flush;
                                }
                                else
                                {
                                    std::cerr << "[GLInjector] Injection timed out: pipe was not created (target exited).\n> " << std::flush;
                                }
                            }
                        }
                        else
                        {
                            injectFailPid = pid;
                            injectFailCooldownUntil = GetTickCount() + 30000;
                            std::cerr << "[GLInjector] Injection failed — cooldown 30s before retry on PID " << pid
                                      << " (avoids Hyperion spam / crashes).\n> "
                                      << std::flush;
                        }
                    }
                }
            }

            Sleep(500);
        }
    });

    if (silent)
    {
        // Silent / background mode: just keep the watcher alive until killed.
        watcher.join();
    }
    else
    {
        // Interactive console mode — allows typing Luau directly.
        std::string buffer;
        std::string line;
        while (running.load())
        {
            if (!std::getline(std::cin, line))
                break;

            if (line == "exit")
                break;

            if (line.rfind("file ", 0) == 0)
            {
                std::string filePath = line.substr(5);
                std::ifstream ifs(filePath);
                if (!ifs)
                {
                    std::cerr << "[GLInjector] Cannot open file: " << filePath << "\n> " << std::flush;
                    continue;
                }
                std::ostringstream ss;
                ss << ifs.rdbuf();
                buffer = ss.str();
            }
            else
            {
                if (!buffer.empty())
                    buffer += "\n";
                buffer += line;

                if (std::cin.rdbuf()->in_avail() > 0)
                    continue;

                int openBraces = 0, openParens = 0;
                bool inString = false;
                char stringQuote = 0;
                for (size_t i = 0; i < buffer.size(); ++i)
                {
                    char c = buffer[i];
                    if (inString)
                    {
                        if (c == '\\' && i + 1 < buffer.size()) { ++i; continue; }
                        if (c == stringQuote) inString = false;
                    }
                    else
                    {
                        if (c == '"' || c == '\'') { inString = true; stringQuote = c; }
                        else if (c == '{') openBraces++;
                        else if (c == '}') openBraces = (std::max)(0, openBraces - 1);
                        else if (c == '(') openParens++;
                        else if (c == ')') openParens = (std::max)(0, openParens - 1);
                    }
                }
                if (openBraces > 0 || openParens > 0)
                {
                    std::cout << ">> " << std::flush;
                    continue;
                }
            }

            if (!buffer.empty())
            {
                DWORD pipeErr = 0;
                if (SendScriptToPipe(buffer, &pipeErr))
                    std::cout << "[GLInjector] GLInternal acknowledged receipt.\n> " << std::flush;
                else if (pipeErr == kAckRejected)
                    std::cerr << "[GLInjector] Sent, but GLInternal rejected it (empty/oversized?).\n> " << std::flush;
                else
                    std::cerr << "[GLInjector] Pipe not ready or no ack received (error " << pipeErr << ").\n> " << std::flush;
                buffer.clear();
            }
            else
            {
                std::cout << "> " << std::flush;
            }
        }

        running.store(false);
        if (watcher.joinable())
            watcher.join();
    }

    return 0;
}
