#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include <functional>
#include <atomic>
#include "../Offsets.hpp"

namespace Scheduler
{
    uintptr_t GetRawScheduler();
    std::vector<uintptr_t> GetJobs();
    std::string GetJobName(uintptr_t job);
    // excludeJob: skip this job address when choosing among same-name matches,
    // falling back to it anyway if it's the only match (never returns 0 just
    // because the only candidate happens to be excluded).
    uintptr_t FindJobByName(const std::string& name, uintptr_t excludeJob = 0);

    uintptr_t GetScriptContext();
    lua_State* GetMainLuaState();

    void SetThreadCapabilities(lua_State* L, uint32_t identity = 8, uint64_t capabilities = 0xFFFFFFFFFFFFFFFFULL);
    void MarkHookedJobBad();
    bool HasAlternateNonBadJob();
    bool InstallStepHook(std::function<void()> onStep);

    // Installe un patch inline permanent sur la fonction "lacking capability"
    // (RVA 0x1CD6CF0 sur build 0.749.0.7491426, confirme par RoDumper's
    // gl_capability_check). Les 4 premiers octets deviennent "xor eax,eax; ret"
    // -- la fn retourne 0 au lieu de throw l'exception C++ "lacking capability
    // <name>". Tous les checks capability passent silencieusement : l'appelant
    // native suppose que la verification a reussi et continue. Impact sur les
    // threads du jeu : nul en pratique, ces threads ne tombent jamais dans
    // cette fonction a moins qu'un script tente une violation (qui serait
    // normalement rejetee, maintenant elle passe). Idempotent : no-op si deja
    // installe. Retourne false si VirtualProtect/ecriture echoue.
    bool InstallCapabilityErrorBypass();

    // Safer alternative to InstallCapabilityErrorBypass above -- that one
    // patches error_fn's own body to "ret" normally, which crashes
    // (0x80000003) because MSVC emits a trailing int3 trap after every CALL
    // to a function it infers is noreturn (error_fn always throws), and a
    // normal return falls straight into that trap at EVERY call site in the
    // binary. This instead scans the live .text section for the exact
    // 6-byte pattern "E8 <rel32> CC" whose computed call target equals
    // error_fn's address (kCapabilityErrorFnRva) and NOPs only those 6 bytes
    // -- skipping the call and its trap at each specific capability-check
    // site, while error_fn's body and the noreturn assumption stay intact
    // everywhere else in the binary. Idempotent (atomic guard), safe to call
    // every time. Returns false if the module/.text section can't be read or
    // zero call sites were found (patched at least one site => true).
    bool InstallCapabilityErrorCallSiteBypass();
    void RemoveStepHook();

    // POD only (no destructors) -- passed/returned across the SEH boundary in
    // TaskScheduler.cpp, same C2712 constraint as everywhere else SEH is used
    // in this project.
    struct TlsIdentitySnapshot
    {
        void* identityStruct = nullptr;
        uint32_t savedIdentity = 0;
        uint64_t savedCapabilities = 0;
        uintptr_t savedResolver = 0;
        bool valid = false;
    };

    // Narrowly-scoped native TLS identity/capability override -- NOT the same
    // thing as SetThreadCapabilities() above, which only stamps the Lua
    // userdata extra-space field. This instead writes the native per-OS-thread
    // IdentityStruct (RobloxThread::GetTlsPointer/IdentityStruct* in
    // Offsets.hpp) that Roblox's own "lacking capability X" checks actually
    // read -- confirmed by live disassembly of that exact error path (see
    // RobloxDumper's gl_capability_check job) before this was written, not
    // guessed. A PREVIOUS, unscoped version of writing this same struct
    // (stamped once per Step() tick, left in place for the whole frame,
    // affecting every job/script on that thread) is suspected of having
    // crashed the game once already (see TaskScheduler.cpp's removed
    // HookedStep code). This version must only ever wrap a single synchronous
    // call WE make ourselves (e.g. the TaskSpawn/TaskDefer call that resumes
    // our own script to its first yield) so the restore below always runs
    // before anything else gets a chance to observe the forged state.
    // Returns a snapshot with valid=false (identityStruct=nullptr) if
    // anything about the read failed -- callers must still call
    // RestoreTlsCapabilities with it (a no-op when invalid) to keep the
    // override/restore pairing unconditional at the call site.
    TlsIdentitySnapshot OverrideTlsCapabilities(uint32_t identity, uint64_t capabilities);
    void RestoreTlsCapabilities(const TlsIdentitySnapshot& snapshot);

    // Inline hook on the REAL capability-check function (Offsets::RobloxThread::
    // RealCapabilityCheck, 0x10E1680 on build 0.749.0.7491426) -- found
    // 2026-12-07 after OverrideTlsCapabilities above proved insufficient: that
    // function reads a per-property-descriptor required-capability value and
    // passes a threadCtx pointer down an argument chain this project could not
    // find the origin of after tracing back one full call frame. Rather than
    // keep chasing where threadCtx is first captured, this hooks the check
    // function itself -- a classic inline/trampoline hook, 14 bytes stolen from
    // its prologue (verified RIP-relative-free, see Offsets.hpp), detour
    // installed once, trampoline preserves normal behaviour for every call that
    // isn't ours. SetForceCapabilityPass(true) must only ever wrap a single
    // synchronous call WE make ourselves (same discipline as
    // OverrideTlsCapabilities), set immediately before and cleared immediately
    // after, never left standing across a frame/tick -- while set, every call
    // into the real check from ANY thread returns true, not just ours, so the
    // window must stay as short as the synchronous TaskSpawn/TaskDefer call it
    // wraps. InstallCapabilityCheckHook is idempotent and safe to call every
    // time; it only writes once. Returns false (nothing written/hooked) if the
    // target isn't safely readable or VirtualAlloc/VirtualProtect fails.
    bool InstallCapabilityCheckHook();
    void SetForceCapabilityPass(bool enable);

