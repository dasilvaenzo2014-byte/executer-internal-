#include "Execution.hpp"
#include "Compiler.hpp"
#include "ChunkSplitter.hpp"
#include "CustomLuauLoad.hpp"
#include "../Environment/Environment.hpp"
#include "../Scheduler/TaskScheduler.hpp"
#include "../../Logger.hpp"
#include <mutex>
#include <queue>

namespace Execution
{
    static lua_State* g_MainState = nullptr;
    static std::mutex g_QueueMutex;
    static std::queue<std::string> g_ScriptQueue;

    // Offsets::LuaVMLoad is fed the compressed RSB1-wrapped payload (see
    // CompileAndLoad below), not raw bytecode, and starts rejecting that payload
    // as "corrupted" somewhere around 200-230 bytes. ChunkSplitter now measures
    // each candidate chunk's actual compressed wire size against this limit
    // (two chunks of the same raw bytecode size can compress very differently
    // depending on their strings/constants, which is why one chunk could pass
    // and the very next one fail even at a similar raw size). Kept with margin
    // below the observed failure point, since the exact boundary may still
    // shift slightly with content.
    constexpr size_t kMaxSafeChunkBytecodeSize = 128;

    void Initialize(lua_State* L)
    {
        g_MainState = L;
    }

    void QueueScript(const std::string& source)
    {
        if (source.empty())
            return;

        std::lock_guard<std::mutex> lock(g_QueueMutex);
        g_ScriptQueue.push(source);
    }

    static int32_t CallLuaVM_Load(lua_State* L, const Roblox::BytecodeSpan* span, const char* chunkName, DWORD* outEx)
    {
        __try
        {
            return Roblox::LuaVM_Load(L, span, chunkName, 0);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            if (outEx) *outEx = GetExceptionCode();
            return -999;
        }
    }

    static int32_t CallLuau_Load(lua_State* L, const char* chunkName, const char* data, size_t size, DWORD* outEx)
    {
        Roblox::LuauLoadArgs args{};
        args.chunkName = chunkName;
        args.data = data;
        args.size = size;
        args.env = 0;
        args.status = 0;
        __try
        {
            Roblox::Luau_Load(L, &args);
            return args.status;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            if (outEx) *outEx = GetExceptionCode();
            return -999;
        }
    }

    // Calls a single candidate (TaskSpawn/TaskDefer/Luau_Execute) under its own
    // SEH guard. Each candidate gets its own independent __try/__except: a
    // single shared __try around the whole fallback chain (as this used to be
    // written) means one candidate throwing an exception aborts the entire
    // function immediately, skipping every remaining fallback instead of
    // actually falling through to it -- confirmed in practice when
    // Luau_Execute's offset turned out to be wrong for this build: it raised
    // 0xC0000005 and TaskSpawn, which works fine on its own, was never even
    // attempted afterwards.
    //
    // TaskSpawn/TaskDefer are real lua_CFunction-shaped calls: their int return
    // value is the ordinary Lua C-call convention (how many values the callee
    // pushed for its caller), NOT a status code -- it was previously discarded
    // entirely (cast to a void-returning function pointer). Capturing it now is
    // a cheap, read-only diagnostic: if it's ever 0 (pushed nothing, not even
    // the thread it's supposed to return), that's a strong sign the call did
    // nothing meaningful despite not crashing, which a silent void return could
    // never have shown.
    struct SehFailureInfo
    {
        DWORD code = 0;
        uintptr_t rip = 0;
        uintptr_t rsp = 0;
        uintptr_t faultAddr = 0;
        bool hasFaultAddr = false;
        uintptr_t stackSlots[8]{};
    };

    static int FilterExceptionInfo(EXCEPTION_POINTERS* ep, SehFailureInfo* info)
    {
        if (ep && ep->ExceptionRecord && info)
        {
            info->code = ep->ExceptionRecord->ExceptionCode;
            info->rip = reinterpret_cast<uintptr_t>(ep->ExceptionRecord->ExceptionAddress);
            if (info->code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2)
            {
                info->hasFaultAddr = true;
                info->faultAddr = static_cast<uintptr_t>(ep->ExceptionRecord->ExceptionInformation[1]);
            }
            if (ep->ContextRecord)
            {
                info->rsp = static_cast<uintptr_t>(ep->ContextRecord->Rsp);
                const uintptr_t* sp = reinterpret_cast<const uintptr_t*>(info->rsp);
                if (sp && !IsBadReadPtr(sp, sizeof(info->stackSlots)))
                {
                    for (int i = 0; i < 8; ++i)
                        info->stackSlots[i] = sp[i];
                }
            }
        }
        return EXCEPTION_EXECUTE_HANDLER;
    }

