#include <Windows.h>
#include <cstdio>
#include <cstdint>
#include <string>
#include <atomic>

#include "Logger.hpp"
#include "Roblox/Offsets.hpp"
#include "Roblox/Scheduler/TaskScheduler.hpp"
#include "Roblox/Execution/Execution.hpp"
#include "Roblox/Environment/Environment.hpp"
#include "Rendering/D3DHook.hpp"
#include "Rendering/Menu.hpp"
#include "Communication/BridgeAuth.hpp"
#include "ManualMapInit.hpp"

// Named pipe server — overlapped I/O on Windows thread pool, zero new threads.
// Retry timer for StepHook — waitable timer + RegisterWaitForSingleObject, same pool.

static HANDLE g_hPipe        = INVALID_HANDLE_VALUE;
static HANDLE g_hConnEvent   = nullptr;
static OVERLAPPED g_ov       {};
static HANDLE g_hWait        = nullptr;
// Tracks which Lua global_State we last ran Execution::Initialize/Environment::Initialize
// for. Switching Roblox experiences (leave + join a different game, not just
// rejoining the same one) tears down the old DataModel/ScriptContext/lua_State and
// builds a brand new one with its own global table -- this used to be a plain
// one-shot bool that latched true on the FIRST game and never ran again, so every
// UNC function stayed anchored on the old (now-destroyed) game's real global table.
// Environment::Initialize() already guards itself on L->global changing (see
// g_LastGlobal there) specifically so it's safe/cheap to call again per tick;
// comparing against the global_State pointer here lets that re-init actually
// happen when the game is switched, instead of being gated off forever after the
// first successful init.
static void* g_lastInitGlobal{ nullptr };
static std::atomic<bool> g_d3hDone { false };
static std::atomic<bool> g_hookDone{ false };

// Retry timer handles
static HANDLE g_hRetryTimer  = nullptr;
static HANDLE g_hRetryWait   = nullptr;

static void BeginListen();
static void StepCallback();
static void CancelRetryTimer();

// Wire protocol (both directions use the same duplex pipe instance):
//   client -> server: [4-byte little-endian length][that many bytes of script]
//   server -> client: [1 status byte] (0x01 = queued, 0x00 = rejected/error)
// The length prefix replaces the old "read until the client closes its write
// handle" framing: that framing had no way to send a reply, since closing the
// handle was the only EOF signal. Every sender (GLInterface, GLInjector) must
// write the same 4-byte prefix now. Kept as a loose sanity bound rather than
// trusting the prefix outright, consistent with validating everything else
// that crosses this boundary.
static constexpr size_t kMaxScriptSize = 16 * 1024 * 1024;

static bool PipeReadExact(HANDLE pipe, HANDLE ioEvent, std::string& dst, size_t want)
{
    dst.clear();
    dst.reserve(want);
    char buf[65536];

    while (dst.size() < want)
    {
        ResetEvent(ioEvent);
        OVERLAPPED ov{};
        ov.hEvent = ioEvent;

        size_t remaining = want - dst.size();
        DWORD toRead = (sizeof(buf) < remaining) ? static_cast<DWORD>(sizeof(buf)) : static_cast<DWORD>(remaining);

        DWORD bytesRead = 0;
        BOOL ok = ReadFile(pipe, buf, toRead, &bytesRead, &ov);
        if (!ok)
        {
            DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING)
            {
                if (!GetOverlappedResult(pipe, &ov, &bytesRead, TRUE))
                    return false;
            }
            else
            {
                return false; // ERROR_BROKEN_PIPE once the client closes, or a real error.
            }
        }

        if (bytesRead == 0)
            return false;

        dst.append(buf, bytesRead);
    }
    return true;
}

static bool PipeWriteExact(HANDLE pipe, HANDLE ioEvent, const char* src, DWORD want)
{
    DWORD totalWritten = 0;
    while (totalWritten < want)
    {
        ResetEvent(ioEvent);
        OVERLAPPED ov{};
        ov.hEvent = ioEvent;

        DWORD written = 0;
        BOOL ok = WriteFile(pipe, src + totalWritten, want - totalWritten, &written, &ov);
        if (!ok)
        {
            DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING)
            {
                if (!GetOverlappedResult(pipe, &ov, &written, TRUE))
                    return false;
            }
            else
            {
                return false;
            }
        }

        if (written == 0)
            return false;

        totalWritten += written;
    }
    return true;
}