    // Pure observer, no behaviour change ever: Players.LocalPlayer and
    // RenderStepped:Wait() still fail after InstallCapabilityCheckHook above --
    // confirmed live they don't go through 0x10E1680 at all, and neither
    // backward-from-error_fn nor forward-from-name-literal static searches
    // found their real check function (2026-12-07, both dead ends -- see
    // RoDumper's gl_error_fn_callers / gl_localplayer_rendersteped_search).
    // Every capability check path in the binary calls GetTlsPointer at some
    // point (confirmed), so this hooks it just to log each distinct caller
    // RVA the first time it's seen (deduped, via _ReturnAddress()), then calls
    // the real original unmodified and returns its real result -- it can
    // never change what any check decides. Safe to install once and leave
    // installed for the whole session (unlike SetForceCapabilityPass, there
    // is no window to open/close here). Idempotent.
    bool InstallGetTlsPointerObserver();

    // Experimental, same narrow-window discipline as OverrideTlsCapabilities above:
    // ScriptContext::RequireBypass (Offsets.hpp 0xBC4) is a named-but-never-used
    // field found in the 2026-12-05 RoDumper run; read live on 2026-12-06 and
    // confirmed to be a plain 0 right now (not a pointer -- nothing mapped there),
    // consistent with "bypass off" on a simple flag. Tries writing 1, restores the
    // original value unconditionally. Returns false (nothing written) if
    // ScriptContext can't be found or the field isn't safely readable/writable.
    struct RequireBypassSnapshot
    {
        uintptr_t fieldAddr = 0;
        uintptr_t savedValue = 0;
        bool valid = false;
    };
    RequireBypassSnapshot OverrideRequireBypass();
    void RestoreRequireBypass(const RequireBypassSnapshot& snapshot);

    // Same narrow-window discipline as the two above. Calls the (unverified,
    // zero-arg, read from its own disassembly) per-thread scope-context getter
    // found 2026-12-06, then forces the depth word at +0x1C0 on the returned
    // object down to 0 -- the hypothesis being require()'s depth-vs-threshold
    // compare (also found that session) always succeeds once our own depth is
    // not greater than the target's. First real call to a function this project
    // has only ever reached via static disassembly before; SEH-guarded, and the
    // first live use logs the raw pointer/values so a wrong guess is visible
    // immediately rather than silently doing nothing or crashing unexplained.
    struct ScopeDepthSnapshot
    {
        void* ctx = nullptr;
        uint16_t savedDepth = 0;
        bool valid = false;
    };
    ScopeDepthSnapshot OverrideScopeDepth();
    void RestoreScopeDepth(const ScopeDepthSnapshot& snapshot);

    // ===== Script weak_ptr stamping (option D) =====
    // Dump ton hyperion_win_live confirme : la verification capability moderne
    // ne lit ni TLS +0x28 ni ExtraSpace.Capabilities. Elle lit la propriete
    // SecurityCapabilities (ReflectionType 0x52) directement sur le Script
    // Instance pointe par ExtraSpace.Script (weak_ptr<Script> a +0x78).
    // Comme notre ExecThread a Script=null, la resolution tombe sur "aucune
    // capability" peu importe ce qu'on ecrit ailleurs.
    //
    // Technique : au premier game-side HookedTaskSpawn/HookedCoroutineCreate
    // ou le L passed a Script!=null, on snapshot les 16 octets (_Ptr + _Rep
    // du weak_ptr). Avant chaque run de script executeur, on injecte ces
    // 16 octets dans notre ExecThread's ExtraSpace +0x78..+0x88. Apres run,
    // on restore a zero. Pas de refcount a toucher -- on EMPRUNTE la valeur,
    // on ne la detruit jamais. Le control block du jeu reste intact.
    //
    // Risque : si le Script emprunte est GC-collect pendant notre fenetre,
    // weak_ptr::lock() renverra nullptr et on retombe sur "aucune" (comme
    // avant, pas de regression). Scope narrow garantit que la fenetre est
    // de l'ordre de la ms, donc risque GC quasi-null.
    bool TrySnapshotGameScriptWeakPtr(lua_State* gameL);
    bool HasGameScriptSnapshot();
    struct ScriptWeakPtrSnapshot
    {
        uint8_t savedBytes[16] = {0};
        void* extraSpace = nullptr;
        bool valid = false;
    };
    ScriptWeakPtrSnapshot InjectScriptWeakPtr(lua_State* execL);
    void RestoreScriptWeakPtr(const ScriptWeakPtrSnapshot& snapshot);

    // ===== Script.Capabilities patch (option D-2) =====
    // Analyse du hex dump 2026-12-06 : la propriete SecurityCapabilities du
    // Script vit a +0x90 (uint64_t bitmask). Le Script qu'on emprunte est un
    // game script user avec caps restreintes (0x80FF800000080000, pas Players
    // ni Basic). On patche temporairement la propriete sur le Script emprunte
    // avec 0xFFFFFFFFFFFFFFFF pendant notre fenetre d'execution, puis on
    // restore la valeur originale (snapshotte au moment ou on a capture
    // le weak_ptr). Scope narrow pour minimiser l'impact sur le game script
    // qui possede ce Script -- il verrait brievement +caps elevees.
    struct ScriptCapsPatchSnapshot
    {
        void* capsAddr = nullptr;
        uint64_t savedValue = 0;
        bool valid = false;
    };
    ScriptCapsPatchSnapshot PatchSnapshottedScriptCapabilities(uint64_t newCaps);
    void RestoreSnapshottedScriptCapabilities(const ScriptCapsPatchSnapshot& snapshot);
}