    static void LogSehDetails(const char* stage, const SehFailureInfo& info)
    {
        uintptr_t gameBase = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
        HMODULE selfMod = nullptr;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCSTR>(&FilterExceptionInfo), &selfMod);
        uintptr_t selfBase = reinterpret_cast<uintptr_t>(selfMod);
        uintptr_t rbxRva = (info.rip >= gameBase) ? (info.rip - gameBase) : 0;
        uintptr_t glRva = (selfBase && info.rip >= selfBase) ? (info.rip - selfBase) : 0;
        GLLog::Write("[Execution] %s raised 0x%08X at RIP=0x%p (rbx+0x%llX gl+0x%llX fault=0x%p RSP=0x%p).",
            stage, info.code, reinterpret_cast<void*>(info.rip),
            static_cast<unsigned long long>(rbxRva),
            static_cast<unsigned long long>(glRva),
            reinterpret_cast<void*>(info.hasFaultAddr ? info.faultAddr : 0),
            reinterpret_cast<void*>(info.rsp));
        for (int i = 0; i < 8; ++i)
        {
            uintptr_t v = info.stackSlots[i];
            if (!v) continue;
            uintptr_t vr = (v >= gameBase && v < gameBase + 0x10000000ULL) ? (v - gameBase) : 0;
            uintptr_t vg = (selfBase && v >= selfBase && v < selfBase + 0x02000000ULL) ? (v - selfBase) : 0;
            if (vr || vg)
                GLLog::Write("[Execution]   stack[%d]=0x%p (rbx+0x%llX gl+0x%llX)", i,
                    reinterpret_cast<void*>(v), static_cast<unsigned long long>(vr), static_cast<unsigned long long>(vg));
        }
    }

    using TaskCallFn = int(__fastcall*)(lua_State*);
    static bool TryOneScheduler(TaskCallFn fn, lua_State* L, int* outReturn, SehFailureInfo* outFail)
    {
        __try
        {
            int ret = fn(L);
            if (outReturn) *outReturn = ret;
            return true;
        }
        __except (FilterExceptionInfo(GetExceptionInformation(), outFail))
        {
            return false;
        }
    }

    static bool CallTaskDefer(lua_State* L, TValue* loadedBase, TValue* loadedTop, DWORD* outEx)
    {
        // TaskSpawn first: confirmed to actually run scripts reliably within
        // a single stable Roblox session (observed repeatedly). It has been
        // seen to stop working specifically right after switching to a
        // different experience without restarting the whole Roblox client
        // (suspected timing/engine-state issue on the new DataModel, not an
        // offset problem) -- if that happens again, restart Roblox entirely
        // rather than just rejoining/teleporting.
        //
        // TaskDefer: confirmed unreliable from this call site on its own
        // (every load/schedule step reports success, nothing ever actually
        // resumes) -- kept only as a last-resort fallback.
        //
        // Luau_Execute: its current offset (Offsets::Luau::Luau_Execute) is
        // UNVERIFIED and has been observed to crash with 0xC0000005 when
        // called -- NOT attempted at all until that offset is confirmed
        // against a real dump. Re-enable only after re-deriving it.
        // TaskSpawn/TaskDefer are declared as returning int (ignored by every
        // caller, including here); reinterpret_cast to the void-returning
        // TaskCallFn is safe since the ABI return value is simply never read.
        //
        // L->base/L->top are reset to the just-loaded-closure state before EACH
        // attempt, not just once before the first: if TaskSpawn partially runs
        // the script (executing some bytecode that pushes/pops stack values)
        // before faulting with a SEH exception, the stack would otherwise be
        // left in whatever intermediate state that partial run produced, and
        // TaskDefer would then be attempted against a corrupted stack instead
        // of the clean post-load one.
        if (Roblox::TaskSpawn)
        {
            L->base = loadedBase;
            L->top = loadedTop;
            int ret = 0;
            SehFailureInfo fail{};
            if (TryOneScheduler(Roblox::TaskSpawn, L, &ret, &fail))
            {
                GLLog::Write("[Execution] TaskSpawn call returned %d.", ret);
                return true;
            }
            if (fail.code != 0)
            {
                if (outEx) *outEx = fail.code;
                LogSehDetails("TaskSpawn", fail);
                GLLog::Write("[Execution] TaskSpawn raised exception 0x%08X — aborting TaskDefer.", fail.code);
                return false;
            }
        }
        if (Roblox::TaskDefer)
        {
            L->base = loadedBase;
            L->top = loadedTop;
            int ret = 0;
            SehFailureInfo fail{};
            if (TryOneScheduler(Roblox::TaskDefer, L, &ret, &fail))
            {
                GLLog::Write("[Execution] TaskDefer call returned %d.", ret);
                return true;
            }
            if (fail.code != 0)
            {
                if (outEx) *outEx = fail.code;
                LogSehDetails("TaskDefer", fail);
            }
        }
        return false;
    }

    bool CompileAndLoad(lua_State* L, const std::string& source, const char* chunkName, std::string* outError)
    {
        auto setError = [&](const char* msg) {
            if (outError)
                *outError = msg ? msg : "unknown error";
        };

        if (!L)
        {
            setError("null lua_State");
            return false;
        }

        if (Roblox::Lua_CheckStack)
            Roblox::Lua_CheckStack(L, 4);

        std::string bytecode = LuauCompiler::Compile(source);
        if (bytecode.empty())
        {
            GLLog::Write("[Execution] Compilation failed: empty bytecode.");
            setError("compilation failed: empty bytecode");
            return false;
        }

        if (bytecode[0] == '\0')
        {
            const char* errMsg = bytecode.size() > 1 ? bytecode.c_str() + 1 : "Unknown compile error";
            GLLog::Write("[Execution] Compile error: %s", errMsg);
            setError(errMsg);
            return false;
        }

        std::string compressed = LuauCompiler::ZstdCompress(bytecode);
        if (compressed.empty())
        {
            GLLog::Write("[Execution] Zstd compression failed.");
            setError("zstd compression failed");
            return false;
        }

        Scheduler::SetThreadCapabilities(L, kExecutorIdentity, 0xFFFFFFFFFFFFFFFFULL);

        TValue* savedTop = L->top;
        int32_t loadResult = -1;
        std::string lastErr = "all load methods failed";

        // 1. Try Roblox::LuaVM_Load with RSB1 container only when under the ~128B limit
        if (Roblox::LuaVM_Load && !compressed.empty() && compressed.size() <= kMaxSafeChunkBytecodeSize)
        {
            Roblox::BytecodeSpan spanCompressed{ compressed.data(), compressed.size() };
            DWORD exCode = 0;
            loadResult = CallLuaVM_Load(L, &spanCompressed, chunkName, &exCode);
            if (loadResult == 0)
            {
                GLLog::Write("[Execution] LuaVM_Load (RSB1) succeeded!");
            }
            else if (loadResult == -999)
            {
                GLLog::Write("[Execution] Exception in LuaVM_Load: 0x%08X", exCode);
                lastErr = "exception in LuaVM_Load";
                L->top = savedTop;
            }
            else
            {
                const char* vmErr = "unknown";
                if (L->top > savedTop)
                {
                    TValue* errVal = L->top - 1;
                    if (errVal->tt == LUA_TSTRING && errVal->value.gc)
                        vmErr = reinterpret_cast<TString*>(errVal->value.gc)->data;
                }
                GLLog::Write("[Execution] LuaVM_Load (RSB1) failed (code %d): %s", loadResult, vmErr);
                lastErr = vmErr;
                L->top = savedTop;
            }
        }

        // 2. Direct Proto/Closure deserialization (bypasses LuaVM_Load/Luau_Load size & signing limits)
        std::vector<const Proto*> directProtos;
        if (loadResult != 0)
        {
            std::string directErr;
            if (CustomLuauLoad::CompileAndLoadDirect(L, source, chunkName, &directErr, &directProtos, Environment::GetExecutorEnv()))
            {
                loadResult = 0;
            }
            else
            {
                GLLog::Write("[Execution] CustomLuauLoad failed: %s", directErr.c_str());
                lastErr = directErr;
                L->top = savedTop;
            }
        }

        // 3. Fallback to raw Luau_Load if still not loaded
        if (loadResult != 0 && Roblox::Luau_Load)
        {
            DWORD exCode = 0;
            loadResult = CallLuau_Load(L, chunkName, bytecode.data(), bytecode.size(), &exCode);
            if (loadResult == 0)
            {
                GLLog::Write("[Execution] Luau_Load fallback succeeded!");
            }
            else if (loadResult == -999)
            {
                GLLog::Write("[Execution] Exception in Luau_Load: 0x%08X", exCode);
                lastErr = "exception in Luau_Load";
                L->top = savedTop;
            }
            else
            {
                const char* vmErr = "unknown";
                if (L->top > savedTop)
                {
                    TValue* errVal = L->top - 1;
                    if (errVal->tt == LUA_TSTRING && errVal->value.gc)
                        vmErr = reinterpret_cast<TString*>(errVal->value.gc)->data;
                }
                GLLog::Write("[Execution] Luau_Load fallback failed (code %d): %s", loadResult, vmErr);
                lastErr = vmErr;
                L->top = savedTop;
            }
        }

        if (loadResult != 0)
        {
            GLLog::Write("[Execution] All load methods failed.");
            L->top = savedTop;
            setError(lastErr.c_str());
            return false;
        }

        if (!directProtos.empty())
        {
            for (const Proto* dp : directProtos)
                Environment::MarkExecutorProto(dp);
        }
        else if (L->top > savedTop)
        {
            const TValue* tv = L->top - 1;
            if (tv->tt == LUA_TFUNCTION && tv->value.gc)
            {
                Closure* cl = reinterpret_cast<Closure*>(tv->value.gc);
                Environment::ApplyExecutorEnv(L, cl);
                if (!cl->isC && cl->l.p)
                    Environment::MarkExecutorProto(cl->l.p);
            }
        }

        return true;
    }

    bool ExecuteImmediate(lua_State* L, const std::string& source, const char* chunkName)
    {
        if (!L || source.empty())
            return false;

        TValue* savedTop = L->top;
        TValue* savedBase = L->base;

        if (!CompileAndLoad(L, source, chunkName, nullptr))
        {
            L->base = savedBase;
            L->top = savedTop;
            return false;
        }

        // Scripts keep their natural (real) environment here on purpose: Roblox's
        // actual VM does not consult __index metamethods for plain global lookups
        // (confirmed empirically -- swapping cl->env to g_Genv made every global,
        // including `print`, resolve to nil for every script loaded this way).
        // Environment::Initialize() now writes every UNC function directly onto
        // the real global table (g_Renv) instead, so they're already reachable
        // as ordinary globals without touching this closure's environment at all.

        // Align L->base to the loaded closure so TaskSpawn/TaskDefer sees it as argument 1,
        // and convert it into a suspended thread pre-stamped with Identity=8 & full capabilities
        // BEFORE TaskSpawn runs ScriptContext::resume (so even synchronous line-1 code has all
        // 64 capability bits including CreateInstances).
        L->base = savedTop;
        if (!Environment::CreatePrivilegedThreadForClosure(L))
            GLLog::Write("[Execution] Pre-stamped thread creation unavailable; falling back to closure TaskSpawn.");
        TValue* loadedBase = L->base;
        TValue* loadedTop = L->top;

        // Re-stamp capabilities on L right before scheduling, not just once back in
        // CompileAndLoad: TaskSpawn resumes the new thread SYNCHRONOUSLY whenever the
        // closure doesn't yield (confirmed by the thread diagnostic: status=0,
        // ci==base_ci means "already finished" by the time we look at it), so whatever
        // capabilities the child inherits at creation are whatever L had at that exact
        // instant. LuaVM_Load/Luau_Load run a normal script-load path in between, which
        // may reassign L's identity the same way loading a real Script/LocalScript does
        // -- re-asserting identity 8 here, as the very last write before TaskSpawn runs,
        // closes that window instead of relying on the post-hoc stamp on the child
        // thread below, which only helps code that runs after a first yield.
        static bool s_LoggedNativeCaps = false;
        if (!s_LoggedNativeCaps && L->userdata)
        {
            s_LoggedNativeCaps = true;
            GLLog::Write("[Execution] Native L->userdata Identity=%u Caps=0x%llX",
                L->userdata->Identity, static_cast<unsigned long long>(L->userdata->Capabilities));
        }
        Scheduler::SetThreadCapabilities(L, kExecutorIdentity, kExecutorCapabilities);

        Scheduler::TlsIdentitySnapshot tlsSnap = Scheduler::OverrideTlsCapabilities(kExecutorIdentity, 0xFFFFFFFFFFFFFFFFULL);
        static bool s_LoggedTlsCaps = false;
        if (!s_LoggedTlsCaps && tlsSnap.valid)
        {
            s_LoggedTlsCaps = true;
            GLLog::Write("[Execution] Native TLS Identity=%u Caps=0x%llX",
                tlsSnap.savedIdentity, static_cast<unsigned long long>(tlsSnap.savedCapabilities));
        }

        // Real capability-check inline hook (2026-12-07): OverrideTlsCapabilities
        // above writes the IdentityStruct's own Capabilities field, which the
        // real check function (0x10E1680) does NOT read directly for several of
        // the real call sites traced live -- it's handed a per-property-
        // descriptor required-capability value and a threadCtx pointer whose
        // origin this project could not pin down after one full call-frame of
        // tracing. Hooking the check function itself sidesteps that entirely.
        // The force-true window used to be armed/disarmed right here, around
        // just this synchronous CallTaskDefer call -- removed 2026-12-07 after
        // UNC testing showed that only covers a script up to its first yield.
        // HookedStep (TaskScheduler.cpp) now owns the window for the whole Step
        // tick, including Roblox's own Step() where yielded coroutines actually
        // resume, so by the time execution reaches here the flag is already on.

        // RequireBypass=1 tried live on 2026-12-06: write confirmed to take effect
        // (read back as 0x1 inside this same window) but had zero effect on the
        // "Cannot require a non-RobloxScript module from a RobloxScript" error --
        // so this field isn't the gate for that check, at least not as a plain
        // bool. Not calling Override/RestoreRequireBypass here anymore (no proven
        // benefit, no reason to carry an extra unverified native write on every
        // single execute() call); the functions stay in TaskScheduler for whenever
        // a live-disassembly session (RoDumper) finds the real mechanism.

        // First real call to an internal function this project has only ever
        // reached via static disassembly before (OverrideScopeDepth). Tried live
        // on 2026-12-06 at the user's explicit request after the TLS/RequireBypass
        // experiments above came up empty -- same narrow window discipline.
        Scheduler::ScopeDepthSnapshot scopeSnap = Scheduler::OverrideScopeDepth();

        // Option D (InjectScriptWeakPtr + PatchSnapshottedScriptCapabilities):
        // closed out for good, 2026-12-07. Three takes: (1) 5 offsets, hard
        // crash -- 3 were real pointers, smashed, never restored. (2) narrowed to
        // the single +0x90 offset with a pointer-shape guard and unconditional
        // restore, no crash but a ~1 minute engine-wide stall (real unrelated
        // CoreScripts timed out). (3), with the proactive-snapshot fallback
        // actually wired this time so the patch genuinely ran: a shorter (~2s)
        // stall, no crash, UNC results identical to every prior attempt (still
        // 20/20 the same "lacking capability" failures). Every run where this
        // patch actually executed caused a stall; every run where it fixed
        // nothing. 2 for 2 on cost, 0 for 2 on benefit -- the +0x90 = Security-
        // Capabilities hypothesis from hyperion_win_live does not hold up live,
        // whatever that qword actually is. Not re-attempting this (mutating a
        // borrowed real Script's fields) again without a fundamentally different
        // angle and a fresh reason to believe it'll work.
        // if (!Scheduler::HasGameScriptSnapshot())
        //     Environment::TryProactiveScriptSnapshot(L);
        // Scheduler::ScriptWeakPtrSnapshot scriptSnap = Scheduler::InjectScriptWeakPtr(L);
        // Scheduler::ScriptCapsPatchSnapshot capsSnap = Scheduler::PatchSnapshottedScriptCapabilities(0xFFFFFFFFFFFFFFFFULL);

        GLLog::Write("[Execution] Scheduling closure via TaskSpawn (preferred) / TaskDefer (fallback)...");
        DWORD deferEx = 0;
        bool executed = CallTaskDefer(L, loadedBase, loadedTop, &deferEx);

        // Scheduler::RestoreSnapshottedScriptCapabilities(capsSnap);
        // Scheduler::RestoreScriptWeakPtr(scriptSnap);
        Scheduler::RestoreScopeDepth(scopeSnap);
        Scheduler::RestoreTlsCapabilities(tlsSnap);

        if (executed)
        {
            GLLog::Write("[Execution] TaskSpawn/TaskDefer returned successfully.");

            // Set capabilities directly on the newly created thread returned by TaskSpawn/TaskDefer
            bool threadFound = false;
            bool scriptErrored = false;
            if (L->top > savedTop)
            {
                for (TValue* val = L->top - 1; val >= savedTop; --val)
                {
                    if (val->tt == LUA_TTHREAD && val->value.gc)
                    {
                        lua_State* th = reinterpret_cast<lua_State*>(val->value.gc);
                        Scheduler::SetThreadCapabilities(th, kExecutorIdentity, kExecutorCapabilities);
                        // TaskSpawn resumes the thread synchronously, so by now it has already
                        // run. status 0 + ci==base_ci = ran to completion; status 2 = errored;
                        // ci!=base_ci = yielded (wait/task.wait) and will resume later.
                        // NOTE: identity set here only affects code after the first yield.
                        const char* state = th->status == 2 ? "ERRORED (check F9 console)"
                                          : th->ci != th->base_ci ? "yielded"
                                          : th->status == 0 ? "finished" : "other";
                        if (th->status == 2 && th->top > th->stack)
                        {
                            scriptErrored = true;
                            TValue* errTv = th->top - 1;
                            const uint32_t thId = th->userdata ? th->userdata->Identity : 0;
                            const unsigned long long thCaps = th->userdata ? static_cast<unsigned long long>(th->userdata->Capabilities) : 0ULL;
                            const int thGtIsGenv = (th->gt && th->gt == Environment::GetExecutorEnv()) ? 1 : 0;
                            if (errTv->tt == LUA_TSTRING && errTv->value.gc)
                                GLLog::Write("[Execution] Thread 0x%p ERRORED (id=%u caps=0x%llX genv=%d): %s",
                                    th, thId, thCaps, thGtIsGenv, reinterpret_cast<TString*>(errTv->value.gc)->data);
                            else
                                GLLog::Write("[Execution] Thread 0x%p ERRORED (tt=%d id=%u caps=0x%llX genv=%d).",
                                    th, errTv->tt, thId, thCaps, thGtIsGenv);
                        }
                        else
                        {
                            GLLog::Write("[Execution] Thread 0x%p after TaskSpawn: %s (status=%u).", th, state, th->status);
                        }
                        threadFound = true;
                        break;
                    }
                }
            }
            if (!threadFound)
            {
                GLLog::Write("[Execution] Note: stack top diff: %d (capabilities maintained on main state)", (int)(L->top - savedTop));
            }
            if (scriptErrored)
                executed = false;
        }
        else if (deferEx != 0)
        {
            GLLog::Write("[Execution] Exception during TaskSpawn/TaskDefer execution: 0x%08X", deferEx);
        }
        else
        {
            GLLog::Write("[Execution] TaskSpawn/TaskDefer pointers were both null.");
        }

        L->base = savedBase;
        L->top = savedTop;
        return executed;
    }

    void ProcessQueue()
    {
        std::queue<std::string> pending;
        {
            std::lock_guard<std::mutex> lock(g_QueueMutex);
            if (g_ScriptQueue.empty())
                return;
            std::swap(pending, g_ScriptQueue);
        }

        lua_State* L = Scheduler::GetMainLuaState();
        if (!L)
            L = g_MainState;
        if (!L)
            return;

        g_MainState = L;

        while (!pending.empty())
        {
            const std::string& source = pending.front();
            ExecuteImmediate(L, source);
            pending.pop();
        }
    }
}
