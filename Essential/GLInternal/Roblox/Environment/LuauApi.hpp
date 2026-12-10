#pragma once

#include "../Offsets.hpp"
#include "../../Logger.hpp"
#include <cstring>
#include <string>
#include <vector>

namespace LuauApi
{
    constexpr int kRegistryIndex = -10000;
    constexpr int kEnvironIndex  = -10001;
    constexpr int kGlobalsIndex  = -10002;
    constexpr int kMultiReturn   = -1;

    constexpr uint8_t kWhiteBits = 0x03;
    constexpr uint8_t kBlackBit  = 0x04;
    constexpr uint8_t kFixedBit  = 0x08;

    inline const TValue* NilObject()
    {
        return reinterpret_cast<const TValue*>(Offsets::Luau::LuaO_NilObject);
    }

    inline const LuaNode* DummyNode()
    {
        return reinterpret_cast<const LuaNode*>(Offsets::Luau::LuaH_DummyNode);
    }

    inline int GetTop(lua_State* L)
    {
        return static_cast<int>(L->top - L->base);
    }

    inline void SetTop(lua_State* L, int idx)
    {
        if (idx >= 0)
        {
            TValue* newTop = L->base + idx;
            while (L->top < newTop)
            {
                L->top->value.gc = nullptr;
                L->top->extra[0] = 0;
                L->top->tt = LUA_TNIL;
                L->top++;
            }
            L->top = newTop;
        }
        else
        {
            L->top += idx + 1;
            if (L->top < L->base)
                L->top = L->base;
        }
    }

    inline void Pop(lua_State* L, int n)
    {
        SetTop(L, -n - 1);
    }

    inline void EnsureStack(lua_State* L, int slots)
    {
        if (L && Roblox::Lua_CheckStack)
            Roblox::Lua_CheckStack(L, slots);
    }

    inline TValue* Addr(lua_State* L, int idx)
    {
        if (idx > 0)
        {
            TValue* tv = L->base + (idx - 1);
            if (tv < L->top)
                return tv;
            return const_cast<TValue*>(NilObject());
        }
        if (idx > kRegistryIndex && idx < 0)
        {
            TValue* tv = L->top + idx;
            if (tv >= L->base)
                return tv;
            return const_cast<TValue*>(NilObject());
        }
        return Roblox::Pseudo2Addr(L, idx);
    }

    inline int Type(lua_State* L, int idx)
    {
        const TValue* tv = Addr(L, idx);
        if (!tv || tv == NilObject())
            return LUA_TNONE;
        return tv->tt;
    }

    inline const char* TypeName(lua_State* L, int tp)
    {
        return Roblox::Lua_TypeName(L, tp);
    }

    inline void PushNil(lua_State* L)
    {
        EnsureStack(L, 1);
        L->top->value.gc = nullptr;
        L->top->extra[0] = 0;
        L->top->tt = LUA_TNIL;
        L->top++;
    }

    inline void PushBoolean(lua_State* L, bool b)
    {
        EnsureStack(L, 1);
        L->top->value.b = b ? 1 : 0;
        L->top->extra[0] = 0;
        L->top->tt = LUA_TBOOLEAN;
        L->top++;
    }

    inline void PushNumber(lua_State* L, double n)
    {
        EnsureStack(L, 1);
        L->top->value.n = n;
        L->top->tt = LUA_TNUMBER;
        L->top++;
    }

    inline void PushInteger(lua_State* L, int n)
    {
        Roblox::Lua_PushInteger(L, n);
    }

    inline void PushLString(lua_State* L, const char* data, size_t len)
    {
        EnsureStack(L, 2);
        Roblox::luaL_Strbuf buf{};
        buf.L = L;
        buf.p = buf.buff;
        buf.end = buf.buff + sizeof(buf.buff);
        buf.storage = nullptr;
        if (data && len > 0)
            Roblox::LuaL_AddLString(&buf, data, len);
        Roblox::LuaL_PushResult(&buf);
    }

    inline void PushString(lua_State* L, const std::string& s)
    {
        PushLString(L, s.data(), s.size());
    }

    inline void PushCString(lua_State* L, const char* s)
    {
        PushLString(L, s ? s : "", s ? std::strlen(s) : 0);
    }

    inline void PushTable(lua_State* L, LuaTable* tbl)
    {
        if (!tbl)
        {
            PushNil(L);
            return;
        }
        EnsureStack(L, 1);
        L->top->value.gc = reinterpret_cast<GCObject*>(tbl);
        L->top->extra[0] = 0;
        L->top->tt = LUA_TTABLE;
        L->top++;
    }