static VOID CALLBACK OnPipeConnected(PVOID, BOOLEAN)
{
    DWORD dummy = 0;
    BOOL ok = GetOverlappedResult(g_hPipe, &g_ov, &dummy, FALSE);
    if (!ok)
    {
        GLLog::Write("[Pipe] Pending ConnectNamedPipe failed: %lu — re-listening.", GetLastError());
        DisconnectNamedPipe(g_hPipe);
        BeginListen();
        return;
    }

    GLLog::Write("[Pipe] Client connected — reading...");

    HANDLE ioEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    if (!ioEvent)
    {
        GLLog::Write("[Pipe] CreateEvent (io) failed: %lu", GetLastError());
        DisconnectNamedPipe(g_hPipe);
        BeginListen();
        return;
    }

    std::string lenPrefix;
    std::string script;
    bool haveScript = false;

    if (PipeReadExact(g_hPipe, ioEvent, lenPrefix, 4))
    {
        uint32_t wantLen =
            (static_cast<uint8_t>(lenPrefix[0])) |
            (static_cast<uint8_t>(lenPrefix[1]) << 8) |
            (static_cast<uint8_t>(lenPrefix[2]) << 16) |
            (static_cast<uint8_t>(lenPrefix[3]) << 24);

        if (wantLen == 0 || wantLen > kMaxScriptSize)
        {
            GLLog::Write("[Pipe] Rejected length prefix %u (zero or over %zu bytes).", wantLen, kMaxScriptSize);
        }
        else if (PipeReadExact(g_hPipe, ioEvent, script, wantLen))
        {
            haveScript = true;
        }
        else
        {
            GLLog::Write("[Pipe] Client disconnected mid-script (expected %u bytes).", wantLen);
        }
    }
    else
    {
        GLLog::Write("[Pipe] Client disconnected before sending a length prefix.");
    }

    uint8_t ack = 0x00;
    if (haveScript)
    {
        GLLog::Write("[Pipe] Received %zu bytes — queuing script.", script.size());
        Execution::QueueScript(script);
        ack = 0x01;
    }

    // Best-effort: an older or third-party caller that never reads a reply will
    // just leave this write unread, which is harmless -- it only means that
    // particular caller can't see the ack.
    PipeWriteExact(g_hPipe, ioEvent, reinterpret_cast<const char*>(&ack), 1);

    CloseHandle(ioEvent);
    DisconnectNamedPipe(g_hPipe);
    BeginListen();
}

static void BeginListen()
{
    if (g_hWait)
    {
        UnregisterWait(g_hWait);
        g_hWait = nullptr;
    }

    ResetEvent(g_hConnEvent);
    ZeroMemory(&g_ov, sizeof(g_ov));
    g_ov.hEvent = g_hConnEvent;

    BOOL connected = ConnectNamedPipe(g_hPipe, &g_ov);
    if (!connected)
    {
        DWORD err = GetLastError();
        if (err == ERROR_PIPE_CONNECTED)
            SetEvent(g_hConnEvent);
        else if (err != ERROR_IO_PENDING)
        {
            GLLog::Write("[Pipe] ConnectNamedPipe error: %lu", err);
            return;
        }
    }

    RegisterWaitForSingleObject(
        &g_hWait, g_hConnEvent,
        OnPipeConnected, nullptr,
        INFINITE, WT_EXECUTEONLYONCE);
}

static void StepCallback()
{
    if (!g_d3hDone.load())
    {
        if (D3DHook::TryInit())
            g_d3hDone.store(true);
    }

    {
        lua_State* L = Scheduler::GetMainLuaState();
        if (L && L->global != g_lastInitGlobal)
        {
            Execution::Initialize(L);
            Environment::Initialize(L);
            if (Environment::GetExecutorEnv() != nullptr)
            {
                g_lastInitGlobal = L->global;
                Menu::g_luaReady.store(true);
                GLLog::Write("[GLInternal] lua_State ready — environment (re)initialized for global_State 0x%p.", L->global);
            }
        }
    }

    Execution::ProcessQueue();

    {
        lua_State* L = Scheduler::GetMainLuaState();
        if (L)
            Environment::PumpWebSocketEvents(L);
    }
}

