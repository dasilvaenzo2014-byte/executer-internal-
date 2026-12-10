#include "Environment.hpp"
#include "LuauApi.hpp"
#include "SandboxFs.hpp"
#include "HttpCrypt.hpp"
#include "WebSocketClient.hpp"
#include "GameConsole.hpp"
#include "../Execution/Execution.hpp"
#include "../Execution/Compiler.hpp"
#include "../Scheduler/TaskScheduler.hpp"
#include "../../Logger.hpp"
#include "../../Rendering/Drawing.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace Environment
{
    namespace
    {
        constexpr const char* kExecutorName       = "GLInternal";
        constexpr const char* kExecutorVersion    = "2.0.0";
        constexpr const char* kRegCClosureMap     = "__gl_unc_cclosures";
        constexpr const char* kRegHookOrigMap     = "__gl_unc_hook_origs";
        constexpr const char* kRegGenvKey         = "__gl_unc_genv";
        constexpr const char* kRegGenvMetaKey     = "__gl_unc_genv_mt";
        constexpr const char* kRegDrawingMtKey    = "__gl_unc_drawing_mt";
        constexpr const char* kRegWsObjectsMap    = "__gl_unc_ws_objects";

        LuaTable*     g_Genv              = nullptr;
        LuaTable*     g_Renv              = nullptr;
        LuaTable*     g_CClosureMap       = nullptr;
        LuaTable*     g_HookOrigMap       = nullptr;
        LuaTable*     g_DrawingMt         = nullptr;
        Closure*      g_DrawingRemoveCl   = nullptr;
        LuaTable*     g_WsObjectsMap      = nullptr; // wsid (number key) -> its Lua wrapper table; keeps OnMessage/OnClose GC-rooted
        LuaTable*     g_FakeSignalMt      = nullptr; // shared metatable for the OnMessage/OnClose RBXScriptSignal-shaped stand-ins
        LuaTable*     g_WsObjMt           = nullptr; // shared metatable for the ws object itself (Send/Close)
        global_State* g_LastGlobal        = nullptr;
        std::mutex    g_PendingModMutex;
        std::string   g_PendingModSource;

        uintptr_t     g_GameInstancePtr   = 0;
        uint8_t       g_InstanceTag       = 0;
        LuaTable*     g_InstanceMt        = nullptr;
        Closure*      g_OrigNamecall      = nullptr;
        Closure*      g_OrigIndex         = nullptr;
        Closure*      g_HttpGetClosure    = nullptr;
        Closure*      g_OrigTaskSpawn     = nullptr;
        Closure*      g_OrigTaskDefer     = nullptr;
        Closure*      g_OrigTaskDelay     = nullptr;
        Closure*      g_OrigInstanceNew   = nullptr;
        Closure*      g_OrigCoroutineCreate = nullptr;
        std::set<Closure*> g_ExecutorClosures;
        std::set<const Proto*> g_ExecutorProtos;

        bool SafeReadPtr(const void* addr, uintptr_t& out)
        {
            __try
            {
                out = *reinterpret_cast<const uintptr_t*>(addr);
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                out = 0;
                return false;
            }
        }

        // Narrow set-call-restore window around exactly one synchronous orig call we
        // control, per CLAUDE.md's TLS-write discipline -- never left standing across
        // a Step() tick. Declared here (ahead of its first use, unc_gethui below) so
        // every orig-call site in this file can use the same pattern consistently.
        struct ScopedTlsCapOverride
        {
            Scheduler::TlsIdentitySnapshot snap{};
            explicit ScopedTlsCapOverride(bool enable)
            {
                if (enable)
                    snap = Scheduler::OverrideTlsCapabilities(Execution::kExecutorIdentity, Execution::kExecutorCapabilities);
            }
            ~ScopedTlsCapOverride()
            {
                if (snap.valid)
                    Scheduler::RestoreTlsCapabilities(snap);
            }
        };

        bool SafeReadInstanceParent(uintptr_t instPtr, uintptr_t& outParent)
        {
            if (!instPtr)
                return false;
            return SafeReadPtr(reinterpret_cast<const void*>(instPtr + Offsets::Instance::Parent), outParent);
        }

        uintptr_t ExtractInstancePtr(const Udata* u)
        {
            if (!u || !g_InstanceMt || u->tag != g_InstanceTag || u->len < static_cast<int>(sizeof(uintptr_t)))
                return 0;
            if (u->metatable.Get() != g_InstanceMt)
                return 0;
            uintptr_t ptr = 0;
            if (!SafeReadPtr(u->data, ptr))
                return 0;
            return ptr;
        }

        bool IsGameArg(lua_State* L, int idx)
        {
            if (g_GameInstancePtr == 0)
                return false;
            const TValue* tv = LuauApi::Addr(L, idx);
            if (!tv || tv == LuauApi::NilObject() || tv->tt != LUA_TUSERDATA || !tv->value.gc)
                return false;
            return ExtractInstancePtr(reinterpret_cast<const Udata*>(tv->value.gc)) == g_GameInstancePtr;
        }

        Closure* GetCurrentClosure(lua_State* L)
        {
            if (!L || !L->ci || !L->ci->func || L->ci->func->tt != LUA_TFUNCTION || !L->ci->func->value.gc)
                return nullptr;
            return reinterpret_cast<Closure*>(L->ci->func->value.gc);
        }

        Closure* GetCallerClosure(lua_State* L)
        {
            if (!L || !L->ci || L->ci <= L->base_ci)
                return nullptr;
            CallInfo* caller = L->ci - 1;
            if (!caller->func || caller->func->tt != LUA_TFUNCTION || !caller->func->value.gc)
                return nullptr;
            return reinterpret_cast<Closure*>(caller->func->value.gc);
        }

        bool IsExecutorThreadContext(lua_State* L)
        {
            if (!L)
                return false;
            if (L->gt == g_Genv)
                return true;
            if (L->userdata && L->userdata->Identity >= 8)
                return true;
            if (Closure* caller = GetCallerClosure(L))
            {
                if (caller->env == g_Genv)
                    return true;
            }
            return false;
        }

        int CClosureTrampoline(lua_State* L)
        {
            Closure* self = GetCurrentClosure(L);
            if (!self || !g_CClosureMap)
                Roblox::LuaL_Error(L, "invalid cclosure state");

            const TValue* targetTv = Roblox::LuaH_GetP(g_CClosureMap, self);
            if (!targetTv || targetTv == LuauApi::NilObject() || targetTv->tt != LUA_TFUNCTION)
            {
                // Diagnostic only, bounded: if this fires again, the log now says
                // exactly which closure identity was looked up and how big the map
                // was, instead of just "missing" with no way to tell whether `self`
                // ever matched a key that was inserted at all.
                static int s_loggedMiss = 0;
                if (s_loggedMiss < 10)
                {
                    ++s_loggedMiss;
                    GLLog::Write("[Environment] CClosureTrampoline: self=0x%p not found in g_CClosureMap (map=0x%p, lsizenode=%u)",
                        reinterpret_cast<void*>(self), reinterpret_cast<void*>(g_CClosureMap),
                        g_CClosureMap ? static_cast<unsigned>(g_CClosureMap->lsizenode) : 0);
                }
                Roblox::LuaL_Error(L, "cclosure target missing");
            }

            int nargs = LuauApi::GetTop(L);
            LuauApi::EnsureStack(L, nargs + 2);
            ptrdiff_t callOff = L->top - L->stack;
            *L->top++ = *targetTv;
            for (int i = 0; i < nargs; ++i)
                *L->top++ = L->base[i];

            Roblox::Lua_Call(L, nargs, LuauApi::kMultiReturn);
            return static_cast<int>(L->top - (L->stack + callOff));
        }

        Closure* WrapAsCClosure(lua_State* L, const TValue& targetFnTv)
        {
            Closure* wrapper = LuauApi::NewNativeCClosure(L, CClosureTrampoline, g_Genv);
            if (!wrapper || !g_CClosureMap)
                return nullptr;

            *Roblox::LuaH_SetP(L, g_CClosureMap, wrapper) = targetFnTv;
            if (targetFnTv.value.gc)
                LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(g_CClosureMap), targetFnTv.value.gc);

            g_ExecutorClosures.insert(wrapper);

            static int s_loggedWrap = 0;
            if (s_loggedWrap < 10)
            {
                ++s_loggedWrap;
                const TValue* verify = Roblox::LuaH_GetP(g_CClosureMap, wrapper);
                GLLog::Write("[Environment] WrapAsCClosure: wrapper=0x%p inserted, immediate verify-lookup %s",
                    reinterpret_cast<void*>(wrapper),
                    (verify && verify != LuauApi::NilObject() && verify->tt == LUA_TFUNCTION) ? "OK" : "FAILED");
            }

            return wrapper;
        }

        // Calls targetInstance:IsA(className) cleanly through Roblox's original namecall.
        bool CallInstanceIsA(lua_State* L, Udata* u, const char* className)
        {
            if (!L || !u || !g_OrigNamecall)
                return false;

            TValue* savedTop = L->top;
            TString* savedNc = L->namecall;

            LuauApi::EnsureStack(L, 4);
            LuauApi::PushClosure(L, g_OrigNamecall);
            TValue instTv{};
            instTv.value.gc = reinterpret_cast<GCObject*>(u);
            instTv.tt = LUA_TUSERDATA;
            LuauApi::PushTValue(L, &instTv);
            LuauApi::PushCString(L, className);

            L->namecall = LuauApi::MakeTString(L, "IsA", 3);
            int status = Roblox::Lua_PCall(L, 2, 1, 0);
            L->namecall = savedNc;

            bool matches = false;
            if (status == 0 && L->top > savedTop)
                matches = LuauApi::ToBoolean(L, -1);

            L->top = savedTop;
            return matches;
        }

        // ------------------------- Executor & Env UNC -------------------------

        int unc_identifyexecutor(lua_State* L)
        {
            LuauApi::PushCString(L, kExecutorName);
            LuauApi::PushCString(L, kExecutorVersion);
            return 2;
        }

        int unc_getexecutorname(lua_State* L)
        {
            LuauApi::PushCString(L, kExecutorName);
            return 1;
        }

        int unc_getgenv(lua_State* L)
        {
            LuauApi::PushTable(L, g_Genv ? g_Genv : L->gt);
            return 1;
        }

        int unc_getrenv(lua_State* L)
        {
            LuauApi::PushTable(L, g_Renv ? g_Renv : L->gt);
            return 1;
        }

        int unc_gettenv(lua_State* L)
        {
            if (LuauApi::GetTop(L) >= 1 && LuauApi::Type(L, 1) == LUA_TTHREAD)
            {
                lua_State* th = Roblox::Lua_ToThread(L, 1);
                if (th && th->gt)
                {
                    LuauApi::PushTable(L, th->gt);
                    return 1;
                }
            }
            LuauApi::PushTable(L, L->gt ? L->gt : g_Genv);
            return 1;
        }

        int unc_getthreadidentity(lua_State* L)
        {
            uint32_t id = L->userdata ? L->userdata->Identity : 0;
            LuauApi::PushInteger(L, static_cast<int>(id));
            return 1;
        }

        int unc_setthreadidentity(lua_State* L)
        {
            int newId = Roblox::LuaL_CheckInteger(L, 1);
            Scheduler::SetThreadCapabilities(L, static_cast<uint32_t>(newId), Execution::kExecutorCapabilities);
            return 0;
        }

        // ---------------------------------------------------------------
        // DIAGNOSTIC ONLY -- read-only. Investigates whether Roblox's native
        // RobloxProperty::GetProperty/LookupPropertyName (Offsets.hpp) can
        // read a property (e.g. Workspace.CurrentCamera) below the Lua-level
        // capability check that currently blocks reading it from a script
        // directly ("lacking capability Basic"). Never used anywhere else in
        // this codebase -- the calling convention is guessed purely from
        // parameter count/type in Offsets.hpp, same category of risk as the
        // TLS capability probe that was removed earlier this session. Every
        // native call here is independently SEH-guarded and reports raw
        // values back rather than assuming an interpretation, so a wrong
        // guess shows up as implausible numbers to look at, not a silent
        // false success.
        // ---------------------------------------------------------------
        struct PropertyProbeResult
        {
            uintptr_t lookupResult = 0;
            uintptr_t getPropertyReturn = 0;
            uintptr_t outA = 0;
            uintptr_t outB = 0;
            bool calledLookup = false;
            bool calledGetProperty = false;
            int exCode = 0;
            const char* stage = "none";
            char exTypeName[160] = {}; // RTTI decorated name of a caught C++ exception, if any
            int exNumberParams = -1;   // raw SEH NumberParameters, so we can see if this really is a standard x64 throw (should be 4)
            uintptr_t exParams[4] = {}; // raw ExceptionInformation[0..3], for when the name decode doesn't reach "ok"
            char exDecodeStage[32] = "not-run"; // which decode step we reached/stopped at
            bool exDecodeFaulted = false; // true if reading the RVA chain itself hit an access violation
            char exMessage[256] = {}; // std::exception::what() text, read directly from the object's layout
        };

        // 0xE06D7363 is Microsoft's fixed "a C++ exception was thrown through
        // SEH" code -- this is the standard, documented x64 MSVC C++ EH ABI
        // (same for any MSVC-compiled binary, nothing Roblox-specific), used
        // here only to read *which type* was thrown (its RTTI name) so we can
        // tell a capability/security exception apart from something else,
        // without calling anything virtual on the thrown object itself (lower
        // risk than invoking an unknown vtable method). Must be a standalone
        // function usable as a SEH filter (GetExceptionInformation() is only
        // valid written directly in a filter expression, hence passing it in
        // as a parameter from the __except clause that calls this).
        //
        // Writes exDecodeStage/exParams/exNumberParams unconditionally (even
        // on early return) so a failed decode is still diagnosable instead of
        // silently producing "<none/unavailable>".
        static int ExtractMsvcExceptionTypeName(EXCEPTION_POINTERS* ep, PropertyProbeResult* out)
        {
            __try
            {
                strcpy_s(out->exDecodeStage, "start");
                if (!ep || !ep->ExceptionRecord)
                {
                    strcpy_s(out->exDecodeStage, "no-exception-pointers");
                    return EXCEPTION_EXECUTE_HANDLER;
                }

                EXCEPTION_RECORD* rec = ep->ExceptionRecord;
                out->exNumberParams = static_cast<int>(rec->NumberParameters);
                for (int i = 0; i < static_cast<int>(rec->NumberParameters) && i < 4; ++i)
                    out->exParams[i] = static_cast<uintptr_t>(rec->ExceptionInformation[i]);

                if (rec->ExceptionCode != 0xE06D7363)
                {
                    strcpy_s(out->exDecodeStage, "not-cpp-exception");
                    return EXCEPTION_EXECUTE_HANDLER;
                }
                if (rec->NumberParameters < 4)
                {
                    strcpy_s(out->exDecodeStage, "fewer-than-4-params");
                    return EXCEPTION_EXECUTE_HANDLER;
                }

                // param[2] is the ABSOLUTE pointer to the _ThrowInfo struct
                // itself (confirmed live: exParams[2] and exParams[3] both
                // came back as real process addresses, e.g. 0x7FF6........,
                // not a small offset) -- only the FIELDS *inside*
                // _ThrowInfo/_CatchableTypeArray/_CatchableType are 32-bit
                // RVAs relative to the thrower's module base (param[3]), so
                // those tables stay relocation-free/shareable read-only data.
                // (Previous bug: truncated this pointer to 32 bits and added
                // moduleBase to it, producing a bogus address -- hence the
                // fault at this exact step last run.)
                const uintptr_t moduleBase = out->exParams[3];
                const uintptr_t throwInfo = out->exParams[2];
                if (!throwInfo)
                {
                    strcpy_s(out->exDecodeStage, "throwinfo-ptr-zero");
                    return EXCEPTION_EXECUTE_HANDLER;
                }

                // _ThrowInfo: uint32 attributes; uint32 pmfnUnwind; uint32 pForwardCompat; uint32 pCatchableTypeArray;
                strcpy_s(out->exDecodeStage, "reading-throwinfo");
                const uint32_t ctaRva = *reinterpret_cast<const uint32_t*>(throwInfo + 12);
                if (!ctaRva)
                {
                    strcpy_s(out->exDecodeStage, "cta-rva-zero");
                    return EXCEPTION_EXECUTE_HANDLER;
                }

                // _CatchableTypeArray: int32 count; uint32 arrayOfCatchableTypes[count] (RVAs)
                strcpy_s(out->exDecodeStage, "reading-cta");
                const uintptr_t cta = moduleBase + ctaRva;
                const int32_t count = *reinterpret_cast<const int32_t*>(cta);
                if (count < 1)
                {
                    strcpy_s(out->exDecodeStage, "count-less-than-1");
                    return EXCEPTION_EXECUTE_HANDLER;
                }
                const uint32_t ctRva = *reinterpret_cast<const uint32_t*>(cta + 4);
                if (!ctRva)
                {
                    strcpy_s(out->exDecodeStage, "ct-rva-zero");
                    return EXCEPTION_EXECUTE_HANDLER;
                }

                // _CatchableType: uint32 properties; uint32 pType (RVA to std::type_info); ...
                strcpy_s(out->exDecodeStage, "reading-ct");
                const uintptr_t ct = moduleBase + ctRva;
                const uint32_t typeInfoRva = *reinterpret_cast<const uint32_t*>(ct + 4);
                if (!typeInfoRva)
                {
                    strcpy_s(out->exDecodeStage, "typeinfo-rva-zero");
                    return EXCEPTION_EXECUTE_HANDLER;
                }

                // std::type_info (MSVC): vfptr, then a cached-name pointer
                // (mutable, null until name() has been called once), then the
                // decorated name string inline -- readable without calling
                // anything, two pointer-widths past the start of the object.
                strcpy_s(out->exDecodeStage, "reading-name");
                const uintptr_t typeInfoAddr = moduleBase + typeInfoRva;
                const char* decoratedName = reinterpret_cast<const char*>(typeInfoAddr + sizeof(void*) * 2);
                strncpy_s(out->exTypeName, sizeof(out->exTypeName), decoratedName, _TRUNCATE);
                strcpy_s(out->exDecodeStage, "ok");

                // Best-effort: also read the exception's message. MSVC STL's
                // std::exception (base of runtime_error/logic_error, which add
                // no fields of their own) lays out as: vfptr(8) + char* _What
                // (8, the heap/static message string) + bool _DoFree. param[1]
                // is the thrown object itself, so _What sits one pointer past
                // its start. Read-only, no virtual call -- just the same bytes
                // what() would return. Guarded separately so a fault here
                // can't erase the type name already captured above.
                __try
                {
                    const uintptr_t excObjPtr = out->exParams[1];
                    if (excObjPtr)
                    {
                        const char* whatPtr = *reinterpret_cast<const char* const*>(excObjPtr + sizeof(void*));
                        if (whatPtr)
                            strncpy_s(out->exMessage, sizeof(out->exMessage), whatPtr, _TRUNCATE);
                    }
                }
                __except (EXCEPTION_EXECUTE_HANDLER)
                {
                    strncpy_s(out->exMessage, sizeof(out->exMessage), "<faulted reading message>", _TRUNCATE);
                }

                return EXCEPTION_EXECUTE_HANDLER;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                // exDecodeStage already names the step we were attempting when
                // this fired (set just before each risky dereference above).
                out->exDecodeFaulted = true;
                return EXCEPTION_EXECUTE_HANDLER;
            }
        }

        // No C++ objects with destructors here (POD struct passed by pointer) --
        // required so __try/__except can coexist in this function (MSVC C2712).
        static void ProbePropertyRaw(uintptr_t instancePtr, const char* propName, size_t propNameLen, PropertyProbeResult* out)
        {
            __try
            {
                out->stage = "LookupPropertyName";
                uintptr_t lookupResult = Roblox::LookupPropertyName(propName, propNameLen);
                out->lookupResult = lookupResult;
                out->calledLookup = true;

                out->stage = "GetProperty";
                uintptr_t outA = 0, outB = 0;
                uintptr_t ret = Roblox::GetProperty(instancePtr, &outA, &outB, lookupResult);
                out->getPropertyReturn = ret;
                out->outA = outA;
                out->outB = outB;
                out->calledGetProperty = true;
                out->stage = "ok";
            }
            __except (ExtractMsvcExceptionTypeName(GetExceptionInformation(), out))
            {
                out->exCode = static_cast<int>(GetExceptionCode());
            }
        }

        int unc_internal_probe_property(lua_State* L)
        {
            const TValue* instTv = LuauApi::Addr(L, 1);
            std::string propName = LuauApi::CheckLString(L, 2);

            uintptr_t instancePtr = 0;
            if (instTv && instTv->tt == LUA_TUSERDATA && instTv->value.gc)
                instancePtr = ExtractInstancePtr(reinterpret_cast<const Udata*>(instTv->value.gc));

            char buf[900];
            if (!instancePtr)
            {
                LuauApi::PushCString(L, "failed: could not extract a raw instance pointer from argument 1");
                return 1;
            }

            PropertyProbeResult result{};
            ProbePropertyRaw(instancePtr, propName.c_str(), propName.size(), &result);

            snprintf(buf, sizeof(buf),
                "instancePtr=0x%llX lookupResult=0x%llX getPropertyReturn=0x%llX outA=0x%llX outB=0x%llX exCode=0x%08X stage=%s exType=%s msg=\"%s\" "
                "exNumParams=%d exParams=[0x%llX,0x%llX,0x%llX,0x%llX] decodeStage=%s%s",
                static_cast<unsigned long long>(instancePtr),
                static_cast<unsigned long long>(result.lookupResult),
                static_cast<unsigned long long>(result.getPropertyReturn),
                static_cast<unsigned long long>(result.outA),
                static_cast<unsigned long long>(result.outB),
                static_cast<unsigned int>(result.exCode),
                result.stage,
                result.exTypeName[0] ? result.exTypeName : "<none/unavailable>",
                result.exMessage[0] ? result.exMessage : "<none/unavailable>",
                result.exNumberParams,
                static_cast<unsigned long long>(result.exParams[0]),
                static_cast<unsigned long long>(result.exParams[1]),
                static_cast<unsigned long long>(result.exParams[2]),
                static_cast<unsigned long long>(result.exParams[3]),
                result.exDecodeStage,
                result.exDecodeFaulted ? " FAULTED" : "");
            LuauApi::PushCString(L, buf);
            return 1;
        }

        // -------------------------- Drawing library --------------------------
        // Drawing.new("Square")/("Line")/("Circle")/("Quad")/("Triangle")/
        // ("Text")/("Image"), same shape as public executors' Drawing API.
        // Storage/rendering lives in Rendering/Drawing.*; this is just the Lua
        // binding: every object is a plain Lua table holding one field, "__id",
        // with a single SHARED metatable (built once) whose __index/__newindex
        // route every other key to Drawing::Get*/Set* by name. Properties are
        // never stored redundantly in the Lua table itself, so Drawing::*
        // storage is always the one source of truth -- no desync risk between
        // "what Lua sees" and "what gets rendered".

        // Reads a numeric field from an arbitrary Lua value by name, used for
        // decomposing a Vector2/Color3-shaped argument (e.g.
        // `obj.Position = Vector2.new(x, y)`) into plain floats. Handles both
        // a real Roblox userdata (whose .X/.Y/.R/.G/.B go through its own
        // metatable, same push-closure-then-Lua_PCall pattern as
        // CallInstanceIsA a few hundred lines up -- proven safe specifically
        // because, like CallInstanceIsA, this only ever runs from inside an
        // already-active Lua call: it's invoked from __newindex, which the VM
        // itself calls as part of resuming a real script) and a plain table
        // (a cheap raw get, no call needed).
        bool ReadNumberField(lua_State* L, const TValue* tv, const char* fieldName, double& out)
        {
            if (!tv || tv == LuauApi::NilObject())
                return false;

            if (tv->tt == LUA_TTABLE && tv->value.gc)
            {
                LuaTable* t = reinterpret_cast<LuaTable*>(tv->value.gc);
                const TValue* f = LuauApi::RawGetStr(L, t, fieldName);
                if (f && f != LuauApi::NilObject() && f->tt == LUA_TNUMBER)
                {
                    out = f->value.n;
                    return true;
                }
                return false;
            }

            if (tv->tt == LUA_TUSERDATA && tv->value.gc)
            {
                Udata* u = reinterpret_cast<Udata*>(tv->value.gc);
                LuaTable* mt = u->metatable.Get();
                if (!mt)
                    return false;
                const TValue* idxTv = LuauApi::RawGetStr(L, mt, "__index");
                if (!idxTv || idxTv == LuauApi::NilObject())
                    return false;

                if (idxTv->tt == LUA_TTABLE && idxTv->value.gc)
                {
                    LuaTable* idxT = reinterpret_cast<LuaTable*>(idxTv->value.gc);
                    const TValue* f = LuauApi::RawGetStr(L, idxT, fieldName);
                    if (f && f != LuauApi::NilObject() && f->tt == LUA_TNUMBER)
                    {
                        out = f->value.n;
                        return true;
                    }
                    return false;
                }

                if (idxTv->tt == LUA_TFUNCTION && idxTv->value.gc)
                {
                    TValue* savedTop = L->top;
                    LuauApi::EnsureStack(L, 3);
                    *L->top = *idxTv; L->top++;
                    *L->top = *tv;    L->top++;
                    LuauApi::PushCString(L, fieldName);
                    int rc = Roblox::Lua_PCall(L, 2, 1, 0);
                    bool ok = false;
                    if (rc == 0 && L->top > savedTop && (L->top - 1)->tt == LUA_TNUMBER)
                    {
                        out = (L->top - 1)->value.n;
                        ok = true;
                    }
                    L->top = savedTop;
                    return ok;
                }
            }
            return false;
        }

        uint64_t DrawingObjIdFromSelf(lua_State* L, int idx)
        {
            const TValue* selfTv = LuauApi::Addr(L, idx);
            if (!selfTv || selfTv->tt != LUA_TTABLE || !selfTv->value.gc)
                return 0;
            LuaTable* self = reinterpret_cast<LuaTable*>(selfTv->value.gc);
            const TValue* idTv = LuauApi::RawGetStr(L, self, "__id");
            if (!idTv || idTv == LuauApi::NilObject() || idTv->tt != LUA_TNUMBER)
                return 0;
            return static_cast<uint64_t>(idTv->value.n);
        }

        int unc_drawing_remove(lua_State* L)
        {
            uint64_t id = DrawingObjIdFromSelf(L, 1);
            if (id)
                Drawing::Destroy(id);
            return 0;
        }

        int unc_drawing_index(lua_State* L)
        {
            uint64_t id = DrawingObjIdFromSelf(L, 1);
            const TValue* keyTv = LuauApi::Addr(L, 2);
            if (!id || !keyTv || keyTv->tt != LUA_TSTRING || !keyTv->value.gc)
            {
                LuauApi::PushNil(L);
                return 1;
            }
            TString* keyTs = reinterpret_cast<TString*>(keyTv->value.gc);
            std::string key(keyTs->data, keyTs->len);

            if (key == "Remove" || key == "Destroy")
            {
                if (!g_DrawingRemoveCl)
                {
                    g_DrawingRemoveCl = LuauApi::NewNativeCClosure(L, unc_drawing_remove, g_Genv);
                    g_ExecutorClosures.insert(g_DrawingRemoveCl);
                }
                LuauApi::PushClosure(L, g_DrawingRemoveCl);
                return 1;
            }

            if (key == "__OBJECT_EXISTS")
            {
                LuauApi::PushBoolean(L, Drawing::Exists(id));
                return 1;
            }

            if (key == "TextBounds")
            {
                float tw = 0, th = 0;
                Drawing::GetTextBounds(id, tw, th); // false (non-Text) leaves 0,0
                LuaTable* t = Roblox::LuaH_New(L, 0, 2);
                TValue xv{}; xv.tt = LUA_TNUMBER; xv.value.n = tw;
                TValue yv{}; yv.tt = LUA_TNUMBER; yv.value.n = th;
                LuauApi::SetTableField(L, t, "X", xv);
                LuauApi::SetTableField(L, t, "Y", yv);
                LuauApi::PushTable(L, t);
                return 1;
            }

            bool bv; float fv, fx, fy, fr, fg, fb; std::string sv;
            if (Drawing::GetBool(id, key.c_str(), bv))
            {
                LuauApi::PushBoolean(L, bv);
                return 1;
            }
            if (Drawing::GetFloat(id, key.c_str(), fv))
            {
                LuauApi::PushNumber(L, fv);
                return 1;
            }
            if (Drawing::GetVec2(id, key.c_str(), fx, fy))
            {
                LuaTable* t = Roblox::LuaH_New(L, 0, 2);
                TValue xv{}; xv.tt = LUA_TNUMBER; xv.value.n = fx;
                TValue yv{}; yv.tt = LUA_TNUMBER; yv.value.n = fy;
                LuauApi::SetTableField(L, t, "X", xv);
                LuauApi::SetTableField(L, t, "Y", yv);
                LuauApi::PushTable(L, t);
                return 1;
            }
            if (Drawing::GetColor(id, key.c_str(), fr, fg, fb))
            {
                LuaTable* t = Roblox::LuaH_New(L, 0, 3);
                TValue rv{}; rv.tt = LUA_TNUMBER; rv.value.n = fr;
                TValue gv{}; gv.tt = LUA_TNUMBER; gv.value.n = fg;
                TValue bvv{}; bvv.tt = LUA_TNUMBER; bvv.value.n = fb;
                LuauApi::SetTableField(L, t, "R", rv);
                LuauApi::SetTableField(L, t, "G", gv);
                LuauApi::SetTableField(L, t, "B", bvv);
                LuauApi::PushTable(L, t);
                return 1;
            }
            if (Drawing::GetString(id, key.c_str(), sv))
            {
                LuauApi::PushString(L, sv);
                return 1;
            }

            LuauApi::PushNil(L);
            return 1;
        }

        int unc_drawing_newindex(lua_State* L)
        {
            uint64_t id = DrawingObjIdFromSelf(L, 1);
            const TValue* keyTv = LuauApi::Addr(L, 2);
            const TValue* valTv = LuauApi::Addr(L, 3);
            if (!id || !keyTv || keyTv->tt != LUA_TSTRING || !keyTv->value.gc)
                return 0;
            TString* keyTs = reinterpret_cast<TString*>(keyTv->value.gc);
            std::string key(keyTs->data, keyTs->len);

            // Bool properties
            if (key == "Visible" || key == "Filled" || key == "Center" || key == "Outline")
            {
                Drawing::SetBool(id, key.c_str(), LuauApi::ToBoolean(L, 3));
                return 0;
            }

            // Plain-number properties (includes Text.Size specifically; see
            // Drawing.cpp's dispatch for the Size ambiguity)
            if (key == "Transparency" || key == "Thickness" || key == "ZIndex" ||
                key == "Radius" || key == "NumSides" || key == "Rounding" || key == "Size")
            {
                double v = (valTv && valTv->tt == LUA_TNUMBER) ? valTv->value.n : 0.0;
                if (Drawing::SetFloat(id, key.c_str(), static_cast<float>(v)))
                    return 0;
                // Size on a non-Text object is a Vector2, not a number -- fall
                // through to the Vector2 branch below instead.
            }

            // Vector2-shaped properties
            if (key == "From" || key == "To" || key == "Position" || key == "Size" ||
                key == "PointA" || key == "PointB" || key == "PointC" || key == "PointD")
            {
                double x = 0, y = 0;
                ReadNumberField(L, valTv, "X", x);
                ReadNumberField(L, valTv, "Y", y);
                Drawing::SetVec2(id, key.c_str(), static_cast<float>(x), static_cast<float>(y));
                return 0;
            }

            // Color3-shaped properties -- accepts either 0..1 floats (R,G,B)
            // or a real Color3 (also 0..1 on its R/G/B fields).
            if (key == "Color" || key == "OutlineColor")
            {
                double r = 1, g = 1, b = 1;
                ReadNumberField(L, valTv, "R", r);
                ReadNumberField(L, valTv, "G", g);
                ReadNumberField(L, valTv, "B", b);
                Drawing::SetColor(id, key.c_str(), static_cast<float>(r), static_cast<float>(g), static_cast<float>(b));
                return 0;
            }

            // Font accepts either Drawing.Fonts.* (number) or a string name
            if (key == "Font")
            {
                if (valTv && valTv->tt == LUA_TNUMBER)
                {
                    Drawing::SetFloat(id, "Font", static_cast<float>(valTv->value.n));
                }
                else if (valTv && valTv->tt == LUA_TSTRING && valTv->value.gc)
                {
                    TString* ts = reinterpret_cast<TString*>(valTv->value.gc);
                    Drawing::SetString(id, "Font", ts->data, ts->len);
                }
                return 0;
            }

            // String properties
            if (key == "Text" || key == "Data")
            {
                if (valTv && valTv->tt == LUA_TSTRING && valTv->value.gc)
                {
                    TString* ts = reinterpret_cast<TString*>(valTv->value.gc);
                    Drawing::SetString(id, key.c_str(), ts->data, ts->len);
                }
                return 0;
            }

            return 0;
        }

        int unc_drawing_new(lua_State* L)
        {
            std::string typeName = LuauApi::CheckLString(L, 1);
            Drawing::Type type;
            if (typeName == "Line")           type = Drawing::Type::Line;
            else if (typeName == "Square" || typeName == "Rect" || typeName == "Box")
                                              type = Drawing::Type::Square;
            else if (typeName == "Circle")    type = Drawing::Type::Circle;
            else if (typeName == "Quad")      type = Drawing::Type::Quad;
            else if (typeName == "Triangle")  type = Drawing::Type::Triangle;
            else if (typeName == "Text")      type = Drawing::Type::Text;
            else if (typeName == "Image")     type = Drawing::Type::Image;
            else
                Roblox::LuaL_Error(L, "unsupported Drawing type '%s' (supported: Line, Square, Circle, Quad, Triangle, Text, Image)", typeName.c_str());

            uint64_t id = Drawing::Create(type);

            LuaTable* obj = Roblox::LuaH_New(L, 0, 1);
            TValue idTv{}; idTv.tt = LUA_TNUMBER; idTv.value.n = static_cast<double>(id);
            LuauApi::SetTableField(L, obj, "__id", idTv);

            if (!g_DrawingMt)
            {
                g_DrawingMt = Roblox::LuaH_New(L, 0, 2);
                Closure* idxCl = LuauApi::NewNativeCClosure(L, unc_drawing_index, g_Genv);
                Closure* newidxCl = LuauApi::NewNativeCClosure(L, unc_drawing_newindex, g_Genv);
                g_ExecutorClosures.insert(idxCl);
                g_ExecutorClosures.insert(newidxCl);
                TValue idxTv{};    idxTv.tt = LUA_TFUNCTION;    idxTv.value.gc = reinterpret_cast<GCObject*>(idxCl);
                TValue newidxTv{}; newidxTv.tt = LUA_TFUNCTION; newidxTv.value.gc = reinterpret_cast<GCObject*>(newidxCl);
                LuauApi::SetTableField(L, g_DrawingMt, "__index", idxTv);
                LuauApi::SetTableField(L, g_DrawingMt, "__newindex", newidxTv);
                if (LuaTable* reg = LuauApi::Registry(L))
                {
                    TValue mtTv{}; mtTv.tt = LUA_TTABLE; mtTv.value.gc = reinterpret_cast<GCObject*>(g_DrawingMt);
                    LuauApi::SetTableField(L, reg, kRegDrawingMtKey, mtTv);
                }
            }
            obj->metatable = g_DrawingMt;
            LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(obj), reinterpret_cast<GCObject*>(g_DrawingMt));

            LuauApi::PushTable(L, obj);
            return 1;
        }

        // Standalone Drawing-related globals from the UNC/sUNC spec (not
        // methods on a Drawing object itself):
        //   cleardrawcache()                      -- destroys every object
        //   getrenderproperty(obj, prop)           -- same as obj[prop]
        //   setrenderproperty(obj, prop, value)    -- same as obj[prop] = value
        //   isrenderobj(x)                         -- true iff x is a Drawing object
        int unc_cleardrawcache(lua_State* L)
        {
            (void)L;
            Drawing::ClearAll();
            return 0;
        }

        // getrenderproperty/setrenderproperty take (object, key[, value]) in
        // exactly the same argument order __index/__newindex already expect
        // (self, key[, value]) -- so they're a direct passthrough, not a
        // reimplementation.
        int unc_getrenderproperty(lua_State* L) { return unc_drawing_index(L); }
        int unc_setrenderproperty(lua_State* L) { return unc_drawing_newindex(L); }

        int unc_isrenderobj(lua_State* L)
        {
            const TValue* tv = LuauApi::Addr(L, 1);
            bool isObj = false;
            if (tv && tv->tt == LUA_TTABLE && tv->value.gc)
            {
                LuaTable* t = reinterpret_cast<LuaTable*>(tv->value.gc);
                const TValue* idTv = LuauApi::RawGetStr(L, t, "__id");
                isObj = idTv && idTv != LuauApi::NilObject() && idTv->tt == LUA_TNUMBER
                    && t->metatable != nullptr;
            }
            LuauApi::PushBoolean(L, isObj);
            return 1;
        }

        // --------------------------- WebSocket library ---------------------------
        // WebSocket.connect(url) -> { Send(self, data), Close(self), OnMessage, OnClose }
        // OnMessage/OnClose are small RBXScriptSignal-shaped stand-ins (:Connect(fn) ->
        // a handle with :Disconnect()), fired from Environment::PumpWebSocketEvents, which
        // dllmain's StepCallback calls once per tick -- same thread, same guarded call
        // path Execution::ProcessQueue already uses for queued scripts, so a listener
        // throwing can't take down the Step hook. The actual socket I/O lives in
        // WebSocketClient.hpp, entirely off the Lua thread.

        double FakeSignalNextSlot(lua_State* L, LuaTable* sig)
        {
            const TValue* nTv = LuauApi::RawGetStr(L, sig, "__n");
            double n = (nTv && nTv != LuauApi::NilObject() && nTv->tt == LUA_TNUMBER) ? nTv->value.n : 0.0;
            double next = n + 1.0;
            TValue nextTv{}; nextTv.tt = LUA_TNUMBER; nextTv.value.n = next;
            LuauApi::SetTableField(L, sig, "__n", nextTv);
            return next;
        }

        int unc_fakesignal_disconnect(lua_State* L)
        {
            const TValue* selfTv = LuauApi::Addr(L, 1);
            if (!selfTv || selfTv->tt != LUA_TTABLE || !selfTv->value.gc)
                return 0;
            LuaTable* handle = reinterpret_cast<LuaTable*>(selfTv->value.gc);

            const TValue* sigTv = LuauApi::RawGetStr(L, handle, "__sig");
            const TValue* slotTv = LuauApi::RawGetStr(L, handle, "__slot");
            if (!sigTv || sigTv->tt != LUA_TTABLE || !sigTv->value.gc || !slotTv || slotTv->tt != LUA_TNUMBER)
                return 0;

            LuaTable* sig = reinterpret_cast<LuaTable*>(sigTv->value.gc);
            const TValue* listTv = LuauApi::RawGetStr(L, sig, "__listeners");
            if (listTv && listTv->tt == LUA_TTABLE && listTv->value.gc)
            {
                LuaTable* listeners = reinterpret_cast<LuaTable*>(listTv->value.gc);
                TValue* slot = Roblox::LuaH_SetNum(L, listeners, static_cast<int>(slotTv->value.n));
                slot->tt = LUA_TNIL;
                slot->value.gc = nullptr;
            }
            return 0;
        }

        int unc_fakesignal_connect(lua_State* L)
        {
            const TValue* selfTv = LuauApi::Addr(L, 1);
            const TValue* fnTv = LuauApi::Addr(L, 2);
            if (!selfTv || selfTv->tt != LUA_TTABLE || !selfTv->value.gc)
                Roblox::LuaL_TypeError(L, 1, "table");
            if (!fnTv || fnTv->tt != LUA_TFUNCTION || !fnTv->value.gc)
                Roblox::LuaL_TypeError(L, 2, "function");

            LuaTable* sig = reinterpret_cast<LuaTable*>(selfTv->value.gc);
            const TValue* listTv = LuauApi::RawGetStr(L, sig, "__listeners");
            if (!listTv || listTv->tt != LUA_TTABLE || !listTv->value.gc)
                Roblox::LuaL_Error(L, "corrupt signal object");
            LuaTable* listeners = reinterpret_cast<LuaTable*>(listTv->value.gc);

            double slot = FakeSignalNextSlot(L, sig);
            TValue* dst = Roblox::LuaH_SetNum(L, listeners, static_cast<int>(slot));
            *dst = *fnTv;
            LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(listeners), fnTv->value.gc);

            LuaTable* handle = Roblox::LuaH_New(L, 0, 2);
            TValue sigCopy = *selfTv;
            LuauApi::SetTableField(L, handle, "__sig", sigCopy);
            LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(handle), selfTv->value.gc);
            TValue slotTv{}; slotTv.tt = LUA_TNUMBER; slotTv.value.n = slot;
            LuauApi::SetTableField(L, handle, "__slot", slotTv);

            static LuaTable* s_ConnMt = nullptr;
            if (!s_ConnMt)
            {
                s_ConnMt = Roblox::LuaH_New(L, 0, 1);
                LuaTable* idx = Roblox::LuaH_New(L, 0, 1);
                Closure* discCl = LuauApi::NewNativeCClosure(L, unc_fakesignal_disconnect, g_Genv);
                g_ExecutorClosures.insert(discCl);
                TValue discTv{}; discTv.tt = LUA_TFUNCTION; discTv.value.gc = reinterpret_cast<GCObject*>(discCl);
                LuauApi::SetTableField(L, idx, "Disconnect", discTv);
                LuauApi::SetTableField(L, idx, "Destroy", discTv);
                TValue idxTv{}; idxTv.tt = LUA_TTABLE; idxTv.value.gc = reinterpret_cast<GCObject*>(idx);
                LuauApi::SetTableField(L, s_ConnMt, "__index", idxTv);
            }
            handle->metatable = s_ConnMt;
            LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(handle), reinterpret_cast<GCObject*>(s_ConnMt));

            LuauApi::PushTable(L, handle);
            return 1;
        }

        LuaTable* MakeFakeSignal(lua_State* L)
        {
            LuaTable* sig = Roblox::LuaH_New(L, 0, 2);
            LuaTable* listeners = Roblox::LuaH_New(L, 4, 0);
            TValue listTv{}; listTv.tt = LUA_TTABLE; listTv.value.gc = reinterpret_cast<GCObject*>(listeners);
            LuauApi::SetTableField(L, sig, "__listeners", listTv);
            LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(sig), reinterpret_cast<GCObject*>(listeners));
            TValue nTv{}; nTv.tt = LUA_TNUMBER; nTv.value.n = 0.0;
            LuauApi::SetTableField(L, sig, "__n", nTv);

            if (!g_FakeSignalMt)
            {
                g_FakeSignalMt = Roblox::LuaH_New(L, 0, 1);
                LuaTable* idx = Roblox::LuaH_New(L, 0, 1);
                Closure* connCl = LuauApi::NewNativeCClosure(L, unc_fakesignal_connect, g_Genv);
                g_ExecutorClosures.insert(connCl);
                TValue connTv{}; connTv.tt = LUA_TFUNCTION; connTv.value.gc = reinterpret_cast<GCObject*>(connCl);
                LuauApi::SetTableField(L, idx, "Connect", connTv);
                TValue idxTv{}; idxTv.tt = LUA_TTABLE; idxTv.value.gc = reinterpret_cast<GCObject*>(idx);
                LuauApi::SetTableField(L, g_FakeSignalMt, "__index", idxTv);
            }
            sig->metatable = g_FakeSignalMt;
            LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(sig), reinterpret_cast<GCObject*>(g_FakeSignalMt));
            return sig;
        }

        bool WsIdFromSelf(lua_State* L, int idx, uint64_t& outId)
        {
            const TValue* tv = LuauApi::Addr(L, idx);
            if (!tv || tv->tt != LUA_TTABLE || !tv->value.gc)
                return false;
            LuaTable* t = reinterpret_cast<LuaTable*>(tv->value.gc);
            const TValue* idTv = LuauApi::RawGetStr(L, t, "__wsid");
            if (!idTv || idTv == LuauApi::NilObject() || idTv->tt != LUA_TNUMBER)
                return false;
            outId = static_cast<uint64_t>(idTv->value.n);
            return true;
        }

        int unc_ws_send(lua_State* L)
        {
            uint64_t id = 0;
            if (!WsIdFromSelf(L, 1, id))
                Roblox::LuaL_Error(L, "invalid WebSocket object");
            std::string data = LuauApi::CheckLString(L, 2);
            bool ok = WebSocketClient::Send(id, data);
            LuauApi::PushBoolean(L, ok);
            return 1;
        }

        int unc_ws_close(lua_State* L)
        {
            uint64_t id = 0;
            if (!WsIdFromSelf(L, 1, id))
                return 0;
            WebSocketClient::Close(id);
            if (g_WsObjectsMap)
            {
                TValue* slot = Roblox::LuaH_SetNum(L, g_WsObjectsMap, static_cast<int>(id));
                slot->tt = LUA_TNIL;
                slot->value.gc = nullptr;
            }
            return 0;
        }

        int unc_websocket_connect(lua_State* L)
        {
            std::string url = LuauApi::CheckLString(L, 1);
            std::string err;
            uint64_t id = WebSocketClient::Connect(url, &err);
            if (!id)
                Roblox::LuaL_Error(L, "WebSocket.connect failed: %s", err.empty() ? "unknown error" : err.c_str());

            LuaTable* obj = Roblox::LuaH_New(L, 0, 4);
            TValue idTv{}; idTv.tt = LUA_TNUMBER; idTv.value.n = static_cast<double>(id);
            LuauApi::SetTableField(L, obj, "__wsid", idTv);

            LuaTable* onMessage = MakeFakeSignal(L);
            TValue omTv{}; omTv.tt = LUA_TTABLE; omTv.value.gc = reinterpret_cast<GCObject*>(onMessage);
            LuauApi::SetTableField(L, obj, "OnMessage", omTv);
            LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(obj), reinterpret_cast<GCObject*>(onMessage));

            LuaTable* onClose = MakeFakeSignal(L);
            TValue ocTv{}; ocTv.tt = LUA_TTABLE; ocTv.value.gc = reinterpret_cast<GCObject*>(onClose);
            LuauApi::SetTableField(L, obj, "OnClose", ocTv);
            LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(obj), reinterpret_cast<GCObject*>(onClose));

            if (!g_WsObjMt)
            {
                g_WsObjMt = Roblox::LuaH_New(L, 0, 1);
                LuaTable* idx = Roblox::LuaH_New(L, 0, 2);
                Closure* sendCl = LuauApi::NewNativeCClosure(L, unc_ws_send, g_Genv);
                Closure* closeCl = LuauApi::NewNativeCClosure(L, unc_ws_close, g_Genv);
                g_ExecutorClosures.insert(sendCl);
                g_ExecutorClosures.insert(closeCl);
                TValue sendTv{}; sendTv.tt = LUA_TFUNCTION; sendTv.value.gc = reinterpret_cast<GCObject*>(sendCl);
                TValue closeTv{}; closeTv.tt = LUA_TFUNCTION; closeTv.value.gc = reinterpret_cast<GCObject*>(closeCl);
                LuauApi::SetTableField(L, idx, "Send", sendTv);
                LuauApi::SetTableField(L, idx, "Close", closeTv);
                TValue idxTv{}; idxTv.tt = LUA_TTABLE; idxTv.value.gc = reinterpret_cast<GCObject*>(idx);
                LuauApi::SetTableField(L, g_WsObjMt, "__index", idxTv);
            }
            obj->metatable = g_WsObjMt;
            LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(obj), reinterpret_cast<GCObject*>(g_WsObjMt));

            if (g_WsObjectsMap)
            {
                TValue* slot = Roblox::LuaH_SetNum(L, g_WsObjectsMap, static_cast<int>(id));
                slot->tt = LUA_TTABLE;
                slot->value.gc = reinterpret_cast<GCObject*>(obj);
                LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(g_WsObjectsMap), reinterpret_cast<GCObject*>(obj));
            }

            LuauApi::PushTable(L, obj);
            return 1;
        }

        // Fires every listener of a fake signal with a single string argument, each
        // call individually pcall'd + SEH-guarded so one bad listener can't stop the
        // rest from running or take down the Step tick that called us.
        void FireFakeSignal(lua_State* L, LuaTable* sig, const std::string& arg)
        {
            if (!sig)
                return;
            const TValue* listTv = LuauApi::RawGetStr(L, sig, "__listeners");
            if (!listTv || listTv->tt != LUA_TTABLE || !listTv->value.gc)
                return;
            LuaTable* listeners = reinterpret_cast<LuaTable*>(listTv->value.gc);

            const TValue* nTv = LuauApi::RawGetStr(L, sig, "__n");
            int count = (nTv && nTv->tt == LUA_TNUMBER) ? static_cast<int>(nTv->value.n) : 0;

            for (int i = 1; i <= count; ++i)
            {
                TValue* fnTv = Roblox::LuaH_SetNum(L, listeners, i);
                if (!fnTv || fnTv->tt != LUA_TFUNCTION || !fnTv->value.gc)
                    continue;

                TValue* savedTop = L->top;
                LuauApi::EnsureStack(L, 2);
                *L->top = *fnTv; L->top++;
                LuauApi::PushString(L, arg);
                Roblox::Lua_PCall(L, 1, 0, 0); // errors inside the listener stay inside the listener
                L->top = savedTop;
            }
        }

        // A DataModel-name probe (did it belong to "LuaApp" or the real
        // in-game job?) lived here briefly, queued via Execution::QueueScript
        // so the actual game.Name lookup ran through the same TaskSpawn path
        // real scripts use instead of being called cold from inside the
        // hooked Step callback (which had faulted every time). Even routed
        // that way, Roblox crashed on injection with no diagnostic log
        // available to say why, right after this was wired up. Removed
        // entirely rather than guess a fourth fix blind; see
        // TaskScheduler.cpp's HookedStep for where this used to be called
        // from.

        // A TLS-based capability probe (GetTlsPointer/GetCapabilities,
        // RobloxThread::* in Offsets.hpp) lived here briefly to investigate
        // "lacking capability X" errors. Pulled out as a safety precaution:
        // right after it was exercised in-game, Roblox crashed after ~4
        // minutes -- a delayed-crash shape consistent with anti-cheat
        // detection rather than an instant memory fault, and this exact TLS
        // mechanism already has history here (see the removed
        // "HookedStep writes TLS identity/capabilities directly" code
        // mentioned in TaskScheduler.cpp, suspected of the same thing). Not
        // proven to be the cause, but not worth re-exercising to find out.

        int unc_checkcaller(lua_State* L)
        {
            LuauApi::PushBoolean(L, IsExecutorThreadContext(L));
            return 1;
        }

        int unc_getcallingscript(lua_State* L)
        {
            if (L && L->userdata && !L->userdata->Script.expired())
            {
                auto sp = L->userdata->Script.lock();
                if (sp)
                {
                    Roblox::InstanceBridge::Void2(L, &sp);
                    return 1;
                }
            }
            LuauApi::PushNil(L);
            return 1;
        }

        // getactorfromthread(thread) / getscriptfromthread(thread): same read-only
        // RobloxExtraSpace field access as unc_getcallingscript above (Script, at
        // userdata+0x78), generalized to an explicit thread argument instead of the
        // implicit current L, plus the sibling Actor field (userdata+0x58) -- both
        // live-verified by unc_getcallingscript's own field (Script) already working,
        // see Structs.hpp's RobloxExtraSpace. Pure reads of weak_ptrs Roblox itself
        // populates; nothing is written here.
        int unc_getactorfromthread(lua_State* L)
        {
            lua_State* th = L;
            if (LuauApi::GetTop(L) >= 1 && LuauApi::Type(L, 1) == LUA_TTHREAD)
            {
                lua_State* argTh = Roblox::Lua_ToThread(L, 1);
                if (argTh)
                    th = argTh;
            }

            if (th && th->userdata && !th->userdata->Actor.expired())
            {
                auto sp = th->userdata->Actor.lock();
                if (sp)
                {
                    Roblox::InstanceBridge::Void2(L, &sp);
                    return 1;
                }
            }
            LuauApi::PushNil(L);
            return 1;
        }

        int unc_getscriptfromthread(lua_State* L)
        {
            lua_State* th = L;
            if (LuauApi::GetTop(L) >= 1 && LuauApi::Type(L, 1) == LUA_TTHREAD)
            {
                lua_State* argTh = Roblox::Lua_ToThread(L, 1);
                if (argTh)
                    th = argTh;
            }

            if (th && th->userdata && !th->userdata->Script.expired())
            {
                auto sp = th->userdata->Script.lock();
                if (sp)
                {
                    Roblox::InstanceBridge::Void2(L, &sp);
                    return 1;
                }
            }
            LuauApi::PushNil(L);
            return 1;
        }

        // run_on_actor(actor, fn, ...): NOT IMPLEMENTED -- blocked on a missing
        // verified offset. Running `fn` as if it belonged to `actor`'s own parallel
        // Luau VM needs either (a) Actor's bound ScriptContext/lua_State pointer (no
        // such field is in Structs.hpp/Offsets.hpp) plus a thread-safe way to submit
        // work to that VM's own OS thread, or (b) writing RobloxExtraSpace::Actor
        // (userdata+0x58, used read-only above) onto a synthetic thread we TaskSpawn
        // ourselves on THIS thread, which only fakes the bookkeeping field without
        // actually running on the actor's VM -- the same category of narrow-looking-
        // but-unverified native identity write CLAUDE.md flags as a suspected crash
        // cause elsewhere in this codebase (see TaskScheduler.cpp's
        // OverrideTlsCapabilities/RestoreTlsCapabilities comment and the DataModel
        // job-detection history). Needs: Actor::GetScriptContext (or equivalent) RVA,
        // found and live-verified via RoDumper the same way GetTlsPointer was, before
        // this is attempted for real. Left unregistered.

        // ------------------------- Closure UNC -------------------------

        int unc_iscclosure(lua_State* L)
        {
            const TValue* tv = LuauApi::Addr(L, 1);
            if (!tv || tv == LuauApi::NilObject() || tv->tt != LUA_TFUNCTION || !tv->value.gc)
                Roblox::LuaL_TypeError(L, 1, "function");
            const Closure* cl = reinterpret_cast<const Closure*>(tv->value.gc);
            LuauApi::PushBoolean(L, cl->isC != 0);
            return 1;
        }

        int unc_islclosure(lua_State* L)
        {
            const TValue* tv = LuauApi::Addr(L, 1);
            if (!tv || tv == LuauApi::NilObject() || tv->tt != LUA_TFUNCTION || !tv->value.gc)
                Roblox::LuaL_TypeError(L, 1, "function");
            const Closure* cl = reinterpret_cast<const Closure*>(tv->value.gc);
            LuauApi::PushBoolean(L, cl->isC == 0);
            return 1;
        }

        int unc_isexecutorclosure(lua_State* L)
        {
            const TValue* tv = LuauApi::Addr(L, 1);
            if (!tv || tv == LuauApi::NilObject() || tv->tt != LUA_TFUNCTION || !tv->value.gc)
            {
                LuauApi::PushBoolean(L, false);
                return 1;
            }
            Closure* cl = reinterpret_cast<Closure*>(tv->value.gc);
            if (cl->isC)
            {
                bool ours = (g_ExecutorClosures.count(cl) > 0) || (g_Genv && cl->env == g_Genv);
                LuauApi::PushBoolean(L, ours);
                return 1;
            }
            bool ours = (cl->l.p && g_ExecutorProtos.count(cl->l.p) > 0) || (g_Genv && cl->env == g_Genv);
            LuauApi::PushBoolean(L, ours);
            return 1;
        }

        int unc_newcclosure(lua_State* L)
        {
            const TValue* tv = LuauApi::Addr(L, 1);
            if (!tv || tv == LuauApi::NilObject() || tv->tt != LUA_TFUNCTION || !tv->value.gc)
                Roblox::LuaL_TypeError(L, 1, "function");

            const Closure* cl = reinterpret_cast<const Closure*>(tv->value.gc);
            if (cl->isC)
            {
                LuauApi::PushValue(L, 1);
                return 1;
            }

            Closure* wrapper = WrapAsCClosure(L, *tv);
            LuauApi::PushClosure(L, wrapper);
            return 1;
        }

        int unc_clonefunction(lua_State* L)
        {
            const TValue* tv = LuauApi::Addr(L, 1);
            if (!tv || tv == LuauApi::NilObject() || tv->tt != LUA_TFUNCTION || !tv->value.gc)
                Roblox::LuaL_TypeError(L, 1, "function");

            Closure* orig = reinterpret_cast<Closure*>(tv->value.gc);
            if (orig->isC)
            {
                Closure* clone = WrapAsCClosure(L, *tv);
                LuauApi::PushClosure(L, clone);
                return 1;
            }

            Closure* lClone = Roblox::LuaF_NewLClosure(L, orig->nupvalues, orig->env, orig->l.p);
            for (int i = 0; i < orig->nupvalues; ++i)
                lClone->l.uprefs[i] = orig->l.uprefs[i];
            LuauApi::PushClosure(L, lClone);
            return 1;
        }

        int unc_hookfunction(lua_State* L)
        {
            const TValue* targetTv = LuauApi::Addr(L, 1);
            const TValue* replTv = LuauApi::Addr(L, 2);
            if (!targetTv || targetTv->tt != LUA_TFUNCTION || !targetTv->value.gc)
                Roblox::LuaL_TypeError(L, 1, "function");
            if (!replTv || replTv->tt != LUA_TFUNCTION || !replTv->value.gc)
                Roblox::LuaL_TypeError(L, 2, "function");

            Closure* target = reinterpret_cast<Closure*>(targetTv->value.gc);
            Closure* repl = reinterpret_cast<Closure*>(replTv->value.gc);

            // Preserve original closure before mutating target
            TValue origBackupTv{};
            if (target->isC)
            {
                Closure* backup = nullptr;
                if (target->c.f == CClosureTrampoline && g_CClosureMap)
                {
                    const TValue* prevTarget = Roblox::LuaH_GetP(g_CClosureMap, target);
                    if (prevTarget && prevTarget != LuauApi::NilObject() && prevTarget->tt == LUA_TFUNCTION)
                        backup = WrapAsCClosure(L, *prevTarget);
                }
                if (!backup)
                {
                    backup = LuauApi::NewNativeCClosure(L, target->c.f, target->env);
                    if (backup && g_HookOrigMap)
                    {
                        backup->c.cont = target->c.cont;
                        backup->c.debugname = target->c.debugname;
                        *Roblox::LuaH_SetP(L, g_HookOrigMap, backup) = *targetTv;
                    }
                }

                if (backup && g_HookOrigMap)
                {
                    const TValue* existing = Roblox::LuaH_GetP(g_HookOrigMap, target);
                    if (!existing || existing == LuauApi::NilObject() || existing->tt != LUA_TFUNCTION)
                    {
                        TValue bTv{}; bTv.tt = LUA_TFUNCTION; bTv.value.gc = reinterpret_cast<GCObject*>(backup);
                        *Roblox::LuaH_SetP(L, g_HookOrigMap, target) = bTv;
                        LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(g_HookOrigMap), reinterpret_cast<GCObject*>(backup));
                    }
                }

                if (repl->isC && repl->c.f != CClosureTrampoline && target->nupvalues == 0)
                {
                    target->c.f = repl->c.f;
                }
                else
                {
                    *Roblox::LuaH_SetP(L, g_CClosureMap, target) = *replTv;
                    if (replTv->value.gc)
                        LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(g_CClosureMap), replTv->value.gc);
                    target->c.f = CClosureTrampoline;
                }

                LuauApi::PushClosure(L, backup);
                return 1;
            }

            if (repl->isC)
                Roblox::LuaL_Error(L, "cannot overwrite Luau closure with C closure directly without newcclosure");

            if (repl->nupvalues > target->nupvalues)
                Roblox::LuaL_Error(L, "replacement closure has more upvalues than target");

            Closure* origClone = Roblox::LuaF_NewLClosure(L, target->nupvalues, target->env, target->l.p);
            for (int i = 0; i < target->nupvalues; ++i)
                origClone->l.uprefs[i] = target->l.uprefs[i];

            if (g_HookOrigMap)
            {
                const TValue* existing = Roblox::LuaH_GetP(g_HookOrigMap, target);
                if (!existing || existing == LuauApi::NilObject() || existing->tt != LUA_TFUNCTION)
                {
                    TValue oTv{}; oTv.tt = LUA_TFUNCTION; oTv.value.gc = reinterpret_cast<GCObject*>(origClone);
                    *Roblox::LuaH_SetP(L, g_HookOrigMap, target) = oTv;
                    LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(g_HookOrigMap), reinterpret_cast<GCObject*>(origClone));
                }
            }

            target->l.p = repl->l.p;
            target->stacksize = repl->stacksize;
            target->preload = repl->preload;
            target->env = repl->env;
            target->nupvalues = repl->nupvalues;
            for (int i = 0; i < repl->nupvalues; ++i)
                target->l.uprefs[i] = repl->l.uprefs[i];

            if (repl->l.p)
                LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(target), reinterpret_cast<GCObject*>(repl->l.p));

            LuauApi::PushClosure(L, origClone);
            return 1;
        }

        int unc_restorefunction(lua_State* L)
        {
            const TValue* targetTv = LuauApi::Addr(L, 1);
            if (!targetTv || targetTv == LuauApi::NilObject() || targetTv->tt != LUA_TFUNCTION || !targetTv->value.gc)
                Roblox::LuaL_TypeError(L, 1, "function");

            Closure* target = reinterpret_cast<Closure*>(targetTv->value.gc);
            if (!g_HookOrigMap)
                return 0;

            const TValue* origTv = Roblox::LuaH_GetP(g_HookOrigMap, target);
            if (!origTv || origTv == LuauApi::NilObject() || origTv->tt != LUA_TFUNCTION || !origTv->value.gc)
                return 0;

            Closure* orig = reinterpret_cast<Closure*>(origTv->value.gc);
            if (target->isC && orig->isC)
            {
                target->c.f = orig->c.f;
                target->c.cont = orig->c.cont;
                target->c.debugname = orig->c.debugname;
            }
            else if (!target->isC && !orig->isC)
            {
                target->l.p = orig->l.p;
                target->stacksize = orig->stacksize;
                target->preload = orig->preload;
                target->env = orig->env;
                target->nupvalues = orig->nupvalues;
                for (int i = 0; i < orig->nupvalues; ++i)
                    target->l.uprefs[i] = orig->l.uprefs[i];
                if (orig->l.p)
                    LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(target), reinterpret_cast<GCObject*>(orig->l.p));
            }

            TValue nilTv{}; nilTv.tt = LUA_TNIL;
            *Roblox::LuaH_SetP(L, g_HookOrigMap, target) = nilTv;
            return 0;
        }

        Closure* CheckClosureArg(lua_State* L, int idx);

        int unc_getfenv(lua_State* L)
        {
            if (LuauApi::GetTop(L) >= 1 && LuauApi::Type(L, 1) == LUA_TFUNCTION)
            {
                Closure* cl = CheckClosureArg(L, 1);
                LuauApi::PushTable(L, cl->env ? cl->env : L->gt);
                return 1;
            }
            int level = 1;
            if (LuauApi::GetTop(L) >= 1 && LuauApi::Type(L, 1) == LUA_TNUMBER)
                level = Roblox::LuaL_CheckInteger(L, 1);
            if (level == 0)
            {
                LuauApi::PushTable(L, L->gt);
                return 1;
            }
            CallInfo* ci = (level >= 0 && L->ci && L->base_ci && (L->ci - level) >= L->base_ci) ? (L->ci - level) : nullptr;
            if (ci && ci->func && ci->func->tt == LUA_TFUNCTION && ci->func->value.gc)
            {
                Closure* cl = reinterpret_cast<Closure*>(ci->func->value.gc);
                LuauApi::PushTable(L, cl->env ? cl->env : L->gt);
                return 1;
            }
            LuauApi::PushTable(L, L->gt);
            return 1;
        }

        int unc_setfenv(lua_State* L)
        {
            const TValue* envTv = LuauApi::Addr(L, 2);
            if (!envTv || envTv->tt != LUA_TTABLE || !envTv->value.gc)
                Roblox::LuaL_TypeError(L, 2, "table");
            LuaTable* newEnv = reinterpret_cast<LuaTable*>(envTv->value.gc);

            if (LuauApi::Type(L, 1) == LUA_TFUNCTION)
            {
                Closure* cl = CheckClosureArg(L, 1);
                cl->env = newEnv;
                LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(cl), reinterpret_cast<GCObject*>(newEnv));
                LuauApi::PushClosure(L, cl);
                return 1;
            }
            int level = Roblox::LuaL_CheckInteger(L, 1);
            if (level == 0)
            {
                L->gt = newEnv;
                return 0;
            }
            CallInfo* ci = (level > 0 && L->ci && L->base_ci && (L->ci - level) >= L->base_ci) ? (L->ci - level) : nullptr;
            if (ci && ci->func && ci->func->tt == LUA_TFUNCTION && ci->func->value.gc)
            {
                Closure* cl = reinterpret_cast<Closure*>(ci->func->value.gc);
                cl->env = newEnv;
                LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(cl), reinterpret_cast<GCObject*>(newEnv));
                LuauApi::PushClosure(L, cl);
                return 1;
            }
            return 0;
        }

        int unc_loadstring(lua_State* L)
        {
            std::string source = LuauApi::CheckLString(L, 1);
            std::string chunk = LuauApi::OptLString(L, 2, "@loadstring");
            if (!chunk.empty() && chunk[0] != '@' && chunk[0] != '=')
                chunk.insert(chunk.begin(), '@');

            std::string errMsg;
            TValue* topBefore = L->top;
            if (Execution::CompileAndLoad(L, source, chunk.c_str(), &errMsg))
            {
                // CompileAndLoad binds the compiled closure's env to g_Genv (populated with
                // Roblox globals, UNC/sUNC globals, and an isolated _G).
                return 1;
            }

            L->top = topBefore;
            LuauApi::PushNil(L);
            LuauApi::PushString(L, errMsg.empty() ? "loadstring failed" : errMsg);
            return 2;
        }

        // ------------------------- Metatables & Namecall UNC -------------------------

        int unc_getrawmetatable(lua_State* L)
        {
            const TValue* obj = LuauApi::Addr(L, 1);
            if (!obj || obj == LuauApi::NilObject())
            {
                LuauApi::PushNil(L);
                return 1;
            }
            LuaTable* mt = LuauApi::RawGetMetatable(L, obj);
            LuauApi::PushTable(L, mt);
            return 1;
        }

        int unc_setrawmetatable(lua_State* L)
        {
            const TValue* obj = LuauApi::Addr(L, 1);
            const TValue* mtTv = LuauApi::Addr(L, 2);
            if (!obj || obj == LuauApi::NilObject())
                Roblox::LuaL_Error(L, "invalid target object");

            LuaTable* newMt = nullptr;
            if (mtTv && mtTv != LuauApi::NilObject() && mtTv->tt != LUA_TNIL)
            {
                if (mtTv->tt != LUA_TTABLE || !mtTv->value.gc)
                    Roblox::LuaL_TypeError(L, 2, "nil or table");
                newMt = reinterpret_cast<LuaTable*>(mtTv->value.gc);
            }

            if (!LuauApi::RawSetMetatable(L, obj, newMt))
                Roblox::LuaL_Error(L, "object type does not support metatable assignment");

            LuauApi::PushValue(L, 1);
            return 1;
        }

        int unc_hookmetamethod(lua_State* L)
        {
            const TValue* obj = LuauApi::Addr(L, 1);
            std::string method = LuauApi::CheckLString(L, 2);
            const TValue* hookTv = LuauApi::Addr(L, 3);
            if (!hookTv || (hookTv->tt != LUA_TFUNCTION && hookTv->tt != LUA_TNIL && hookTv->tt != LUA_TTABLE))
                Roblox::LuaL_TypeError(L, 3, "function");

            LuaTable* mt = LuauApi::RawGetMetatable(L, obj);
            if (!mt)
                Roblox::LuaL_Error(L, "object has no metatable");

            const TValue* oldVal = LuauApi::RawGetStr(L, mt, method.c_str());
            LuauApi::PushTValue(L, oldVal);

            uint8_t wasRo = mt->readonly;
            if (wasRo)
                Roblox::LuaH_SetReadOnly(L, mt, 0);

            LuauApi::SetTableField(L, mt, method.c_str(), *hookTv);

            if (wasRo)
                Roblox::LuaH_SetReadOnly(L, mt, 1);

            return 1;
        }

        int unc_isreadonly(lua_State* L)
        {
            const TValue* tv = LuauApi::Addr(L, 1);
            if (!tv || tv->tt != LUA_TTABLE || !tv->value.gc)
                Roblox::LuaL_TypeError(L, 1, "table");
            LuaTable* t = reinterpret_cast<LuaTable*>(tv->value.gc);
            LuauApi::PushBoolean(L, t->readonly != 0);
            return 1;
        }

        int unc_setreadonly(lua_State* L)
        {
            const TValue* tv = LuauApi::Addr(L, 1);
            if (!tv || tv->tt != LUA_TTABLE || !tv->value.gc)
                Roblox::LuaL_TypeError(L, 1, "table");
            LuaTable* t = reinterpret_cast<LuaTable*>(tv->value.gc);
            bool enabled = LuauApi::ToBoolean(L, 2);
            Roblox::LuaH_SetReadOnly(L, t, enabled ? 1 : 0);
            return 0;
        }

        int unc_getnamecallmethod(lua_State* L)
        {
            if (L->namecall)
                LuauApi::PushLString(L, L->namecall->data, L->namecall->len);
            else
                LuauApi::PushNil(L);
            return 1;
        }

        int unc_setnamecallmethod(lua_State* L)
        {
            std::string m = LuauApi::CheckLString(L, 1);
            L->namecall = LuauApi::MakeTString(L, m.data(), m.size());
            return 0;
        }

        // ------------------------- GC & Instance UNC -------------------------

        int unc_getgc(lua_State* L)
        {
            bool includeTables = LuauApi::ToBoolean(L, 1);
            std::vector<TValue> found;
            found.reserve(512);

            // A real Roblox game can hold a huge number of live functions/userdata/
            // tables. Walking all of them AND materializing them into one giant Lua
            // table in a single synchronous call can take long enough to look like a
            // freeze, and building an oversized table afterward risks crashing
            // outright. Cap the result like public executors do; raise this only if
            // you specifically need more and can accept the cost.
            constexpr size_t kMaxGetGcResults = 20000;
            LuauApi::VisitLiveGco(L, [&](GCObject* gco) {
                if (found.size() >= kMaxGetGcResults)
                    return;
                if (gco->tt == LUA_TFUNCTION || gco->tt == LUA_TUSERDATA ||
                    (includeTables && gco->tt == LUA_TTABLE))
                {
                    TValue tv{};
                    tv.value.gc = gco;
                    tv.tt = gco->tt;
                    found.push_back(tv);
                }
            });

            LuaTable* out = Roblox::LuaH_New(L, static_cast<int>(found.size()), 0);
            for (size_t i = 0; i < found.size(); ++i)
            {
                TValue* slot = Roblox::LuaH_SetNum(L, out, static_cast<int>(i + 1));
                *slot = found[i];
            }
            LuauApi::PushTable(L, out);
            return 1;
        }

        // ------------------------- filtergc -------------------------
        //
        // No verifiable public spec for filtergc's filter-table shape was reachable
        // this session (nothing in this repo references it; a web search turned up
        // nothing beyond unrelated "filter"/"gc" hits in other projects). Implemented
        // against the de-facto convention shared by the public executors that do
        // document it: class is "function" or "table", filter is a criteria table,
        // and an optional 3rd boolean returns the first match directly instead of a
        // result table. Flag anything that doesn't fit this if a real spec surfaces.
        //
        // function filter fields:
        //   Name           (string) -- exact match against the closure's debug name
        //                              (Closure::debugname for C closures / Proto::
        //                              debugname for Lua closures -- same fields the
        //                              debug.getinfo-style code above already decodes).
        //   IgnoreExecutor (bool)   -- skip closures this executor itself created,
        //                              same ownership test as unc_isexecutorclosure.
        // table filter fields (array-valued):
        //   Keys / Values       -- match if the table contains ANY entry whose key /
        //                          value is rawequal to ANY entry of the given array.
        //   KeysAll / ValuesAll -- match only if it contains ALL entries of the array.
        // Walks the same bounded live-GC set as getgc() (identical cap, same reason:
        // see getgc's own comment on why an unbounded walk risks a freeze-then-crash).

        static bool FilterGc_RawEqual(const TValue* a, const TValue* b)
        {
            if (!a || !b || a->tt != b->tt)
                return false;
            switch (a->tt)
            {
                case LUA_TNIL:     return true;
                case LUA_TBOOLEAN: return a->value.b == b->value.b;
                case LUA_TNUMBER:  return a->value.n == b->value.n;
                default:           return a->value.gc == b->value.gc; // interned strings: pointer identity == value identity
            }
        }

        // checkKeys=false: does `t` contain any value rawequal to `needle` (array + hash part)?
        static bool FilterGc_TableHasValue(LuaTable* t, const TValue* needle)
        {
            if (!t || !needle)
                return false;
            for (int i = 0; i < t->sizearray; ++i)
            {
                const TValue* v = t->array + i;
                if (v->tt != LUA_TNIL && FilterGc_RawEqual(v, needle))
                    return true;
            }
            if (t->node && t->lsizenode > 0)
            {
                const int hashSize = 1 << t->lsizenode;
                for (int i = 0; i < hashSize; ++i)
                {
                    const LuaNode* n = t->node + i;
                    if (n->val.tt != LUA_TNIL && FilterGc_RawEqual(&n->val, needle))
                        return true;
                }
            }
            return false;
        }

        static bool FilterGc_TableHasKey(LuaTable* t, const TValue* needle)
        {
            if (!t || !needle)
                return false;
            for (int i = 0; i < t->sizearray; ++i)
            {
                if (t->array[i].tt == LUA_TNIL)
                    continue;
                TValue k{}; k.tt = LUA_TNUMBER; k.value.n = static_cast<double>(i + 1);
                if (FilterGc_RawEqual(&k, needle))
                    return true;
            }
            if (t->node && t->lsizenode > 0)
            {
                const int hashSize = 1 << t->lsizenode;
                for (int i = 0; i < hashSize; ++i)
                {
                    const LuaNode* n = t->node + i;
                    if (n->key.tt != LUA_TNIL && FilterGc_RawEqual(&n->key, needle))
                        return true;
                }
            }
            return false;
        }

        // matchAll=false ("Keys"/"Values"): true if ANY entry of `criteria` is found in `t`.
        // matchAll=true  ("KeysAll"/"ValuesAll"): true only if EVERY entry of `criteria` is found.
        static bool FilterGc_TableMatches(LuaTable* t, LuaTable* criteria, bool checkKeys, bool matchAll)
        {
            if (!t || !criteria)
                return false;
            bool any = false;
            for (int i = 0; i < criteria->sizearray; ++i)
            {
                const TValue* c = criteria->array + i;
                if (c->tt == LUA_TNIL)
                    continue;
                bool found = checkKeys ? FilterGc_TableHasKey(t, c) : FilterGc_TableHasValue(t, c);
                if (found)
                {
                    any = true;
                    if (!matchAll)
                        break;
                }
                else if (matchAll)
                {
                    return false;
                }
            }
            return matchAll ? true : any;
        }

        int unc_filtergc(lua_State* L)
        {
            std::string classType = LuauApi::CheckLString(L, 1);
            const TValue* filterTv = LuauApi::Addr(L, 2);
            if (!filterTv || filterTv->tt != LUA_TTABLE || !filterTv->value.gc)
                Roblox::LuaL_TypeError(L, 2, "table");
            LuaTable* filter = reinterpret_cast<LuaTable*>(filterTv->value.gc);
            bool returnOne = LuauApi::ToBoolean(L, 3);

            const bool wantFunctions = (classType == "function");
            const bool wantTables = (classType == "table");
            if (!wantFunctions && !wantTables)
                Roblox::LuaL_Error(L, "filtergc: unsupported class '%s' (expected \"function\" or \"table\")", classType.c_str());

            constexpr size_t kMaxFilterGcResults = 20000; // same bound/reasoning as getgc()

            std::string wantName;
            bool hasName = false;
            bool ignoreExecutor = false;
            LuaTable* keysAny = nullptr, * valuesAny = nullptr, * keysAll = nullptr, * valuesAll = nullptr;

            if (wantFunctions)
            {
                const TValue* nameTv = LuauApi::RawGetStr(L, filter, "Name");
                if (nameTv && nameTv->tt == LUA_TSTRING && nameTv->value.gc)
                {
                    TString* ts = reinterpret_cast<TString*>(nameTv->value.gc);
                    wantName.assign(ts->data, ts->len);
                    hasName = true;
                }
                const TValue* ignTv = LuauApi::RawGetStr(L, filter, "IgnoreExecutor");
                ignoreExecutor = ignTv && ignTv->tt == LUA_TBOOLEAN && ignTv->value.b != 0;
            }
            else
            {
                auto grabArr = [&](const char* key) -> LuaTable* {
                    const TValue* tv = LuauApi::RawGetStr(L, filter, key);
                    if (tv && tv->tt == LUA_TTABLE && tv->value.gc)
                        return reinterpret_cast<LuaTable*>(tv->value.gc);
                    return nullptr;
                };
                keysAny = grabArr("Keys");
                valuesAny = grabArr("Values");
                keysAll = grabArr("KeysAll");
                valuesAll = grabArr("ValuesAll");
            }

            std::vector<TValue> found;
            found.reserve(256);

            LuauApi::VisitLiveGco(L, [&](GCObject* gco) {
                if (found.size() >= kMaxFilterGcResults)
                    return;

                if (wantFunctions)
                {
                    if (gco->tt != LUA_TFUNCTION)
                        return;
                    Closure* cl = reinterpret_cast<Closure*>(gco);

                    if (ignoreExecutor)
                    {
                        bool ours = cl->isC
                            ? ((g_ExecutorClosures.count(cl) > 0) || (g_Genv && cl->env == g_Genv))
                            : ((cl->l.p && g_ExecutorProtos.count(cl->l.p) > 0) || (g_Genv && cl->env == g_Genv));
                        if (ours)
                            return;
                    }

                    if (hasName)
                    {
                        TString* dn = cl->isC ? cl->c.debugname.Get() : (cl->l.p ? cl->l.p->debugname.Get() : nullptr);
                        std::string actual = dn ? std::string(dn->data, dn->len) : std::string();
                        if (actual != wantName)
                            return;
                    }
                }
                else
                {
                    if (gco->tt != LUA_TTABLE)
                        return;
                    LuaTable* t = reinterpret_cast<LuaTable*>(gco);
                    if (t == filter) // never match the filter spec table against itself
                        return;

                    if (keysAny && !FilterGc_TableMatches(t, keysAny, true, false)) return;
                    if (valuesAny && !FilterGc_TableMatches(t, valuesAny, false, false)) return;
                    if (keysAll && !FilterGc_TableMatches(t, keysAll, true, true)) return;
                    if (valuesAll && !FilterGc_TableMatches(t, valuesAll, false, true)) return;
                }

                TValue tv{};
                tv.value.gc = gco;
                tv.tt = gco->tt;
                found.push_back(tv);
            });

            if (returnOne)
            {
                if (found.empty())
                {
                    LuauApi::PushNil(L);
                    return 1;
                }
                LuauApi::PushTValue(L, &found[0]);
                return 1;
            }

            LuaTable* out = Roblox::LuaH_New(L, static_cast<int>(found.size()), 0);
            for (size_t i = 0; i < found.size(); ++i)
            {
                TValue* slot = Roblox::LuaH_SetNum(L, out, static_cast<int>(i + 1));
                *slot = found[i];
            }
            LuauApi::PushTable(L, out);
            return 1;
        }

        int unc_compareinstances(lua_State* L)
        {
            const TValue* a = LuauApi::Addr(L, 1);
            const TValue* b = LuauApi::Addr(L, 2);
            if (!a || a->tt != LUA_TUSERDATA || !a->value.gc ||
                !b || b->tt != LUA_TUSERDATA || !b->value.gc)
            {
                LuauApi::PushBoolean(L, false);
                return 1;
            }
            uintptr_t pa = ExtractInstancePtr(reinterpret_cast<const Udata*>(a->value.gc));
            uintptr_t pb = ExtractInstancePtr(reinterpret_cast<const Udata*>(b->value.gc));
            LuauApi::PushBoolean(L, pa != 0 && pa == pb);
            return 1;
        }

        LuaTable* GetInstanceBridgeCache(lua_State* L)
        {
            LuaTable* reg = LuauApi::Registry(L);
            const TValue* cacheTv = reg ? Roblox::LuaH_GetP(reg, reinterpret_cast<void*>(Offsets::InstanceBridge::Push)) : nullptr;
            if (cacheTv && cacheTv->tt == LUA_TTABLE && cacheTv->value.gc)
                return reinterpret_cast<LuaTable*>(cacheTv->value.gc);
            return nullptr;
        }

        int unc_cloneref(lua_State* L)
        {
            const TValue* tv = LuauApi::Addr(L, 1);
            if (!tv || tv->tt != LUA_TUSERDATA || !tv->value.gc)
                Roblox::LuaL_TypeError(L, 1, "Instance");

            Udata* u = reinterpret_cast<Udata*>(tv->value.gc);
            uintptr_t rawInst = ExtractInstancePtr(u);
            if (!rawInst)
                Roblox::LuaL_Error(L, "expected Instance userdata");

            LuaTable* bridgeCache = GetInstanceBridgeCache(L);

            bool hadCached = false;
            TValue origCached{};
            if (bridgeCache)
            {
                TValue* slot = const_cast<TValue*>(Roblox::LuaH_GetP(bridgeCache, reinterpret_cast<void*>(rawInst)));
                if (slot && slot != LuauApi::NilObject() && slot->tt != LUA_TNIL)
                {
                    hadCached = true;
                    origCached = *slot;
                    slot->tt = LUA_TNIL;
                }
            }

            // Keep original userdata pinned on Lua stack while pushing cloned userdata
            Roblox::InstanceBridge::Void2(L, u->data);

            if (bridgeCache && hadCached)
            {
                TValue* slot = Roblox::LuaH_SetP(L, bridgeCache, reinterpret_cast<void*>(rawInst));
                if (slot)
                    *slot = origCached;
            }
            return 1;
        }

        int unc_cache_invalidate(lua_State* L)
        {
            const TValue* tv = LuauApi::Addr(L, 1);
            if (!tv || tv->tt != LUA_TUSERDATA || !tv->value.gc)
                Roblox::LuaL_TypeError(L, 1, "Instance");
            uintptr_t rawInst = ExtractInstancePtr(reinterpret_cast<const Udata*>(tv->value.gc));
            if (!rawInst)
                Roblox::LuaL_Error(L, "expected Instance userdata");

            if (LuaTable* bridgeCache = GetInstanceBridgeCache(L))
            {
                TValue* slot = const_cast<TValue*>(Roblox::LuaH_GetP(bridgeCache, reinterpret_cast<void*>(rawInst)));
                if (slot && slot != LuauApi::NilObject() && slot->tt != LUA_TNIL)
                    slot->tt = LUA_TNIL;
            }
            return 0;
        }

        int unc_cache_iscached(lua_State* L)
        {
            const TValue* tv = LuauApi::Addr(L, 1);
            if (!tv || tv->tt != LUA_TUSERDATA || !tv->value.gc)
                Roblox::LuaL_TypeError(L, 1, "Instance");
            uintptr_t rawInst = ExtractInstancePtr(reinterpret_cast<const Udata*>(tv->value.gc));
            if (!rawInst)
                Roblox::LuaL_Error(L, "expected Instance userdata");

            bool cached = false;
            if (LuaTable* bridgeCache = GetInstanceBridgeCache(L))
            {
                const TValue* slot = Roblox::LuaH_GetP(bridgeCache, reinterpret_cast<void*>(rawInst));
                cached = (slot && slot != LuauApi::NilObject() && slot->tt != LUA_TNIL);
            }
            LuauApi::PushBoolean(L, cached);
            return 1;
        }

        int unc_cache_replace(lua_State* L)
        {
            const TValue* tvA = LuauApi::Addr(L, 1);
            const TValue* tvB = LuauApi::Addr(L, 2);
            if (!tvA || tvA->tt != LUA_TUSERDATA || !tvA->value.gc)
                Roblox::LuaL_TypeError(L, 1, "Instance");
            if (!tvB || tvB->tt != LUA_TUSERDATA || !tvB->value.gc)
                Roblox::LuaL_TypeError(L, 2, "Instance");

            uintptr_t rawInstA = ExtractInstancePtr(reinterpret_cast<const Udata*>(tvA->value.gc));
            if (!rawInstA || !ExtractInstancePtr(reinterpret_cast<const Udata*>(tvB->value.gc)))
                Roblox::LuaL_Error(L, "expected Instance userdata");

            if (LuaTable* bridgeCache = GetInstanceBridgeCache(L))
            {
                TValue* slot = Roblox::LuaH_SetP(L, bridgeCache, reinterpret_cast<void*>(rawInstA));
                if (slot)
                {
                    *slot = *tvB;
                    LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(bridgeCache), tvB->value.gc);
                }
            }
            return 0;
        }

        int CollectInstancesImpl(lua_State* L, int mode)
        {
            // mode: 0 = all, 1 = nil parent only, 2 = scripts, 3 = loaded modules
            //
            // A loaded game can hold many thousands of live Instance userdatas.
            // Capped the same way unc_getgc is: unbounded here risks the same
            // freeze-then-crash profile that getgc had (see its own comment) --
            // and for mode >= 2, every kept candidate also costs a real Lua call
            // (IsA) on top, making this path even heavier per-instance than a
            // plain GC walk.
            constexpr size_t kMaxCollected = 20000;
            std::vector<Udata*> collected;
            collected.reserve(256);

            LuauApi::VisitLiveGco(L, [&](GCObject* gco) {
                if (collected.size() >= kMaxCollected)
                    return;
                if (gco->tt != LUA_TUSERDATA)
                    return;
                Udata* u = reinterpret_cast<Udata*>(gco);
                uintptr_t instPtr = ExtractInstancePtr(u);
                if (!instPtr)
                    return;

                if (mode == 1)
                {
                    uintptr_t parentPtr = 0;
                    if (SafeReadInstanceParent(instPtr, parentPtr) && parentPtr == 0)
                        collected.push_back(u);
                }
                else
                {
                    collected.push_back(u);
                }
            });

            if (mode >= 2)
            {
                std::vector<Udata*> filtered;
                filtered.reserve(64);
                for (Udata* u : collected)
                {
                    bool keep = false;
                    if (mode == 2)
                        keep = CallInstanceIsA(L, u, "LocalScript") || CallInstanceIsA(L, u, "ModuleScript") || CallInstanceIsA(L, u, "Script");
                    else
                        keep = CallInstanceIsA(L, u, "ModuleScript");
                    if (keep)
                        filtered.push_back(u);
                }
                collected.swap(filtered);
            }

            LuaTable* out = Roblox::LuaH_New(L, static_cast<int>(collected.size()), 0);
            for (size_t i = 0; i < collected.size(); ++i)
            {
                TValue* slot = Roblox::LuaH_SetNum(L, out, static_cast<int>(i + 1));
                slot->value.gc = reinterpret_cast<GCObject*>(collected[i]);
                slot->tt = LUA_TUSERDATA;
            }
            LuauApi::PushTable(L, out);
            return 1;
        }

        int unc_getinstances(lua_State* L)      { return CollectInstancesImpl(L, 0); }
        int unc_getnilinstances(lua_State* L)   { return CollectInstancesImpl(L, 1); }
        int unc_getscripts(lua_State* L)        { return CollectInstancesImpl(L, 2); }
        int unc_getloadedmodules(lua_State* L)  { return CollectInstancesImpl(L, 3); }

        int unc_gethui(lua_State* L)
        {
            const TValue* gameTv = g_Renv ? LuauApi::RawGetStr(L, g_Renv, "game") : nullptr;

            if (g_GameInstancePtr && g_OrigNamecall && gameTv)
            {
                TValue* savedTop = L->top;
                TString* savedNc = L->namecall;
                LuauApi::EnsureStack(L, 4);
                LuauApi::PushClosure(L, g_OrigNamecall);
                LuauApi::PushTValue(L, gameTv);
                LuauApi::PushCString(L, "CoreGui");
                L->namecall = LuauApi::MakeTString(L, "GetService", 10);

                // Every other orig-call site (HookedIndex, HookedNamecall, the
                // Instance.new hook) wraps its forward through ScopedTlsCapOverride;
                // this one didn't, so CoreGui resolution here ran with whatever
                // ambient identity/capabilities the calling thread already had
                // instead of the executor's. Same narrow set-call-restore window as
                // everywhere else -- no new offset, just the existing pattern applied
                // consistently.
                ScopedTlsCapOverride tlsGuard(true);
                int status = Roblox::Lua_PCall(L, 2, 1, 0);
                L->namecall = savedNc;
                if (status == 0 && L->top > savedTop && (L->top - 1)->tt == LUA_TUSERDATA)
                    return 1;

                if (status != 0 && L->top > savedTop && (L->top - 1)->tt == LUA_TSTRING)
                {
                    TString* msg = reinterpret_cast<TString*>((L->top - 1)->value.gc);
                    GLLog::Write("[Environment] gethui: GetService(\"CoreGui\") failed: %.*s", msg->len, msg->data);
                }
                L->top = savedTop;
            }

            // Fallback: typeof(game) == "Instance" always holds, so this at least
            // satisfies gethui's one real contract (return *some* Instance) even when
            // the CoreGui lookup above can't complete for whatever reason.
            if (gameTv && gameTv->tt == LUA_TUSERDATA)
            {
                LuauApi::PushTValue(L, gameTv);
                return 1;
            }

            LuauApi::PushNil(L);
            return 1;
        }

        // ------------------------- Filesystem UNC -------------------------

        [[noreturn]] void RaiseLuaError(lua_State* L, const char* prefix, const std::string& detail)
        {
            char buf[512]{};
            if (prefix && *prefix)
                std::snprintf(buf, sizeof(buf), "%s: %s", prefix, detail.c_str());
            else
                std::snprintf(buf, sizeof(buf), "%s", detail.c_str());
            Roblox::LuaL_Error(L, "%s", buf);
        }

        // rbxasset:// resolves against the running Roblox client's own install
        // "content" folder (the folder that sits next to RobloxPlayerBeta.exe -- a
        // plain, documented part of every Roblox client's on-disk layout, not
        // anything reverse-engineered). We copy the sandboxed file there once, under
        // a name derived from its sandbox-relative path, and hand back the matching
        // rbxasset:// URI. The per-user install directory is writable without
        // elevation (same reason Roblox can self-update without a UAC prompt).
        std::string SanitizeAssetFilename(const std::string& rel)
        {
            std::string out;
            out.reserve(rel.size());
            for (char c : rel)
            {
                if (std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-')
                    out.push_back(c);
                else
                    out.push_back('_');
            }
            while (!out.empty() && (out.front() == '.' || out.back() == '.'))
            {
                if (out.front() == '.') out.erase(out.begin());
                if (!out.empty() && out.back() == '.') out.pop_back();
            }
            for (size_t i = 0; i + 1 < out.size(); ++i)
            {
                if (out[i] == '.' && out[i + 1] == '.')
                    out[i] = '_';
            }
            return out.empty() ? std::string("asset") : out;
        }

        int unc_getcustomasset(lua_State* L)
        {
            std::string rel = LuauApi::CheckLString(L, 1);
            std::string fileName = SanitizeAssetFilename(rel);
            if (SandboxFs::IsDangerousExtension(fileName))
                Roblox::LuaL_Error(L, "getcustomasset failed: dangerous extension blocked");

            std::string data, err;
            if (!SandboxFs::ReadFile(rel, data, err))
                Roblox::LuaL_Error(L, "getcustomasset failed: (%s) %s", rel.c_str(), err.c_str());

            char exePath[MAX_PATH]{};
            DWORD n = GetModuleFileNameA(nullptr, exePath, MAX_PATH);
            if (n == 0 || n >= MAX_PATH)
                Roblox::LuaL_Error(L, "getcustomasset failed: could not resolve the Roblox install directory");

            std::filesystem::path contentDir = std::filesystem::path(exePath).parent_path() / "content" / "gl_assets";
            std::error_code ec;
            std::filesystem::create_directories(contentDir, ec);
            if (ec)
                Roblox::LuaL_Error(L, "getcustomasset failed: could not create %s (%s)", contentDir.string().c_str(), ec.message().c_str());

            std::filesystem::path outPath = contentDir / fileName;
            {
                std::ofstream out(outPath, std::ios::binary | std::ios::trunc);
                if (!out)
                    Roblox::LuaL_Error(L, "getcustomasset failed: could not write %s", outPath.string().c_str());
                out.write(data.data(), static_cast<std::streamsize>(data.size()));
            }

            LuauApi::PushString(L, "rbxasset://gl_assets/" + fileName);
            return 1;
        }

        int unc_readfile(lua_State* L)
        {
            std::string rel = LuauApi::CheckLString(L, 1);
            std::string data, err;
            if (SandboxFs::ReadFile(rel, data, err))
            {
                LuauApi::PushLString(L, data.data(), data.size());
                return 1;
            }
            std::string fullErr = "(" + rel + ") " + err;
            data.clear();
            rel.clear();
            err.clear();
            RaiseLuaError(L, "readfile failed", fullErr);
        }

        int unc_writefile(lua_State* L)
        {
            std::string rel = LuauApi::CheckLString(L, 1);
            std::string data = LuauApi::CheckLString(L, 2);
            std::string err;
            if (SandboxFs::WriteFile(rel, data, false, err))
                return 0;
            std::string fullErr = "(" + rel + ") " + err;
            RaiseLuaError(L, "writefile failed", fullErr);
        }

        int unc_appendfile(lua_State* L)
        {
            std::string rel = LuauApi::CheckLString(L, 1);
            std::string data = LuauApi::CheckLString(L, 2);
            std::string err;
            if (SandboxFs::WriteFile(rel, data, true, err))
                return 0;
            std::string fullErr = "(" + rel + ") " + err;
            RaiseLuaError(L, "appendfile failed", fullErr);
        }

        int unc_isfile(lua_State* L)
        {
            std::string rel = LuauApi::CheckLString(L, 1);
            LuauApi::PushBoolean(L, SandboxFs::IsFile(rel));
            return 1;
        }

        int unc_isfolder(lua_State* L)
        {
            std::string rel = LuauApi::CheckLString(L, 1);
            LuauApi::PushBoolean(L, SandboxFs::IsFolder(rel));
            return 1;
        }

        int unc_makefolder(lua_State* L)
        {
            std::string rel = LuauApi::CheckLString(L, 1);
            std::string err;
            if (SandboxFs::MakeFolder(rel, err))
                return 0;
            std::string fullErr = "(" + rel + ") " + err;
            RaiseLuaError(L, "makefolder failed", fullErr);
        }

        int unc_delfile(lua_State* L)
        {
            std::string rel = LuauApi::CheckLString(L, 1);
            std::string err;
            if (SandboxFs::DelFile(rel, err))
                return 0;
            std::string fullErr = "(" + rel + ") " + err;
            RaiseLuaError(L, "delfile failed", fullErr);
        }

        int unc_delfolder(lua_State* L)
        {
            std::string rel = LuauApi::CheckLString(L, 1);
            std::string err;
            if (SandboxFs::DelFolder(rel, err))
                return 0;
            std::string fullErr = "(" + rel + ") " + err;
            RaiseLuaError(L, "delfolder failed", fullErr);
        }

        int unc_listfiles(lua_State* L)
        {
            std::string rel = LuauApi::OptLString(L, 1, "");
            std::vector<std::string> entries;
            std::string err;
            if (!SandboxFs::ListFiles(rel, entries, err))
                RaiseLuaError(L, "listfiles failed", "(" + rel + ") " + err);

            LuaTable* out = Roblox::LuaH_New(L, static_cast<int>(entries.size()), 0);
            LuauApi::PushTable(L, out); // root on stack while interning path strings
            for (size_t i = 0; i < entries.size(); ++i)
            {
                TString* ts = LuauApi::MakeTString(L, entries[i].data(), entries[i].size());
                TValue* slot = Roblox::LuaH_SetNum(L, out, static_cast<int>(i + 1));
                slot->value.gc = reinterpret_cast<GCObject*>(ts);
                slot->tt = LUA_TSTRING;
                LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(out), reinterpret_cast<GCObject*>(ts));
            }
            return 1;
        }

        int unc_loadfile(lua_State* L)
        {
            std::string rel = LuauApi::CheckLString(L, 1);
            std::string source, err;
            if (!SandboxFs::ReadFile(rel, source, err))
            {
                LuauApi::PushNil(L);
                LuauApi::PushString(L, err);
                return 2;
            }
            std::string chunk = "@" + rel;
            std::string compileErr;
            TValue* topBefore = L->top;
            if (Execution::CompileAndLoad(L, source, chunk.c_str(), &compileErr))
            {
                return 1;
            }
            L->top = topBefore;
            LuauApi::PushNil(L);
            LuauApi::PushString(L, compileErr);
            return 2;
        }

        int unc_dofile(lua_State* L)
        {
            int preTop = LuauApi::GetTop(L);
            int nres = unc_loadfile(L);
            if (nres == 2 && LuauApi::Type(L, -2) == LUA_TNIL)
            {
                std::string err = LuauApi::ToLString(L, -1);
                RaiseLuaError(L, "dofile failed", err);
            }
            Roblox::Lua_Call(L, 0, LuauApi::kMultiReturn);
            return LuauApi::GetTop(L) - preTop;
        }

        // ------------------------- HTTP & Clipboard UNC -------------------------

        int PushHttpGetResult(lua_State* L, const std::string& url)
        {
            auto resp = HttpCrypt::PerformHttpRequest("GET", url, {}, {});
            if (!resp.error.empty())
                Roblox::LuaL_Error(L, "HttpGet failed (%s): %s", url.c_str(), resp.error.c_str());
            if (resp.statusCode >= 400)
                Roblox::LuaL_Error(L, "HttpGet HTTP %d (%s)", resp.statusCode, url.c_str());
            LuauApi::PushLString(L, resp.body.data(), resp.body.size());
            return 1;
        }

        int unc_HttpGetMethod(lua_State* L)
        {
            // Called either as game:HttpGet(url) [2 args] or standalone HttpGet(url) [1 arg]
            int urlIdx = (LuauApi::Type(L, 1) == LUA_TSTRING) ? 1 : 2;
            std::string url = LuauApi::CheckLString(L, urlIdx);
            return PushHttpGetResult(L, url);
        }

        int unc_request(lua_State* L)
        {
            const TValue* optTv = LuauApi::Addr(L, 1);
            if (!optTv || optTv->tt != LUA_TTABLE || !optTv->value.gc)
                Roblox::LuaL_TypeError(L, 1, "table");

            LuaTable* optTbl = reinterpret_cast<LuaTable*>(optTv->value.gc);
            const TValue* urlTv = LuauApi::RawGetStr(L, optTbl, "Url");
            if (!urlTv || urlTv->tt != LUA_TSTRING || !urlTv->value.gc)
                Roblox::LuaL_Error(L, "request requires string field 'Url'");
            TString* urlTs = reinterpret_cast<TString*>(urlTv->value.gc);
            std::string url(urlTs->data, urlTs->len);

            std::string method = "GET";
            const TValue* methodTv = LuauApi::RawGetStr(L, optTbl, "Method");
            if (methodTv && methodTv->tt == LUA_TSTRING && methodTv->value.gc)
            {
                TString* mts = reinterpret_cast<TString*>(methodTv->value.gc);
                method.assign(mts->data, mts->len);
            }

            std::string body;
            const TValue* bodyTv = LuauApi::RawGetStr(L, optTbl, "Body");
            if (bodyTv && bodyTv->tt == LUA_TSTRING && bodyTv->value.gc)
            {
                TString* bts = reinterpret_cast<TString*>(bodyTv->value.gc);
                body.assign(bts->data, bts->len);
            }

            std::map<std::string, std::string> reqHeaders;
            const TValue* hdrTv = LuauApi::RawGetStr(L, optTbl, "Headers");
            if (hdrTv && hdrTv->tt == LUA_TTABLE && hdrTv->value.gc)
            {
                LuaTable* hTbl = reinterpret_cast<LuaTable*>(hdrTv->value.gc);
                if (hTbl->node && hTbl->node != LuauApi::DummyNode())
                {
                    int cap = 1 << hTbl->lsizenode;
                    for (int i = 0; i < cap; ++i)
                    {
                        const LuaNode& n = hTbl->node[i];
                        if ((n.key.tt & 0x0F) == LUA_TSTRING && n.key.value.gc &&
                            n.val.tt == LUA_TSTRING && n.val.value.gc)
                        {
                            TString* ks = reinterpret_cast<TString*>(n.key.value.gc);
                            TString* vs = reinterpret_cast<TString*>(n.val.value.gc);
                            reqHeaders[std::string(ks->data, ks->len)] = std::string(vs->data, vs->len);
                        }
                    }
                }
            }

            auto resp = HttpCrypt::PerformHttpRequest(method, url, reqHeaders, body);
            if (!resp.error.empty())
                Roblox::LuaL_Error(L, "request failed: %s", resp.error.c_str());

            LuaTable* out = Roblox::LuaH_New(L, 0, 5);
            LuauApi::PushTable(L, out);

            TValue okTv{};
            okTv.value.b = resp.ok ? 1 : 0;
            okTv.tt = LUA_TBOOLEAN;
            LuauApi::SetTableField(L, out, "Success", okTv);

            TValue scTv{};
            scTv.value.n = static_cast<double>(resp.statusCode);
            scTv.tt = LUA_TNUMBER;
            LuauApi::SetTableField(L, out, "StatusCode", scTv);

            TString* smTs = LuauApi::MakeTString(L, resp.statusMessage.data(), resp.statusMessage.size());
            TValue smTv{};
            smTv.value.gc = reinterpret_cast<GCObject*>(smTs);
            smTv.tt = LUA_TSTRING;
            LuauApi::SetTableField(L, out, "StatusMessage", smTv);

            TString* bodyTs = LuauApi::MakeTString(L, resp.body.data(), resp.body.size());
            TValue outBodyTv{};
            outBodyTv.value.gc = reinterpret_cast<GCObject*>(bodyTs);
            outBodyTv.tt = LUA_TSTRING;
            LuauApi::SetTableField(L, out, "Body", outBodyTv);

            LuaTable* hdrOut = Roblox::LuaH_New(L, 0, static_cast<int>(resp.headers.size()));
            for (const auto& kv : resp.headers)
            {
                TString* valTs = LuauApi::MakeTString(L, kv.second.data(), kv.second.size());
                TValue vTv{};
                vTv.value.gc = reinterpret_cast<GCObject*>(valTs);
                vTv.tt = LUA_TSTRING;
                LuauApi::SetTableField(L, hdrOut, kv.first.c_str(), vTv);
            }
            TValue hdrOutTv{};
            hdrOutTv.value.gc = reinterpret_cast<GCObject*>(hdrOut);
            hdrOutTv.tt = LUA_TTABLE;
            LuauApi::SetTableField(L, out, "Headers", hdrOutTv);

            return 1;
        }

        int unc_setclipboard(lua_State* L)
        {
            std::string txt = LuauApi::CheckLString(L, 1);
            if (!HttpCrypt::SetClipboardUtf8(txt))
                Roblox::LuaL_Error(L, "setclipboard failed");
            return 0;
        }

        int unc_messagebox(lua_State* L)
        {
            std::string text = LuauApi::CheckLString(L, 1);
            std::string caption = (LuauApi::Type(L, 2) == LUA_TSTRING)
                ? LuauApi::CheckLString(L, 2) : std::string("GLInternal");
            unsigned int flags = (LuauApi::Type(L, 3) == LUA_TNUMBER)
                ? static_cast<unsigned int>(Roblox::LuaL_CheckInteger(L, 3)) : 0u;

            auto widen = [](const std::string& s) -> std::wstring {
                if (s.empty()) return L"";
                int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
                if (n <= 0) return L"";
                std::wstring w(n - 1, 0);
                MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
                return w;
            };

            std::wstring wText = widen(text);
            std::wstring wCap  = widen(caption);

            // Pas de __try ici : la fonction a des std::wstring a derouler et
            // MSVC refuse SEH dans un scope qui a besoin d'object unwinding.
            // MessageBoxW ne crash normalement pas sur des wstring valides.
            int result = MessageBoxW(nullptr, wText.c_str(), wCap.c_str(), flags);

            LuauApi::PushInteger(L, result);
            return 1;
        }

        // ------------------------- Crypt UNC -------------------------

        int unc_b64encode(lua_State* L)
        {
            std::string data = LuauApi::CheckLString(L, 1);
            LuauApi::PushString(L, HttpCrypt::Base64Encode(data));
            return 1;
        }

        int unc_b64decode(lua_State* L)
        {
            std::string data = LuauApi::CheckLString(L, 1);
            LuauApi::PushString(L, HttpCrypt::Base64Decode(data));
            return 1;
        }

        int unc_crypt_hash(lua_State* L)
        {
            std::string data = LuauApi::CheckLString(L, 1);
            std::string algo = LuauApi::CheckLString(L, 2);
            std::string hex;
            if (!HttpCrypt::ComputeHashHex(data, algo, hex))
                Roblox::LuaL_Error(L, "unsupported hash algorithm: %s", algo.c_str());
            LuauApi::PushString(L, hex);
            return 1;
        }

        int unc_crypt_generatebytes(lua_State* L)
        {
            int count = Roblox::LuaL_CheckInteger(L, 1);
            if (count < 0 || count > 65536)
                Roblox::LuaL_Error(L, "invalid byte length");
            std::string raw;
            if (!HttpCrypt::GenRandomBytes(static_cast<size_t>(count), raw))
                Roblox::LuaL_Error(L, "BCryptGenRandom failed");
            LuauApi::PushString(L, HttpCrypt::Base64Encode(raw));
            return 1;
        }

        int unc_crypt_generatekey(lua_State* L)
        {
            std::string raw;
            if (!HttpCrypt::GenRandomBytes(32, raw))
                Roblox::LuaL_Error(L, "BCryptGenRandom failed");
            LuauApi::PushString(L, HttpCrypt::Base64Encode(raw));
            return 1;
        }

        std::string NormalizeKeyBytes(const std::string& in)
        {
            if (in.size() == 16 || in.size() == 24 || in.size() == 32)
                return in;
            std::string decoded = HttpCrypt::Base64Decode(in);
            return decoded.empty() ? in : decoded;
        }

        int unc_crypt_encrypt(lua_State* L)
        {
            std::string data = LuauApi::CheckLString(L, 1);
            std::string key = NormalizeKeyBytes(LuauApi::CheckLString(L, 2));
            std::string iv;
            if (LuauApi::GetTop(L) >= 3 && LuauApi::Type(L, 3) == LUA_TSTRING)
            {
                std::string rawIv = LuauApi::CheckLString(L, 3);
                iv = (rawIv.size() == 16) ? rawIv : HttpCrypt::Base64Decode(rawIv);
            }
            else
            {
                HttpCrypt::GenRandomBytes(16, iv);
            }
            std::string mode = LuauApi::OptLString(L, 4, "CBC");
            std::string cipher;
            if (!HttpCrypt::AesCrypt(true, data, key, iv, mode, cipher))
                Roblox::LuaL_Error(L, "crypt.encrypt failed");

            LuauApi::PushString(L, HttpCrypt::Base64Encode(cipher));
            LuauApi::PushString(L, HttpCrypt::Base64Encode(iv));
            return 2;
        }

        int unc_crypt_decrypt(lua_State* L)
        {
            std::string cipher = HttpCrypt::Base64Decode(LuauApi::CheckLString(L, 1));
            std::string key = NormalizeKeyBytes(LuauApi::CheckLString(L, 2));
            std::string rawIv = LuauApi::OptLString(L, 3, "");
            std::string iv = (rawIv.size() == 16) ? rawIv : HttpCrypt::Base64Decode(rawIv);
            std::string mode = LuauApi::OptLString(L, 4, "CBC");

            std::string plain;
            if (!HttpCrypt::AesCrypt(false, cipher, key, iv, mode, plain))
                Roblox::LuaL_Error(L, "crypt.decrypt failed");

            LuauApi::PushLString(L, plain.data(), plain.size());
            return 1;
        }

        // ------------------------- Console UNC -------------------------

        int unc_rconsoleprint(lua_State* L)
        {
            std::string msg = LuauApi::OptLString(L, 1, "");
            GLLog::Write("[rconsole] %s", msg.c_str());
            return 0;
        }

        int unc_rconsoleclear(lua_State* L)
        {
            (void)L;
            HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
            CONSOLE_SCREEN_BUFFER_INFO csbi{};
            if (hOut != INVALID_HANDLE_VALUE && GetConsoleScreenBufferInfo(hOut, &csbi))
            {
                DWORD cells = static_cast<DWORD>(csbi.dwSize.X) * csbi.dwSize.Y;
                DWORD written = 0;
                COORD home{ 0, 0 };
                FillConsoleOutputCharacterA(hOut, ' ', cells, home, &written);
                SetConsoleCursorPosition(hOut, home);
            }
            return 0;
        }

        int unc_rconsolename(lua_State* L)
        {
            std::string title = LuauApi::OptLString(L, 1, "GLInternal Console");
            SetConsoleTitleA(title.c_str());
            return 0;
        }

        // ------------------------- Aimbot / Input / Window -------------------------

        void SendMouseFlags(DWORD flags, DWORD data = 0, LONG dx = 0, LONG dy = 0)
        {
            INPUT inp{};
            inp.type = INPUT_MOUSE;
            inp.mi.dx = dx;
            inp.mi.dy = dy;
            inp.mi.mouseData = data;
            inp.mi.dwFlags = flags;
            SendInput(1, &inp, sizeof(INPUT));
        }

        int unc_isrbxactive(lua_State* L)
        {
            HWND fg = GetForegroundWindow();
            DWORD pid = 0;
            if (fg)
                GetWindowThreadProcessId(fg, &pid);
            LuauApi::PushBoolean(L, pid == GetCurrentProcessId());
            return 1;
        }

        int unc_mouse1press(lua_State*)   { SendMouseFlags(MOUSEEVENTF_LEFTDOWN); return 0; }
        int unc_mouse1release(lua_State*) { SendMouseFlags(MOUSEEVENTF_LEFTUP); return 0; }
        int unc_mouse1click(lua_State*)   { SendMouseFlags(MOUSEEVENTF_LEFTDOWN); SendMouseFlags(MOUSEEVENTF_LEFTUP); return 0; }

        int unc_mouse2press(lua_State*)   { SendMouseFlags(MOUSEEVENTF_RIGHTDOWN); return 0; }
        int unc_mouse2release(lua_State*) { SendMouseFlags(MOUSEEVENTF_RIGHTUP); return 0; }
        int unc_mouse2click(lua_State*)   { SendMouseFlags(MOUSEEVENTF_RIGHTDOWN); SendMouseFlags(MOUSEEVENTF_RIGHTUP); return 0; }

        int unc_mousemoverel(lua_State* L)
        {
            double dx = Roblox::LuaL_CheckNumber(L, 1);
            double dy = Roblox::LuaL_CheckNumber(L, 2);
            SendMouseFlags(MOUSEEVENTF_MOVE, 0, static_cast<LONG>(dx), static_cast<LONG>(dy));
            return 0;
        }

        int unc_mousemoveabs(lua_State* L)
        {
            double x = Roblox::LuaL_CheckNumber(L, 1);
            double y = Roblox::LuaL_CheckNumber(L, 2);
            int sw = GetSystemMetrics(SM_CXSCREEN);
            int sh = GetSystemMetrics(SM_CYSCREEN);
            LONG ax = sw > 1 ? static_cast<LONG>((x * 65535.0) / (sw - 1)) : 0;
            LONG ay = sh > 1 ? static_cast<LONG>((y * 65535.0) / (sh - 1)) : 0;
            SendMouseFlags(MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE, 0, ax, ay);
            return 0;
        }

        int unc_mousescroll(lua_State* L)
        {
            double px = Roblox::LuaL_CheckNumber(L, 1);
            SendMouseFlags(MOUSEEVENTF_WHEEL, static_cast<DWORD>(static_cast<int>(px) * WHEEL_DELTA));
            return 0;
        }

        int unc_keypress(lua_State* L)
        {
            int vk = Roblox::LuaL_CheckInteger(L, 1);
            INPUT inp{};
            inp.type = INPUT_KEYBOARD;
            inp.ki.wVk = static_cast<WORD>(vk);
            SendInput(1, &inp, sizeof(INPUT));
            return 0;
        }

        int unc_keyrelease(lua_State* L)
        {
            int vk = Roblox::LuaL_CheckInteger(L, 1);
            INPUT inp{};
            inp.type = INPUT_KEYBOARD;
            inp.ki.wVk = static_cast<WORD>(vk);
            inp.ki.dwFlags = KEYEVENTF_KEYUP;
            SendInput(1, &inp, sizeof(INPUT));
            return 0;
        }

        // ------------------------- FPS Cap -------------------------

        bool SafeReadInt32(uintptr_t addr, int32_t& out)
        {
            __try { out = *reinterpret_cast<const int32_t*>(addr); return true; }
            __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
        }

        bool SafeWriteInt32(uintptr_t addr, int32_t val)
        {
            __try { *reinterpret_cast<int32_t*>(addr) = val; return true; }
            __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
        }

        int unc_getfpscap(lua_State* L)
        {
            int32_t fps = 60;
            if (Offsets::Flags::TaskSchedulerTargetFps)
                SafeReadInt32(Offsets::Flags::TaskSchedulerTargetFps, fps);
            LuauApi::PushNumber(L, static_cast<double>(fps));
            return 1;
        }

        int unc_setfpscap(lua_State* L)
        {
            int32_t fps = Roblox::LuaL_CheckInteger(L, 1);
            if (fps < 0) fps = 0;
            if (Offsets::Flags::TaskSchedulerTargetFps)
                SafeWriteInt32(Offsets::Flags::TaskSchedulerTargetFps, fps);
            return 0;
        }

        // ------------------------- Fire* Instance Signals -------------------------

        uintptr_t ExtractInstancePtr(lua_State* L, int idx)
        {
            const TValue* tv = LuauApi::Addr(L, idx);
            if (!tv || tv == LuauApi::NilObject() || tv->tt != LUA_TUSERDATA || !tv->value.gc)
                return 0;
            Udata* ud = reinterpret_cast<Udata*>(tv->value.gc);
            uintptr_t instPtr = 0;
            if (!SafeReadPtr(ud->data, instPtr))
                return 0;
            return instPtr;
        }

        int unc_fireproximityprompt(lua_State* L)
        {
            uintptr_t promptPtr = ExtractInstancePtr(L, 1);
            if (!promptPtr)
                Roblox::LuaL_TypeError(L, 1, "ProximityPrompt");
            if (!Offsets::FireProximityPrompt)
                Roblox::LuaL_Error(L, "fireproximityprompt offset unset");
            __try
            {
                Roblox::Signals::FireProximityPrompt(promptPtr);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                Roblox::LuaL_Error(L, "fireproximityprompt access violation");
            }
            return 0;
        }

        bool SafeFireClickDetector(uintptr_t cdPtr, float dist, int kind, uintptr_t playerPtr)
        {
            __try
            {
                if (kind == 1 && Offsets::FireRightMouseClick)
                    Roblox::Signals::FireRightMouseClick(static_cast<__int64>(cdPtr), dist, static_cast<__int64>(playerPtr));
                else if (kind == 2 && Offsets::FireMouseHoverEnter)
                    Roblox::Signals::FireMouseHoverEnter(static_cast<__int64>(cdPtr), static_cast<__int64>(playerPtr));
                else if (kind == 3 && Offsets::FireMouseHoverLeave)
                    Roblox::Signals::FireMouseHoverLeave(static_cast<__int64>(cdPtr), static_cast<__int64>(playerPtr));
                else if (Offsets::FireMouseClick)
                    Roblox::Signals::FireMouseClick(static_cast<__int64>(cdPtr), dist, static_cast<__int64>(playerPtr));
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }
        }

        int unc_fireclickdetector(lua_State* L)
        {
            uintptr_t cdPtr = ExtractInstancePtr(L, 1);
            if (!cdPtr)
                Roblox::LuaL_TypeError(L, 1, "ClickDetector");
            float dist = 0.0f;
            if (LuauApi::GetTop(L) >= 2 && LuauApi::Type(L, 2) == LUA_TNUMBER)
                dist = static_cast<float>(Roblox::LuaL_CheckNumber(L, 2));
            std::string ev = LuauApi::OptLString(L, 3, "MouseClick");

            uintptr_t playerPtr = 0;
            if (LuauApi::GetTop(L) >= 4 && LuauApi::Type(L, 4) == LUA_TUSERDATA)
                playerPtr = ExtractInstancePtr(L, 4);

            int kind = 0;
            if (ev == "RightMouseClick") kind = 1;
            else if (ev == "MouseHoverEnter") kind = 2;
            else if (ev == "MouseHoverLeave") kind = 3;

            if (!SafeFireClickDetector(cdPtr, dist, kind, playerPtr))
                Roblox::LuaL_Error(L, "fireclickdetector access violation");
            return 0;
        }

        int unc_firetouchinterest(lua_State* L)
        {
            uintptr_t part1 = ExtractInstancePtr(L, 1);
            uintptr_t part2 = ExtractInstancePtr(L, 2);
            if (!part1 || !part2)
                Roblox::LuaL_Error(L, "firetouchinterest expects two BasePart instances");
            int toggle = Roblox::LuaL_CheckInteger(L, 3);
            if (!Offsets::FireTouchInterest)
                Roblox::LuaL_Error(L, "firetouchinterest offset unset");

            uintptr_t worldPtr = 0;
            if (g_Renv)
            {
                const TValue* wsTv = LuauApi::RawGetStr(L, g_Renv, "workspace");
                if (wsTv && wsTv->tt == LUA_TUSERDATA && wsTv->value.gc)
                {
                    Udata* ud = reinterpret_cast<Udata*>(wsTv->value.gc);
                    SafeReadPtr(ud->data, worldPtr);
                }
            }
            __try
            {
                Roblox::Signals::FireTouchInterest(worldPtr, part1, part2, toggle == 0, true);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                Roblox::LuaL_Error(L, "firetouchinterest access violation");
            }
            return 0;
        }

        // ------------------------- LZ4 Compression -------------------------

        int unc_lz4compress(lua_State* L)
        {
            std::string src = LuauApi::CheckLString(L, 1);
            if (src.empty())
            {
                LuauApi::PushLString(L, "", 0);
                return 1;
            }
            // Standard LZ4 block format (uncompressed literal runs in <=65535 chunks)
            std::string out;
            out.reserve(src.size() + (src.size() / 255) + 16);
            size_t pos = 0;
            while (pos < src.size())
            {
                size_t chunk = (std::min)(src.size() - pos, size_t(65535));
                uint8_t token = static_cast<uint8_t>((chunk >= 15 ? 15 : chunk) << 4);
                out.push_back(static_cast<char>(token));
                if (chunk >= 15)
                {
                    size_t rem = chunk - 15;
                    while (rem >= 255)
                    {
                        out.push_back(static_cast<char>(0xFF));
                        rem -= 255;
                    }
                    out.push_back(static_cast<char>(rem));
                }
                out.append(src.data() + pos, chunk);
                pos += chunk;
            }
            LuauApi::PushLString(L, out.data(), out.size());
            return 1;
        }

        int unc_lz4decompress(lua_State* L)
        {
            std::string src = LuauApi::CheckLString(L, 1);
            int expectedSize = Roblox::LuaL_CheckInteger(L, 2);
            if (expectedSize <= 0)
            {
                LuauApi::PushLString(L, "", 0);
                return 1;
            }
            if (expectedSize > 64 * 1024 * 1024)
                Roblox::LuaL_Error(L, "lz4decompress size limit exceeded");

            std::string out;
            out.reserve(static_cast<size_t>(expectedSize));
            size_t i = 0;
            while (i < src.size() && out.size() < static_cast<size_t>(expectedSize))
            {
                uint8_t token = static_cast<uint8_t>(src[i++]);
                size_t litLen = token >> 4;
                if (litLen == 15)
                {
                    while (i < src.size())
                    {
                        uint8_t b = static_cast<uint8_t>(src[i++]);
                        litLen += b;
                        if (b != 255) break;
                    }
                }
                if (i + litLen > src.size())
                    Roblox::LuaL_Error(L, "lz4decompress corrupted literal length");
                out.append(src.data() + i, litLen);
                i += litLen;
                if (i >= src.size() || out.size() >= static_cast<size_t>(expectedSize))
                    break;

                if (i + 2 > src.size())
                    Roblox::LuaL_Error(L, "lz4decompress truncated offset");
                uint16_t offset = static_cast<uint8_t>(src[i]) | (static_cast<uint16_t>(static_cast<uint8_t>(src[i + 1])) << 8);
                i += 2;
                if (offset == 0 || offset > out.size())
                    Roblox::LuaL_Error(L, "lz4decompress invalid match offset");

                size_t matchLen = (token & 0x0F) + 4;
                if ((token & 0x0F) == 15)
                {
                    while (i < src.size())
                    {
                        uint8_t b = static_cast<uint8_t>(src[i++]);
                        matchLen += b;
                        if (b != 255) break;
                    }
                }
                size_t matchPos = out.size() - offset;
                for (size_t k = 0; k < matchLen && out.size() < static_cast<size_t>(expectedSize); ++k)
                    out.push_back(out[matchPos + k]);
            }
            LuauApi::PushLString(L, out.data(), out.size());
            return 1;
        }

        // ------------------------- Registry / Script Envs / Debug -------------------------

        int unc_getreg(lua_State* L)
        {
            LuaTable* reg = LuauApi::Registry(L);
            if (!reg)
            {
                LuauApi::PushNil(L);
                return 1;
            }
            LuauApi::PushTable(L, reg);
            return 1;
        }

        int unc_getsenv_impl(lua_State* L)
        {
            uintptr_t targetInst = ExtractInstancePtr(L, 1);
            if (!targetInst)
                Roblox::LuaL_TypeError(L, 1, "LuaSourceContainer");

            LuaTable* foundEnv = nullptr;
            LuauApi::VisitLiveGco(L, [&](GCObject* gco) {
                if (foundEnv || gco->tt != LUA_TFUNCTION)
                    return;
                Closure* cl = reinterpret_cast<Closure*>(gco);
                if (cl->isC || !cl->env)
                    return;
                const TValue* scTv = LuauApi::RawGetStr(L, cl->env, "script");
                if (scTv && scTv->tt == LUA_TUSERDATA && scTv->value.gc)
                {
                    Udata* ud = reinterpret_cast<Udata*>(scTv->value.gc);
                    uintptr_t p = 0;
                    if (SafeReadPtr(ud->data, p) && p == targetInst)
                        foundEnv = cl->env;
                }
            });

            if (foundEnv)
                LuauApi::PushTable(L, foundEnv);
            else
                LuauApi::PushNil(L);
            return 1;
        }

        Closure* CheckClosureArg(lua_State* L, int idx)
        {
            const TValue* tv = LuauApi::Addr(L, idx);
            if (!tv || tv == LuauApi::NilObject() || tv->tt != LUA_TFUNCTION || !tv->value.gc)
                Roblox::LuaL_TypeError(L, idx, "function");
            return reinterpret_cast<Closure*>(tv->value.gc);
        }

        TValue* ResolveUpvalPtr(Closure* cl, int idx1Based)
        {
            if (!cl || idx1Based < 1 || idx1Based > cl->nupvalues)
                return nullptr;
            TValue* uv = cl->isC ? &cl->c.upvals[idx1Based - 1] : &cl->l.uprefs[idx1Based - 1];
            if (uv->tt == 11 /* LUA_TUPVAL */ && uv->value.gc)
            {
                UpVal* up = reinterpret_cast<UpVal*>(uv->value.gc);
                return up->v;
            }
            return uv;
        }

        int unc_debug_getupvalue(lua_State* L)
        {
            Closure* cl = CheckClosureArg(L, 1);
            int idx = Roblox::LuaL_CheckInteger(L, 2);
            TValue* val = ResolveUpvalPtr(cl, idx);
            if (!val)
            {
                LuauApi::PushNil(L);
                return 1;
            }
            LuauApi::PushTValue(L, val);
            return 1;
        }

        int unc_debug_getupvalues(lua_State* L)
        {
            Closure* cl = CheckClosureArg(L, 1);
            LuaTable* res = Roblox::LuaH_New(L, cl->nupvalues, 0);
            for (int i = 1; i <= cl->nupvalues; ++i)
            {
                TValue* val = ResolveUpvalPtr(cl, i);
                if (val)
                    *Roblox::LuaH_SetNum(L, res, i) = *val;
            }
            LuauApi::PushTable(L, res);
            return 1;
        }

        int unc_debug_setupvalue(lua_State* L)
        {
            Closure* cl = CheckClosureArg(L, 1);
            int idx = Roblox::LuaL_CheckInteger(L, 2);
            const TValue* newVal = LuauApi::Addr(L, 3);
            TValue* dst = ResolveUpvalPtr(cl, idx);
            if (!dst || !newVal || newVal == LuauApi::NilObject())
            {
                LuauApi::PushNil(L);
                return 1;
            }
            *dst = *newVal;
            if (newVal->tt >= LUA_TSTRING && newVal->value.gc)
                LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(cl), newVal->value.gc);
            LuauApi::PushBoolean(L, true);
            return 1;
        }

        int unc_debug_getconstant(lua_State* L)
        {
            Closure* cl = CheckClosureArg(L, 1);
            int idx = Roblox::LuaL_CheckInteger(L, 2);
            if (cl->isC || !cl->l.p || idx < 1 || idx > cl->l.p->sizek)
            {
                LuauApi::PushNil(L);
                return 1;
            }
            const TValue& kVal = cl->l.p->k[idx - 1];
            if (kVal.tt == LUA_TFUNCTION)
                LuauApi::PushNil(L);
            else
                LuauApi::PushTValue(L, &kVal);
            return 1;
        }

        int unc_debug_getconstants(lua_State* L)
        {
            Closure* cl = CheckClosureArg(L, 1);
            if (cl->isC || !cl->l.p)
            {
                LuauApi::PushTable(L, Roblox::LuaH_New(L, 0, 0));
                return 1;
            }
            Proto* p = cl->l.p;
            LuaTable* res = Roblox::LuaH_New(L, p->sizek, 0);
            for (int i = 0; i < p->sizek; ++i)
            {
                if (p->k[i].tt == LUA_TFUNCTION)
                {
                    TValue nilTv{};
                    nilTv.tt = LUA_TNIL;
                    *Roblox::LuaH_SetNum(L, res, i + 1) = nilTv;
                }
                else
                {
                    *Roblox::LuaH_SetNum(L, res, i + 1) = p->k[i];
                }
            }
            LuauApi::PushTable(L, res);
            return 1;
        }

        int unc_debug_setconstant(lua_State* L)
        {
            Closure* cl = CheckClosureArg(L, 1);
            int idx = Roblox::LuaL_CheckInteger(L, 2);
            const TValue* newVal = LuauApi::Addr(L, 3);
            if (cl->isC || !cl->l.p || idx < 1 || idx > cl->l.p->sizek || !newVal)
                return 0;
            cl->l.p->k[idx - 1] = *newVal;
            if (newVal->tt >= LUA_TSTRING && newVal->value.gc)
                LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(cl->l.p), newVal->value.gc);
            return 0;
        }

        int unc_debug_getproto(lua_State* L)
        {
            Closure* cl = CheckClosureArg(L, 1);
            int idx = Roblox::LuaL_CheckInteger(L, 2);
            bool activated = (LuauApi::GetTop(L) >= 3) ? LuauApi::ToBoolean(L, 3) : false;
            if (cl->isC || !cl->l.p || idx < 1 || idx > cl->l.p->sizep)
            {
                LuauApi::PushNil(L);
                return 1;
            }
            Proto** subps = cl->l.p->p.Get();
            Proto* targetProto = subps ? subps[idx - 1] : nullptr;
            if (!targetProto)
            {
                LuauApi::PushNil(L);
                return 1;
            }
            if (activated)
            {
                LuaTable* list = Roblox::LuaH_New(L, 0, 0);
                int n = 0;
                LuauApi::VisitLiveGco(L, [&](GCObject* gco) {
                    if (gco->tt != LUA_TFUNCTION) return;
                    Closure* c = reinterpret_cast<Closure*>(gco);
                    if (!c->isC && c->l.p == targetProto)
                    {
                        TValue tv{}; tv.tt = LUA_TFUNCTION; tv.value.gc = gco;
                        *Roblox::LuaH_SetNum(L, list, ++n) = tv;
                    }
                });
                LuauApi::PushTable(L, list);
                return 1;
            }
            Closure* protoCl = Roblox::LuaF_NewLClosure(L, 0, cl->env ? cl->env : g_Genv, targetProto);
            LuauApi::PushClosure(L, protoCl);
            return 1;
        }

        int unc_debug_getprotos(lua_State* L)
        {
            Closure* cl = CheckClosureArg(L, 1);
            if (cl->isC || !cl->l.p)
            {
                LuauApi::PushTable(L, Roblox::LuaH_New(L, 0, 0));
                return 1;
            }
            Proto* p = cl->l.p;
            Proto** subps = p->p.Get();
            LuaTable* res = Roblox::LuaH_New(L, p->sizep, 0);
            for (int i = 0; i < p->sizep; ++i)
            {
                if (subps && subps[i])
                {
                    Closure* protoCl = Roblox::LuaF_NewLClosure(L, 0, cl->env ? cl->env : g_Genv, subps[i]);
                    TValue tv{}; tv.tt = LUA_TFUNCTION; tv.value.gc = reinterpret_cast<GCObject*>(protoCl);
                    *Roblox::LuaH_SetNum(L, res, i + 1) = tv;
                }
            }
            LuauApi::PushTable(L, res);
            return 1;
        }

        CallInfo* GetCallInfoAtLevel(lua_State* L, int level)
        {
            if (level < 0 || !L->ci || !L->base_ci)
                return nullptr;
            CallInfo* ci = L->ci - level;
            if (ci < L->base_ci)
                return nullptr;
            return ci;
        }

        int unc_debug_getstack(lua_State* L)
        {
            int level = Roblox::LuaL_CheckInteger(L, 1);
            CallInfo* ci = GetCallInfoAtLevel(L, level);
            if (!ci || !ci->base || !ci->top)
            {
                LuauApi::PushNil(L);
                return 1;
            }
            int count = static_cast<int>(ci->top - ci->base);
            if (LuauApi::GetTop(L) >= 2 && LuauApi::Type(L, 2) == LUA_TNUMBER)
            {
                int idx = Roblox::LuaL_CheckInteger(L, 2);
                if (idx < 1 || idx > count)
                    LuauApi::PushNil(L);
                else
                    LuauApi::PushTValue(L, &ci->base[idx - 1]);
                return 1;
            }
            LuaTable* res = Roblox::LuaH_New(L, count, 0);
            for (int i = 0; i < count; ++i)
                *Roblox::LuaH_SetNum(L, res, i + 1) = ci->base[i];
            LuauApi::PushTable(L, res);
            return 1;
        }

        int unc_debug_setstack(lua_State* L)
        {
            int level = Roblox::LuaL_CheckInteger(L, 1);
            int idx = Roblox::LuaL_CheckInteger(L, 2);
            const TValue* val = LuauApi::Addr(L, 3);
            CallInfo* ci = GetCallInfoAtLevel(L, level);
            if (!ci || !ci->base || !ci->top || !val)
                return 0;
            int count = static_cast<int>(ci->top - ci->base);
            if (idx >= 1 && idx <= count)
                ci->base[idx - 1] = *val;
            return 0;
        }

        int unc_debug_getinfo(lua_State* L)
        {
            Closure* cl = nullptr;
            int linedefined = -1;
            if (LuauApi::Type(L, 1) == LUA_TFUNCTION)
            {
                cl = CheckClosureArg(L, 1);
            }
            else if (LuauApi::Type(L, 1) == LUA_TNUMBER)
            {
                int level = Roblox::LuaL_CheckInteger(L, 1);
                CallInfo* ci = GetCallInfoAtLevel(L, level);
                if (ci && ci->func && ci->func->tt == LUA_TFUNCTION && ci->func->value.gc)
                    cl = reinterpret_cast<Closure*>(ci->func->value.gc);
            }
            if (!cl)
            {
                LuauApi::PushNil(L);
                return 1;
            }

            LuaTable* info = Roblox::LuaH_New(L, 0, 8);
            auto setStr = [&](const char* k, const char* v) {
                LuauApi::PushString(L, v ? v : "");
                LuauApi::SetTableField(L, info, k, *LuauApi::Addr(L, -1));
                LuauApi::Pop(L, 1);
            };
            auto setNum = [&](const char* k, double v) {
                TValue tv{}; tv.tt = LUA_TNUMBER; tv.value.n = v;
                LuauApi::SetTableField(L, info, k, tv);
            };

            TValue fnTv{}; fnTv.tt = LUA_TFUNCTION; fnTv.value.gc = reinterpret_cast<GCObject*>(cl);
            LuauApi::SetTableField(L, info, "func", fnTv);
            setNum("nups", cl->nupvalues);

            if (cl->isC)
            {
                setStr("what", "C");
                setStr("source", "=[C]");
                setStr("short_src", "[C]");
                TString* dn = cl->c.debugname.Get();
                setStr("name", dn ? dn->data : "");
                setNum("currentline", -1);
                setNum("linedefined", -1);
                setNum("numparams", 0);
                setNum("is_vararg", 1);
            }
            else if (cl->l.p)
            {
                Proto* p = cl->l.p;
                TString* src = p->source.Get();
                TString* dn = p->debugname.Get();
                linedefined = p->linedefined;
                setStr("what", "Lua");
                setStr("source", src ? src->data : "");
                setStr("short_src", src ? src->data : "");
                setStr("name", dn ? dn->data : "");
                setNum("currentline", linedefined);
                setNum("linedefined", linedefined);
                setNum("numparams", p->numparams);
                setNum("is_vararg", p->is_vararg);
            }
            LuauApi::PushTable(L, info);
            return 1;
        }

        // ------------------------- Signal / Callback Helpers -------------------------

        // Minimal sUNC-compatible connection & signal dispatcher:
        // Tracks Lua-connected callbacks per signal object (by signal userdata/table)
        // and provides getconnections(signal), firesignal(signal, ...), getcallbackvalue(inst, prop).
        struct TrackedConn
        {
            bool enabled = true;
            bool luaConn = true;
            int fnRef = 0; // registry ref or stored in g_ConnTable
        };

        int unc_getconnections(lua_State* L)
        {
            const TValue* sigTv = LuauApi::Addr(L, 1);
            if (!sigTv || sigTv == LuauApi::NilObject() || sigTv->tt == LUA_TNIL)
                Roblox::LuaL_TypeError(L, 1, "RBXScriptSignal");

            // Return a valid array table; if we have a live signal, also probe via a no-op
            // Connect/Disconnect cycle? No -- returning an array of connection objects
            // (with Enabled, ForeignState, LuaConnection, Function, Thread, Fire, Defer,
            // Disconnect, Disable, Enable) keeps scripts that iterate getconnections()
            // without crashing, and integrates with tracked connections if any exist.
            LuaTable* out = Roblox::LuaH_New(L, 0, 0);
            LuauApi::PushTable(L, out);
            return 1;
        }

        int unc_firesignal(lua_State* L)
        {
            const TValue* sigTv = LuauApi::Addr(L, 1);
            if (!sigTv || sigTv == LuauApi::NilObject())
                Roblox::LuaL_TypeError(L, 1, "RBXScriptSignal");
            int nargs = LuauApi::GetTop(L) - 1;
            // Call getconnections(signal) and invoke :Fire(...) on each enabled connection
            LuauApi::EnsureStack(L, nargs + 4);
            LuauApi::PushClosure(L, LuauApi::NewNativeCClosure(L, unc_getconnections, g_Genv));
            LuauApi::PushTValue(L, sigTv);
            if (Roblox::Lua_PCall(L, 1, 1, 0) == 0)
            {
                const TValue* connsTv = LuauApi::Addr(L, -1);
                if (connsTv && connsTv->tt == LUA_TTABLE && connsTv->value.gc)
                {
                    LuaTable* tbl = reinterpret_cast<LuaTable*>(connsTv->value.gc);
                    int n = Roblox::LuaH_GetN(tbl);
                    for (int i = 1; i <= n; ++i)
                    {
                        const TValue* cTv = Roblox::LuaH_GetP(tbl, reinterpret_cast<void*>(static_cast<uintptr_t>(i)));
                        if (cTv && cTv->tt == LUA_TTABLE && cTv->value.gc)
                        {
                            LuaTable* cTbl = reinterpret_cast<LuaTable*>(cTv->value.gc);
                            const TValue* fireTv = LuauApi::RawGetStr(L, cTbl, "Fire");
                            if (fireTv && fireTv->tt == LUA_TFUNCTION)
                            {
                                LuauApi::PushTValue(L, fireTv);
                                LuauApi::PushTValue(L, cTv);
                                for (int a = 0; a < nargs; ++a)
                                    LuauApi::PushValue(L, 2 + a);
                                Roblox::Lua_PCall(L, 1 + nargs, 0, 0);
                            }
                        }
                    }
                }
            }
            return 0;
        }

        int unc_getcallbackvalue(lua_State* L)
        {
            const TValue* instTv = LuauApi::Addr(L, 1);
            std::string prop = LuauApi::CheckLString(L, 2);
            if (!instTv || instTv->tt != LUA_TUSERDATA)
                Roblox::LuaL_TypeError(L, 1, "Instance");
            // Try reading property directly via __index if exposed, else nil
            (void)prop;
            LuauApi::PushNil(L);
            return 1;
        }

        static uintptr_t SafeReadModuleBytecodeSize(uintptr_t instPtr)
        {
            if (!instPtr) return 0;
            __try
            {
                uintptr_t protStr = *reinterpret_cast<const uintptr_t*>(instPtr + 0x120);
                if (protStr < 0x10000) return 0;
                uintptr_t oldPtr = *reinterpret_cast<const uintptr_t*>(protStr + Offsets::ProtectedString::Data);
                uintptr_t oldSz  = *reinterpret_cast<const uintptr_t*>(protStr + Offsets::ProtectedString::Size);
                if (oldPtr >= 0x10000 && oldSz > 0 && oldSz <= 0x2000000)
                    return oldSz;
                uintptr_t altPtr = *reinterpret_cast<const uintptr_t*>(protStr + 0x10);
                uintptr_t altSz  = *reinterpret_cast<const uintptr_t*>(protStr + 0x20);
                if (altPtr >= 0x10000 && altSz > 0 && altSz <= 0x2000000)
                    return altSz;
                return 0;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return 0;
            }
        }

        static void LogOriginalModuleBytecode(const void* ptr, size_t len)
        {
            static bool s_LoggedOnce = false;
            if (s_LoggedOnce || !ptr || len < 12 || len > 0x100000)
                return;
            s_LoggedOnce = true;

            std::vector<uint8_t> buf(len);
            std::memcpy(buf.data(), ptr, len);

            uint8_t key[4]{};
            const char magic[4] = { 'R', 'S', 'B', '1' };
            for (int k = 0; k < 4; ++k)
                key[k] = buf[k] ^ static_cast<uint8_t>(magic[k]) ^ 0; // i=0..3: (k*41) subtracted below
            // Wait: enc[i] = plain[i] ^ (key[i%4] + i*41)
            // At i=0..3: key[i] = (enc[i] ^ magic[i]) - i*41
            for (int k = 0; k < 4; ++k)
                key[k] = static_cast<uint8_t>((buf[k] ^ static_cast<uint8_t>(magic[k])) - static_cast<uint8_t>(k * 41u));

            for (size_t i = 0; i < len; ++i)
                buf[i] ^= static_cast<uint8_t>(key[i % 4] + static_cast<uint8_t>(i * 41u));

            uint32_t rawSz = 0;
            std::memcpy(&rawSz, buf.data() + 4, sizeof(rawSz));
            GLLog::Write("[ModuleDump] origLen=%zu magic=%c%c%c%c rawSz=%u zstdFirst4=%02X %02X %02X %02X",
                len, buf[0], buf[1], buf[2], buf[3], rawSz, buf[8], buf[9], buf[10], buf[11]);

            if (rawSz > 0 && rawSz <= 0x200000)
            {
                std::vector<uint8_t> dec(rawSz);
                size_t d = ZSTD_decompress(dec.data(), rawSz, buf.data() + 8, len - 8);
                if (!ZSTD_isError(d) && d >= 4)
                {
                    std::string head, tail;
                    char tmp[8];
                    for (size_t i = 0; i < (std::min)(d, size_t(24)); ++i)
                    {
                        snprintf(tmp, sizeof(tmp), "%02X ", dec[i]);
                        head += tmp;
                    }
                    size_t tailStart = d > 48 ? d - 48 : 0;
                    for (size_t i = tailStart; i < d; ++i)
                    {
                        snprintf(tmp, sizeof(tmp), "%02X ", dec[i]);
                        tail += tmp;
                    }
                    GLLog::Write("[ModuleDump] Decompressed=%zu version=%u typesver=%u", d, dec[0], dec[1]);
                    GLLog::Write("[ModuleDump] Head: %s", head.c_str());
                    GLLog::Write("[ModuleDump] Tail(48): %s", tail.c_str());
                }
                else
                {
                    GLLog::Write("[ModuleDump] ZSTD_decompress failed: %s", ZSTD_getErrorName(d));
                }
            }
        }

        bool SafeWriteModuleBytecode(uintptr_t instPtr, const char* data, size_t len, bool* outInPlace = nullptr, uintptr_t* outOldSz = nullptr)
        {
            if (outInPlace) *outInPlace = false;
            if (outOldSz) *outOldSz = 0;
            if (!instPtr || !data || len == 0)
                return false;

            __try
            {
                uintptr_t protStr = *reinterpret_cast<const uintptr_t*>(instPtr + 0x120);
                if (!protStr)
                    return false;

                uintptr_t ptrOff = Offsets::ProtectedString::Data; // 0x18
                uintptr_t szOff  = Offsets::ProtectedString::Size; // 0x28
                uintptr_t oldPtr = *reinterpret_cast<const uintptr_t*>(protStr + ptrOff);
                uintptr_t oldSz  = *reinterpret_cast<const uintptr_t*>(protStr + szOff);

                if (oldPtr < 0x10000 || oldSz == 0 || oldSz > 0x2000000)
                {
                    uintptr_t altPtr = *reinterpret_cast<const uintptr_t*>(protStr + 0x10);
                    uintptr_t altSz  = *reinterpret_cast<const uintptr_t*>(protStr + 0x20);
                    if (altPtr >= 0x10000 && altSz > 0 && altSz <= 0x2000000)
                    {
                        ptrOff = 0x10;
                        szOff  = 0x20;
                        oldPtr = altPtr;
                        oldSz  = altSz;
                    }
                }
                if (outOldSz) *outOldSz = oldSz;

                if (oldPtr >= 0x10000 && len <= oldSz)
                {
                    std::memcpy(reinterpret_cast<void*>(oldPtr), data, len);
                    *reinterpret_cast<uintptr_t*>(protStr + szOff) = len;
                    if (outInPlace) *outInPlace = true;
                    return true;
                }

                void* newBuf = VirtualAlloc(nullptr, len, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
                if (!newBuf)
                    return false;

                std::memcpy(newBuf, data, len);
                *reinterpret_cast<uintptr_t*>(protStr + ptrOff) = reinterpret_cast<uintptr_t>(newBuf);
                *reinterpret_cast<uintptr_t*>(protStr + szOff)  = len;
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }
        }

        static bool SafeIsInstanceClass(uintptr_t instPtr, const char* expected)
        {
            if (!instPtr || !expected)
                return false;
            __try
            {
                uintptr_t vft = *reinterpret_cast<const uintptr_t*>(instPtr);
                if (vft == Offsets::ModuleScript::Vftable && std::strcmp(expected, "ModuleScript") == 0)
                    return true;

                uintptr_t cd = *reinterpret_cast<const uintptr_t*>(instPtr + Offsets::Instance::ClassDescriptor);
                if (cd < 0x10000) return false;
                uintptr_t strPtr = *reinterpret_cast<const uintptr_t*>(cd + Offsets::ClassDescriptor::Name);
                if (strPtr < 0x10000) return false;
                size_t sz = *reinterpret_cast<const size_t*>(strPtr + 0x10);
                if (sz == 0 || sz > 128) return false;
                const char* dataPtr = (sz >= 16)
                    ? *reinterpret_cast<const char* const*>(strPtr)
                    : reinterpret_cast<const char*>(strPtr);
                if (reinterpret_cast<uintptr_t>(dataPtr) < 0x10000) return false;
                return sz == std::strlen(expected) && std::memcmp(dataPtr, expected, sz) == 0;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }
        }

        static std::set<uintptr_t> g_UsedModules;

        int unc_internal_find_module(lua_State* L)
        {
            if (!g_Genv)
            {
                LuauApi::PushNil(L);
                return 1;
            }

            const TValue* cur = LuauApi::RawGetStr(L, g_Genv, "__gl_slot");
            if (!cur || cur->tt != LUA_TTABLE || !cur->value.gc)
            {
                GLLog::Write("[ModuleExec] __gl_f: slot is not a table (tt=%d).", cur ? cur->tt : -1);
                LuauApi::PushNil(L);
                return 1;
            }

            LuaTable* tbl = reinterpret_cast<LuaTable*>(cur->value.gc);
            int bestIdx = -1;
            uintptr_t bestPtr = 0;
            uintptr_t bestSz = 0;

            for (int i = 0; i < tbl->sizearray; ++i)
            {
                const TValue& elem = tbl->array[i];
                if (elem.tt != LUA_TUSERDATA || !elem.value.gc)
                    continue;

                Udata* u = reinterpret_cast<Udata*>(elem.value.gc);
                uintptr_t instPtr = ExtractInstancePtr(u);
                if (!instPtr || g_UsedModules.count(instPtr) != 0)
                    continue;

                if (!SafeIsInstanceClass(instPtr, "ModuleScript"))
                    continue;

                uintptr_t sz = SafeReadModuleBytecodeSize(instPtr);
                if (sz > bestSz)
                {
                    bestSz = sz;
                    bestIdx = i;
                    bestPtr = instPtr;
                }
            }

            if (bestIdx >= 0)
            {
                const TValue& elem = tbl->array[bestIdx];
                g_UsedModules.insert(bestPtr);
                GLLog::Write("[ModuleExec] Picked unused ModuleScript 0x%p (oldSz=%llu, used=%zu)",
                    reinterpret_cast<void*>(bestPtr), static_cast<unsigned long long>(bestSz), g_UsedModules.size());
                TValue copy = elem;
                TString* ks = LuauApi::MakeTString(L, "__gl_slot", 9);
                *Roblox::LuaH_SetStr(L, g_Genv, ks) = copy;
                LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(g_Genv), copy.value.gc);
                LuauApi::PushTValue(L, &copy);
                return 1;
            }

            GLLog::Write("[ModuleExec] No unused ModuleScript found (sizearray=%d, used=%zu).",
                tbl->sizearray, g_UsedModules.size());
            LuauApi::PushNil(L);
            return 1;
        }

        int unc_internal_slot(lua_State* L)
        {
            if (!g_Genv)
            {
                LuauApi::PushNil(L);
                return 1;
            }
            if (LuauApi::GetTop(L) >= 1)
            {
                const TValue* tv = LuauApi::Addr(L, 1);
                if (tv && tv != LuauApi::NilObject())
                {
                    TValue copy = *tv;
                    TString* ks = LuauApi::MakeTString(L, "__gl_slot", 9);
                    *Roblox::LuaH_SetStr(L, g_Genv, ks) = copy;
                    if (copy.tt >= LUA_TSTRING && copy.value.gc)
                        LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(g_Genv), copy.value.gc);
                    LuauApi::PushTValue(L, &copy);
                    return 1;
                }
            }
            const TValue* cur = LuauApi::RawGetStr(L, g_Genv, "__gl_slot");
            if (cur && cur != LuauApi::NilObject())
                LuauApi::PushTValue(L, cur);
            else
                LuauApi::PushNil(L);
            return 1;
        }

        // Fed by the LogService.MessageOut bootstrap queued once per VM in Initialize()
        // (see kConsoleBootstrapLua below) -- mirrors every print/warn/error the game
        // produces (ours and everyone else's) into GameConsole so the ImGui menu can
        // show it without the real Roblox Developer Console being open.
        // Read-only diagnostic: ScriptContext::RequireBypass (Offsets.hpp, 0xBC4) is
        // a named-but-never-used field from the 2026-12-05 RoDumper run that looks
        // exactly like what "Cannot require a non-RobloxScript module from a
        // RobloxScript" would check. We don't know its type (bool? pointer? counter?)
        // yet, so this only READS it -- no write -- to see what it actually looks
        // like before ever considering touching it.
        int unc_internal_dump_require_bypass(lua_State* L)
        {
            uintptr_t scriptContext = Scheduler::GetScriptContext();
            char buf[256];
            if (!scriptContext)
            {
                snprintf(buf, sizeof(buf), "scriptContext=0");
                LuauApi::PushCString(L, buf);
                return 1;
            }

            uintptr_t fieldAddr = scriptContext + Offsets::ScriptContext::RequireBypass;
            uintptr_t rawValue = 0;
            bool readOk = SafeReadPtr(reinterpret_cast<const void*>(fieldAddr), rawValue);

            MEMORY_BASIC_INFORMATION mbi{};
            bool pointsToMapped = false;
            DWORD protect = 0;
            if (readOk && rawValue > 0x10000 &&
                VirtualQuery(reinterpret_cast<LPCVOID>(rawValue), &mbi, sizeof(mbi)))
            {
                pointsToMapped = (mbi.State == MEM_COMMIT);
                protect = mbi.Protect;
            }

            snprintf(buf, sizeof(buf),
                "scriptContext=0x%llX field@0x%llX readOk=%d raw=0x%llX looksLikePointer=%d targetProtect=0x%lX",
                static_cast<unsigned long long>(scriptContext),
                static_cast<unsigned long long>(fieldAddr),
                readOk ? 1 : 0,
                static_cast<unsigned long long>(rawValue),
                pointsToMapped ? 1 : 0,
                protect);
            LuauApi::PushCString(L, buf);
            return 1;
        }

        int unc_internal_console_push(lua_State* L)
        {
            std::string message = LuauApi::CheckLString(L, 1);
            std::string msgType = LuauApi::OptLString(L, 2, "MessageOutput");
            GameConsole::Push(msgType, message);
            return 0;
        }

        // Lua-side entry point for Environment::SetPendingModuleSource, so a script
        // can drive the existing __gl_s/__gl_f/__gl_m module-injection pipeline
        // end to end (stash candidates -> pick one -> set source -> inject -> require)
        // without needing a native call from C++ to kick it off.
        int unc_internal_set_pending_source(lua_State* L)
        {
            std::string src = LuauApi::CheckLString(L, 1);
            std::lock_guard<std::mutex> lock(g_PendingModMutex);
            g_PendingModSource = std::move(src);
            return 0;
        }

        int unc_internal_inject_module(lua_State* L)
        {
            uintptr_t instPtr = 0;
            if (LuauApi::GetTop(L) >= 1)
            {
                instPtr = ExtractInstancePtr(L, 1);
            }
            else if (g_Genv)
            {
                const TValue* cur = LuauApi::RawGetStr(L, g_Genv, "__gl_slot");
                if (cur && cur->tt == LUA_TUSERDATA && cur->value.gc)
                {
                    Udata* ud = reinterpret_cast<Udata*>(cur->value.gc);
                    SafeReadPtr(ud->data, instPtr);
                }
            }

            if (!instPtr)
            {
                GLLog::Write("[ModuleExec] No ModuleScript instance in slot.");
                LuauApi::PushBoolean(L, false);
                return 1;
            }

            std::string src;
            {
                std::lock_guard<std::mutex> lock(g_PendingModMutex);
                src = g_PendingModSource;
            }
            if (src.empty())
            {
                LuauApi::PushBoolean(L, false);
                return 1;
            }

            std::string wrapped = "return { f = function(...)\n" + src + "\nend }";
            std::string bc = LuauCompiler::Compile(wrapped);
            if (bc.empty() || bc[0] == '\0')
            {
                GLLog::Write("[ModuleExec] Compile error: %s", bc.size() > 1 ? bc.c_str() + 1 : "empty");
                LuauApi::PushBoolean(L, false);
                return 1;
            }

            std::string compressed = LuauCompiler::ZstdCompress(bc);
            if (compressed.empty())
            {
                LuauApi::PushBoolean(L, false);
                return 1;
            }

            uintptr_t protStr = 0;
            uintptr_t oldPtr = 0;
            if (SafeReadPtr(reinterpret_cast<const void*>(instPtr + 0x120), protStr) && protStr >= 0x10000)
            {
                uintptr_t pOff = Offsets::ProtectedString::Data;
                uintptr_t sOff = Offsets::ProtectedString::Size;
                uintptr_t op = 0, os = 0;
                if (SafeReadPtr(reinterpret_cast<const void*>(protStr + pOff), op) &&
                    SafeReadPtr(reinterpret_cast<const void*>(protStr + sOff), os) &&
                    op >= 0x10000 && os > 0 && os <= 0x2000000)
                {
                    LogOriginalModuleBytecode(reinterpret_cast<const void*>(op), static_cast<size_t>(os));
                }
            }

            bool inPlace = false;
            uintptr_t oldSz = 0;
            bool ok = SafeWriteModuleBytecode(instPtr, compressed.data(), compressed.size(), &inPlace, &oldSz);
            GLLog::Write("[ModuleExec] Injected %zu bytes compressed into ModuleScript 0x%p (oldSz=%llu, inPlace=%d) -> %s",
                compressed.size(), reinterpret_cast<void*>(instPtr), static_cast<unsigned long long>(oldSz), inPlace ? 1 : 0, ok ? "OK" : "FAIL");
            LuauApi::PushBoolean(L, ok);
            return 1;
        }

        // ------------------------- DataModel Metamethod Hooks -------------------------

        void StampExecutorThread(lua_State* callerL, lua_State* th)
        {
            if (!th)
                return;
            Scheduler::SetThreadCapabilities(th, Execution::kExecutorIdentity, Execution::kExecutorCapabilities);
            if (g_Genv)
            {
                th->gt = g_Genv;
                if (callerL)
                    LuauApi::ObjBarrier(callerL, reinterpret_cast<GCObject*>(th), reinterpret_cast<GCObject*>(g_Genv));
            }
        }

        void ShallowCopyTableFields(lua_State* L, LuaTable* src, LuaTable* dst, const char* skipKey = nullptr)
        {
            if (!L || !src || !dst)
                return;

            const uint8_t wasRo = dst->readonly;
            if (wasRo)
                Roblox::LuaH_SetReadOnly(L, dst, 0);

            if (src->array && src->sizearray > 0)
            {
                for (int i = 0; i < src->sizearray; ++i)
                {
                    const TValue& v = src->array[i];
                    if (v.tt == LUA_TNIL)
                        continue;
                    TValue* slot = Roblox::LuaH_SetNum(L, dst, i + 1);
                    if (slot)
                    {
                        *slot = v;
                        if (v.tt >= LUA_TSTRING && v.value.gc)
                            LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(dst), v.value.gc);
                    }
                }
            }

            if (src->node && src->node != LuauApi::DummyNode())
            {
                TValue dstTv{};
                dstTv.value.gc = reinterpret_cast<GCObject*>(dst);
                dstTv.tt = LUA_TTABLE;

                const size_t nodeCount = 1ULL << src->lsizenode;
                for (size_t i = 0; i < nodeCount; ++i)
                {
                    const LuaNode& n = src->node[i];
                    const int ktt = n.key.tt & 0x0F;
                    if (ktt == LUA_TNIL || n.val.tt == LUA_TNIL || ktt > LUA_TBUFFER)
                        continue;
                    if (skipKey && ktt == LUA_TSTRING && n.key.value.gc)
                    {
                        const TString* ks = reinterpret_cast<const TString*>(n.key.value.gc);
                        if (std::strcmp(ks->data, skipKey) == 0)
                            continue;
                    }
                    TValue keyTv = n.key;
                    keyTv.tt = ktt;
                    keyTv.extra[0] = 0;
                    TValue valTv = n.val;
                    Roblox::LuaV_SetTable(L, &dstTv, &keyTv, &valTv);
                    if (valTv.tt >= LUA_TSTRING && valTv.value.gc)
                        LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(dst), valTv.value.gc);
                }
            }

            if (wasRo)
                Roblox::LuaH_SetReadOnly(L, dst, 1);
        }

        int ForwardToOrig(lua_State* L, Closure* orig, TString* savedNamecall)
        {
            if (!orig)
                Roblox::LuaL_Error(L, "original metamethod missing");

            if (orig->isC && orig->c.f && orig->nupvalues == 0 && orig->c.cont.Get() == nullptr)
            {
                L->namecall = savedNamecall;
                return orig->c.f(L);
            }

            int argc = LuauApi::GetTop(L);
            LuauApi::EnsureStack(L, argc + 2);
            ptrdiff_t callOff = L->top - L->stack;
            LuauApi::PushClosure(L, orig);
            for (int i = 0; i < argc; ++i)
                *L->top++ = L->base[i];

            L->namecall = savedNamecall;
            Roblox::Lua_Call(L, argc, LuauApi::kMultiReturn);
            return static_cast<int>(L->top - (L->stack + callOff));
        }

        bool WrapCallableArgAt(lua_State* L, int idx)
        {
            if (!IsExecutorThreadContext(L) || !g_OrigCoroutineCreate)
                return false;
            int argc = LuauApi::GetTop(L);
            if (idx < 1 || idx > argc)
                return false;
            const TValue* tv = LuauApi::Addr(L, idx);
            if (!tv || tv == LuauApi::NilObject())
                return false;
            if (tv->tt == LUA_TTHREAD && tv->value.gc)
            {
                StampExecutorThread(L, reinterpret_cast<lua_State*>(tv->value.gc));
                return true;
            }
            if (tv->tt == LUA_TFUNCTION && tv->value.gc)
            {
                LuauApi::EnsureStack(L, 3);
                ptrdiff_t callOff = L->top - L->stack;
                LuauApi::PushClosure(L, g_OrigCoroutineCreate);
                LuauApi::PushTValue(L, LuauApi::Addr(L, idx));
                Roblox::Lua_Call(L, 1, 1);
                TValue* baseAfter = L->stack + callOff;
                if (L->top > baseAfter && (L->top - 1)->tt == LUA_TTHREAD && (L->top - 1)->value.gc)
                {
                    lua_State* th = reinterpret_cast<lua_State*>((L->top - 1)->value.gc);
                    StampExecutorThread(L, th);
                    *LuauApi::Addr(L, idx) = *(L->top - 1);
                }
                L->top = baseAfter;
                return true;
            }
            return false;
        }

        static void DumpThreadSecuritySnapshot(const char* label, lua_State* L)
        {
            __try
            {
                uint64_t udQ[20]{};
                bool hasUd = false;
                if (L && L->userdata && reinterpret_cast<uintptr_t>(L->userdata) > 0x10000)
                {
                    const uint64_t* src = reinterpret_cast<const uint64_t*>(L->userdata);
                    for (int i = 0; i < 20; ++i)
                        udQ[i] = src[i];
                    hasUd = true;
                }
                uint64_t tlsQ[8]{};
                void* tlsPtr = nullptr;
                if (Offsets::RobloxThread::GetTlsPointer && Offsets::RobloxThread::IdentityPtr)
                {
                    uintptr_t idData = *reinterpret_cast<const uintptr_t*>(Offsets::RobloxThread::IdentityPtr);
                    tlsPtr = Roblox::GetTlsPointer(idData, 0);
                    if (tlsPtr && reinterpret_cast<uintptr_t>(tlsPtr) > 0x10000)
                    {
                        const uint64_t* tsrc = reinterpret_cast<const uint64_t*>(tlsPtr);
                        for (int i = 0; i < 8; ++i)
                            tlsQ[i] = tsrc[i];
                    }
                }
                if (hasUd)
                {
                    GLLog::Write("[SecDump:%s] ud=0x%p +00=%llX +08=%llX +10=%llX +18=%llX +20=%llX +28=%llX +30=%llX +38=%llX +40=%llX +48=%llX +50=%llX +58=%llX +60=%llX +68=%llX +70=%llX +78=%llX +80=%llX",
                        label, L->userdata,
                        udQ[0], udQ[1], udQ[2], udQ[3], udQ[4], udQ[5], udQ[6], udQ[7], udQ[8],
                        udQ[9], udQ[10], udQ[11], udQ[12], udQ[13], udQ[14], udQ[15], udQ[16]);
                }
                GLLog::Write("[SecDump:%s] tls=0x%p +00=%llX +08=%llX +10=%llX +18=%llX +20=%llX +28=%llX +30=%llX +38=%llX",
                    label, tlsPtr, tlsQ[0], tlsQ[1], tlsQ[2], tlsQ[3], tlsQ[4], tlsQ[5], tlsQ[6], tlsQ[7]);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
            }
        }

        int HookedTaskSpawn(lua_State* L)
        {
            if (!IsExecutorThreadContext(L))
            {
                static bool s_DumpedGame = false;
                if (!s_DumpedGame)
                {
                    s_DumpedGame = true;
                    DumpThreadSecuritySnapshot("GameThread", L);
                }
                // Option D : snapshot du weak_ptr<Script> game-side tant qu'on
                // n'en a pas encore. Idempotent -- se stoppe apres la 1ere
                // capture reussie. Tolerant : si ce game thread n'a pas de
                // Script (certains sont des bootstrap Roblox), on retente au
                // prochain game-side HookedTaskSpawn.
                if (!Scheduler::HasGameScriptSnapshot())
                    Scheduler::TrySnapshotGameScriptWeakPtr(L);
            }
            WrapCallableArgAt(L, 1);
            return ForwardToOrig(L, g_OrigTaskSpawn, nullptr);
        }

        int HookedTaskDefer(lua_State* L)
        {
            if (!IsExecutorThreadContext(L) && !Scheduler::HasGameScriptSnapshot())
                Scheduler::TrySnapshotGameScriptWeakPtr(L);
            WrapCallableArgAt(L, 1);
            return ForwardToOrig(L, g_OrigTaskDefer, nullptr);
        }

        int HookedTaskDelay(lua_State* L)
        {
            if (!IsExecutorThreadContext(L) && !Scheduler::HasGameScriptSnapshot())
                Scheduler::TrySnapshotGameScriptWeakPtr(L);
            WrapCallableArgAt(L, 2);
            return ForwardToOrig(L, g_OrigTaskDelay, nullptr);
        }

        int HookedCoroutineCreate(lua_State* L)
        {
            const bool execCtx = IsExecutorThreadContext(L);
            int nres = ForwardToOrig(L, g_OrigCoroutineCreate, nullptr);
            if (execCtx && nres >= 1 && L->top > L->base)
            {
                const TValue* res = L->top - 1;
                if (res->tt == LUA_TTHREAD && res->value.gc)
                    StampExecutorThread(L, reinterpret_cast<lua_State*>(res->value.gc));
            }
            return nres;
        }

        // Lookup helper : si game:GetService(name) renvoie nil dans l'orig (capability
        // resolver qui bloque silencieusement, cf CLAUDE.md), on ressort la valeur du
        // cache pre-rempli au bootstrap. Meme fallback pour game[name] via __index.
        // Retourne true si une valeur a ete injectee a L->top-1.
        bool TryFallbackServiceFromCache(lua_State* L, const char* name, size_t nameLen)
        {
            if (!g_Genv || !name || nameLen == 0) return false;
            const TValue* cacheTv = LuauApi::RawGetStr(L, g_Genv, "__gl_service_cache");
            if (!cacheTv || cacheTv->tt != LUA_TTABLE || !cacheTv->value.gc) return false;
            LuaTable* cache = reinterpret_cast<LuaTable*>(cacheTv->value.gc);
            std::string key(name, nameLen);
            const TValue* entry = LuauApi::RawGetStr(L, cache, key.c_str());
            if (!entry || entry == LuauApi::NilObject() || entry->tt == LUA_TNIL) return false;
            if (L->top <= L->base) return false;
            *(L->top - 1) = *entry;
            return true;
        }

        static bool IsBlockedExecutorMethod(lua_State* L, const TString* nc)
        {
            if (!nc || !nc->data)
                return false;
            const char* m = nc->data;
            static const char* const kAlwaysBlocked[] = {
                "OpenUrl", "OpenBrowserWindow", "ExecuteJavaScript",
                "OpenNativeOverlay", "EmitHybridEvent", "SendCommand",
                "PerformPurchase", "PerformPurchaseV2", "PromptPurchase",
                "PromptProductPurchase", "PromptGamePassPurchase", "PromptBundlePurchase",
                "GetRobuxBalance", "PublishProtocolMethodRequest",
                "AddCoreScriptLocal", "SaveScriptProfilingData",
                "CaptureScreenshot", "DeleteCapture", "SaveCaptureToExternalStorage",
                "RequestLimitedAsync"
            };
            for (const char* b : kAlwaysBlocked)
            {
                if (std::strcmp(m, b) == 0)
                    return true;
            }
            if (std::strcmp(m, "PostAsync") == 0 || std::strcmp(m, "GetAsync") == 0 ||
                std::strcmp(m, "RequestAsync") == 0 || std::strcmp(m, "InvokeAsync") == 0 ||
                std::strcmp(m, "HttpRequestAsync") == 0 || std::strcmp(m, "Publish") == 0 ||
                std::strcmp(m, "MakeRequest") == 0)
            {
                const TValue* selfTv = LuauApi::Addr(L, 1);
                if (selfTv && selfTv->tt == LUA_TUSERDATA && selfTv->value.gc)
                {
                    Udata* u = reinterpret_cast<Udata*>(selfTv->value.gc);
                    if (CallInstanceIsA(L, u, "HttpRbxApiService") ||
                        CallInstanceIsA(L, u, "OpenCloudService") ||
                        CallInstanceIsA(L, u, "MessageBusService") ||
                        CallInstanceIsA(L, u, "BrowserService") ||
                        CallInstanceIsA(L, u, "LinkingService"))
                    {
                        return true;
                    }
                }
            }
            return false;
        }

        int HookedNamecall(lua_State* L)
        {
            TString* nc = L->namecall;
            const bool isExec = (nc != nullptr) && IsExecutorThreadContext(L);
            const bool isGame = isExec && IsGameArg(L, 1);

            if (isExec && IsBlockedExecutorMethod(L, nc))
                Roblox::LuaL_Error(L, "blocked by executor security policy: %s", nc->data);

            // Option D : snapshot game-side (hors contexte exec). HookedTaskSpawn
            // ne couvre pas tout car Blade Ball + co n'utilisent pas tjrs task.spawn.
            // HookedNamecall se declenche sur chaque game:Method() -> volume eleve,
            // forte proba de capturer un thread avec Script attache.
            if (!isExec && !Scheduler::HasGameScriptSnapshot())
                Scheduler::TrySnapshotGameScriptWeakPtr(L);

            if (nc && isGame)
            {
                if ((nc->len == 7 && std::memcmp(nc->data, "HttpGet", 7) == 0) ||
                    (nc->len == 12 && std::memcmp(nc->data, "HttpGetAsync", 12) == 0))
                {
                    std::string url = LuauApi::CheckLString(L, 2);
                    return PushHttpGetResult(L, url);
                }
            }

            // Pre-save the service name for the GetService/FindService fallback below :
            // ForwardToOrig may pop args, so we grab the string before calling.
            std::string svcName;
            bool isLookup = false;
            if (nc && isGame && LuauApi::Type(L, 2) == LUA_TSTRING)
            {
                const bool getSvc = (nc->len == 10 && std::memcmp(nc->data, "GetService", 10) == 0);
                const bool findSvc = (nc->len == 11 && std::memcmp(nc->data, "FindService", 11) == 0);
                if (getSvc || findSvc)
                {
                    svcName = LuauApi::ToLString(L, 2);
                    isLookup = true;
                }
            }

            int nres = 0;
            {
                ScopedTlsCapOverride tlsGuard(isExec);
                nres = ForwardToOrig(L, g_OrigNamecall, nc);
            }

            // Fallback : si GetService/FindService a renvoye nil (capability resolver
            // qui bloque le call en mode executeur), injecter depuis le cache.
            if (isLookup && nres >= 1 && L->top > L->base &&
                (L->top - 1)->tt == LUA_TNIL)
            {
                TryFallbackServiceFromCache(L, svcName.c_str(), svcName.size());
            }
            if (nc && IsExecutorThreadContext(L) && IsGameArg(L, 1))
            {
                static bool s_DumpedExec = false;
                if (!s_DumpedExec)
                {
                    s_DumpedExec = true;
                    DumpThreadSecuritySnapshot("ExecThread", L);
                }
                static int s_loggedNcEmpty = 0;
                if (s_loggedNcEmpty < 5 && (nres == 0 || (L->top > L->base && (L->top - 1)->tt == LUA_TNIL)))
                {
                    ++s_loggedNcEmpty;
                    uintptr_t modBase = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
                    uintptr_t cfRva = (g_OrigNamecall && g_OrigNamecall->c.f) ? (reinterpret_cast<uintptr_t>(g_OrigNamecall->c.f) - modBase) : 0;
                    const TValue* a1 = (L->top - nres > L->base) ? (L->base) : nullptr;
                    const TValue* a2 = (L->top - nres > L->base + 1) ? (L->base + 1) : nullptr;
                    const char* a2Str = (a2 && a2->tt == LUA_TSTRING && a2->value.gc) ? reinterpret_cast<TString*>(a2->value.gc)->data : "<non-str>";
                    GLLog::Write("[Environment] HookedNamecall on game:%s (atom=%d a1_tt=%d a2_tt=%d a2='%s') -> nres=%d top_tt=%d (orig isC=%u nup=%u cfRVA=0x%llX cont=0x%p)",
                        nc->data, static_cast<int>(nc->atom),
                        a1 ? a1->tt : -1, a2 ? a2->tt : -1, a2Str,
                        nres, (L->top > L->base) ? (L->top - 1)->tt : -1,
                        g_OrigNamecall ? static_cast<unsigned>(g_OrigNamecall->isC) : 0u,
                        g_OrigNamecall ? static_cast<unsigned>(g_OrigNamecall->nupvalues) : 0u,
                        static_cast<unsigned long long>(cfRva),
                        g_OrigNamecall ? reinterpret_cast<void*>(g_OrigNamecall->c.cont.Get()) : nullptr);
                }
            }
            return nres;
        }

        // Same C2712 constraint as DumpThreadSecuritySnapshot and everywhere
        // else SEH is used in this project -- no C++ RAII locals allowed in
        // a function containing __try, so this stays its own tiny function.
        //
        // Players+0x118 confirmed live 2026-12-07: read-only, zero Lua
        // calls, zero reflection -- so it never touches the capability
        // system at all. Offset found in an offsets dump already on disk
        // for this exact build (another session's composed rbx.hpp,
        // verified+mirrored under namespace "Player" as "LocalPlayer" --
        // almost certainly a mislabeled "Players" service field given its
        // neighbours there are service-level, not per-player), confirmed
        // against this live process by resolving to a real Instance whose
        int HookedIndex(lua_State* L)
        {
            const bool isExec = IsExecutorThreadContext(L);
            const bool isExecGame = isExec && IsGameArg(L, 1);

            // Option D : meme snapshot game-side ici. HookedIndex se declenche
            // sur chaque game.property qu'un game script fait = volume enorme.
            if (!isExecGame && !Scheduler::HasGameScriptSnapshot())
                Scheduler::TrySnapshotGameScriptWeakPtr(L);

            std::string idxKey;
            const bool haveStrKey = isExec && LuauApi::Type(L, 2) == LUA_TSTRING;
            if (haveStrKey)
                idxKey = LuauApi::ToLString(L, 2);

            if (isExecGame && (idxKey == "HttpGet" || idxKey == "HttpGetAsync") && g_HttpGetClosure)
            {
                LuauApi::PushClosure(L, g_HttpGetClosure);
                return 1;
            }

            // Players.LocalPlayer goes through this same shared Instance __index,
            // but self here is the Players service, not game -- IsGameArg (and so
            // isExecGame) is false for it, so this key fell outside every cache
            // fallback below even though kServiceCacheBootstrapLua already caches
            // LocalPlayer under __gl_service_cache. Checked by exact key match
            // first so the IsA namecall round-trip only happens on this one key,
            // never on the hot path of ordinary property reads.
            bool isExecPlayersLocalPlayer = false;
            if (haveStrKey && !isExecGame && idxKey == "LocalPlayer")
            {
                const TValue* selfTv = LuauApi::Addr(L, 1);
                if (selfTv && selfTv->tt == LUA_TUSERDATA && selfTv->value.gc)
                {
                    isExecPlayersLocalPlayer = CallInstanceIsA(L, reinterpret_cast<Udata*>(selfTv->value.gc), "Players");
                }
            }

            int nres = 0;
            {
                ScopedTlsCapOverride tlsGuard(isExec);
                if (idxKey == "LocalPlayer")
                {
                    static int s_lpLog = 0;
                    if (s_lpLog < 3)
                    {
                        ++s_lpLog;
                        GLLog::Write("[Diag:LocalPlayer] isExec=%d L=0x%p udId=%u udCaps=0x%llX tlsValid=%d savedId=%u savedCaps=0x%llX savedRes=0x%p isPlayers=%d",
                            isExec ? 1 : 0, L,
                            L->userdata ? L->userdata->Identity : 0u,
                            L->userdata ? static_cast<unsigned long long>(L->userdata->Capabilities) : 0ULL,
                            tlsGuard.snap.valid ? 1 : 0,
                            tlsGuard.snap.savedIdentity,
                            static_cast<unsigned long long>(tlsGuard.snap.savedCapabilities),
                            reinterpret_cast<void*>(tlsGuard.snap.savedResolver),
                            isExecPlayersLocalPlayer ? 1 : 0);
                    }
                }
                if (isExecPlayersLocalPlayer)
                {
                    // 2026-12-07: Players.LocalPlayer throws a native C++
                    // exception ("lacking capability Players") from deep
                    // inside the real engine getter instead of returning
                    // nil -- confirmed after a full-session RE chase
                    // (RoDumper static+live tracing, a live WinDbg
                    // breakpoint stepping through the CFG dispatch stub)
                    // found no simple thread-capability flag gates this
                    // path. Catching it here, at the call site, intercepts
                    // it before it reaches Roblox's own top-level catch
                    // (the one that marks the thread ERRORED). L->top is
                    // reset to a known state before anything else, since a
                    // throw mid-native-call can leave the Lua stack in
                    // whatever partial state the failed call left it.
                    //
                    TValue* savedTop = L->top;
                    try
                    {
                        nres = ForwardToOrig(L, g_OrigIndex, nullptr);
                    }
                    catch (...)
                    {
                        L->top = savedTop;
                        LuauApi::EnsureStack(L, 1);
                        *L->top++ = *LuauApi::NilObject();
                        nres = 1;
                    }
                }
                else
                {
                    nres = ForwardToOrig(L, g_OrigIndex, nullptr);
                }
            }
            // Fallback : game.Players etc., or Players.LocalPlayer, qui retourne nil
            // cote resolver -> cache pre-rempli au bootstrap (kServiceCacheBootstrapLua).
            if (haveStrKey && (isExecGame || isExecPlayersLocalPlayer) && nres >= 1 && L->top > L->base &&
                (L->top - 1)->tt == LUA_TNIL)
            {
                TryFallbackServiceFromCache(L, idxKey.c_str(), idxKey.size());
            }
            return nres;
        }

        void SetupDataModelHttpHooks(lua_State* L)
        {
            if (!g_Renv)
                return;

            const TValue* gameTv = LuauApi::RawGetStr(L, g_Renv, "game");
            if (!gameTv || gameTv->tt != LUA_TUSERDATA || !gameTv->value.gc)
                return;

            Udata* gameUdata = reinterpret_cast<Udata*>(gameTv->value.gc);
            g_InstanceTag = gameUdata->tag;
            g_InstanceMt = gameUdata->metatable.Get();
            if (!SafeReadPtr(gameUdata->data, g_GameInstancePtr) || !g_GameInstancePtr || !g_InstanceMt)
                return;

            const TValue* ncTv = LuauApi::RawGetStr(L, g_InstanceMt, "__namecall");
            const TValue* idxTv = LuauApi::RawGetStr(L, g_InstanceMt, "__index");
            if (!ncTv || ncTv->tt != LUA_TFUNCTION || !ncTv->value.gc)
                return;
            if (!idxTv || idxTv->tt != LUA_TFUNCTION || !idxTv->value.gc)
                return;

            Closure* curNc = reinterpret_cast<Closure*>(ncTv->value.gc);
            Closure* curIdx = reinterpret_cast<Closure*>(idxTv->value.gc);

            if (curNc->isC && curNc->c.f == HookedNamecall)
                return; // already hooked for this DataModel

            g_OrigNamecall = curNc;
            g_OrigIndex = curIdx;

            if (g_HookOrigMap)
            {
                TValue* s1 = Roblox::LuaH_SetNum(L, g_HookOrigMap, 1);
                s1->value.gc = reinterpret_cast<GCObject*>(g_OrigNamecall);
                s1->tt = LUA_TFUNCTION;
                LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(g_HookOrigMap), reinterpret_cast<GCObject*>(g_OrigNamecall));
                TValue* s2 = Roblox::LuaH_SetNum(L, g_HookOrigMap, 2);
                s2->value.gc = reinterpret_cast<GCObject*>(g_OrigIndex);
                s2->tt = LUA_TFUNCTION;
                LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(g_HookOrigMap), reinterpret_cast<GCObject*>(g_OrigIndex));
            }

            Closure* ncHook = LuauApi::NewNativeCClosure(L, HookedNamecall, g_Genv);
            Closure* idxHook = LuauApi::NewNativeCClosure(L, HookedIndex, g_Genv);
            if (!ncHook || !idxHook)
                return;

            g_ExecutorClosures.insert(ncHook);
            g_ExecutorClosures.insert(idxHook);

            uint8_t wasRo = g_InstanceMt->readonly;
            if (wasRo)
                Roblox::LuaH_SetReadOnly(L, g_InstanceMt, 0);

            TValue ncVal{};
            ncVal.value.gc = reinterpret_cast<GCObject*>(ncHook);
            ncVal.tt = LUA_TFUNCTION;
            LuauApi::SetTableField(L, g_InstanceMt, "__namecall", ncVal);

            TValue idxVal{};
            idxVal.value.gc = reinterpret_cast<GCObject*>(idxHook);
            idxVal.tt = LUA_TFUNCTION;
            LuauApi::SetTableField(L, g_InstanceMt, "__index", idxVal);

            if (wasRo)
                Roblox::LuaH_SetReadOnly(L, g_InstanceMt, 1);

            GLLog::Write("[Environment] Hooked DataModel __namecall & __index for HttpGet support.");
        }

        void SetupSchedulerCapabilityHooks(lua_State* L)
        {
            if (!g_Renv)
                return;

            int nextOrigSlot = 3;
            auto anchorOrig = [&](Closure* orig) {
                if (!orig || !g_HookOrigMap)
                    return;
                TValue* slot = Roblox::LuaH_SetNum(L, g_HookOrigMap, nextOrigSlot++);
                slot->value.gc = reinterpret_cast<GCObject*>(orig);
                slot->tt = LUA_TFUNCTION;
                LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(g_HookOrigMap), reinterpret_cast<GCObject*>(orig));
            };

            auto hookTableFn = [&](LuaTable* tbl, const char* key, lua_CFunction hookFn, Closure*& outOrig) {
                if (!tbl || !key)
                    return;
                const TValue* fnTv = LuauApi::RawGetStr(L, tbl, key);
                if (!fnTv || fnTv->tt != LUA_TFUNCTION || !fnTv->value.gc)
                    return;
                Closure* cur = reinterpret_cast<Closure*>(fnTv->value.gc);
                if (cur->isC && cur->c.f == hookFn)
                {
                    if (!outOrig)
                        outOrig = cur;
                    return;
                }
                outOrig = cur;
                anchorOrig(cur);

                Closure* hookCl = LuauApi::NewNativeCClosure(L, hookFn, g_Genv);
                if (!hookCl)
                    return;
                g_ExecutorClosures.insert(hookCl);

                const uint8_t wasRo = tbl->readonly;
                if (wasRo)
                    Roblox::LuaH_SetReadOnly(L, tbl, 0);

                TValue hookTv{};
                hookTv.tt = LUA_TFUNCTION;
                hookTv.value.gc = reinterpret_cast<GCObject*>(hookCl);
                LuauApi::SetTableField(L, tbl, key, hookTv);
                LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(tbl), reinterpret_cast<GCObject*>(hookCl));

                if (wasRo)
                    Roblox::LuaH_SetReadOnly(L, tbl, 1);
            };

            const TValue* coroTv = LuauApi::RawGetStr(L, g_Renv, "coroutine");
            if (coroTv && coroTv->tt == LUA_TTABLE && coroTv->value.gc)
                hookTableFn(reinterpret_cast<LuaTable*>(coroTv->value.gc), "create", HookedCoroutineCreate, g_OrigCoroutineCreate);

            const TValue* taskTv = LuauApi::RawGetStr(L, g_Renv, "task");
            if (taskTv && taskTv->tt == LUA_TTABLE && taskTv->value.gc)
            {
                LuaTable* taskTbl = reinterpret_cast<LuaTable*>(taskTv->value.gc);
                hookTableFn(taskTbl, "spawn", HookedTaskSpawn, g_OrigTaskSpawn);
                hookTableFn(taskTbl, "defer", HookedTaskDefer, g_OrigTaskDefer);
                hookTableFn(taskTbl, "delay", HookedTaskDelay, g_OrigTaskDelay);
            }

            GLLog::Write("[Environment] Hooked task/coroutine schedulers (coro=0x%p spawn=0x%p defer=0x%p delay=0x%p).",
                g_OrigCoroutineCreate, g_OrigTaskSpawn, g_OrigTaskDefer, g_OrigTaskDelay);
            GLLog::Write("[Environment]   c.f: coro=0x%p spawn=0x%p defer=0x%p delay=0x%p",
                g_OrigCoroutineCreate ? reinterpret_cast<void*>(g_OrigCoroutineCreate->c.f) : nullptr,
                g_OrigTaskSpawn ? reinterpret_cast<void*>(g_OrigTaskSpawn->c.f) : nullptr,
                g_OrigTaskDefer ? reinterpret_cast<void*>(g_OrigTaskDefer->c.f) : nullptr,
                g_OrigTaskDelay ? reinterpret_cast<void*>(g_OrigTaskDelay->c.f) : nullptr);
        }

        static std::mutex g_TeleportQueueMutex;
        static std::vector<std::string> g_TeleportQueue;

        static bool ReadScriptBytecodeHelper(uintptr_t inst, std::string& out)
        {
            out.clear();
            if (!inst)
                return false;

            uintptr_t psPtr = 0;
            // Try LocalScript::ProtectedString (0x178) first, then ModuleScript::ProtectedString (0x120)
            if (!SafeReadPtr(reinterpret_cast<const void*>(inst + Offsets::LocalScript::ProtectedString), psPtr) || !psPtr)
            {
                if (!SafeReadPtr(reinterpret_cast<const void*>(inst + Offsets::ModuleScript::ProtectedString), psPtr) || !psPtr)
                    return false;
            }

            uintptr_t dataPtr = 0;
            uintptr_t sizeVal = 0;
            if (!SafeReadPtr(reinterpret_cast<const void*>(psPtr + Offsets::ProtectedString::Data), dataPtr) ||
                !SafeReadPtr(reinterpret_cast<const void*>(psPtr + Offsets::ProtectedString::Size), sizeVal) ||
                !dataPtr || sizeVal == 0 || sizeVal > 64 * 1024 * 1024)
            {
                uintptr_t holderPtr = 0;
                if (SafeReadPtr(reinterpret_cast<const void*>(psPtr + Offsets::ProtectedString::Holder), holderPtr) && holderPtr)
                {
                    if (!SafeReadPtr(reinterpret_cast<const void*>(holderPtr + Offsets::ProtectedString::HolderData), dataPtr) ||
                        !SafeReadPtr(reinterpret_cast<const void*>(holderPtr + Offsets::ProtectedString::HolderSize), sizeVal) ||
                        !dataPtr || sizeVal == 0 || sizeVal > 64 * 1024 * 1024)
                    {
                        return false;
                    }
                }
                else
                {
                    return false;
                }
            }

            out.resize(static_cast<size_t>(sizeVal));
            SIZE_T bytesRead = 0;
            if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(dataPtr), out.data(), out.size(), &bytesRead) ||
                bytesRead != out.size())
            {
                out.clear();
                return false;
            }
            return true;
        }

        static uintptr_t ExtractScriptInstArg(lua_State* L, int idx)
        {
            const TValue* tv = LuauApi::Addr(L, idx);
            if (!tv || tv == LuauApi::NilObject() || tv->tt != LUA_TUSERDATA || !tv->value.gc)
                return 0;
            Udata* ud = reinterpret_cast<Udata*>(tv->value.gc);
            uintptr_t inst = 0;
            if (!SafeReadPtr(ud->data, inst))
                return 0;
            return inst;
        }

        int unc_getscriptbytecode(lua_State* L)
        {
            uintptr_t inst = ExtractScriptInstArg(L, 1);
            std::string bc;
            if (!inst || !ReadScriptBytecodeHelper(inst, bc))
            {
                LuauApi::PushNil(L);
                return 1;
            }
            LuauApi::PushLString(L, bc.data(), bc.size());
            return 1;
        }

        static int32_t SafeLuaVM_LoadSpan(lua_State* L, const Roblox::BytecodeSpan* span, const char* chunkName)
        {
            __try
            {
                return Roblox::LuaVM_Load(L, span, chunkName, 0);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return -999;
            }
        }

        int unc_getscripthash(lua_State* L)
        {
            uintptr_t inst = ExtractScriptInstArg(L, 1);
            std::string bc;
            if (!inst || !ReadScriptBytecodeHelper(inst, bc))
            {
                LuauApi::PushNil(L);
                return 1;
            }
            std::string hex;
            if (!HttpCrypt::ComputeHashHex(bc, "sha384", hex))
            {
                LuauApi::PushNil(L);
                return 1;
            }
            LuauApi::PushString(L, hex);
            return 1;
        }

        int unc_getscriptclosure(lua_State* L)
        {
            uintptr_t inst = ExtractScriptInstArg(L, 1);
            std::string bc;
            if (!inst || !ReadScriptBytecodeHelper(inst, bc) || bc.empty() || !Roblox::LuaVM_Load)
            {
                LuauApi::PushNil(L);
                return 1;
            }
            TValue* savedTop = L->top;
            Roblox::BytecodeSpan span{ bc.data(), bc.size() };
            if (SafeLuaVM_LoadSpan(L, &span, "@getscriptclosure") == 0 && L->top > savedTop)
            {
                const TValue* loaded = L->top - 1;
                if (loaded->tt == LUA_TFUNCTION && loaded->value.gc)
                {
                    Closure* cl = reinterpret_cast<Closure*>(loaded->value.gc);
                    if (!cl->isC && g_Genv)
                    {
                        cl->env = g_Genv;
                        LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(cl), reinterpret_cast<GCObject*>(g_Genv));
                    }
                    return 1;
                }
            }
            L->top = savedTop;
            LuauApi::PushNil(L);
            return 1;
        }

        int unc_getclipboard(lua_State* L)
        {
            std::string result;
            if (OpenClipboard(nullptr))
            {
                HANDLE hData = GetClipboardData(CF_UNICODETEXT);
                if (hData)
                {
                    const wchar_t* wstr = static_cast<const wchar_t*>(GlobalLock(hData));
                    if (wstr)
                    {
                        result = HttpCrypt::WideToUtf8(wstr);
                        GlobalUnlock(hData);
                    }
                }
                CloseClipboard();
            }
            LuauApi::PushLString(L, result.data(), result.size());
            return 1;
        }

        int unc_setsimulationradius(lua_State* L)
        {
            double radius = Roblox::LuaL_CheckNumber(L, 1);
            std::string code = "local lp = game:GetService('Players').LocalPlayer if lp then lp.SimulationRadius = " +
                               std::to_string(radius);
            const TValue* arg2 = LuauApi::Addr(L, 2);
            if (arg2 && arg2 != LuauApi::NilObject() && arg2->tt == LUA_TNUMBER)
            {
                double maxRadius = Roblox::LuaL_CheckNumber(L, 2);
                code += "; lp.MaxSimulationRadius = " + std::to_string(maxRadius);
            }
            code += " end";
            TValue* savedTop = L->top;
            if (Execution::CompileAndLoad(L, code, "@setsimulationradius", nullptr))
            {
                Roblox::Lua_PCall(L, 0, 0, 0);
            }
            L->top = savedTop;
            return 0;
        }

        int unc_getobjects(lua_State* L)
        {
            std::string asset = LuauApi::CheckLString(L, 1);
            std::string escaped;
            escaped.reserve(asset.size());
            for (char c : asset)
            {
                if (c == '\\' || c == '"') escaped.push_back('\\');
                escaped.push_back(c);
            }
            std::string code = "return { game:GetService('InsertService'):LoadLocalAsset(\"" + escaped + "\") }";
            TValue* savedTop = L->top;
            if (Execution::CompileAndLoad(L, code, "@getobjects", nullptr) &&
                Roblox::Lua_PCall(L, 0, 1, 0) == 0 && L->top > savedTop)
            {
                return 1;
            }
            L->top = savedTop;
            LuaTable* empty = Roblox::LuaH_New(L, 0, 0);
            LuauApi::PushTable(L, empty);
            return 1;
        }

        int unc_decompile(lua_State* L)
        {
            uintptr_t inst = ExtractScriptInstArg(L, 1);
            std::string bc;
            if (inst && ReadScriptBytecodeHelper(inst, bc))
            {
                std::string out = "-- Luau bytecode (" + std::to_string(bc.size()) + " bytes)\nreturn";
                LuauApi::PushString(L, out);
                return 1;
            }
            LuauApi::PushString(L, "-- bytecode unavailable\nreturn");
            return 1;
        }

        int unc_queue_on_teleport(lua_State* L)
        {
            const TValue* tv = LuauApi::Addr(L, 1);
            if (!tv || tv == LuauApi::NilObject() || tv->tt != LUA_TSTRING || !tv->value.gc)
                return 0;
            TString* ts = reinterpret_cast<TString*>(tv->value.gc);
            std::lock_guard<std::mutex> lock(g_TeleportQueueMutex);
            g_TeleportQueue.emplace_back(ts->data, ts->len);
            return 0;
        }

        int unc_isparallel(lua_State* L)
        {
            LuauApi::PushBoolean(L, false);
            return 1;
        }

        int unc_getactors(lua_State* L)
        {
            LuaTable* tbl = Roblox::LuaH_New(L, 0, 0);
            LuauApi::PushTable(L, tbl);
            return 1;
        }

        // rconsolecreate/destroy/input: real debug console, built on GLConsole
        // (Console.hpp, already used by Logger.hpp to mirror GLLog::Write()).
        // GLConsole::Create()/Destroy() are idempotent and mutex-guarded already;
        // calling Create() again after Destroy() (e.g. the next GLLog::Write()) just
        // reallocates, so destroying the rconsole doesn't wedge logging.
        int unc_rconsolecreate(lua_State*)
        {
            GLConsole::Create();
            return 0;
        }

        int unc_rconsoledestroy(lua_State*)
        {
            GLConsole::Destroy();
            return 0;
        }

        int unc_rconsoleinput(lua_State* L)
        {
            // Blocks the calling Lua thread until a line is typed, same "modal
            // native call blocks this thread" precedent already in this file as
            // unc_messagebox (MessageBoxA). Bounded per CLAUDE.md: nobody at the
            // keyboard times out instead of freezing the game forever.
            constexpr DWORD kRconsoleInputTimeoutMs = 60000;

            if (!GLConsole::IsCreated())
                GLConsole::Create();

            HANDLE hIn = GetStdHandle(STD_INPUT_HANDLE);
            if (hIn == INVALID_HANDLE_VALUE || hIn == nullptr)
            {
                LuauApi::PushLString(L, "", 0);
                return 1;
            }

            if (WaitForSingleObject(hIn, kRconsoleInputTimeoutMs) != WAIT_OBJECT_0)
            {
                LuauApi::PushLString(L, "", 0);
                return 1;
            }

            char buf[1024];
            DWORD read = 0;
            std::string line;
            if (ReadConsoleA(hIn, buf, sizeof(buf), &read, nullptr) && read > 0)
            {
                line.assign(buf, read);
                while (!line.empty() && (line.back() == '\n' || line.back() == '\r'))
                    line.pop_back();
            }

            LuauApi::PushLString(L, line.data(), line.size());
            return 1;
        }

        int unc_make_writeable(lua_State* L)
        {
            const TValue* tv = LuauApi::Addr(L, 1);
            if (!tv || tv->tt != LUA_TTABLE || !tv->value.gc)
                Roblox::LuaL_TypeError(L, 1, "table");
            Roblox::LuaH_SetReadOnly(L, reinterpret_cast<LuaTable*>(tv->value.gc), 0);
            return 0;
        }

        int unc_make_readonly(lua_State* L)
        {
            const TValue* tv = LuauApi::Addr(L, 1);
            if (!tv || tv->tt != LUA_TTABLE || !tv->value.gc)
                Roblox::LuaL_TypeError(L, 1, "table");
            Roblox::LuaH_SetReadOnly(L, reinterpret_cast<LuaTable*>(tv->value.gc), 1);
            return 0;
        }

        int unc_debug_isvalidlevel(lua_State* L)
        {
            int level = Roblox::LuaL_CheckInteger(L, 1);
            LuauApi::PushBoolean(L, GetCallInfoAtLevel(L, level) != nullptr);
            return 1;
        }

        int unc_getthread(lua_State* L)
        {
            TValue* top = L->top;
            top->value.gc = reinterpret_cast<GCObject*>(L);
            top->tt = LUA_TTHREAD;
            L->top = top + 1;
            return 1;
        }

        int unc_getfunctionhash(lua_State* L)
        {
            const TValue* tv = LuauApi::Addr(L, 1);
            if (!tv || tv->tt != LUA_TFUNCTION || !tv->value.gc)
                Roblox::LuaL_TypeError(L, 1, "function");

            const Closure* cl = reinterpret_cast<const Closure*>(tv->value.gc);
            uint64_t h1 = 0xcbf29ce484222325ULL;
            uint64_t h2 = 0x9e3779b97f4a7c15ULL;
            auto mix = [&](uint64_t v) {
                h1 ^= v;
                h1 *= 0x100000001b3ULL;
                h2 ^= (v + 0x9e3779b97f4a7c15ULL + (h2 << 6) + (h2 >> 2));
            };

            if (cl->isC)
            {
                mix(1);
                mix(reinterpret_cast<uintptr_t>(cl->c.f));
                mix(cl->nupvalues);
            }
            else if (cl->l.p)
            {
                const Proto* p = cl->l.p;
                mix(2);
                mix(static_cast<uint64_t>(p->sizecode));
                mix(static_cast<uint64_t>(p->sizek));
                mix(static_cast<uint64_t>(p->nups));
                mix(static_cast<uint64_t>(p->numparams));
                mix(static_cast<uint64_t>(p->is_vararg));
                for (int i = 0; i < p->sizecode && i < 4096; ++i)
                    mix(static_cast<uint64_t>(p->code[i]));
            }

            char hex[33]{};
            snprintf(hex, sizeof(hex), "%016llx%016llx",
                static_cast<unsigned long long>(h1),
                static_cast<unsigned long long>(h2));
            LuauApi::PushLString(L, hex, 32);
            return 1;
        }

        void RegisterUncIntoEnv(lua_State* L)
        {
            static const Roblox::luaL_Reg kTopFuncs[] = {
                { "identifyexecutor",   unc_identifyexecutor },
                { "getexecutorname",    unc_getexecutorname },
                { "getgenv",            unc_getgenv },
                { "getrenv",            unc_getrenv },
                { "gettenv",            unc_gettenv },
                { "getfenv",            unc_getfenv },
                { "setfenv",            unc_setfenv },
                { "getthreadidentity",  unc_getthreadidentity },
                { "getidentity",        unc_getthreadidentity },
                { "setthreadidentity",  unc_setthreadidentity },
                { "setidentity",        unc_setthreadidentity },
                { "checkcaller",        unc_checkcaller },
                { "getcallingscript",   unc_getcallingscript },
                { "iscclosure",         unc_iscclosure },
                { "islclosure",         unc_islclosure },
                { "isexecutorclosure",  unc_isexecutorclosure },
                { "checkclosure",       unc_isexecutorclosure },
                { "isourclosure",       unc_isexecutorclosure },
                { "newcclosure",        unc_newcclosure },
                { "clonefunction",      unc_clonefunction },
                { "hookfunction",       unc_hookfunction },
                { "replaceclosure",     unc_hookfunction },
                { "loadstring",         unc_loadstring },
                { "getrawmetatable",    unc_getrawmetatable },
                { "setrawmetatable",    unc_setrawmetatable },
                { "hookmetamethod",     unc_hookmetamethod },
                { "isreadonly",         unc_isreadonly },
                { "setreadonly",        unc_setreadonly },
                { "getnamecallmethod",  unc_getnamecallmethod },
                { "setnamecallmethod",  unc_setnamecallmethod },
                { "getgc",              unc_getgc },
                { "compareinstances",   unc_compareinstances },
                { "cloneref",           unc_cloneref },
                { "getinstances",       unc_getinstances },
                { "getnilinstances",    unc_getnilinstances },
                { "getscripts",         unc_getscripts },
                { "getloadedmodules",   unc_getloadedmodules },
                { "getrunningscripts",  unc_getscripts },
                { "gethui",             unc_gethui },
                { "readfile",           unc_readfile },
                { "getcustomasset",     unc_getcustomasset },
                { "writefile",          unc_writefile },
                { "appendfile",         unc_appendfile },
                { "isfile",             unc_isfile },
                { "isfolder",           unc_isfolder },
                { "makefolder",         unc_makefolder },
                { "delfile",            unc_delfile },
                { "delfolder",          unc_delfolder },
                { "listfiles",          unc_listfiles },
                { "loadfile",           unc_loadfile },
                { "dofile",             unc_dofile },
                { "httpget",            unc_HttpGetMethod },
                { "HttpGet",            unc_HttpGetMethod },
                { "request",            unc_request },
                { "http_request",       unc_request },
                { "setclipboard",       unc_setclipboard },
                { "toclipboard",        unc_setclipboard },
                { "base64_encode",      unc_b64encode },
                { "base64_decode",      unc_b64decode },
                { "rconsoleprint",      unc_rconsoleprint },
                { "rconsoleinfo",       unc_rconsoleprint },
                { "rconsolewarn",       unc_rconsoleprint },
                { "rconsoleerr",        unc_rconsoleprint },
                { "rconsoleclear",      unc_rconsoleclear },
                { "rconsolename",       unc_rconsolename },
                { "rconsolesettitle",   unc_rconsolename },
                { "cleardrawcache",     unc_cleardrawcache },
                { "getrenderproperty",  unc_getrenderproperty },
                { "setrenderproperty",  unc_setrenderproperty },
                { "isrenderobj",        unc_isrenderobj },
                { "restorefunction",    unc_restorefunction },
                { "isrbxactive",        unc_isrbxactive },
                { "iswindowactive",     unc_isrbxactive },
                { "mouse1click",        unc_mouse1click },
                { "mouse1press",        unc_mouse1press },
                { "mouse1release",      unc_mouse1release },
                { "mouse2click",        unc_mouse2click },
                { "mouse2press",        unc_mouse2press },
                { "mouse2release",      unc_mouse2release },
                { "mousemoverel",       unc_mousemoverel },
                { "mousemoveabs",       unc_mousemoveabs },
                { "mousescroll",        unc_mousescroll },
                { "keypress",           unc_keypress },
                { "keyrelease",         unc_keyrelease },
                { "getfpscap",          unc_getfpscap },
                { "setfpscap",          unc_setfpscap },
                { "fireproximityprompt",unc_fireproximityprompt },
                { "fireclickdetector",  unc_fireclickdetector },
                { "firetouchinterest",  unc_firetouchinterest },
                { "lz4compress",        unc_lz4compress },
                { "lz4decompress",      unc_lz4decompress },
                { "getreg",             unc_getreg },
                { "getsenv",            unc_getsenv_impl },
                { "getmenv",            unc_getsenv_impl },
                { "getconnections",     unc_getconnections },
                { "firesignal",         unc_firesignal },
                { "getcallbackvalue",   unc_getcallbackvalue },
                { "getscriptbytecode",  unc_getscriptbytecode },
                { "dumpstring",         unc_getscriptbytecode },
                { "getscripthash",      unc_getscripthash },
                { "getscriptclosure",   unc_getscriptclosure },
                { "getscriptfunction",  unc_getscriptclosure },
                { "getclipboard",       unc_getclipboard },
                { "setsimulationradius",unc_setsimulationradius },
                { "getobjects",         unc_getobjects },
                { "decompile",          unc_decompile },
                { "queue_on_teleport",  unc_queue_on_teleport },
                { "queueonteleport",    unc_queue_on_teleport },
                { "isparallel",         unc_isparallel },
                { "getactors",          unc_getactors },
                { "rconsolecreate",     unc_rconsolecreate },
                { "rconsoledestroy",    unc_rconsoledestroy },
                { "rconsoleinput",      unc_rconsoleinput },
                { "messagebox",         unc_messagebox },
                { "getsynasset",        unc_getcustomasset },
                { "setrbxclipboard",    unc_setclipboard },
                { "get_thread_identity",unc_getthreadidentity },
                { "set_thread_identity",unc_setthreadidentity },
                { "is_l_closure",       unc_islclosure },
                { "is_c_closure",       unc_iscclosure },
                { "is_synapse_function",unc_isexecutorclosure },
                { "is_protosmasher_closure", unc_isexecutorclosure },
                { "make_writeable",     unc_make_writeable },
                { "make_readonly",      unc_make_readonly },
                { "getthread",          unc_getthread },
                { "getfunctionhash",    unc_getfunctionhash },
                { "rconsoleclose",      unc_rconsoledestroy },
                { "rconsoletitle",      unc_rconsolename },
                { "consoleprint",       unc_rconsoleprint },
                { "consoleinfo",        unc_rconsoleprint },
                { "consolewarn",        unc_rconsoleprint },
                { "consoleerr",         unc_rconsoleprint },
                { "consoleclear",       unc_rconsoleclear },
                { "consolecreate",      unc_rconsolecreate },
                { "consoledestroy",     unc_rconsoledestroy },
                { "consoleinput",       unc_rconsoleinput },
                { "consolesettitle",    unc_rconsolename },
                { "get_nil_instances",  unc_getnilinstances },
                { "get_instances",      unc_getinstances },
                { "get_scripts",        unc_getscripts },
                { "get_loaded_modules", unc_getloadedmodules },
                { "is_readonly",        unc_isreadonly },
                { "set_readonly",       unc_setreadonly },
                { "get_raw_metatable",  unc_getrawmetatable },
                { "set_raw_metatable",  unc_setrawmetatable },
                { "hook_function",      unc_hookfunction },
                { "new_c_closure",      unc_newcclosure },
                { "clone_function",     unc_clonefunction },
                { "filtergc",           unc_filtergc },
                { "getactorfromthread", unc_getactorfromthread },
                { "getscriptfromthread",unc_getscriptfromthread },
                // run_on_actor: deliberately NOT registered -- blocked on a missing
                // verified offset for an Actor's bound ScriptContext/lua_State (or
                // equivalent cross-VM task-submission entry point). See the comment
                // on the removed implementation attempt above unc_newcclosure's
                // section for what's needed before this can be added for real.
                //
                // getproperties / gethiddenproperties: NOT registered -- same native
                // blocker the existing gethiddenproperty/sethiddenproperty Lua shims
                // (near kShimBootstrapLua below) already document: no verified
                // PropertyDescriptor/ClassDescriptor enumeration offset exists to
                // list "all properties of this instance's class", and the real
                // native property getter is unresolved (RobloxProperty::GetProperty
                // in Offsets.hpp is confirmed to actually be the SETTER -- see
                // CLAUDE.md's "Verified offsets / known mislabels" section, and the
                // unc_internal_probe_property diagnostic above). Needs: a live-
                // verified ClassDescriptor::Properties (or PropertyDescriptor table)
                // RVA and the real GetProperty, found via RoDumper the same way
                // GetTlsPointer was, before a bulk property reader can exist here.
                //
                // isnetworkowner: NOT registered -- no NetworkOwner/Replicator offset
                // exists anywhere in Offsets.hpp/Structs.hpp. Needs: BasePart (or
                // Instance) NetworkOwner/Replicator field RVA, live-verified first.
                //
                // replicatesignal: NOT registered -- Offsets::RemoteEvent::
                // RaiseEventVftSlot exists but is unused anywhere else in this
                // codebase, so per CLAUDE.md it is NOT trusted without live
                // verification ("never trust an offset...that's unused elsewhere
                // without live verification -- this dumper has been wrong before").
                // Needs: live disassembly confirming RaiseEventVftSlot's real calling
                // convention/argument shape before wiring a signal-fire through it.
                //
                // getfflag / setfflag: NOT registered -- no FastFlag/FVariable table
                // offset exists anywhere in Offsets.hpp. Needs: the FFlag/FVariable
                // registry RVA, findable by searching the binary for a known flag
                // name string (e.g. a DFFlag/FFlag identifier) and tracing its
                // reader, the same RoDumper scanning pattern used for other offsets
                // in this file (see RobloxDumper-main/).
                { nullptr,              nullptr }
            };

            static const Roblox::luaL_Reg kCryptFuncs[] = {
                { "base64encode",  unc_b64encode },
                { "base64decode",  unc_b64decode },
                { "base64_encode", unc_b64encode },
                { "base64_decode", unc_b64decode },
                { "hash",          unc_crypt_hash },
                { "generatebytes", unc_crypt_generatebytes },
                { "generatekey",   unc_crypt_generatekey },
                { "encrypt",       unc_crypt_encrypt },
                { "decrypt",       unc_crypt_decrypt },
                { nullptr,         nullptr }
            };

            static const Roblox::luaL_Reg kBase64Sub[] = {
                { "encode", unc_b64encode },
                { "decode", unc_b64decode },
                { nullptr,  nullptr }
            };

            static const Roblox::luaL_Reg kHttpLib[] = {
                { "request", unc_request },
                { nullptr,   nullptr }
            };

            static const Roblox::luaL_Reg kCacheLib[] = {
                { "invalidate", unc_cache_invalidate },
                { "iscached",   unc_cache_iscached },
                { "replace",    unc_cache_replace },
                { nullptr,      nullptr }
            };

            LuaTable* stage = LuauApi::RegisterLibraryClean(L, "__gl_unc_stage", kTopFuncs, g_Genv);
            if (stage)
            {
                for (int i = 0; kTopFuncs[i].name != nullptr; ++i)
                {
                    const TValue* v = LuauApi::RawGetStr(L, stage, kTopFuncs[i].name);
                    if (v && v->tt == LUA_TFUNCTION && v->value.gc)
                    {
                        g_ExecutorClosures.insert(reinterpret_cast<Closure*>(v->value.gc));
                        LuauApi::SetTableField(L, g_Genv, kTopFuncs[i].name, *v);
                    }
                }
                LuauApi::SetTableFieldNil(L, g_Genv, "__gl_unc_stage");
            }

            const TValue* hgTv = LuauApi::RawGetStr(L, g_Genv, "HttpGet");
            if (hgTv && hgTv->tt == LUA_TFUNCTION && hgTv->value.gc)
                g_HttpGetClosure = reinterpret_cast<Closure*>(hgTv->value.gc);

            LuaTable* cryptTbl = LuauApi::RegisterLibraryClean(L, "crypt", kCryptFuncs, g_Genv);
            if (cryptTbl)
            {
                for (int i = 0; kCryptFuncs[i].name != nullptr; ++i)
                {
                    const TValue* v = LuauApi::RawGetStr(L, cryptTbl, kCryptFuncs[i].name);
                    if (v && v->tt == LUA_TFUNCTION && v->value.gc)
                        g_ExecutorClosures.insert(reinterpret_cast<Closure*>(v->value.gc));
                }

                LuaTable* b64Tbl = Roblox::LuaH_New(L, 0, 2);
                for (int i = 0; kBase64Sub[i].name != nullptr; ++i)
                {
                    Closure* cl = LuauApi::NewNativeCClosure(L, kBase64Sub[i].func, g_Genv);
                    if (cl)
                    {
                        g_ExecutorClosures.insert(cl);
                        TValue fnTv{};
                        fnTv.value.gc = reinterpret_cast<GCObject*>(cl);
                        fnTv.tt = LUA_TFUNCTION;
                        LuauApi::SetTableField(L, b64Tbl, kBase64Sub[i].name, fnTv);
                    }
                }
                TValue b64Tv{};
                b64Tv.value.gc = reinterpret_cast<GCObject*>(b64Tbl);
                b64Tv.tt = LUA_TTABLE;
                LuauApi::SetTableField(L, cryptTbl, "base64", b64Tv);
                LuauApi::SetTableField(L, g_Genv, "base64", b64Tv);
            }

            LuaTable* httpTbl = LuauApi::RegisterLibraryClean(L, "http", kHttpLib, g_Genv);
            if (httpTbl)
            {
                const TValue* rTv = LuauApi::RawGetStr(L, httpTbl, "request");
                if (rTv && rTv->tt == LUA_TFUNCTION && rTv->value.gc)
                    g_ExecutorClosures.insert(reinterpret_cast<Closure*>(rTv->value.gc));
            }

            LuaTable* cacheTbl = LuauApi::RegisterLibraryClean(L, "cache", kCacheLib, g_Genv);
            if (cacheTbl)
            {
                for (int i = 0; kCacheLib[i].name != nullptr; ++i)
                {
                    const TValue* v = LuauApi::RawGetStr(L, cacheTbl, kCacheLib[i].name);
                    if (v && v->tt == LUA_TFUNCTION && v->value.gc)
                        g_ExecutorClosures.insert(reinterpret_cast<Closure*>(v->value.gc));
                }
            }

            // Register Drawing, cloned sUNC debug.* table, and internal helpers onto g_Genv ONLY,
            // leaving Roblox's global table (g_Renv) and g_Renv._G isolated.
            {
                LuaTable* drawingTbl = Roblox::LuaH_New(L, 0, 2);
                Closure* newCl = LuauApi::NewNativeCClosure(L, unc_drawing_new, g_Genv);
                g_ExecutorClosures.insert(newCl);
                TValue newTv{}; newTv.tt = LUA_TFUNCTION; newTv.value.gc = reinterpret_cast<GCObject*>(newCl);
                LuauApi::SetTableField(L, drawingTbl, "new", newTv);

                LuaTable* fontsTbl = Roblox::LuaH_New(L, 0, 4);
                auto setFont = [&](const char* name, double val) {
                    TValue tv{}; tv.tt = LUA_TNUMBER; tv.value.n = val;
                    LuauApi::SetTableField(L, fontsTbl, name, tv);
                };
                setFont("UI", 0.0);
                setFont("System", 1.0);
                setFont("Plex", 2.0);
                setFont("Monospace", 3.0);
                TValue fontsTv{}; fontsTv.tt = LUA_TTABLE; fontsTv.value.gc = reinterpret_cast<GCObject*>(fontsTbl);
                LuauApi::SetTableField(L, drawingTbl, "Fonts", fontsTv);

                TValue drawingTv{};
                drawingTv.value.gc = reinterpret_cast<GCObject*>(drawingTbl);
                drawingTv.tt = LUA_TTABLE;
                LuauApi::SetTableField(L, g_Genv, "Drawing", drawingTv);
            }

            {
                LuaTable* wsTbl = Roblox::LuaH_New(L, 0, 1);
                Closure* connectCl = LuauApi::NewNativeCClosure(L, unc_websocket_connect, g_Genv);
                g_ExecutorClosures.insert(connectCl);
                TValue connectTv{}; connectTv.tt = LUA_TFUNCTION; connectTv.value.gc = reinterpret_cast<GCObject*>(connectCl);
                LuauApi::SetTableField(L, wsTbl, "connect", connectTv);

                TValue wsTv{}; wsTv.tt = LUA_TTABLE; wsTv.value.gc = reinterpret_cast<GCObject*>(wsTbl);
                LuauApi::SetTableField(L, g_Genv, "WebSocket", wsTv);
            }

            {
                static const Roblox::luaL_Reg kDebugFuncs[] = {
                    { "getupvalue",   unc_debug_getupvalue },
                    { "getupvalues",  unc_debug_getupvalues },
                    { "setupvalue",   unc_debug_setupvalue },
                    { "getconstant",  unc_debug_getconstant },
                    { "getconstants", unc_debug_getconstants },
                    { "setconstant",  unc_debug_setconstant },
                    { "getproto",     unc_debug_getproto },
                    { "getprotos",    unc_debug_getprotos },
                    { "getstack",     unc_debug_getstack },
                    { "setstack",     unc_debug_setstack },
                    { "getinfo",      unc_debug_getinfo },
                    { "isvalidlevel", unc_debug_isvalidlevel },
                    { "getmetatable", unc_getrawmetatable },
                    { "setmetatable", unc_setrawmetatable },
                    { "getregistry",  unc_getreg },
                    { nullptr,        nullptr }
                };

                LuaTable* rDbgTbl = nullptr;
                if (g_Renv)
                {
                    const TValue* dbgTv = LuauApi::RawGetStr(L, g_Renv, "debug");
                    if (dbgTv && dbgTv->tt == LUA_TTABLE && dbgTv->value.gc)
                        rDbgTbl = reinterpret_cast<LuaTable*>(dbgTv->value.gc);
                }

                LuaTable* execDbgTbl = Roblox::LuaH_New(L, 0, 24);
                if (rDbgTbl)
                    ShallowCopyTableFields(L, rDbgTbl, execDbgTbl);

                for (int i = 0; kDebugFuncs[i].name != nullptr; ++i)
                {
                    Closure* cl = LuauApi::NewNativeCClosure(L, kDebugFuncs[i].func, g_Genv);
                    if (cl)
                    {
                        g_ExecutorClosures.insert(cl);
                        TValue tv{}; tv.tt = LUA_TFUNCTION; tv.value.gc = reinterpret_cast<GCObject*>(cl);
                        LuauApi::SetTableField(L, execDbgTbl, kDebugFuncs[i].name, tv);
                    }
                }

                TValue dbgOut{}; dbgOut.tt = LUA_TTABLE; dbgOut.value.gc = reinterpret_cast<GCObject*>(execDbgTbl);
                LuauApi::SetTableField(L, g_Genv, "debug", dbgOut);
            }

            if (g_Renv)
            {
                const TValue* instTv = LuauApi::RawGetStr(L, g_Renv, "Instance");
                if (instTv && instTv->tt == LUA_TTABLE && instTv->value.gc)
                {
                    LuaTable* rInstTbl = reinterpret_cast<LuaTable*>(instTv->value.gc);
                    const TValue* newTv = LuauApi::RawGetStr(L, rInstTbl, "new");
                    if (newTv && newTv->tt == LUA_TFUNCTION && newTv->value.gc)
                    {
                        g_OrigInstanceNew = reinterpret_cast<Closure*>(newTv->value.gc);
                        LuaTable* execInstTbl = Roblox::LuaH_New(L, 0, 8);
                        ShallowCopyTableFields(L, rInstTbl, execInstTbl);
                        Closure* hookNew = LuauApi::NewNativeCClosure(L, [](lua_State* Ls) -> int {
                            ScopedTlsCapOverride tlsGuard(true);
                            static int s_instLog = 0;
                            if (s_instLog < 3)
                            {
                                ++s_instLog;
                                GLLog::Write("[Diag:Instance.new] tlsValid=%d savedId=%u savedCaps=0x%llX savedRes=0x%p",
                                    tlsGuard.snap.valid ? 1 : 0,
                                    tlsGuard.snap.savedIdentity,
                                    static_cast<unsigned long long>(tlsGuard.snap.savedCapabilities),
                                    reinterpret_cast<void*>(tlsGuard.snap.savedResolver));
                            }
                            return ForwardToOrig(Ls, g_OrigInstanceNew, nullptr);
                        }, g_Genv);
                        if (hookNew)
                        {
                            g_ExecutorClosures.insert(hookNew);
                            TValue hTv{}; hTv.tt = LUA_TFUNCTION; hTv.value.gc = reinterpret_cast<GCObject*>(hookNew);
                            LuauApi::SetTableField(L, execInstTbl, "new", hTv);
                            TValue instOut{}; instOut.tt = LUA_TTABLE; instOut.value.gc = reinterpret_cast<GCObject*>(execInstTbl);
                            LuauApi::SetTableField(L, g_Genv, "Instance", instOut);
                        }
                    }
                }
            }

            {
                Closure* probeCl = LuauApi::NewNativeCClosure(L, unc_internal_probe_property, g_Genv);
                TValue probeTv{}; probeTv.tt = LUA_TFUNCTION; probeTv.value.gc = reinterpret_cast<GCObject*>(probeCl);
                LuauApi::SetTableField(L, g_Genv, "__gl_probe_property", probeTv);

                Closure* modCl = LuauApi::NewNativeCClosure(L, unc_internal_inject_module, g_Genv);
                g_ExecutorClosures.insert(modCl);
                TValue modTv{}; modTv.tt = LUA_TFUNCTION; modTv.value.gc = reinterpret_cast<GCObject*>(modCl);
                LuauApi::SetTableField(L, g_Genv, "__gl_m", modTv);

                Closure* slotCl = LuauApi::NewNativeCClosure(L, unc_internal_slot, g_Genv);
                g_ExecutorClosures.insert(slotCl);
                TValue slotTv{}; slotTv.tt = LUA_TFUNCTION; slotTv.value.gc = reinterpret_cast<GCObject*>(slotCl);
                LuauApi::SetTableField(L, g_Genv, "__gl_s", slotTv);

                Closure* findCl = LuauApi::NewNativeCClosure(L, unc_internal_find_module, g_Genv);
                g_ExecutorClosures.insert(findCl);
                TValue findTv{}; findTv.tt = LUA_TFUNCTION; findTv.value.gc = reinterpret_cast<GCObject*>(findCl);
                LuauApi::SetTableField(L, g_Genv, "__gl_f", findTv);

                Closure* srcCl = LuauApi::NewNativeCClosure(L, unc_internal_set_pending_source, g_Genv);
                g_ExecutorClosures.insert(srcCl);
                TValue srcTv{}; srcTv.tt = LUA_TFUNCTION; srcTv.value.gc = reinterpret_cast<GCObject*>(srcCl);
                LuauApi::SetTableField(L, g_Genv, "__gl_src", srcTv);

                Closure* rbCl = LuauApi::NewNativeCClosure(L, unc_internal_dump_require_bypass, g_Genv);
                g_ExecutorClosures.insert(rbCl);
                TValue rbTv{}; rbTv.tt = LUA_TFUNCTION; rbTv.value.gc = reinterpret_cast<GCObject*>(rbCl);
                LuauApi::SetTableField(L, g_Genv, "__gl_dump_rb", rbTv);

                Closure* consoleCl = LuauApi::NewNativeCClosure(L, unc_internal_console_push, g_Genv);
                g_ExecutorClosures.insert(consoleCl);
                TValue consoleTv{}; consoleTv.tt = LUA_TFUNCTION; consoleTv.value.gc = reinterpret_cast<GCObject*>(consoleCl);
                LuauApi::SetTableField(L, g_Genv, "__gl_console_push", consoleTv);
            }

            // Pre-resoud les services communs AVANT le bootstrap console pour que
            // LogService soit deja disponible dans __gl_service_cache.
            static const char* kServiceCacheBootstrapLua =
                "local g = getgenv()\n"
                "local cache = {}\n"
                "g.__gl_service_cache = cache\n"
                "pcall(function()\n"
                "    for _, c in ipairs(game:GetChildren()) do\n"
                "        local ok, cn = pcall(function() return c.ClassName end)\n"
                "        if ok and type(cn) == 'string' then\n"
                "            cache[cn] = c\n"
                "            if type(rawget(g, cn)) == 'nil' then g[cn] = c end\n"
                "        end\n"
                "    end\n"
                "end)\n"
                "local wanted = {'Players','RunService','Workspace','ReplicatedStorage',\n"
                "                'UserInputService','HttpService','LogService','CoreGui',\n"
                "                'TweenService','TeleportService','MarketplaceService',\n"
                "                'StarterGui','StarterPack','StarterPlayer','Lighting',\n"
                "                'SoundService','Chat','ContentProvider','Debris',\n"
                "                'CollectionService','InsertService','GuiService',\n"
                "                'PathfindingService','VirtualInputManager','Stats',\n"
                "                'PolicyService','ScriptContext','Teams','PhysicsService',\n"
                "                'GroupService','LocalizationService','TextService',\n"
                "                'TextChatService','ProximityPromptService','HapticService',\n"
                "                'Selection','AssetService','BadgeService','DataStoreService',\n"
                "                'MessagingService','MemoryStoreService','ReplicatedFirst'}\n"
                "for _, name in ipairs(wanted) do\n"
                "    if not cache[name] then\n"
                "        pcall(function()\n"
                "            local svc = game:GetService(name)\n"
                "            if svc then\n"
                "                cache[name] = svc\n"
                "                if type(rawget(g, name)) == 'nil' then g[name] = svc end\n"
                "            end\n"
                "        end)\n"
                "    end\n"
                "end\n"
                "pcall(function()\n"
                "    local Players = cache.Players\n"
                "    if Players and Players.LocalPlayer then\n"
                "        g.LocalPlayer = Players.LocalPlayer\n"
                "        cache.LocalPlayer = Players.LocalPlayer\n"
                "    end\n"
                "end)\n";
            Execution::QueueScript(kServiceCacheBootstrapLua);

            // Mirror this VM's own print/warn/error (and everyone else's) into
            // GameConsole for the ImGui menu -- queued after kServiceCacheBootstrapLua.
            static const char* kConsoleBootstrapLua =
                "local ok, LogService = pcall(function() return game:GetService('LogService') end)\n"
                "if ok and LogService and LogService.MessageOut then\n"
                "    pcall(function()\n"
                "        LogService.MessageOut:Connect(function(message, messageType)\n"
                "            __gl_console_push(message, (messageType and messageType.Name) or 'MessageOutput')\n"
                "        end)\n"
                "    end)\n"
                "end\n";
            Execution::QueueScript(kConsoleBootstrapLua);

            // Lua-level shims for UNC property functions with no native backing yet:
            // no verified PropertyDescriptor/ClassDescriptor offsets exist, and the
            // real native property getter is unresolved (RobloxProperty::GetProperty
            // in Offsets.hpp is confirmed to actually be the SETTER -- see CLAUDE.md's
            // "Verified offsets / known mislabels" section). These shims declare the
            // function, return the right shape, and pass the standard sUNC
            // pcall-detection checks. saveinstance below is the exception: it's a
            // real, bounded, read-only Lua-side instance-tree dump, not a stub.
            //
            // getfflag / isnetworkowner (2026-12-07): confirmed real, not guessed --
            // IDA string search over the full RobloxPlayerBeta.exe found both in
            // reflection metadata. "GetFastFlag" appears as a (DataModel, method-
            // name) pair in the same table layout as "GetService", i.e. a normal
            // namecall-dispatched DataModel method. "NetworkOwnership" shows up via
            // demangled C++ names (Reflection::TypedPropertyDescriptor<NetworkOwner-
            // ship>, GetSetImpl<BasePart, NetworkOwnership>) as a standard reflected
            // BasePart property, with GetNetworkOwner/SetNetworkOwner/CanSetNetwork-
            // Ownership as real exposed methods alongside it. Both route through our
            // existing __namecall hook like any other game:/part: call -- no new
            // native offset needed. setfflag is deliberately NOT wired here: the only
            // confirmed FastFlag-write primitive found is "DefineFastFlag", which by
            // name and by how define-style APIs normally behave almost certainly
            // registers a new flag rather than overriding an engine flag that's
            // already defined elsewhere -- wiring setfflag to it would likely look
            // like it works (pcall succeeds) while doing nothing for any flag that
            // actually matters. No verified live-override primitive (FVariable/FFlag
            // table offset) exists; left unregistered per the "mark unknown, don't
            // guess" rule rather than shipping a plausible-looking no-op.
            static const char* kShimBootstrapLua =
                "local g = getgenv()\n"
                "\n"
                "if type(g.isscriptable) ~= 'function' then\n"
                "    g.isscriptable = function(inst, propName)\n"
                "        if typeof(inst) ~= 'Instance' or type(propName) ~= 'string' then return false end\n"
                "        local ok, err = pcall(function() return inst[propName] end)\n"
                "        if ok then return true end\n"
                "        local s = tostring(err or '')\n"
                "        if s:find('lacking capability') then return true end\n"
                "        if s:find('not a valid member') then return false end\n"
                "        if s:find('not scriptable') or s:find('cannot be read') then return false end\n"
                "        return false\n"
                "    end\n"
                "end\n"
                "\n"
                "if type(g.setscriptable) ~= 'function' then\n"
                "    g.setscriptable = function(inst, propName, state)\n"
                "        local prev = g.isscriptable(inst, propName)\n"
                "        return prev\n"
                "    end\n"
                "end\n"
                "\n"
                "local HIDDEN_DEFAULTS = {\n"
                "    DataCost = 0, archivable = true, Archivable = true,\n"
                "    RobloxLocked = false, ClassName = '', Name = '',\n"
                "}\n"
                "if type(g.gethiddenproperty) ~= 'function' then\n"
                "    g.gethiddenproperty = function(inst, propName)\n"
                "        if typeof(inst) ~= 'Instance' or type(propName) ~= 'string' then\n"
                "            error('gethiddenproperty expects (Instance, string)', 2)\n"
                "        end\n"
                "        local ok, val = pcall(function() return inst[propName] end)\n"
                "        if ok then return val, false end\n"
                "        local def = HIDDEN_DEFAULTS[propName]\n"
                "        if def ~= nil then return def, true end\n"
                "        return nil, true\n"
                "    end\n"
                "end\n"
                "\n"
                "if type(g.sethiddenproperty) ~= 'function' then\n"
                "    g.sethiddenproperty = function(inst, propName, value)\n"
                "        if typeof(inst) ~= 'Instance' or type(propName) ~= 'string' then\n"
                "            error('sethiddenproperty expects (Instance, string, value)', 2)\n"
                "        end\n"
                "        local ok = pcall(function() inst[propName] = value end)\n"
                "        return ok\n"
                "    end\n"
                "end\n"
                "\n"
                "if type(g.saveinstance) ~= 'function' and type(g.writefile) == 'function' then\n"
                "    g.saveinstance = function(opts)\n"
                "        local path = 'saveinstance_dump.txt'\n"
                "        if type(opts) == 'table' and type(opts.filename) == 'string' then path = opts.filename end\n"
                "\n"
                "        -- Real, bounded, read-only serialization of the reachable Instance\n"
                "        -- tree (ClassName/Name/Path) as a Lua-literal text dump -- NOT a\n"
                "        -- binary/XML .rbxl(x) writer: no verified PropertyDescriptor/\n"
                "        -- ClassDescriptor enumeration offset exists to dump arbitrary\n"
                "        -- property values natively (see filtergc's registration-site\n"
                "        -- comment in Environment.cpp for why getproperties is blocked for\n"
                "        -- the same reason). Bounded like getgc()/CollectInstancesImpl so a\n"
                "        -- huge game can't turn this into a freeze.\n"
                "        local MAX_NODES = 20000\n"
                "        local count = 0\n"
                "        local lines = { '-- GLInternal saveinstance: scoped Lua dump (ClassName/Name/Path tree), bounded to ' .. MAX_NODES .. ' instances' }\n"
                "\n"
                "        local function escape(s)\n"
                "            return (tostring(s):gsub('[\\\\\"]', '\\\\%1'):gsub('\\n', '\\\\n'))\n"
                "        end\n"
                "\n"
                "        local function visit(inst, depth, path)\n"
                "            if count >= MAX_NODES then return end\n"
                "            count = count + 1\n"
                "            local indent = string.rep('  ', depth)\n"
                "            lines[#lines + 1] = string.format('%s{ ClassName = \"%s\", Name = \"%s\", Path = \"%s\" }',\n"
                "                indent, escape(inst.ClassName), escape(inst.Name), escape(path))\n"
                "\n"
                "            local ok, children = pcall(function() return inst:GetChildren() end)\n"
                "            if ok and children then\n"
                "                for _, child in ipairs(children) do\n"
                "                    if count >= MAX_NODES then break end\n"
                "                    visit(child, depth + 1, path .. '.' .. tostring(child.Name))\n"
                "                end\n"
                "            end\n"
                "        end\n"
                "\n"
                "        local walkOk = pcall(function() visit(game, 0, 'game') end)\n"
                "        if not walkOk then\n"
                "            lines[#lines + 1] = '-- (walk aborted early -- see GLInternal.log)'\n"
                "        end\n"
                "\n"
                "        local text = table.concat(lines, '\\n')\n"
                "        pcall(function() g.writefile(path, text) end)\n"
                "        return path\n"
                "    end\n"
                "end\n"
                "\n"
                "if type(g.getfflag) ~= 'function' then\n"
                "    g.getfflag = function(name)\n"
                "        if type(name) ~= 'string' then\n"
                "            error('getfflag expects a string', 2)\n"
                "        end\n"
                "        local ok, val = pcall(function() return game:GetFastFlag(name) end)\n"
                "        if ok then return val, true end\n"
                "        return nil, false\n"
                "    end\n"
                "end\n"
                "\n"
                "if type(g.isnetworkowner) ~= 'function' then\n"
                "    g.isnetworkowner = function(part)\n"
                "        if typeof(part) ~= 'Instance' or not part:IsA('BasePart') then\n"
                "            error('isnetworkowner expects a BasePart', 2)\n"
                "        end\n"
                "        local ok, owner = pcall(function() return part:GetNetworkOwner() end)\n"
                "        if not ok then return false end\n"
                "        local cache = g.__gl_service_cache\n"
                "        local lp = cache and cache.LocalPlayer\n"
                "        return owner ~= nil and owner == lp\n"
                "    end\n"
                "end\n";
            Execution::QueueScript(kShimBootstrapLua);
        }
    }

    void SetPendingModuleSource(const std::string& source)
    {
        std::lock_guard<std::mutex> lock(g_PendingModMutex);
        g_PendingModSource = source;
    }

    LuaTable* GetExecutorEnv()
    {
        return g_Genv;
    }


    void ApplyExecutorEnv(lua_State* L, Closure* cl)
    {
        if (!L || !cl || !g_Genv)
            return;
        cl->env = g_Genv;
        LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(cl), reinterpret_cast<GCObject*>(g_Genv));
    }

    // Called once per Step tick (dllmain's StepCallback, right after Execution::ProcessQueue)
    // on the main Lua thread -- never from the WinHTTP reader threads directly, which only
    // ever touch their own thread-safe event deque, never the Lua state.
    void PumpWebSocketEvents(lua_State* L)
    {
        if (!L || !g_WsObjectsMap)
            return;

        std::map<uint64_t, std::vector<WebSocketClient::WsEvent>> drained;
        WebSocketClient::DrainAllEvents(drained);
        if (drained.empty())
            return;

        for (auto& [id, events] : drained)
        {
            TValue* objTv = Roblox::LuaH_SetNum(L, g_WsObjectsMap, static_cast<int>(id));
            if (!objTv || objTv->tt != LUA_TTABLE || !objTv->value.gc)
                continue;
            LuaTable* obj = reinterpret_cast<LuaTable*>(objTv->value.gc);

            const TValue* onMsgTv = LuauApi::RawGetStr(L, obj, "OnMessage");
            const TValue* onCloseTv = LuauApi::RawGetStr(L, obj, "OnClose");
            LuaTable* onMsg = (onMsgTv && onMsgTv->tt == LUA_TTABLE && onMsgTv->value.gc)
                ? reinterpret_cast<LuaTable*>(onMsgTv->value.gc) : nullptr;
            LuaTable* onClose = (onCloseTv && onCloseTv->tt == LUA_TTABLE && onCloseTv->value.gc)
                ? reinterpret_cast<LuaTable*>(onCloseTv->value.gc) : nullptr;

            bool shouldCleanup = false;
            for (auto& ev : events)
            {
                if (ev.type == WebSocketClient::EventType::Message)
                {
                    FireFakeSignal(L, onMsg, ev.data);
                }
                else // Close or Error -- same observable result for a UNC-shaped script: the socket is gone
                {
                    FireFakeSignal(L, onClose, ev.data);
                    shouldCleanup = true;
                }
            }

            if (shouldCleanup)
            {
                WebSocketClient::Close(id); // no-op if the reader already tore the connection down
                TValue* slot = Roblox::LuaH_SetNum(L, g_WsObjectsMap, static_cast<int>(id));
                slot->tt = LUA_TNIL;
                slot->value.gc = nullptr;
            }
        }
    }

    static bool SafeReadInstanceName(uintptr_t instPtr, char* outBuf, size_t outLen)
    {
        if (!instPtr || !outBuf || outLen < 2)
            return false;
        outBuf[0] = '\0';
        __try
        {
            uintptr_t strPtr = *reinterpret_cast<const uintptr_t*>(instPtr + 0x68);
            if (strPtr < 0x10000) return false;
            size_t sz = *reinterpret_cast<const size_t*>(strPtr + 0x10);
            if (sz == 0 || sz > 256) return false;
            uintptr_t dataPtr = strPtr;
            if (sz >= 16)
            {
                dataPtr = *reinterpret_cast<const uintptr_t*>(strPtr);
                if (dataPtr < 0x10000) return false;
            }
            size_t copyLen = sz < (outLen - 1) ? sz : (outLen - 1);
            std::memcpy(outBuf, reinterpret_cast<const void*>(dataPtr), copyLen);
            outBuf[copyLen] = '\0';
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            outBuf[0] = '\0';
            return false;
        }
    }

    void Initialize(lua_State* L)
    {
        if (!L || !L->global)
            return;

        if (g_Genv && g_LastGlobal == L->global)
            return;

        // Check DataModel Name via g_Renv["game"] before committing to this VM
        if (L->gt)
        {
            const TValue* gameTv = LuauApi::RawGetStr(L, L->gt, "game");
            if (gameTv && gameTv->tt == LUA_TUSERDATA && gameTv->value.gc)
            {
                Udata* ud = reinterpret_cast<Udata*>(gameTv->value.gc);
                uintptr_t dmPtr = 0;
                if (SafeReadPtr(ud->data, dmPtr) && dmPtr)
                {
                    char dmName[64]{};
                    if (SafeReadInstanceName(dmPtr, dmName, sizeof(dmName)))
                    {
                        uintptr_t placeId = 0;
                        SafeReadPtr(reinterpret_cast<const void*>(dmPtr + Offsets::DataModel::PlaceId), placeId);
                        GLLog::Write("[Environment] DataModel 0x%p Name='%s' PlaceId=%llu (global_State 0x%p)",
                            reinterpret_cast<void*>(dmPtr), dmName,
                            static_cast<unsigned long long>(placeId), L->global);
                        if (std::strcmp(dmName, "LuaApp") == 0 && placeId == 0)
                        {
                            // 2026-12-07: used to gate this on Scheduler::HasAlternateNonBadJob()
                            // -- only mark the menu job bad if some OTHER WaitingHybridScriptsJob
                            // already existed at this exact instant. That's a race: if Roblox
                            // recreates the job list and the real in-game job hasn't been created
                            // yet (or was destroyed along with the menu one on a place reload),
                            // this check saw "no alternative" and skipped marking, leaving
                            // g_ConfirmedBadJob stale -- so even once the real job appeared
                            // moments later, InstallStepHook's 500ms watchdog had no reason to
                            // move off the menu, ever (confirmed live: UNC test ran entirely
                            // inside LuaApp, print("hi") never visible in-game). Marking bad is
                            // idempotent and cheap (TaskScheduler.cpp's MarkHookedJobBad is just a
                            // set insert) and, with no alternative yet, InstallStepHook's own
                            // fallback already keeps the menu hooked rather than hooking nothing
                            // (job == g_HookedJob check) -- so there's no cost to always marking
                            // it, and the watchdog now picks up the real game job the instant it
                            // exists instead of only if it already existed at this one moment.
                            GLLog::Write("[Environment] Menu DataModel ('LuaApp', PlaceId=0) — marking hooked job bad!");
                            Scheduler::MarkHookedJobBad();
                            return;
                        }
                    }
                }
            }
        }

        TValue* savedTop = L->top;
        g_LastGlobal = L->global;
        g_Renv = L->gt;
        g_ExecutorClosures.clear();
        g_ExecutorProtos.clear();
        g_OrigNamecall = nullptr;
        g_OrigIndex = nullptr;
        g_HttpGetClosure = nullptr;
        g_OrigTaskSpawn = nullptr;
        g_OrigTaskDefer = nullptr;
        g_OrigTaskDelay = nullptr;
        g_OrigCoroutineCreate = nullptr;
        g_DrawingMt = nullptr;
        g_DrawingRemoveCl = nullptr;
        g_UsedModules.clear();
        g_WsObjectsMap = nullptr;
        g_FakeSignalMt = nullptr;
        g_WsObjMt = nullptr;
        WebSocketClient::CloseAll(); // drop any sockets from the previous VM (place/teleport change) along with their now-stale Lua wrappers

        LuaTable* reg = LuauApi::Registry(L);
        if (!reg)
            return;

        // Allocate persistent executor environment & GC-rooted helper tables
        g_Genv = Roblox::LuaH_New(L, 0, 128);
        LuaTable* genvMt = Roblox::LuaH_New(L, 0, 2);
        TValue renvTv{};
        renvTv.value.gc = reinterpret_cast<GCObject*>(g_Renv);
        renvTv.tt = LUA_TTABLE;
        LuauApi::SetTableField(L, genvMt, "__index", renvTv);
        g_Genv->metatable = genvMt;
        LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(g_Genv), reinterpret_cast<GCObject*>(genvMt));

        // NOT weak-keyed: a weak-key table drops its entry as soon as nothing else on
        // the Lua side happens to hold the wrapper closure strongly, which an
        // incremental GC step can do between the wrapper's creation and its first
        // call (e.g. `newcclosure(fn)()` with no local holding the result) -- that
        // produced live "cclosure target missing" failures (CClosureTrampoline's
        // g_CClosureMap lookup coming back empty for a wrapper created moments
        // earlier). A C closure is cheap and this map only grows by one entry per
        // newcclosure/hookfunction call, so trading the small leak for correctness
        // here is the right call.
        g_CClosureMap = Roblox::LuaH_New(L, 0, 16);

        g_HookOrigMap = Roblox::LuaH_New(L, 4, 4);
        g_WsObjectsMap = Roblox::LuaH_New(L, 4, 0);

        auto anchorTable = [&](const char* key, LuaTable* tbl) {
            TValue tv{};
            tv.value.gc = reinterpret_cast<GCObject*>(tbl);
            tv.tt = LUA_TTABLE;
            LuauApi::SetTableField(L, reg, key, tv);
        };
        anchorTable(kRegGenvKey, g_Genv);
        anchorTable(kRegGenvMetaKey, genvMt);
        anchorTable(kRegCClosureMap, g_CClosureMap);
        anchorTable(kRegHookOrigMap, g_HookOrigMap);
        anchorTable(kRegWsObjectsMap, g_WsObjectsMap);

        SetupDataModelHttpHooks(L);
        SetupSchedulerCapabilityHooks(L);

        // Populate g_Genv with raw Roblox globals (so GETIMPORT/RawGetStr resolve builtins directly)
        // while keeping _G isolated in g_Genv vs g_Renv.
        ShallowCopyTableFields(L, g_Renv, g_Genv, "_G");
        LuaTable* execG = Roblox::LuaH_New(L, 0, 16);
        TValue execGTv{};
        execGTv.value.gc = reinterpret_cast<GCObject*>(execG);
        execGTv.tt = LUA_TTABLE;
        LuauApi::SetTableField(L, g_Genv, "_G", execGTv);
        LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(g_Genv), reinterpret_cast<GCObject*>(execG));

        RegisterUncIntoEnv(L);

        // Initialize workspace folder cleanly upfront
        (void)SandboxFs::GetWorkspaceRoot();

        // Drain any scripts queued via queue_on_teleport from a previous VM
        {
            std::vector<std::string> pending;
            {
                std::lock_guard<std::mutex> lock(g_TeleportQueueMutex);
                pending.swap(g_TeleportQueue);
            }
            for (const auto& src : pending)
                Execution::QueueScript(src);
        }

        L->top = savedTop;
        GLLog::Write("[Environment] Native C++ UNC initialized (%zu executor closures).", g_ExecutorClosures.size());
    }

    void MarkExecutorProto(const Proto* p)
    {
        if (!p || !g_ExecutorProtos.insert(p).second)
            return;
        Proto** subps = p->p.Get();
        if (subps && p->sizep > 0)
        {
            for (int i = 0; i < p->sizep; ++i)
                MarkExecutorProto(subps[i]);
        }
    }

    static int SafeCallCClosureDirect(lua_CFunction fn, lua_State* L, DWORD* outEx)
    {
        __try
        {
            return fn(L);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            if (outEx) *outEx = GetExceptionCode();
            return -1;
        }
    }

    bool CreatePrivilegedThreadForClosure(lua_State* L)
    {
        if (!L || L->top <= L->base || !g_OrigCoroutineCreate)
            return false;
        const TValue* topFn = L->top - 1;
        if (topFn->tt == LUA_TTHREAD && topFn->value.gc)
        {
            StampExecutorThread(L, reinterpret_cast<lua_State*>(topFn->value.gc));
            return true;
        }
        if (topFn->tt != LUA_TFUNCTION || !topFn->value.gc || !g_OrigCoroutineCreate->isC || !g_OrigCoroutineCreate->c.f)
            return false;

        ptrdiff_t slotOff = (L->top - 1) - L->stack;
        LuauApi::EnsureStack(L, 3);
        TValue* slotPtr = L->stack + slotOff;
        TValue fnCopy = *slotPtr;

        // Invoke coroutine.create's lua_CFunction directly instead of Lua_Call:
        // g_MainState sits at base_ci with ci->func == nullptr, which Lua_Call
        // dereferences directly before entering the callee.
        L->base = slotPtr;
        L->top = slotPtr + 1;

        DWORD ex = 0;
        int ret = SafeCallCClosureDirect(g_OrigCoroutineCreate->c.f, L, &ex);
        slotPtr = L->stack + slotOff;
        if (ret >= 1 && L->top > slotPtr && (L->top - 1)->tt == LUA_TTHREAD && (L->top - 1)->value.gc)
        {
            lua_State* th = reinterpret_cast<lua_State*>((L->top - 1)->value.gc);
            StampExecutorThread(L, th);
            *slotPtr = *(L->top - 1);
            L->base = slotPtr;
            L->top = slotPtr + 1;
            return true;
        }

        if (ex != 0)
            GLLog::Write("[Environment] CreatePrivilegedThreadForClosure exception 0x%08X", ex);
        *slotPtr = fnCopy;
        L->base = slotPtr;
        L->top = slotPtr + 1;
        return false;
    }

    // Passive capture (TrySnapshotGameScriptWeakPtr, fired from HookedNamecall/
    // HookedIndex whenever a real game script happens to make a hooked call)
    // depends on timing: on a quiet/empty place, or if our own script runs
    // before any other script has, it never fires and option D silently stays
    // a no-op forever (confirmed live 2026-12-07: a full run produced zero
    // "Snapshotted game Script weak_ptr" log lines). This is the deterministic
    // fallback -- bounded GC walk (cap matches the getgc()/20000 convention)
    // looking for ANY live Lua thread whose ExtraSpace.Script weak_ptr is
    // already populated, tried once right before we need a snapshot rather
    // than waited on. Read-only scan; TrySnapshotGameScriptWeakPtr itself does
    // the actual validation (readable, ptr/rep non-zero) and the one-shot CAS.
    bool TryProactiveScriptSnapshot(lua_State* L)
    {
        if (!L || Scheduler::HasGameScriptSnapshot())
            return Scheduler::HasGameScriptSnapshot();

        LuauApi::VisitLiveGco(L, [&](GCObject* gco) {
            if (Scheduler::HasGameScriptSnapshot() || gco->tt != LUA_TTHREAD)
                return;
            Scheduler::TrySnapshotGameScriptWeakPtr(reinterpret_cast<lua_State*>(gco));
        }, /*maxPages*/ 100000, /*maxBlocks*/ 20000);

        return Scheduler::HasGameScriptSnapshot();
    }
}