    inline void PushClosure(lua_State* L, Closure* cl)
    {
        if (!cl)
        {
            PushNil(L);
            return;
        }
        EnsureStack(L, 1);
        L->top->value.gc = reinterpret_cast<GCObject*>(cl);
        L->top->extra[0] = 0;
        L->top->tt = LUA_TFUNCTION;
        L->top++;
    }

    inline void PushValue(lua_State* L, int idx)
    {
        Roblox::Lua_PushValueTo(L, L, idx);
    }

    inline void PushTValue(lua_State* L, const TValue* tv)
    {
        if (!tv || tv == NilObject() || tv->tt == LUA_TNIL)
        {
            PushNil(L);
            return;
        }
        EnsureStack(L, 1);
        *L->top++ = *tv;
    }

    inline bool ToBoolean(lua_State* L, int idx)
    {
        const TValue* tv = Addr(L, idx);
        if (!tv || tv == NilObject() || tv->tt == LUA_TNIL)
            return false;
        if (tv->tt == LUA_TBOOLEAN)
            return tv->value.b != 0;
        return true;
    }

    inline std::string ToLString(lua_State* L, int idx, bool* ok = nullptr)
    {
        const TValue* tv = Addr(L, idx);
        if (!tv || tv == NilObject() || tv->tt != LUA_TSTRING || !tv->value.gc)
        {
            if (ok) *ok = false;
            return {};
        }
        const TString* ts = reinterpret_cast<const TString*>(tv->value.gc);
        if (ok) *ok = true;
        return std::string(ts->data, ts->len);
    }

    inline std::string CheckLString(lua_State* L, int arg)
    {
        size_t len = 0;
        const char* p = Roblox::LuaL_CheckLString(L, arg, &len);
        return p ? std::string(p, len) : std::string{};
    }

    inline std::string OptLString(lua_State* L, int arg, const std::string& def)
    {
        int t = Type(L, arg);
        if (t == LUA_TNONE || t == LUA_TNIL)
            return def;
        return CheckLString(L, arg);
    }

    inline LuaTable* Registry(lua_State* L)
    {
        const TValue* tv = Roblox::Pseudo2Addr(L, kRegistryIndex);
        if (tv && tv->tt == LUA_TTABLE && tv->value.gc)
            return reinterpret_cast<LuaTable*>(tv->value.gc);
        return nullptr;
    }

    inline TString* MakeTString(lua_State* L, const char* key, size_t len)
    {
        PushLString(L, key, len);
        TString* ts = reinterpret_cast<TString*>((L->top - 1)->value.gc);
        Pop(L, 1);
        return ts;
    }

    // Lock-free O(1) lookup bypassing __index and safe on readonly tables.
    inline const TValue* RawGetTString(LuaTable* t, TString* ts)
    {
        if (!t || !ts || !t->node || t->node == DummyNode())
            return NilObject();

        uint32_t hash = ts->hash.Get();
        size_t mask = (1ULL << t->lsizenode) - 1;
        LuaNode* node = &t->node[hash & mask];
        for (;;)
        {
            if ((node->key.tt & 0x0F) == LUA_TSTRING &&
                node->key.value.gc == reinterpret_cast<GCObject*>(ts))
            {
                return &node->val;
            }
            int32_t nextDelta = node->key.tt >> 4;
            if (nextDelta == 0)
                break;
            node += nextDelta;
        }
        return NilObject();
    }

    inline const TValue* RawGetStr(lua_State* L, LuaTable* t, const char* key)
    {
        if (!t || !key)
            return NilObject();
        TString* ts = MakeTString(L, key, std::strlen(key));
        return RawGetTString(t, ts);
    }

    // RawGetStr safe to invoke before mutating stack (pops temporary TString cleanly)
    inline void SetTableField(lua_State* L, LuaTable* t, const char* key, const TValue& val)
    {
        if (!t || !key)
            return;
        TValue tblVal{};
        tblVal.value.gc = reinterpret_cast<GCObject*>(t);
        tblVal.tt = LUA_TTABLE;

        TString* ts = MakeTString(L, key, std::strlen(key));
        TValue keyVal{};
        keyVal.value.gc = reinterpret_cast<GCObject*>(ts);
        keyVal.tt = LUA_TSTRING;

        TValue vCopy = val;
        Roblox::LuaV_SetTable(L, &tblVal, &keyVal, &vCopy);
    }

    inline void SetTableFieldNil(lua_State* L, LuaTable* t, const char* key)
    {
        TValue nilTv{};
        nilTv.tt = LUA_TNIL;
        SetTableField(L, t, key, nilTv);
    }

