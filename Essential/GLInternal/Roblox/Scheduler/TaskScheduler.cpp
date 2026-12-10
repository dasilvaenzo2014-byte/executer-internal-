#include "TaskScheduler.hpp"
#include "../../Logger.hpp"
#include "../Environment/LuauApi.hpp"
#include <atomic>
#include <cstring>
#include <set>
#include <string>
#include <utility>
#include <mutex>
#include <intrin.h>

namespace Scheduler
{
    // Guards every piece of hook state below. InstallStepHook/RemoveStepHook
    // can be called from more than one thread (scheduler watchdog, menu
    // actions) while HookedStep itself runs concurrently on the Roblox job
    // thread; without this, two overlapping Install/Remove calls can patch
    // or restore the wrong vtable snapshot (one call's g_OriginalVTable gets
    // overwritten before the other finishes using it).
    static std::mutex g_HookMutex;

    static uintptr_t g_HookedJob = 0;
    static void** g_OriginalVTable = nullptr;
    static void* g_CopiedVTable[32] = {};
    static int g_StepSlot = -1;
    static std::function<void()> g_OnStepCallback;

    using StepFn = uintptr_t(__fastcall*)(uintptr_t job, uintptr_t stats);
    static StepFn g_OriginalStep = nullptr;

    // Set from inside HookedStep -- i.e. from the job's own Step call, on
    // Roblox's own game thread -- once that job's DataModel is confirmed (via
    // Environment's __gl_probe_datamodel_name, queued through
    // Execution::QueueScript -- see HookedStep below) to be "LuaApp" (the
    // menu/chat-overlay DataModel, not the real in-game one). InstallStepHook
    // (called from the 500ms retry-timer thread) reads this to steer
    // FindJobByName away from re-selecting that same job, without ever
    // touching the lua_State itself from that thread.
    static std::atomic<uintptr_t> g_ConfirmedBadJob{0};
    static std::set<uintptr_t> g_BadJobs;

    void MarkHookedJobBad()
    {
        std::lock_guard<std::mutex> lock(g_HookMutex);
        if (g_HookedJob)
        {
            g_BadJobs.insert(g_HookedJob);
            g_ConfirmedBadJob.store(g_HookedJob);
        }
    }

    static bool SafeReadJobDataModelName(uintptr_t job, char* outBuf, size_t outBufLen, uintptr_t* outDm = nullptr, uint64_t* outPlaceId = nullptr);

    bool HasAlternateNonBadJob()
    {
        uintptr_t currentJob = 0;
        std::set<uintptr_t> badCopy;
        {
            std::lock_guard<std::mutex> lock(g_HookMutex);
            currentJob = g_HookedJob;
            badCopy = g_BadJobs;
        }
        for (uintptr_t job : GetJobs())
        {
            if (GetJobName(job) != "WaitingHybridScriptsJob")
                continue;
            if (job == currentJob || badCopy.count(job) != 0)
                continue;
            return true;
        }
        return false;
    }

    static bool IsReadablePtr(const void* ptr, size_t size = sizeof(uintptr_t))
    {
        if (!ptr || reinterpret_cast<uintptr_t>(ptr) < 0x10000)
            return false;

        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(ptr, &mbi, sizeof(mbi)))
            return false;

        if (mbi.State != MEM_COMMIT)
            return false;

        const DWORD prot = mbi.Protect & ~(PAGE_GUARD | PAGE_NOCACHE | PAGE_WRITECOMBINE);
        const bool readable = (prot == PAGE_READONLY || prot == PAGE_READWRITE ||
                               prot == PAGE_EXECUTE_READ || prot == PAGE_EXECUTE_READWRITE ||
                               prot == PAGE_WRITECOPY || prot == PAGE_EXECUTE_WRITECOPY);
        if (!readable)
            return false;