static void CancelRetryTimer()
{
    if (g_hRetryWait)
    {
        UnregisterWait(g_hRetryWait);
        g_hRetryWait = nullptr;
    }
    if (g_hRetryTimer)
    {
        CloseHandle(g_hRetryTimer);
        g_hRetryTimer = nullptr;
    }
}

// Fires every 500 ms on a thread-pool thread (ntdll pool, start address in ntdll).
// Keeps running forever as a watchdog: InstallStepHook is idempotent and cheap once
// healthy, but Roblox can recreate WaitingHybridScriptsJob (reverting our vtable patch)
// with no error anywhere, so we must keep re-checking rather than installing once.
static VOID CALLBACK OnRetryTimer(PVOID, BOOLEAN)
{
    static std::atomic<bool> s_inRetry{ false };
    if (s_inRetry.exchange(true))
        return;

    bool wasHooked = g_hookDone.load();
    if (Scheduler::InstallStepHook(StepCallback))
    {
        if (!wasHooked)
        {
            g_hookDone.store(true);
            GLLog::Write("[GLInternal] StepHook installed/reinstalled.");
        }
    }
    else
    {
        g_hookDone.store(false);
        GLLog::Write("[GLInternal] StepHook retry — WaitingHybridScriptsJob not ready yet.");
    }

    s_inRetry.store(false);
}

static void StartRetryTimer()
{
    // CreateWaitableTimerEx not strictly needed; a manual-reset waitable timer works.
    g_hRetryTimer = CreateWaitableTimerA(nullptr, FALSE, nullptr);
    if (!g_hRetryTimer)
    {
        GLLog::Write("[GLInternal] CreateWaitableTimer failed: %lu", GetLastError());
        return;
    }

    // Fire after 150 ms, repeat every 150 ms. Tightened from 500 ms purely so the
    // first successful hook (right after injection) lands sooner -- the watchdog
    // keeps running at this same interval forever afterward (see OnRetryTimer's
    // comment), which costs a few extra cheap job-pointer checks per second and
    // nothing else.
    LARGE_INTEGER due{};
    due.QuadPart = -1500000LL; // 150 ms in 100-ns units, negative = relative
    SetWaitableTimer(g_hRetryTimer, &due, 150, nullptr, nullptr, FALSE);

    RegisterWaitForSingleObject(
        &g_hRetryWait, g_hRetryTimer,
        OnRetryTimer, nullptr,
        INFINITE, WT_EXECUTEDEFAULT);

    GLLog::Write("[GLInternal] StepHook retry timer started (150 ms interval).");
}

BOOL WINAPI GlInternalAttachBody(HMODULE hModule)
{
        GLLog::Clear();
        GLLog::Write("[GLInternal] attach thread started");

        g_hConnEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
        // Only SYSTEM and the current user may connect; refuse remote (SMB) clients.
        PSECURITY_DESCRIPTOR pipeSd = nullptr;
        if (BridgeAuth::BuildCurrentUserPipeSd(&pipeSd))
        {
            SECURITY_ATTRIBUTES pipeSa{ sizeof(pipeSa), pipeSd, FALSE };
            g_hPipe = CreateNamedPipeA(
                "\\\\.\\pipe\\GLInternalPipe",
                PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                PIPE_UNLIMITED_INSTANCES,
                65536, 65536, 0, &pipeSa);
            LocalFree(pipeSd);
        }
        else
        {
            GLLog::Write("[GLInternal] Failed to build pipe security descriptor: %lu", GetLastError());
            g_hPipe = INVALID_HANDLE_VALUE;
        }

        if (g_hPipe == INVALID_HANDLE_VALUE || !g_hConnEvent)
            GLLog::Write("[GLInternal] Pipe creation failed: %lu", GetLastError());
        else
        {
            GLLog::Write("[GLInternal] Pipe ready — \\\\.\\pipe\\GLInternalPipe");
            BeginListen();
        }

        // REVERTED option C : InstallCapabilityErrorBypass causait des crashes
        // 0x80000003 (int 3 "unreachable" apres chaque call error_fn que MSVC
        // insere). Un retour normal de error_fn saute dedans. Le flow TaskSpawn
        // meurt donc le score baisse au lieu de monter. Revert complet, le
        // code de la fn est conserve pour reactivation future si on patch le
        // caller plutot que l'error_fn.
        // Scheduler::InstallCapabilityErrorBypass();

        // Disabled by default. This performs an inline write into Roblox's
        // .text section using a build-specific error-function RVA. A wrong or
        // partially decrypted RVA can corrupt an instruction stream and crash
        // the client during startup. Capability handling remains scoped to the
        // executor's own calls below; re-enable this only after a live-build
        // signature and prologue validation has been added.
        GLLog::Write("[GLInternal] Capability call-site patch disabled: build validation is required.");

        // Try immediately, then start the 500 ms watchdog regardless of the result:
        // it also catches the job being silently recreated later (see OnRetryTimer).
        if (Scheduler::InstallStepHook(StepCallback))
        {
            g_hookDone.store(true);
            GLLog::Write("[GLInternal] StepHook installed.");
        }
        else
        {
            GLLog::Write("[GLInternal] StepHook deferred.");
        }
        StartRetryTimer();
        return TRUE;
}