    inline void ObjBarrier(lua_State* L, GCObject* parent, GCObject* child)
    {
        if (!L || !parent || !child || !L->global)
            return;

        if ((parent->marked & kBlackBit) && (child->marked & kWhiteBits))
        {
            uintptr_t gs = reinterpret_cast<uintptr_t>(L->global);
            uint8_t gcstate = *reinterpret_cast<const uint8_t*>(gs + Offsets::Luau::GlobalStateGcState);
            if (gcstate >= 1 && gcstate <= 3)
            {
                Roblox::ReallyMarkObject(L->global, child);
            }
            else
            {
                uint8_t cw = *reinterpret_cast<const uint8_t*>(gs + Offsets::Luau::GlobalStateCurrentWhite);
                parent->marked = static_cast<uint8_t>((parent->marked & 0xF8) | (cw & kWhiteBits));
            }
        }
    }

    inline LuaTable* RawGetMetatable(lua_State* L, const TValue* obj)
    {
        if (!obj || obj == NilObject())
            return nullptr;
        switch (obj->tt)
        {
        case LUA_TTABLE:
            return obj->value.gc ? reinterpret_cast<LuaTable*>(obj->value.gc)->metatable : nullptr;
        case LUA_TUSERDATA:
            return obj->value.gc ? reinterpret_cast<Udata*>(obj->value.gc)->metatable.Get() : nullptr;
        default:
        {
            if (obj->tt >= 0 && obj->tt <= 12 && L->global)
            {
                uintptr_t gs = reinterpret_cast<uintptr_t>(L->global);
                auto mtArr = reinterpret_cast<LuaTable* const*>(gs + Offsets::Luau::GlobalStateMtArray);
                return mtArr[obj->tt];
            }
            return nullptr;
        }
        }
    }

    inline bool RawSetMetatable(lua_State* L, const TValue* obj, LuaTable* mt)
    {
        if (!obj || obj == NilObject())
            return false;
        if (obj->tt == LUA_TTABLE && obj->value.gc)
        {
            LuaTable* t = reinterpret_cast<LuaTable*>(obj->value.gc);
            t->metatable = mt;
            if (mt)
                ObjBarrier(L, reinterpret_cast<GCObject*>(t), reinterpret_cast<GCObject*>(mt));
            return true;
        }
        if (obj->tt == LUA_TUSERDATA && obj->value.gc)
        {
            Udata* u = reinterpret_cast<Udata*>(obj->value.gc);
            u->metatable.Set(mt);
            if (mt)
                ObjBarrier(L, reinterpret_cast<GCObject*>(u), reinterpret_cast<GCObject*>(mt));
            return true;
        }
        if (obj->tt >= 0 && obj->tt <= 12 && L->global)
        {
            uintptr_t gs = reinterpret_cast<uintptr_t>(L->global);
            auto mtArr = reinterpret_cast<LuaTable**>(gs + Offsets::Luau::GlobalStateMtArray);
            mtArr[obj->tt] = mt;
            return true;
        }
        return false;
    }

    inline bool IsDeadGco(lua_State* L, const GCObject* gco)
    {
        if (!L || !L->global || !gco)
            return true;
        uintptr_t gs = reinterpret_cast<uintptr_t>(L->global);
        uint8_t currentwhite = *reinterpret_cast<const uint8_t*>(gs + Offsets::Luau::GlobalStateCurrentWhite);
        uint8_t otherwhite = static_cast<uint8_t>((~currentwhite) & kWhiteBits);
        return ((gco->marked & (kWhiteBits | kFixedBit)) ^ otherwhite) == 0;
    }

    // maxPages/maxBlocks bound the walk defensively: a real Roblox game can have
    // an enormous live GC heap (hundreds of thousands to millions of objects),
    // and this walk reads raw page/block layout computed from Offsets:: values
    // that, if ever slightly off for a given build, can misinterpret the
    // free-list and walk into garbage `listnext` pointers. Capping both the
    // page count and total blocks visited turns a potential runaway walk (freeze,
    // then a crash on an eventually-invalid pointer) into a bounded, recoverable
    // one -- callers that need "really all of it" can still raise the caps.
    template <typename Fn>
    inline void VisitLiveGco(lua_State* L, Fn&& callback, size_t maxPages = 100000, size_t maxBlocks = 2000000)
    {
        if (!L || !L->global)
            return;

        uintptr_t gs = reinterpret_cast<uintptr_t>(L->global);
        lua_Page* page = *reinterpret_cast<lua_Page* const*>(gs + Offsets::Luau::GlobalStateAllGcoPages);
        size_t pagesVisited = 0;
        size_t blocksVisited = 0;
        while (page && pagesVisited < maxPages && blocksVisited < maxBlocks)
        {
            ++pagesVisited;
            if (page->blockSize > 0 && page->pageSize > static_cast<int>(offsetof(lua_Page, data)))
            {
                char* start = (page->flags == 1) ? page->dataptr : page->data;
                if (start)
                {
                    int nblocks = (page->pageSize - static_cast<int>(offsetof(lua_Page, data))) / page->blockSize;
                    char* end = start + static_cast<ptrdiff_t>(nblocks) * page->blockSize;
                    char* cur = start + page->freeNext + page->blockSize;
                    if (cur >= start && cur <= end)
                    {
                        while (cur < end && blocksVisited < maxBlocks)
                        {
                            GCObject* gco = reinterpret_cast<GCObject*>(cur);
                            if (gco->tt != 0 && !IsDeadGco(L, gco))
                                callback(gco);
                            cur += page->blockSize;
                            ++blocksVisited;
                        }
                    }
                }
            }
            page = page->listnext;
        }
    }