        const uintptr_t end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        return reinterpret_cast<uintptr_t>(ptr) + size <= end;
    }

    // Removed: HookedStep used to unconditionally stamp identity 8 + every
    // capability bit (0xFFFFFFFFFFFFFFFF) onto the native step-thread's TLS
    // security context on *every single tick*, for the whole duration of
    // Step() — not scoped to our own deferred script, but affecting every
    // job and every bit of Roblox engine code that happened to run on that
    // thread during that step. That is very likely what got the process
    // killed (no crash dump was produced, consistent with an anti-cheat
    // detecting an implausible identity broadly applied rather than an
    // actual memory fault). Execution.cpp already does the correct, scoped
    // version of this: it calls Scheduler::SetThreadCapabilities() only on
    // the specific lua_State thread TaskDefer creates for our own script.

    struct CallbackSEHResult
    {
        bool  fired;
        DWORD code;
    };

    // Same C2712 constraint as DoHookedStepIdentity: no C++ RAII locals allowed
    // in a function containing __try. callback is passed by reference (not by
    // value), so nothing here owns or destroys it.
    static __declspec(noinline) void CallStepCallbackGuarded(const std::function<void()>& callback, CallbackSEHResult* r) noexcept
    {
        r->fired = false;
        r->code = 0;
        __try
        {
            callback();
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            r->fired = true;
            r->code = GetExceptionCode();
        }
    }

    static uintptr_t __fastcall HookedStep(uintptr_t job, uintptr_t stats)
    {
        static bool s_LoggedFirstEntry = false;
        if (!s_LoggedFirstEntry)
        {
            s_LoggedFirstEntry = true;
            GLLog::Write("[Scheduler] HookedStep entered!");
        }

        // DataModel-name auto-detection (LuaApp vs. the real in-game job) was
        // tried here three times -- a raw memory read (wrong offsets, twice),
        // a direct Lua_PCall from this exact hook (access violation every
        // call), and finally routing it through Execution::QueueScript to run
        // via the same TaskSpawn path real scripts use. That last one still
        // crashed Roblox on injection with no diagnostic log available to
        // explain why. Reverted entirely rather than guess a fourth fix blind:
        // g_ConfirmedBadJob (declared above) is simply never set anymore, so
        // FindJobByName always falls back to "first match" -- the same
        // behaviour this project had before any of these attempts, which
        // never crashed on injection even though it could occasionally hook
        // the menu instead of the real game on the very first try.

        std::function<void()> callback;
        {
            std::lock_guard<std::mutex> lock(g_HookMutex);
            callback = g_OnStepCallback;
        }

        // 2026-12-07: UNC testing showed the previous narrow window (armed only
        // around the single synchronous CallTaskDefer call in Execution.cpp) only
        // covers a script up to its FIRST yield -- any API called after
        // task.wait/RenderStepped:Wait()/a blocking request resumes through
        // Roblox's OWN scheduler inside original(job, stats) below, which runs
        // AFTER our callback and therefore outside that old window entirely.
        // Widened here on Sam's explicit decision after being told plainly what
        // this costs: the real capability-check hook (not a raw TLS data write,
        // see InstallCapabilityCheckHook's own comment) now stays forced-true for
        // this whole Step tick -- our callback AND Roblox's real Step() logic,
        // where yielded coroutines actually resume. Still toggled off between
        // ticks, never a permanent global flip. InstallCapabilityCheckHook is
        // idempotent/cheap, called here too so this works even before any
        // script has been executed yet.
        // Disabled until the live build's prologue and call sites are
        // validated. Both routines patch Roblox text and an incorrect RVA or
        // instruction boundary can crash the client on the first Step tick.
        // Capability handling remains limited to the executor's own calls.
        constexpr bool kExperimentalCapabilityHooksEnabled = false;
        bool capHookReady = false;
        if constexpr (kExperimentalCapabilityHooksEnabled)
        {
            capHookReady = Scheduler::InstallCapabilityCheckHook();
            if (capHookReady)
                Scheduler::SetForceCapabilityPass(true);
            Scheduler::InstallGetTlsPointerObserver();
        }

        if (callback)
        {
            // Unlike DoHookedStepIdentity, this call used to run completely
            // unguarded, so any access violation inside the callback chain
            // (D3DHook::TryInit, Environment::Initialize, Execution::ProcessQueue,
            // and anything a queued script does) would propagate straight out of
            // this vtable-hooked function into Roblox's own job-stepping code —
            // silently aborting this Step tick with no log anywhere, every single
            // tick, with nothing to show it ever happened.
            CallbackSEHResult cbResult{};
            CallStepCallbackGuarded(callback, &cbResult);
            if (cbResult.fired)
            {
                static int s_LoggedCallbackExCount = 0;
                if (s_LoggedCallbackExCount < 5)
                {
                    ++s_LoggedCallbackExCount;
                    GLLog::Write("[Scheduler] Exception in Step callback (D3DHook/Environment/Execution): 0x%08X", cbResult.code);
                }
            }
        }

        StepFn original;
        {
            std::lock_guard<std::mutex> lock(g_HookMutex);
            original = g_OriginalStep;
        }
        uintptr_t result = original ? original(job, stats) : 0;

        if (capHookReady)
            Scheduler::SetForceCapabilityPass(false);

        return result;
    }

    uintptr_t GetRawScheduler()
    {
        if (!IsReadablePtr(reinterpret_cast<const void*>(Offsets::RawScheduler)))
            return 0;
        return *reinterpret_cast<uintptr_t*>(Offsets::RawScheduler);
    }

    std::vector<uintptr_t> GetJobs()
    {
        std::vector<uintptr_t> jobs;
        uintptr_t scheduler = GetRawScheduler();
        if (!scheduler || !IsReadablePtr(reinterpret_cast<const void*>(scheduler + Offsets::jobs_offsets::end)))
            return jobs;

        uintptr_t start = *reinterpret_cast<uintptr_t*>(scheduler + Offsets::jobs_offsets::start);
        uintptr_t end   = *reinterpret_cast<uintptr_t*>(scheduler + Offsets::jobs_offsets::end);

        if (!start || !end || end <= start || (end - start) > 0x10000)
            return jobs;

        for (uintptr_t ptr = start; ptr < end; ptr += 0x10)
        {
            if (!IsReadablePtr(reinterpret_cast<const void*>(ptr)))
                break;
            uintptr_t job = *reinterpret_cast<uintptr_t*>(ptr);
            if (IsReadablePtr(reinterpret_cast<const void*>(job)))
                jobs.push_back(job);
        }

        return jobs;
    }

    std::string GetJobName(uintptr_t job)
    {
        if (!IsReadablePtr(reinterpret_cast<const void*>(job + Offsets::jobs_offsets::job_name), 32))
            return "";

        const uintptr_t strAddr = job + Offsets::jobs_offsets::job_name;
        const size_t size = *reinterpret_cast<const size_t*>(strAddr + 0x10);
        const size_t capacity = *reinterpret_cast<const size_t*>(strAddr + 0x18);

        if (size == 0 || size > 256)
            return "";

        if (capacity < 16)
        {
            return std::string(reinterpret_cast<const char*>(strAddr), size);
        }

        const char* heapPtr = *reinterpret_cast<const char* const*>(strAddr);
        if (!IsReadablePtr(heapPtr, size))
            return "";

        return std::string(heapPtr, size);
    }


    // Thread-agnostic: called from both the safe game thread (via
    // Execution/GetScriptContext) and the retry-timer thread (via
    // InstallStepHook), so this must never touch a lua_State directly -- only
    // cheap, read-only native memory and the g_ConfirmedBadJob flag set
    // elsewhere (safely) from HookedStep.
    static bool SafeReadJobDataModelName(uintptr_t job, char* outBuf, size_t outBufLen, uintptr_t* outDm, uint64_t* outPlaceId)
    {
        if (!outBuf || outBufLen < 2)
            return false;
        outBuf[0] = '\0';
        if (outPlaceId) *outPlaceId = 0;

        __try
        {
            uintptr_t sc = *reinterpret_cast<const uintptr_t*>(job + Offsets::jobs_offsets::scriptContext);
            if (sc < 0x10000) return false;
            uintptr_t dm = *reinterpret_cast<const uintptr_t*>(sc + Offsets::ScriptContext::DataModel);
            if (dm < 0x10000) return false;
            if (outDm) *outDm = dm;
            if (outPlaceId && IsReadablePtr(reinterpret_cast<const void*>(dm + Offsets::DataModel::PlaceId), sizeof(uint64_t)))
                *outPlaceId = *reinterpret_cast<const uint64_t*>(dm + Offsets::DataModel::PlaceId);

            // Instance::Name (0x68) is a pointer to an MSVC std::string
            uintptr_t strPtr = *reinterpret_cast<const uintptr_t*>(dm + 0x68);
            if (strPtr < 0x10000) return false;

            size_t sz = *reinterpret_cast<const size_t*>(strPtr + 0x10);
            if (sz == 0 || sz > 256) return false;

            uintptr_t dataPtr = strPtr;
            if (sz >= 16)
            {
                dataPtr = *reinterpret_cast<const uintptr_t*>(strPtr);
                if (dataPtr < 0x10000) return false;
            }

            size_t copyLen = sz < (outBufLen - 1) ? sz : (outBufLen - 1);
            std::memcpy(outBuf, reinterpret_cast<const void*>(dataPtr), copyLen);
            outBuf[copyLen] = '\0';
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            outBuf[0] = '\0';
            if (outPlaceId) *outPlaceId = 0;
            return false;
        }
    }

    uintptr_t FindJobByName(const std::string& name, uintptr_t excludeJob)
    {
        uintptr_t lastMatch = 0;
        uintptr_t lastNonExcluded = 0;
        uintptr_t placeIdMatch = 0;
        uintptr_t ugcMatch = 0;
        uintptr_t nonLuaAppMatch = 0;

        static size_t s_LastCount = 0;
        std::vector<uintptr_t> matches;

        for (uintptr_t job : GetJobs())
        {
            if (GetJobName(job) != name)
                continue;
            matches.push_back(job);
            lastMatch = job;

            bool isBad = (job == excludeJob) || (g_BadJobs.count(job) != 0);
            if (!isBad)
                lastNonExcluded = job;

            if (name == "WaitingHybridScriptsJob" && !isBad)
            {
                char dmName[64]{};
                uintptr_t dm = 0;
                uint64_t placeId = 0;
                if (SafeReadJobDataModelName(job, dmName, sizeof(dmName), &dm, &placeId))
                {
                    if (placeId != 0)
                        placeIdMatch = job;
                    if (std::strcmp(dmName, "Ugc") == 0)
                        ugcMatch = job;
                    else if (std::strcmp(dmName, "LuaApp") != 0)
                        nonLuaAppMatch = job;
                }
            }
        }

        if (name == "WaitingHybridScriptsJob" && matches.size() != s_LastCount)
        {
            s_LastCount = matches.size();
            GLLog::Write("[Scheduler] Found %zu WaitingHybridScriptsJob(s):", matches.size());
            for (size_t i = 0; i < matches.size(); ++i)
            {
                uintptr_t sc = 0;
                if (IsReadablePtr(reinterpret_cast<const void*>(matches[i] + Offsets::jobs_offsets::scriptContext)))
                    sc = *reinterpret_cast<uintptr_t*>(matches[i] + Offsets::jobs_offsets::scriptContext);
                char dmName[64]{};
                uintptr_t dm = 0;
                uint64_t placeId = 0;
                SafeReadJobDataModelName(matches[i], dmName, sizeof(dmName), &dm, &placeId);
                GLLog::Write("[Scheduler]   [%zu] job=0x%p sc=0x%p dm=0x%p name='%s' placeId=%llu bad=%d",
                    i, reinterpret_cast<void*>(matches[i]), reinterpret_cast<void*>(sc),
                    reinterpret_cast<void*>(dm), dmName, static_cast<unsigned long long>(placeId),
                    (matches[i] == excludeJob || g_BadJobs.count(matches[i]) != 0) ? 1 : 0);
            }
        }

        if (placeIdMatch)
            return placeIdMatch;
        if (ugcMatch)
            return ugcMatch;
        if (nonLuaAppMatch)
            return nonLuaAppMatch;

        return lastNonExcluded ? lastNonExcluded : lastMatch;
    }

    uintptr_t GetScriptContext()
    {
        uintptr_t job = 0;
        {
            std::lock_guard<std::mutex> lock(g_HookMutex);
            job = g_HookedJob;
        }
        if (!job)
            job = FindJobByName("WaitingHybridScriptsJob");
        if (!job || !IsReadablePtr(reinterpret_cast<const void*>(job + Offsets::jobs_offsets::scriptContext)))
            return 0;
        return *reinterpret_cast<uintptr_t*>(job + Offsets::jobs_offsets::scriptContext);
    }

    lua_State* GetMainLuaState()
    {
        uintptr_t scriptContext = GetScriptContext();
        if (!IsReadablePtr(reinterpret_cast<const void*>(scriptContext)))
            return nullptr;
        return Roblox::GetState(scriptContext);
    }

    void SetThreadCapabilities(lua_State* L, uint32_t identity, uint64_t capabilities)
    {
        if (!IsReadablePtr(L, sizeof(lua_State)) ||
            !IsReadablePtr(L->userdata, offsetof(RobloxExtraSpace, Identity) + sizeof(uint32_t)))
            return;

        L->userdata->Identity = identity;
        L->userdata->Capabilities = capabilities;
    }

    // Calling convention confirmed live via RobloxDumper's gl_capability_check
    // job (static disassembly of the real "lacking capability" error path,
    // 2026-12-05): GetTlsPointer(rcx, edx) is called there as
    // GetTlsPointer(*(uintptr_t*)IdentityPtr, 1) -- i.e. the first argument is
    // the VALUE stored at the IdentityPtr global, not that global's own
    // address, and the second argument (ensure/create-if-missing) is passed
    // as 1. The same trace showed the returned pointer's fields at +0x0 and
    // +0x10 read via movups/movsd immediately after the call, and a later
    // cluster of reads at +0x18/+0x28/+0x30 on the same register -- matching
    // IdentityStructResolverContext/Capabilities/CapabilityResolver exactly,
    // not just "nearby in the function" guesswork.
    // ---------- Capability error bypass (inline patch permanent) ----------
    // RVA de la fn "lacking capability %s" sur build 0.750.0.7502041,
    // confirme par RoDumper gl_capability_check.error_fn / gl_publish_core.
    static constexpr uintptr_t kCapabilityErrorFnRva = 0x1D8E9A0;
    static bool g_CapabilityErrorPatched = false;

    bool InstallCapabilityErrorBypass()
    {
        if (g_CapabilityErrorPatched)
            return true;

        HMODULE mod = GetModuleHandleA(nullptr);
        if (!mod) {
            GLLog::Write("[Scheduler] InstallCapabilityErrorBypass: GetModuleHandleA failed");
            return false;
        }

        uint8_t* target = reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(mod) + kCapabilityErrorFnRva);

        // xor eax,eax; ret -- 4 octets, retourne 0 sans toucher la pile ni les args.
        const uint8_t patch[4] = { 0x33, 0xC0, 0xC3, 0x90 }; // xor eax,eax ; ret ; nop

        DWORD oldProt = 0;
        if (!VirtualProtect(target, sizeof(patch), PAGE_EXECUTE_READWRITE, &oldProt)) {
            GLLog::Write("[Scheduler] InstallCapabilityErrorBypass: VirtualProtect RW failed at 0x%p (err=%lu)",
                target, GetLastError());
            return false;
        }

        __try {
            // Log original bytes for forensics / revert if needed.
            GLLog::Write("[Scheduler] InstallCapabilityErrorBypass: patching 0x%p original bytes = %02X %02X %02X %02X",
                target, target[0], target[1], target[2], target[3]);
            std::memcpy(target, patch, sizeof(patch));
        }
        __except (EXCEPTION_EXECUTE_HANDLER) {
            VirtualProtect(target, sizeof(patch), oldProt, &oldProt);
            GLLog::Write("[Scheduler] InstallCapabilityErrorBypass: SEH during memcpy 0x%08X", GetExceptionCode());
            return false;
        }

        DWORD unused = 0;
        VirtualProtect(target, sizeof(patch), oldProt, &unused);
        FlushInstructionCache(GetCurrentProcess(), target, sizeof(patch));

        g_CapabilityErrorPatched = true;
        GLLog::Write("[Scheduler] InstallCapabilityErrorBypass OK: fn @ 0x%p patched to xor eax,eax ; ret ; nop", target);
        return true;
    }

    // ---------- Capability error bypass, caller-side (safe variant) ----------
    // See the long comment in TaskScheduler.hpp. error_fn itself (kCapabilityErrorFnRva)
    // is never touched here -- only the handful of "E8 <rel32> CC" call sites that
    // actually invoke it get NOPed, which cannot break MSVC's noreturn-trap invariant
    // anywhere else in the binary (every other call to error_fn, if any exist outside
    // the scanned range, is untouched).
    static std::atomic<bool> g_CapabilityErrorSitesPatched{false};

    bool InstallCapabilityErrorCallSiteBypass()
    {
        if (g_CapabilityErrorSitesPatched.load(std::memory_order_acquire))
            return true;

        HMODULE mod = GetModuleHandleA(nullptr);
        if (!mod)
        {
            GLLog::Write("[Scheduler] InstallCapabilityErrorCallSiteBypass: GetModuleHandleA failed");
            return false;
        }

        const uintptr_t base = reinterpret_cast<uintptr_t>(mod);
        const uintptr_t errorFnAddr = base + kCapabilityErrorFnRva;

        auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
        if (!IsReadablePtr(dos, sizeof(IMAGE_DOS_HEADER)) || dos->e_magic != IMAGE_DOS_SIGNATURE)
        {
            GLLog::Write("[Scheduler] InstallCapabilityErrorCallSiteBypass: bad DOS header");
            return false;
        }

        auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(base + static_cast<uintptr_t>(dos->e_lfanew));
        if (!IsReadablePtr(nt, sizeof(IMAGE_NT_HEADERS64)) || nt->Signature != IMAGE_NT_SIGNATURE)
        {
            GLLog::Write("[Scheduler] InstallCapabilityErrorCallSiteBypass: bad NT header");
            return false;
        }

        uintptr_t textStart = 0;
        size_t textSize = 0;
        auto* section = IMAGE_FIRST_SECTION(nt);
        for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section)
        {
            if (!IsReadablePtr(section, sizeof(IMAGE_SECTION_HEADER)))
                break;
            if (std::memcmp(section->Name, ".text", 5) == 0)
            {
                textStart = base + section->VirtualAddress;
                textSize  = section->Misc.VirtualSize;
                break;
            }
        }

        if (!textStart || !textSize || !IsReadablePtr(reinterpret_cast<void*>(textStart), 16))
        {
            GLLog::Write("[Scheduler] InstallCapabilityErrorCallSiteBypass: .text section not found/readable");
            return false;
        }

        size_t patchedCount = 0;
        __try
        {
            uint8_t* p = reinterpret_cast<uint8_t*>(textStart);
            uint8_t* textEnd = p + textSize;
            for (; p + 6 <= textEnd; ++p)
            {
                // E8 = call rel32 (5 bytes); must be immediately followed by the
                // compiler's noreturn trap (CC) to count as a genuine error_fn call site.
                if (p[0] != 0xE8 || p[5] != 0xCC)
                    continue;

                int32_t rel32;
                std::memcpy(&rel32, p + 1, sizeof(rel32));
                const uintptr_t target = reinterpret_cast<uintptr_t>(p) + 5 + static_cast<intptr_t>(rel32);
                if (target != errorFnAddr)
                    continue;

                DWORD oldProt = 0;
                if (!VirtualProtect(p, 6, PAGE_EXECUTE_READWRITE, &oldProt))
                {
                    GLLog::Write("[Scheduler] InstallCapabilityErrorCallSiteBypass: VirtualProtect failed at 0x%p (err=%lu)", p, GetLastError());
                    continue;
                }
                std::memset(p, 0x90, 6);
                VirtualProtect(p, 6, oldProt, &oldProt);
                FlushInstructionCache(GetCurrentProcess(), p, 6);
                GLLog::Write("[Scheduler] InstallCapabilityErrorCallSiteBypass: NOPed call site 0x%p -> error_fn 0x%p", p, reinterpret_cast<void*>(errorFnAddr));
                ++patchedCount;
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            GLLog::Write("[Scheduler] InstallCapabilityErrorCallSiteBypass: SEH exception 0x%08X during scan (patched %zu site(s) before fault)",
                GetExceptionCode(), patchedCount);
        }

        g_CapabilityErrorSitesPatched.store(true, std::memory_order_release);
        GLLog::Write("[Scheduler] InstallCapabilityErrorCallSiteBypass OK: %zu call site(s) NOPed (error_fn body untouched)", patchedCount);
        return patchedCount > 0;
    }

    // ===== Script weak_ptr stamping (option D) =====
    // Snapshot stocke globalement : 16 octets du weak_ptr<Script> capture
    // depuis un lua_State game-side. Protege par mutex sur l'ecriture
    // (lectures sont atomiques pour les pointeurs 64-bit alignes).
    // ExtraSpace layout (confirme hyperion_win_next 0.750.0.7502041) : Script est a
    // +0x68, c'est un std::weak_ptr<Script> (16 octets : _Ptr + _Rep).
    constexpr uintptr_t kExtraSpaceScriptOffset = 0x68;

    // Lock-free pour eviter C2712 SEH-vs-unwinding : atomic + simple spinlock
    // via compare-exchange sur un flag d'initialisation. On n'ecrit le snapshot
    // qu'une seule fois (idempotent), donc pas besoin de mutex RAII.
    static uint8_t g_GameScriptSnapshotBytes[16] = {0};
    static std::atomic<bool> g_HasScriptSnapshot{false};

    bool HasGameScriptSnapshot()
    {
        return g_HasScriptSnapshot.load(std::memory_order_acquire);
    }

    // Helper SEH-pur : lit 16 octets du src vers un buffer de sortie, ok=true si OK
    static void SafeRead16(const void* src, uint8_t* out, bool* ok) noexcept
    {
        *ok = false;
        __try
        {
            std::memcpy(out, src, 16);
            *ok = true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { *ok = false; }
    }

    // Helper SEH-pur : ecrit 16 octets du src vers dst, ok=true si OK
    static void SafeWrite16(void* dst, const uint8_t* src, bool* ok) noexcept
    {
        *ok = false;
        __try
        {
            std::memcpy(dst, src, 16);
            *ok = true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { *ok = false; }
    }

    // SEH-pur : copie up to n bytes du src vers dst, ok=true si OK
    static void SafeReadN(const void* src, uint8_t* out, size_t n, bool* ok) noexcept
    {
        *ok = false;
        __try
        {
            std::memcpy(out, src, n);
            *ok = true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { *ok = false; }
    }

    bool TrySnapshotGameScriptWeakPtr(lua_State* gameL)
    {
        if (g_HasScriptSnapshot.load(std::memory_order_acquire)) return true;
        if (!IsReadablePtr(gameL, sizeof(lua_State))) return false;
        if (!IsReadablePtr(gameL->userdata, 0x90)) return false;

        uint8_t* src = reinterpret_cast<uint8_t*>(gameL->userdata) + kExtraSpaceScriptOffset;
        uint8_t tmp[16] = {0};
        bool ok = false;
        SafeRead16(src, tmp, &ok);
        if (!ok) return false;

        // _Ptr et _Rep du weak_ptr == 0 signifie Script non attache
        uint64_t ptr = 0, rep = 0;
        std::memcpy(&ptr, tmp, 8);
        std::memcpy(&rep, tmp + 8, 8);
        if (ptr == 0 || rep == 0) return false;

        // CAS atomique : premier gagnant installe le snapshot
        bool expected = false;
        if (!g_HasScriptSnapshot.compare_exchange_strong(expected, true,
            std::memory_order_acq_rel))
            return true; // deja installe par un autre thread

        std::memcpy(g_GameScriptSnapshotBytes, tmp, 16);
        GLLog::Write("[Scheduler] Snapshotted game Script weak_ptr: _Ptr=0x%llX _Rep=0x%llX from L->userdata=0x%p",
            static_cast<unsigned long long>(ptr),
            static_cast<unsigned long long>(rep),
            gameL->userdata);

        // DUMP HEX des 0x400 premiers octets du Script Instance pour decoder
        // l'offset de la propriete Capabilities au-dela du range deja scanne.
        // On cherche un uint64_t qui ressemble a une bitmask SecurityCapabilities
        // (bit 0-5, bits 8-53, bit 59-63 selon les valeurs publiques de l'enum).
        if (IsReadablePtr(reinterpret_cast<const void*>(ptr), 0x400))
        {
            uint8_t dump[0x400] = {0};
            bool dumpOk = false;
            SafeReadN(reinterpret_cast<const void*>(ptr), dump, sizeof(dump), &dumpOk);
            if (dumpOk)
            {
                // Log en 32 lignes de 32 octets (hex). Compact pour lecture dans le .log.
                for (int line = 0; line < 32; ++line)
                {
                    char hexbuf[32 * 3 + 16] = {0};
                    int offset = line * 32;
                    char* p = hexbuf;
                    for (int i = 0; i < 32; ++i)
                    {
                        snprintf(p, sizeof(hexbuf) - (p - hexbuf), "%02X ", dump[offset + i]);
                        p += 3;
                    }
                    GLLog::Write("[ScriptDump] +0x%03X: %s", offset, hexbuf);
                }

                // Scan plus large : un uint64 est un candidat capability si :
                //   - Il a au moins 2 bits set dans la zone des capabilities connues
                //   - Il n'est pas un pointeur (pas dans la plage 0x00007F00..00007FFF exe,
                //     ni dans la plage 0x0000013B.. game heap)
                //   - Il n'est pas un petit nombre (>= 0x10000)
                // Mask des bits "known cap" d'apres l'enum Hyperion
                constexpr uint64_t kKnownCapsMask =
                    0x0000003F        // bits 0-5 Plugin..NotAccessible
                    | 0x0000300ULL    // bits 8-9 RunClientScript/RunServerScript
                    | 0x0000800ULL    // bit 11 AccessOutsideWrite
                    | 0x00008000ULL   // bit 15 Unassigned
                    | 0x003FFFFFFFF0000ULL  // bits 16-53 Load...AvatarBehavior
                    | 0xF800000000000000ULL // bits 59-63 PluginOrOpenCloud..Restricted
                    | 0x0800000000000000ULL; // bit 59 RemoteCommand

                for (int off = 0; off < 0x400 - 8; off += 8)
                {
                    uint64_t val = 0;
                    std::memcpy(&val, dump + off, 8);
                    if (val == 0) continue;

                    // Skip pointers : upper 16 bits in canonical user space range
                    uint64_t upper = val >> 48;
                    if (upper == 0x0000 && (val & 0xFFFF00000000ULL) >= 0x010000000000ULL) continue; // heap ptr
                    if (upper == 0x7FF7 || upper == 0x7FFD || upper == 0x7FFE) continue; // module/system ptr

                    // Compte les bits set dans la zone known-caps
                    uint64_t capBits = val & kKnownCapsMask;
                    int capBitCount = 0;
                    for (uint64_t v = capBits; v; v >>= 1) if (v & 1) ++capBitCount;

                    if (capBitCount >= 1 && val < 0x0001000000000000ULL)
                    {
                        // Petit uint64 avec des bits dans la zone capabilities
                        GLLog::Write("[ScriptDump] CANDIDATE Capabilities at +0x%X = 0x%016llX (cap_bits=%d)",
                            off, static_cast<unsigned long long>(val), capBitCount);
                    }
                    else if (capBitCount >= 3 && (val & 0xFFF0000000000000ULL) == 0x8000000000000000ULL)
                    {
                        // Pattern 0x80xx... avec Restricted + d'autres bits
                        GLLog::Write("[ScriptDump] CANDIDATE Capabilities at +0x%X = 0x%016llX (cap_bits=%d, Restricted+)",
                            off, static_cast<unsigned long long>(val), capBitCount);
                    }
                }
            }
        }
        return true;
    }

    ScriptWeakPtrSnapshot InjectScriptWeakPtr(lua_State* execL)
    {
        ScriptWeakPtrSnapshot snap{};
        if (!g_HasScriptSnapshot.load(std::memory_order_acquire)) return snap;
        if (!IsReadablePtr(execL, sizeof(lua_State))) return snap;
        if (!IsReadablePtr(execL->userdata, 0x90)) return snap;

        uint8_t* dst = reinterpret_cast<uint8_t*>(execL->userdata) + kExtraSpaceScriptOffset;

        bool ok = false;
        SafeRead16(dst, snap.savedBytes, &ok);
        if (!ok) return snap;

        SafeWrite16(dst, g_GameScriptSnapshotBytes, &ok);
        if (!ok) return snap;

        snap.extraSpace = execL->userdata;
        snap.valid = true;

        static std::atomic<int> s_logged{0};
        if (s_logged.load() < 5)
        {
            s_logged.fetch_add(1);
            uint64_t ptr = 0, rep = 0;
            std::memcpy(&ptr, dst, 8);
            std::memcpy(&rep, dst + 8, 8);
            GLLog::Write("[Scheduler] InjectScriptWeakPtr OK: exec L->userdata=0x%p _Ptr=0x%llX _Rep=0x%llX",
                execL->userdata,
                static_cast<unsigned long long>(ptr),
                static_cast<unsigned long long>(rep));
        }
        return snap;
    }

    void RestoreScriptWeakPtr(const ScriptWeakPtrSnapshot& snapshot)
    {
        if (!snapshot.valid || !snapshot.extraSpace) return;
        uint8_t* dst = reinterpret_cast<uint8_t*>(snapshot.extraSpace) + kExtraSpaceScriptOffset;
        bool ok = false;
        SafeWrite16(dst, snapshot.savedBytes, &ok);
    }

    // ===== Script.Capabilities patch =====
    // Was: 5 candidate offsets {0x090, 0x250, 0x288, 0x290, 0x360} patched
    // simultaneously on the theory that none held a pointer or a value above
    // 0x10000. Falsified live 2026-12-07: on the real borrowed Script that run,
    // +0x250/+0x288/+0x290 held canonical heap pointers (e.g. 0x1A888B0F400),
    // got stamped to 0xFFFFFFFFFFFFFFFF, and -- per the restore path only ever
    // having covered the +0x90 primary -- were left that way permanently on a
    // real, shared, live game Instance. The game crashed shortly after. Single-
    // offset only from here on; +0x90 is the one independently corroborated
    // elsewhere (TaskScheduler.hpp's SecurityCapabilities/ReflectionType 0x52
    // note) rather than resting solely on this one hex-dump scan.
    constexpr uintptr_t kScriptCapabilitiesOffset = 0x90;

    // Reject-if-pointer-shaped guard: a real SecurityCapabilities bitmask is a
    // sparse 64-bit mask (Roblox currently defines on the order of five dozen
    // capability bits), never a canonical heap/module pointer. Canonical user-
    // space x64 pointers have their top 16 bits zero and still sit above this
    // threshold in every dump seen so far (module/heap addresses start well
    // past 1<<40); treat anything at or above it as "probably a pointer, not a
    // bitmask" and refuse to touch it rather than guess.
    constexpr uint64_t kPointerShapedThreshold = 1ULL << 40;

    static void SafeRead8(const void* src, uint64_t* out, bool* ok) noexcept
    {
        *ok = false;
        __try
        {
            *out = *reinterpret_cast<const uint64_t*>(src);
            *ok = true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { *ok = false; }
    }

    static void SafeWrite8(void* dst, uint64_t val, bool* ok) noexcept
    {
        *ok = false;
        __try
        {
            *reinterpret_cast<uint64_t*>(dst) = val;
            *ok = true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { *ok = false; }
    }

    ScriptCapsPatchSnapshot PatchSnapshottedScriptCapabilities(uint64_t newCaps)
    {
        ScriptCapsPatchSnapshot snap{};
        if (!g_HasScriptSnapshot.load(std::memory_order_acquire)) return snap;

        uint64_t scriptPtr = 0;
        std::memcpy(&scriptPtr, g_GameScriptSnapshotBytes, 8);
        if (scriptPtr == 0) return snap;

        void* capsAddr = reinterpret_cast<void*>(scriptPtr + kScriptCapabilitiesOffset);
        if (!IsReadablePtr(capsAddr, 8)) return snap;

        uint64_t original = 0;
        bool ok = false;
        SafeRead8(capsAddr, &original, &ok);
        if (!ok) return snap;

        if (original >= kPointerShapedThreshold)
        {
            GLLog::Write("[Scheduler] PatchSnapshottedScriptCapabilities: addr=0x%p (+0x%llX) original=0x%016llX looks pointer-shaped, refusing to touch it.",
                capsAddr, static_cast<unsigned long long>(kScriptCapabilitiesOffset),
                static_cast<unsigned long long>(original));
            return snap;
        }

        SafeWrite8(capsAddr, newCaps, &ok);
        if (!ok) return snap;

        snap.capsAddr = capsAddr;
        snap.savedValue = original;
        snap.valid = true;

        static std::atomic<int> s_logged{0};
        if (s_logged.fetch_add(1) < 5)
        {
            GLLog::Write("[Scheduler] PatchSnapshottedScriptCapabilities OK: addr=0x%p (+0x%llX) original=0x%016llX new=0x%016llX",
                capsAddr,
                static_cast<unsigned long long>(kScriptCapabilitiesOffset),
                static_cast<unsigned long long>(original),
                static_cast<unsigned long long>(newCaps));
        }
        return snap;
    }

    void RestoreSnapshottedScriptCapabilities(const ScriptCapsPatchSnapshot& snapshot)
    {
        if (!snapshot.valid || !snapshot.capsAddr) return;
        bool ok = false;
        SafeWrite8(snapshot.capsAddr, snapshot.savedValue, &ok);
    }

    // CapabilityResolver (+0x30) resolution, confirmed live via RoDumper's
    // extended gl_capability_check trace (2026-12-07, RVA 0x7CDE70): the real
    // check only NULL-tests the resolver pointer -- it is never invoked as a
    // callback. When non-null, a fixed global dispatcher is called with
    // (ResolverContext@0x18, Capabilities@0x28), its return value OVERWRITES
    // Capabilities@0x28, and the resolver field is zeroed -- all of this
    // happens immediately before the AND/CMP against the required bitmask.
    // So on any real script thread (resolver != 0), whatever we forge into
    // Capabilities@0x28 gets clobbered one instruction before it matters.
    // Fix: zero the resolver field ourselves so the jz at 0x7CDE97 takes the
    // direct-bitmask branch and the dispatcher is never reached. Narrow-scope
    // only -- set immediately before the synchronous TaskSpawn/TaskDefer call,
    // restored immediately after via RestoreTlsCapabilities (which already
    // writes back snap.savedResolver unconditionally), never left standing,
    // same pattern as the existing Capabilities override.
    TlsIdentitySnapshot OverrideTlsCapabilities(uint32_t identity, uint64_t capabilities)
    {
        TlsIdentitySnapshot snap{};
        __try
        {
            if (!Offsets::RobloxThread::GetTlsPointer || !IsReadablePtr(reinterpret_cast<const void*>(Offsets::RobloxThread::IdentityPtr)))
            {
                GLLog::Write("[Scheduler] OverrideTlsCapabilities: GetTlsPointer or IdentityPtr not readable -- bailing out.");
                return snap;
            }

            uintptr_t identityData = *reinterpret_cast<uintptr_t*>(Offsets::RobloxThread::IdentityPtr);
            void* identityStruct = Roblox::GetTlsPointer(identityData, 1);

            const size_t structTail = Offsets::RobloxThread::IdentityStructCapabilityResolver + sizeof(uintptr_t);
            if (!IsReadablePtr(identityStruct, structTail))
            {
                GLLog::Write("[Scheduler] OverrideTlsCapabilities: identityStruct 0x%p not readable (tail %zu) -- bailing out.",
                    identityStruct, structTail);
                return snap;
            }

            const uintptr_t base = reinterpret_cast<uintptr_t>(identityStruct);
            snap.identityStruct = identityStruct;
            snap.savedIdentity = *reinterpret_cast<uint32_t*>(base + Offsets::RobloxThread::IdentityStructIdentity);
            snap.savedCapabilities = *reinterpret_cast<uint64_t*>(base + Offsets::RobloxThread::IdentityStructCapabilities);
            snap.savedResolver = *reinterpret_cast<uintptr_t*>(base + Offsets::RobloxThread::IdentityStructCapabilityResolver);

            *reinterpret_cast<uint32_t*>(base + Offsets::RobloxThread::IdentityStructIdentity) = identity;
            *reinterpret_cast<uint64_t*>(base + Offsets::RobloxThread::IdentityStructCapabilities) = capabilities;
            // Zero the resolver so the real check's null-test takes the direct-bitmask
            // branch instead of calling the dispatcher that would overwrite Capabilities
            // right before the compare (see comment above OverrideTlsCapabilities).
            *reinterpret_cast<uintptr_t*>(base + Offsets::RobloxThread::IdentityStructCapabilityResolver) = 0;

            snap.valid = true;

            static int s_loggedCount = 0;
            if (s_loggedCount < 20)
            {
                ++s_loggedCount;
                GLLog::Write("[Scheduler] OverrideTlsCapabilities OK: struct=0x%p id %u->%u caps 0x%llX->0x%llX resolver=0x%p->0",
                    identityStruct, snap.savedIdentity, identity,
                    static_cast<unsigned long long>(snap.savedCapabilities), static_cast<unsigned long long>(capabilities),
                    reinterpret_cast<void*>(snap.savedResolver));
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            GLLog::Write("[Scheduler] OverrideTlsCapabilities: SEH exception 0x%08X", GetExceptionCode());
            snap.valid = false;
            snap.identityStruct = nullptr;
        }
        return snap;
    }

    void RestoreTlsCapabilities(const TlsIdentitySnapshot& snapshot)
    {
        if (!snapshot.valid || !snapshot.identityStruct)
            return;

        __try
        {
            const uintptr_t base = reinterpret_cast<uintptr_t>(snapshot.identityStruct);
            *reinterpret_cast<uint32_t*>(base + Offsets::RobloxThread::IdentityStructIdentity) = snapshot.savedIdentity;
            *reinterpret_cast<uint64_t*>(base + Offsets::RobloxThread::IdentityStructCapabilities) = snapshot.savedCapabilities;
            *reinterpret_cast<uintptr_t*>(base + Offsets::RobloxThread::IdentityStructCapabilityResolver) = snapshot.savedResolver;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            // Best-effort restore -- nothing more to do if even this faults.
        }
    }

    // ===== Real capability-check inline hook =====
    using RealCapCheckFn = bool(*)(void* identityStruct, uint64_t requiredCaps);

    static std::atomic<bool> g_CapCheckHookInstalled{false};
    static std::atomic<bool> g_ForceCapabilityPass{false};
    static RealCapCheckFn g_OriginalRealCapCheck = nullptr;
    static uint8_t* g_CapCheckTrampoline = nullptr;

    constexpr size_t kCapCheckPatchMinBytes = 12; // mov rax, imm64 ; jmp rax

    // Walks common MSVC x64 function-prologue instructions starting at code[0]
    // until at least minBytes whole instructions are covered without crossing
    // a RIP-relative memory operand or control-flow opcode. Returns 0 if unsafe.
    static size_t ComputeSafePrologueCopyLen(const uint8_t* code, size_t minBytes, size_t maxBytes)
    {
        size_t pos = 0;
        while (pos < minBytes)
        {
            if (pos >= maxBytes)
                return 0;

            uint8_t b0 = code[pos];
            // Single-byte volatile/saved register pushes (50..57) or NOP (90)
            if ((b0 >= 0x50 && b0 <= 0x57) || b0 == 0x90)
            {
                pos += 1;
                continue;
            }
            // REX + single-byte push (41 54..57)
            if (b0 == 0x41 && pos + 1 < maxBytes && code[pos + 1] >= 0x50 && code[pos + 1] <= 0x57)
            {
                pos += 2;
                continue;
            }
            // REX.W / REX.WR (48/4C) instructions common in prologues
            if ((b0 == 0x48 || b0 == 0x4C) && pos + 2 < maxBytes)
            {
                uint8_t op = code[pos + 1];
                uint8_t modrm = code[pos + 2];
                uint8_t mod = (modrm >> 6) & 3;
                uint8_t rm = modrm & 7;

                // Disallow RIP-relative addressing (mod==0 && rm==5)
                if (mod == 0 && rm == 5)
                    return 0;

                // sub rsp, imm8 (48 83 EC xx) or test/cmp reg, imm8
                if (b0 == 0x48 && op == 0x83 && pos + 4 <= maxBytes && (mod == 3))
                {
                    pos += 4;
                    continue;
                }
                // sub rsp, imm32 (48 81 EC imm32)
                if (b0 == 0x48 && op == 0x81 && pos + 7 <= maxBytes && mod == 3)
                {
                    pos += 7;
                    continue;
                }
                // mov r/m64, r64 or mov r64, r/m64 or test r64, r64 (89/8B/85)
                if (op == 0x89 || op == 0x8B || op == 0x85)
                {
                    size_t insnLen = 3;
                    if (mod != 3 && rm == 4) // SIB byte
                        insnLen += 1;
                    if (mod == 1)
                        insnLen += 1;
                    else if (mod == 2)
                        insnLen += 4;
                    if (pos + insnLen <= maxBytes)
                    {
                        pos += insnLen;
                        continue;
                    }
                }
            }
            return 0;
        }
        return pos;
    }

    // Same C2712 constraint as everywhere else SEH is used in this project: no
    // C++ RAII locals allowed in a function containing __try. Split into a
    // noinline SEH helper so HookedRealCapabilityCheck itself stays trivial.
    //
    // 2026-12-07 crash root-caused via the live .dmp (cdb, no guessing): one of
    // the ~30-odd real call sites into this function does NOT pass a valid
    // IdentityStruct* in rcx -- the captured register state at the fault showed
    // rcx holding a plain capabilities-bitmask-shaped value (0x303FFFFFFFFFFF0B),
    // not a pointer, and the original (unmodified, post-trampoline) code faulted
    // dereferencing it at +0x18. Whether that's genuinely reachable live traffic
    // this project hadn't seen in its ~32-site sample, or an artifact of /OPT:ICF
    // folding two differently-typed call sites onto one physical function body,
    // nothing here can tell from one crash dump -- so this wraps the call
    // defensively (fail closed: false) instead of chasing the exact cause
    // further before shipping a fix.
    static __declspec(noinline) bool CallOriginalCapCheckGuarded(void* identityStruct, uint64_t requiredCaps) noexcept
    {
        __try
        {
            return g_OriginalRealCapCheck(identityStruct, requiredCaps);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            static int s_LoggedCount = 0;
            if (s_LoggedCount < 5)
            {
                ++s_LoggedCount;
                GLLog::Write("[Scheduler] HookedRealCapabilityCheck: SEH calling original, identityStruct=0x%p requiredCaps=0x%llX -- failing closed (false)",
                    identityStruct, static_cast<unsigned long long>(requiredCaps));
            }
            return false;
        }
    }

    // Must stay trivial and never throw -- called from arbitrary engine threads,
    // including ones with no SEH frame of ours anywhere near it.
    static bool HookedRealCapabilityCheck(void* identityStruct, uint64_t requiredCaps)
    {
        if (g_ForceCapabilityPass.load(std::memory_order_acquire))
            return true;
        return g_OriginalRealCapCheck ? CallOriginalCapCheckGuarded(identityStruct, requiredCaps) : false;
    }

    bool InstallCapabilityCheckHook()
    {
        if (g_CapCheckHookInstalled.load(std::memory_order_acquire))
            return true;

        constexpr size_t kMaxProbeBytes = 24;
        uint8_t* target = reinterpret_cast<uint8_t*>(Offsets::RobloxThread::RealCapabilityCheck);
        if (!target || !IsReadablePtr(target, kMaxProbeBytes))
        {
            GLLog::Write("[Scheduler] InstallCapabilityCheckHook: target 0x%p unavailable", target);
            return false;
        }

        uint8_t probe[kMaxProbeBytes]{};
        __try
        {
            std::memcpy(probe, target, kMaxProbeBytes);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            GLLog::Write("[Scheduler] InstallCapabilityCheckHook: SEH reading target 0x%p", target);
            return false;
        }

        if (probe[0] == 0xCC || probe[0] == 0x00 || probe[0] == 0xE9 || probe[0] == 0xFF)
        {
            GLLog::Write("[Scheduler] InstallCapabilityCheckHook: target 0x%p not ready/encrypted (op=0x%02X)", target, probe[0]);
            return false;
        }

        const size_t stolenBytes = ComputeSafePrologueCopyLen(probe, kCapCheckPatchMinBytes, kMaxProbeBytes);
        if (stolenBytes < kCapCheckPatchMinBytes || stolenBytes > kMaxProbeBytes)
        {
            GLLog::Write("[Scheduler] InstallCapabilityCheckHook: unsupported prologue at 0x%p (%02X %02X %02X %02X)",
                target, probe[0], probe[1], probe[2], probe[3]);
            return false;
        }

        uint8_t* trampoline = reinterpret_cast<uint8_t*>(
            VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (!trampoline)
        {
            GLLog::Write("[Scheduler] InstallCapabilityCheckHook: VirtualAlloc failed (err=%lu)", GetLastError());
            return false;
        }

        std::memcpy(trampoline, probe, stolenBytes);

        // jmp qword ptr [rip+0] ; <8-byte absolute address> -- jumps back to
        // target+stolenBytes without clobbering general-purpose registers.
        uint8_t* jmpBack = trampoline + stolenBytes;
        uintptr_t resumeAddr = reinterpret_cast<uintptr_t>(target) + stolenBytes;
        jmpBack[0] = 0xFF; jmpBack[1] = 0x25;
        jmpBack[2] = 0x00; jmpBack[3] = 0x00; jmpBack[4] = 0x00; jmpBack[5] = 0x00;
        std::memcpy(jmpBack + 6, &resumeAddr, sizeof(resumeAddr));

        uint8_t patch[kMaxProbeBytes];
        std::memset(patch, 0x90, stolenBytes);
        uintptr_t detourAddr = reinterpret_cast<uintptr_t>(&HookedRealCapabilityCheck);
        patch[0] = 0x48; patch[1] = 0xB8;
        std::memcpy(patch + 2, &detourAddr, sizeof(detourAddr));
        patch[10] = 0xFF; patch[11] = 0xE0;

        DWORD oldProt = 0;
        if (!VirtualProtect(target, stolenBytes, PAGE_EXECUTE_READWRITE, &oldProt))
        {
            GLLog::Write("[Scheduler] InstallCapabilityCheckHook: VirtualProtect RW failed at 0x%p (err=%lu)", target, GetLastError());
            VirtualFree(trampoline, 0, MEM_RELEASE);
            return false;
        }

        __try
        {
            std::memcpy(target, patch, stolenBytes);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            VirtualProtect(target, stolenBytes, oldProt, &oldProt);
            GLLog::Write("[Scheduler] InstallCapabilityCheckHook: SEH writing patch to 0x%p", target);
            VirtualFree(trampoline, 0, MEM_RELEASE);
            return false;
        }

        DWORD unused = 0;
        VirtualProtect(target, stolenBytes, oldProt, &unused);
        FlushInstructionCache(GetCurrentProcess(), target, stolenBytes);

        g_CapCheckTrampoline = trampoline;
        g_OriginalRealCapCheck = reinterpret_cast<RealCapCheckFn>(trampoline);
        g_CapCheckHookInstalled.store(true, std::memory_order_release);

        GLLog::Write("[Scheduler] InstallCapabilityCheckHook OK: 0x%p (stolen=%zu) -> detour 0x%p, trampoline 0x%p",
            target, stolenBytes, detourAddr, trampoline);
        return true;
    }

    void SetForceCapabilityPass(bool enable)
    {
        g_ForceCapabilityPass.store(enable, std::memory_order_release);
    }

    // ===== GetTlsPointer observer hook (pure logging, zero behaviour change) =====
    using GetTlsPointerFn = void*(*)(uintptr_t identityData, uint32_t ensure);

    static std::atomic<bool> g_TlsObserverInstalled{false};
    static GetTlsPointerFn g_OriginalGetTlsPointer = nullptr;
    static std::mutex g_TlsObserverMutex;
    static std::set<uintptr_t> g_TlsObserverSeenCallers;

    static void* HookedGetTlsPointerObserver(uintptr_t identityData, uint32_t ensure)
    {
        uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
        bool isNew;
        {
            std::lock_guard<std::mutex> lock(g_TlsObserverMutex);
            isNew = g_TlsObserverSeenCallers.insert(caller).second;
        }
        if (isNew)
        {
            HMODULE mod = GetModuleHandleA(nullptr);
            uintptr_t rva = mod ? (caller - reinterpret_cast<uintptr_t>(mod)) : 0;
            GLLog::Write("[Scheduler] GetTlsPointer observer: NEW caller RVA=0x%llX (identityData=0x%llX ensure=%u)",
                static_cast<unsigned long long>(rva), static_cast<unsigned long long>(identityData), ensure);
        }
        return g_OriginalGetTlsPointer(identityData, ensure);
    }

    bool InstallGetTlsPointerObserver()
    {
        if (g_TlsObserverInstalled.load(std::memory_order_acquire))
            return true;

        uint8_t* target = reinterpret_cast<uint8_t*>(Offsets::RobloxThread::GetTlsPointer);
        // Verified live via RoDumper's gl_tlsptr_prologue (2026-12-07): push
        // rbp/rsi/rdi/rbx ; sub rsp,0x28 ; lea rbp,[rsp+0x20] -- 18 bytes, no
        // RIP-relative instruction inside. Deliberately stops BEFORE the next
        // instruction (a `call rel32` saving the two incoming args) -- a
        // relative call's displacement is only correct at its original
        // address, so it can never be included in bytes copied into a
        // trampoline at a different address.
        constexpr size_t kStolen = 18;

        if (!IsReadablePtr(target, kStolen))
        {
            GLLog::Write("[Scheduler] InstallGetTlsPointerObserver: target 0x%p not readable", target);
            return false;
        }

        uint8_t* trampoline = reinterpret_cast<uint8_t*>(
            VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (!trampoline)
        {
            GLLog::Write("[Scheduler] InstallGetTlsPointerObserver: VirtualAlloc failed (err=%lu)", GetLastError());
            return false;
        }

        __try
        {
            std::memcpy(trampoline, target, kStolen);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            GLLog::Write("[Scheduler] InstallGetTlsPointerObserver: SEH copying original bytes from 0x%p", target);
            VirtualFree(trampoline, 0, MEM_RELEASE);
            return false;
        }

        // jmp qword ptr [rip+0] -- register-safe jump back (see the
        // InstallCapabilityCheckHook trampoline comment for why "mov rax,
        // imm64 ; jmp rax" is NOT used here: it clobbers rax, which a
        // not-yet-reached original instruction may still need).
        uint8_t* jmpBack = trampoline + kStolen;
        uintptr_t resumeAddr = reinterpret_cast<uintptr_t>(target) + kStolen;
        jmpBack[0] = 0xFF; jmpBack[1] = 0x25;
        jmpBack[2] = 0x00; jmpBack[3] = 0x00; jmpBack[4] = 0x00; jmpBack[5] = 0x00;
        std::memcpy(jmpBack + 6, &resumeAddr, sizeof(resumeAddr));

        uint8_t patch[kStolen];
        uintptr_t detourAddr = reinterpret_cast<uintptr_t>(&HookedGetTlsPointerObserver);
        patch[0] = 0x48; patch[1] = 0xB8;
        std::memcpy(patch + 2, &detourAddr, sizeof(detourAddr));
        patch[10] = 0xFF; patch[11] = 0xE0;
        for (size_t i = 12; i < kStolen; ++i)
            patch[i] = 0x90;

        DWORD oldProt = 0;
        if (!VirtualProtect(target, kStolen, PAGE_EXECUTE_READWRITE, &oldProt))
        {
            GLLog::Write("[Scheduler] InstallGetTlsPointerObserver: VirtualProtect RW failed at 0x%p (err=%lu)", target, GetLastError());
            VirtualFree(trampoline, 0, MEM_RELEASE);
            return false;
        }

        __try
        {
            std::memcpy(target, patch, kStolen);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            VirtualProtect(target, kStolen, oldProt, &oldProt);
            GLLog::Write("[Scheduler] InstallGetTlsPointerObserver: SEH writing patch to 0x%p", target);
            VirtualFree(trampoline, 0, MEM_RELEASE);
            return false;
        }

        DWORD unused = 0;
        VirtualProtect(target, kStolen, oldProt, &unused);
        FlushInstructionCache(GetCurrentProcess(), target, kStolen);

        g_OriginalGetTlsPointer = reinterpret_cast<GetTlsPointerFn>(trampoline);
        g_TlsObserverInstalled.store(true, std::memory_order_release);

        GLLog::Write("[Scheduler] InstallGetTlsPointerObserver OK: 0x%p -> detour 0x%p, trampoline 0x%p",
            target, detourAddr, trampoline);
        return true;
    }

    RequireBypassSnapshot OverrideRequireBypass()
    {
        RequireBypassSnapshot snap{};
        __try
        {
            uintptr_t scriptContext = GetScriptContext();
            if (!scriptContext || !IsReadablePtr(reinterpret_cast<const void*>(scriptContext), Offsets::ScriptContext::RequireBypass + sizeof(uintptr_t)))
            {
                GLLog::Write("[Scheduler] OverrideRequireBypass: ScriptContext 0x%p not readable at RequireBypass offset.", reinterpret_cast<void*>(scriptContext));
                return snap;
            }

            uintptr_t fieldAddr = scriptContext + Offsets::ScriptContext::RequireBypass;
            snap.fieldAddr = fieldAddr;
            snap.savedValue = *reinterpret_cast<uintptr_t*>(fieldAddr);
            *reinterpret_cast<uintptr_t*>(fieldAddr) = 1;
            snap.valid = true;

            static int s_logged = 0;
            if (s_logged < 20)
            {
                ++s_logged;
                GLLog::Write("[Scheduler] OverrideRequireBypass OK: field@0x%p 0x%llX->1", reinterpret_cast<void*>(fieldAddr),
                    static_cast<unsigned long long>(snap.savedValue));
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            GLLog::Write("[Scheduler] OverrideRequireBypass: SEH exception 0x%08X", GetExceptionCode());
            snap.valid = false;
        }
        return snap;
    }

    void RestoreRequireBypass(const RequireBypassSnapshot& snapshot)
    {
        if (!snapshot.valid || !snapshot.fieldAddr)
            return;
        __try
        {
            *reinterpret_cast<uintptr_t*>(snapshot.fieldAddr) = snapshot.savedValue;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            // Best-effort restore -- nothing more to do if even this faults.
        }
    }

    ScopeDepthSnapshot OverrideScopeDepth()
    {
        ScopeDepthSnapshot snap{};
        __try
        {
            if (!Offsets::RobloxThread::GetScopeContext)
            {
                GLLog::Write("[Scheduler] OverrideScopeDepth: GetScopeContext offset unset.");
                return snap;
            }

            void* ctx = Roblox::GetScopeContext();
            if (!ctx || !IsReadablePtr(ctx, Offsets::RobloxThread::ScopeContextThreshold + sizeof(uint16_t)))
            {
                GLLog::Write("[Scheduler] OverrideScopeDepth: GetScopeContext() returned 0x%p, not readable at +0x%llX.",
                    ctx, static_cast<unsigned long long>(Offsets::RobloxThread::ScopeContextThreshold));
                return snap;
            }

            const uintptr_t base = reinterpret_cast<uintptr_t>(ctx);
            snap.ctx = ctx;
            snap.savedDepth = *reinterpret_cast<uint16_t*>(base + Offsets::RobloxThread::ScopeContextDepth);
            const uint16_t threshold = *reinterpret_cast<uint16_t*>(base + Offsets::RobloxThread::ScopeContextThreshold);

            *reinterpret_cast<uint16_t*>(base + Offsets::RobloxThread::ScopeContextDepth) = 0;
            snap.valid = true;

            static int s_logged = 0;
            if (s_logged < 20)
            {
                ++s_logged;
                GLLog::Write("[Scheduler] OverrideScopeDepth OK: ctx=0x%p depth 0x%X->0 (threshold was 0x%X)",
                    ctx, snap.savedDepth, threshold);
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            GLLog::Write("[Scheduler] OverrideScopeDepth: SEH exception 0x%08X calling/writing GetScopeContext (offset likely wrong for this build)", GetExceptionCode());
            snap.valid = false;
            snap.ctx = nullptr;
        }
        return snap;
    }

    void RestoreScopeDepth(const ScopeDepthSnapshot& snapshot)
    {
        if (!snapshot.valid || !snapshot.ctx)
            return;
        __try
        {
            *reinterpret_cast<uint16_t*>(reinterpret_cast<uintptr_t>(snapshot.ctx) + Offsets::RobloxThread::ScopeContextDepth) = snapshot.savedDepth;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            // Best-effort restore -- nothing more to do if even this faults.
        }
    }

    // True if g_HookedJob is still alive and its vtable still points at our patched copy.
    // Roblox can recreate the job object (e.g. on a script-context reset), which silently
    // reverts it to the original, unpatched vtable — with no error anywhere.
    // Caller must hold g_HookMutex.
    static bool IsHookHealthy_NoLock()
    {
        if (!g_HookedJob || !g_OriginalVTable)
            return false;
        if (!IsReadablePtr(reinterpret_cast<const void*>(g_HookedJob)))
            return false;
        return *reinterpret_cast<void***>(g_HookedJob) == g_CopiedVTable;
    }

    bool InstallStepHook(std::function<void()> onStep)
    {
        std::lock_guard<std::mutex> lock(g_HookMutex);

        // g_ConfirmedBadJob is set (safely, from HookedStep -- see its comment)
        // once a job is confirmed to be LuaApp (the menu), never from here.
        const uintptr_t excludedJob = g_ConfirmedBadJob.load();
        uintptr_t job = FindJobByName("WaitingHybridScriptsJob", excludedJob);

        if (IsHookHealthy_NoLock())
        {
            // Roblox runs a LuaApp (menu) DataModel and the in-game one side by
            // side. If we hooked the menu one (injected before joining, or a
            // game was left), scripts "run" fine but in the wrong VM --
            // nothing visible in-game. Move off it once HookedStep confirms
            // that's what we're on (or if there's simply nothing better to
            // move to, stay put rather than hook nothing).
            if (g_HookedJob != excludedJob || job == g_HookedJob)
                return true;

            GLLog::Write("[Scheduler] Hooked job 0x%p confirmed LuaApp — moving hook to 0x%p.",
                reinterpret_cast<void*>(g_HookedJob), reinterpret_cast<void*>(job));
            *reinterpret_cast<void***>(g_HookedJob) = g_OriginalVTable;
            g_HookedJob = 0;
            g_OriginalVTable = nullptr;
            g_OriginalStep = nullptr;
        }
        else if (g_HookedJob)
        {
            GLLog::Write("[Scheduler] Hook lost (job recreated or vtable reverted) — reinstalling.");
        }
        if (!IsReadablePtr(reinterpret_cast<const void*>(job)))
        {
            GLLog::Write("[Scheduler] WaitingHybridScriptsJob not found.");
            return false;
        }

        void** vtable = *reinterpret_cast<void***>(job);
        if (!IsReadablePtr(vtable, sizeof(void*) * 16))
        {
            GLLog::Write("[Scheduler] Invalid job vtable.");
            return false;
        }

        int foundSlot = -1;
        uintptr_t target = Offsets::Scheduler::StepWaitingHybridScripts;
        for (int i = 0; i < 32; ++i)
        {
            if (!IsReadablePtr(&vtable[i], sizeof(void*)))
                break;
            if (reinterpret_cast<uintptr_t>(vtable[i]) == target)
            {
                foundSlot = i;
                break;
            }
        }

        if (foundSlot == -1)
        {
            const int fallback = Offsets::Scheduler::StepWaitingHybridScriptsSlot;
            if (fallback >= 0 && fallback < 32 &&
                IsReadablePtr(&vtable[fallback], sizeof(void*)) && vtable[fallback])
            {
                foundSlot = fallback;
            }
            else
            {
                GLLog::Write("[Scheduler] Invalid StepWaitingHybridScripts configuration.");
                return false;
            }
        }

        for (int i = 0; i < 32; ++i)
        {
            g_CopiedVTable[i] = IsReadablePtr(&vtable[i], sizeof(void*)) ? vtable[i] : nullptr;
        }

        g_OriginalVTable = vtable;
        g_StepSlot = foundSlot;
        g_OriginalStep = reinterpret_cast<StepFn>(vtable[foundSlot]);
        g_OnStepCallback = std::move(onStep);

        g_CopiedVTable[foundSlot] = reinterpret_cast<void*>(&HookedStep);
        *reinterpret_cast<void***>(job) = g_CopiedVTable;
        g_HookedJob = job;

        GLLog::Write("[Scheduler] Hooked WaitingHybridScriptsJob slot %d (job 0x%p). Its own next step will confirm "
            "which DataModel this is (see the 'Job 0x%p confirmed...' line right after).", foundSlot,
            reinterpret_cast<void*>(job), reinterpret_cast<void*>(job));
        return true;
    }

    void RemoveStepHook()
    {
        std::lock_guard<std::mutex> lock(g_HookMutex);

        if (g_HookedJob && g_OriginalVTable && IsReadablePtr(reinterpret_cast<const void*>(g_HookedJob)))
        {
            *reinterpret_cast<void***>(g_HookedJob) = g_OriginalVTable;
        }
        g_HookedJob = 0;
        g_OriginalVTable = nullptr;
        g_OriginalStep = nullptr;
        g_StepSlot = -1;
        g_OnStepCallback = nullptr;
    }
}
