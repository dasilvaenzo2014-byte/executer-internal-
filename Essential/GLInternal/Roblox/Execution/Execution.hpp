#pragma once

#include <string>
#include "../Offsets.hpp"

namespace Execution
{
    // Identity stamped onto every executed script's thread (Lua-level userdata AND,
    // where used, the native TLS IdentityStruct). Tried 3 (ordinary LocalScript tier)
    // as a live experiment on 2026-12-06 hoping it would let require() treat our
    // closure as an ordinary (non-RobloxScript) script -- confirmed live, via
    // GLInternal.log, that it made zero difference: same "Cannot require a
    // non-RobloxScript module from a RobloxScript" error, and the TLS struct's own
    // CapabilityResolver field was already null before we ever touched it (nothing
    // to "preserve" there either). Whatever the new 2026 Script Capabilities system
    // reads to decide RobloxScript-vs-not is not this struct's Identity or
    // Capabilities fields -- reverted to 8, the longer-tested value, since 3 showed
    // no benefit and could regress unrelated legacy checks that do key off this
    // field. Finding the real field needs live disassembly (RoDumper), not a guess.
    // Identity 7 teste 2026-12-06 : empire le score (73 vs 76) -- casse
    // getscripts/getrunningscripts qui reclassifient des objets differemment.
    // Rollback a 8 (etat stable baseline).
    constexpr uint32_t kExecutorIdentity = 8;
    constexpr uint64_t kExecutorCapabilities = 0xFFFFFFFFFFFFFFFFULL;

    void Initialize(lua_State* L);
    void QueueScript(const std::string& source);
    void ProcessQueue();
    bool CompileAndLoad(lua_State* L, const std::string& source, const char* chunkName = "@GLInternal", std::string* outError = nullptr);
    bool ExecuteImmediate(lua_State* L, const std::string& source, const char* chunkName = "@GLInternal");
}
