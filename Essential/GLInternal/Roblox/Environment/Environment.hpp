#pragma once

#include "../Offsets.hpp"
#include <string>

namespace Environment
{
    void Initialize(lua_State* L);
    LuaTable* GetExecutorEnv();
    void ApplyExecutorEnv(lua_State* L, Closure* cl);
    void SetPendingModuleSource(const std::string& source);
    void MarkExecutorProto(const Proto* p);
    bool CreatePrivilegedThreadForClosure(lua_State* L);
    bool TryProactiveScriptSnapshot(lua_State* L);
    void PumpWebSocketEvents(lua_State* L);
}