    // Allocates a fresh native Roblox C Closure using LuaI_OpenLib staging and cleans _LOADED/_G stage keys.
    inline Closure* NewNativeCClosure(lua_State* L, lua_CFunction fn, LuaTable* targetEnv)
    {
        if (!L || !fn)
            return nullptr;

        constexpr const char* kStageName = "__gl_c_stage__";
        LuaTable* savedGt = L->gt;
        if (targetEnv)
            L->gt = targetEnv;

        LuaTable* reg = Registry(L);
        LuaTable* loadedTbl = nullptr;
        if (reg)
        {
            const TValue* loadedTv = RawGetStr(L, reg, "_LOADED");
            if (loadedTv->tt == LUA_TTABLE && loadedTv->value.gc)
            {
                loadedTbl = reinterpret_cast<LuaTable*>(loadedTv->value.gc);
                SetTableFieldNil(L, loadedTbl, kStageName);
            }
        }
        SetTableFieldNil(L, L->gt, kStageName);

        const Roblox::luaL_Reg singleReg[] = {
            { "f", fn },
            { nullptr, nullptr }
        };
        Roblox::LuaI_OpenLib(L, kStageName, singleReg);

        // Keep the staged table (and the closure inside it) on the Lua stack through
        // BOTH nil-out cleanup calls below, instead of popping it immediately: once
        // popped, the only thing keeping a freshly-allocated closure alive is this
        // raw C++ pointer, and SetTableFieldNil's own table-assignment machinery can
        // trigger an incremental GC step (it did, in practice -- that's what was
        // producing "cclosure target missing": the wrapper from newcclosure/
        // hookfunction got collected in that exact window, before WrapAsCClosure's
        // very next line got to root it in g_CClosureMap). Popping only after both
        // cleanups run closes that window entirely.
        Closure* result = nullptr;
        bool haveStagedTbl = false;
        if (GetTop(L) > 0 && (L->top - 1)->tt == LUA_TTABLE && (L->top - 1)->value.gc)
        {
            haveStagedTbl = true;
            LuaTable* stagedTbl = reinterpret_cast<LuaTable*>((L->top - 1)->value.gc);
            const TValue* fnTv = RawGetStr(L, stagedTbl, "f");
            if (fnTv->tt == LUA_TFUNCTION && fnTv->value.gc)
                result = reinterpret_cast<Closure*>(fnTv->value.gc);
        }

        if (loadedTbl)
            SetTableFieldNil(L, loadedTbl, kStageName);
        SetTableFieldNil(L, L->gt, kStageName);

        if (haveStagedTbl)
            Pop(L, 1);
        L->gt = savedGt;
        return result;
    }

    inline LuaTable* RegisterLibraryClean(lua_State* L, const char* name, const Roblox::luaL_Reg* regs, LuaTable* targetEnv)
    {
        LuaTable* savedGt = L->gt;
        if (targetEnv)
            L->gt = targetEnv;

        LuaTable* reg = Registry(L);
        LuaTable* loadedTbl = nullptr;
        if (reg)
        {
            const TValue* loadedTv = RawGetStr(L, reg, "_LOADED");
            if (loadedTv->tt == LUA_TTABLE && loadedTv->value.gc)
            {
                loadedTbl = reinterpret_cast<LuaTable*>(loadedTv->value.gc);
                SetTableFieldNil(L, loadedTbl, name);
            }
        }
        SetTableFieldNil(L, L->gt, name);

        Roblox::LuaI_OpenLib(L, name, regs);

        LuaTable* tbl = nullptr;
        if (GetTop(L) > 0 && (L->top - 1)->tt == LUA_TTABLE && (L->top - 1)->value.gc)
        {
            tbl = reinterpret_cast<LuaTable*>((L->top - 1)->value.gc);
            Pop(L, 1);
        }

        if (loadedTbl)
            SetTableFieldNil(L, loadedTbl, name);
        L->gt = savedGt;
        return tbl;
    }
}