static void RegisterExceptionTableIfManualMapped(HMODULE hModule)
{
    if (!hModule)
        return;
    static std::atomic<bool> s_registered{ false };
    if (s_registered.exchange(true))
        return;

    HMODULE known = nullptr;
    if (GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCSTR>(&RegisterExceptionTableIfManualMapped),
            &known) && known)
    {
        return; // Loaded by Windows loader; .pdata already registered.
    }

    auto* dos = reinterpret_cast<PIMAGE_DOS_HEADER>(hModule);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return;
    auto* nt = reinterpret_cast<PIMAGE_NT_HEADERS64>(reinterpret_cast<BYTE*>(hModule) + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return;

    const auto& exc = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    if (exc.VirtualAddress && exc.Size)
    {
        RtlAddFunctionTable(
            reinterpret_cast<PRUNTIME_FUNCTION>(reinterpret_cast<BYTE*>(hModule) + exc.VirtualAddress),
            exc.Size / sizeof(RUNTIME_FUNCTION),
            reinterpret_cast<DWORD64>(hModule));
    }
}

static DWORD WINAPI LoadLibraryAttachThread(LPVOID param)
{
    __try
    {
        GlInternalAttachBody(reinterpret_cast<HMODULE>(param));
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
    return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID)
{
    if (ul_reason_for_call == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(hModule);
        RegisterExceptionTableIfManualMapped(hModule);
        if (!QueueUserWorkItem(LoadLibraryAttachThread, hModule, WT_EXECUTEDEFAULT))
        {
            HANDLE th = CreateThread(nullptr, 0, LoadLibraryAttachThread, hModule, 0, nullptr);
            if (th)
                CloseHandle(th);
        }
    }
    else if (ul_reason_for_call == DLL_PROCESS_DETACH)
    {
        CancelRetryTimer();
        D3DHook::Shutdown();
        Scheduler::RemoveStepHook();
        if (g_hWait)      { UnregisterWait(g_hWait);      g_hWait = nullptr; }
        if (g_hPipe != INVALID_HANDLE_VALUE) { CloseHandle(g_hPipe); g_hPipe = INVALID_HANDLE_VALUE; }
        if (g_hConnEvent) { CloseHandle(g_hConnEvent);    g_hConnEvent = nullptr; }
    }
    return TRUE;
}

extern "C" __declspec(dllexport)
uintptr_t g_preFoundLuaState = 0;

extern "C" __declspec(dllexport)
BOOL ModInit(HMODULE hModule, DWORD reason, LPVOID reserved)
{
    (void)reason;
    (void)reserved;
    GlInternalRequestAttach(hModule);
    return TRUE;
}

extern "C" __declspec(dllexport)
BOOL LInjector_Initialize(HMODULE hModule, DWORD reason, LPVOID reserved)
{
    (void)reason;
    (void)reserved;
    GlInternalRequestAttach(hModule);
    return TRUE;
}
