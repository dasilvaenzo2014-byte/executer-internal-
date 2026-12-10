#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "Luau/Bytecode.h"
#include "Luau/BytecodeUtils.h"
#include "Luau/Compiler.h"

#include "../Offsets.hpp"
#include "../Environment/LuauApi.hpp"
#include "../../Logger.hpp"
#include "Compiler.hpp"

namespace Execution::CustomLuauLoad
{
    namespace Detail
    {
        template <typename T>
        inline bool ReadRaw(const uint8_t* data, size_t size, size_t& offset, T& out)
        {
            if (offset + sizeof(T) > size)
                return false;
            std::memcpy(&out, data + offset, sizeof(T));
            offset += sizeof(T);
            return true;
        }

        inline bool ReadVarInt(const uint8_t* data, size_t size, size_t& offset, uint32_t& out)
        {
            uint32_t result = 0;
            uint32_t shift = 0;
            uint8_t byte = 0;
            do
            {
                if (offset >= size || shift >= 35)
                    return false;
                byte = data[offset++];
                result |= static_cast<uint32_t>(byte & 127u) << shift;
                shift += 7;
            } while (byte & 128u);
            out = result;
            return true;
        }

        inline bool ReadVarInt64(const uint8_t* data, size_t size, size_t& offset, uint64_t& out)
        {
            uint64_t result = 0;
            uint32_t shift = 0;
            uint8_t byte = 0;
            do
            {
                if (offset >= size || shift >= 70)
                    return false;
                byte = data[offset++];
                result |= static_cast<uint64_t>(byte & 127u) << shift;
                shift += 7;
            } while (byte & 128u);
            out = result;
            return true;
        }

        inline TString* ReadString(const std::vector<TString*>& strings, const uint8_t* data, size_t size, size_t& offset, bool& ok)
        {
            uint32_t id = 0;
            if (!ReadVarInt(data, size, offset, id) || id > strings.size())
            {
                ok = false;
                return nullptr;
            }
            return id == 0 ? nullptr : strings[id - 1];
        }

        inline TValue ResolveImport(lua_State* L, LuaTable* env, const TValue* k, uint32_t iid)
        {
            TValue nilRes{};
            nilRes.tt = LUA_TNIL;

            int count = static_cast<int>(iid >> 30);
            if (count < 1 || count > 3)
                return nilRes;

            const uint32_t idx[3] = {
                (iid >> 20) & 1023u,
                (iid >> 10) & 1023u,
                iid & 1023u
            };

            TValue cur{};
            cur.tt = LUA_TTABLE;
            cur.value.gc = reinterpret_cast<GCObject*>(env);

            for (int step = 0; step < count; ++step)
            {
                if (cur.tt != LUA_TTABLE || !cur.value.gc)
                    return nilRes;
                const TValue& keyTv = k[idx[step]];
                if (keyTv.tt != LUA_TSTRING || !keyTv.value.gc)
                    return nilRes;
                TString* ts = reinterpret_cast<TString*>(keyTv.value.gc);
                const TValue* found = LuauApi::RawGetTString(reinterpret_cast<LuaTable*>(cur.value.gc), ts);
                if ((!found || found == LuauApi::NilObject()) && step == 0 && L->gt && L->gt != env)
                    found = LuauApi::RawGetTString(L->gt, ts);
                if (!found || found == LuauApi::NilObject() || found->tt == LUA_TNIL)
                    return nilRes;
                cur = *found;
            }
            return cur;
        }

        inline int32_t SafeCallLuaVMLoad(lua_State* L, const Roblox::BytecodeSpan* span, const char* name)
        {
            __try
            {
                return Roblox::LuaVM_Load(L, span, name, 0);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return -1;
            }
        }

        inline bool SafeReadLutBytes(uintptr_t addr, uint8_t out[256])
        {
            if (!addr) return false;
            __try
            {
                std::memcpy(out, reinterpret_cast<const void*>(addr), 256);
                return true;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                return false;
            }
        }

        // Probes LuaVM_Load once with "return 1" (raw opcodes: 65=PREPVARARGS, 4=LOADN, 22=RETURN)
        // and builds the 256-entry rawOpcode -> in-memory VM opcode map using Offsets::OpcodeLookupTable.
        inline const uint8_t* GetRawToVmOpcodeMap(lua_State* L)
        {
            static bool s_Ready = false;
            static uint8_t s_Map[256]{};
            if (s_Ready)
                return s_Map;

            for (int i = 0; i < 256; ++i)
                s_Map[i] = static_cast<uint8_t>(i);
            s_Ready = true;

            if (!Roblox::LuaVM_Load)
                return s_Map;

            std::string probeComp = LuauCompiler::CompileAndCompress("return 1");
            if (probeComp.empty())
                return s_Map;

            TValue* savedTop = L->top;
            Roblox::BytecodeSpan span{ probeComp.data(), probeComp.size() };
            int32_t rc = SafeCallLuaVMLoad(L, &span, "@__gl_probe");

            uint8_t mem0 = 0, mem1 = 0, mem2 = 0;
            bool gotMem = false;
            if (rc == 0 && L->top > savedTop)
            {
                TValue* tv = L->top - 1;
                if (tv->tt == LUA_TFUNCTION && tv->value.gc)
                {
                    Closure* cl = reinterpret_cast<Closure*>(tv->value.gc);
                    if (!cl->isC && cl->l.p && cl->l.p->code && cl->l.p->sizecode >= 3)
                    {
                        mem0 = static_cast<uint8_t>(cl->l.p->code[0] & 0xFFu);
                        mem1 = static_cast<uint8_t>(cl->l.p->code[1] & 0xFFu);
                        mem2 = static_cast<uint8_t>(cl->l.p->code[2] & 0xFFu);
                        gotMem = true;
                    }
                }
            }
            L->top = savedTop;

            uint8_t lut[256]{};
            bool gotLut = SafeReadLutBytes(Offsets::OpcodeLookupTable, lut);
            if (!gotMem || !gotLut)
                return s_Map;

            constexpr uint8_t r0 = LOP_PREPVARARGS; // 65
            constexpr uint8_t r1 = LOP_LOADN;       // 4
            constexpr uint8_t r2 = LOP_RETURN;      // 22
            constexpr uint8_t mult = static_cast<uint8_t>(Offsets::Bytecode::OpcodeWireMultiplier);
            constexpr uint8_t w0 = static_cast<uint8_t>(r0 * mult);
            constexpr uint8_t w1 = static_cast<uint8_t>(r1 * mult);
            constexpr uint8_t w2 = static_cast<uint8_t>(r2 * mult);

            GLLog::Write("[CustomLoader] Probe mem=[%u,%u,%u] lut[wire]=[%u,%u,%u] lut[raw]=[%u,%u,%u] lut[mem]=[%u,%u,%u]",
                mem0, mem1, mem2, lut[w0], lut[w1], lut[w2], lut[r0], lut[r1], lut[r2], lut[mem0], lut[mem1], lut[mem2]);

            if (lut[w0] == mem0 && lut[w1] == mem1 && lut[w2] == mem2)
            {
                for (int i = 0; i < 256; ++i)
                    s_Map[i] = lut[static_cast<uint8_t>(i * mult)];
                GLLog::Write("[CustomLoader] Opcode map mode: lut[raw * 227]");
            }
            else if (lut[r0] == mem0 && lut[r1] == mem1 && lut[r2] == mem2)
            {
                for (int i = 0; i < 256; ++i)
                    s_Map[i] = lut[i];
                GLLog::Write("[CustomLoader] Opcode map mode: lut[raw]");
            }
            else if (lut[mem0] == w0 && lut[mem1] == w1 && lut[mem2] == w2)
            {
                for (int vmOp = 0; vmOp < 256; ++vmOp)
                {
                    uint8_t raw = static_cast<uint8_t>(lut[vmOp] * 139u); // inv(227) mod 256 == 139
                    s_Map[raw] = static_cast<uint8_t>(vmOp);
                }
                GLLog::Write("[CustomLoader] Opcode map mode: inv(lut) via wire");
            }
            else if (lut[mem0] == r0 && lut[mem1] == r1 && lut[mem2] == r2)
            {
                for (int vmOp = 0; vmOp < 256; ++vmOp)
                    s_Map[lut[vmOp]] = static_cast<uint8_t>(vmOp);
                GLLog::Write("[CustomLoader] Opcode map mode: inv(lut) direct");
            }
            else
            {
                GLLog::Write("[CustomLoader] WARNING: OpcodeLookupTable did not match probe!");
            }

            return s_Map;
        }

        struct FeedbackSlot
        {
            uint32_t kind = 0;
            uint32_t a = 0;
            uint32_t b = 0;
            uint32_t c = 0;
        };
        static_assert(sizeof(FeedbackSlot) == 16, "FeedbackSlot must match Luau FeedbackVectorSlot (16 bytes)");

        inline void PinTempGc(lua_State* L, LuaTable* pinTbl, int& pinCount, GCObject* obj)
        {
            if (!pinTbl || !obj)
                return;
            TValue tv{};
            tv.tt = obj->tt;
            tv.value.gc = obj;
            *Roblox::LuaH_SetNum(L, pinTbl, ++pinCount) = tv;
            LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(pinTbl), obj);
        }

        inline void PinClosureInRegistry(lua_State* L, Closure* cl)
        {
            LuaTable* reg = LuauApi::Registry(L);
            if (!reg || !cl)
                return;

            constexpr const char* kPinTableKey = "__gl_pinned_closures";
            const TValue* tv = LuauApi::RawGetStr(L, reg, kPinTableKey);
            LuaTable* pinTbl = nullptr;
            if (tv && tv->tt == LUA_TTABLE && tv->value.gc)
            {
                pinTbl = reinterpret_cast<LuaTable*>(tv->value.gc);
            }
            else
            {
                pinTbl = Roblox::LuaH_New(L, 16, 0);
                TValue tVal{};
                tVal.tt = LUA_TTABLE;
                tVal.value.gc = reinterpret_cast<GCObject*>(pinTbl);
                LuauApi::SetTableField(L, reg, kPinTableKey, tVal);
            }

            int nextIdx = Roblox::LuaH_GetN(pinTbl) + 1;
            TValue cTv{};
            cTv.tt = LUA_TFUNCTION;
            cTv.value.gc = reinterpret_cast<GCObject*>(cl);
            *Roblox::LuaH_SetNum(L, pinTbl, nextIdx) = cTv;
            LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(pinTbl), reinterpret_cast<GCObject*>(cl));
        }
    } // namespace Detail

    // Compiles `source` (using standard unencoded Luau::compile) and loads the
    // resulting bytecode directly into Roblox Proto/Closure structures via
    // LuaF_NewProto + LuaF_NewLClosure, bypassing LuaVM_Load / Luau_Load size
    // and signing gates completely. Pushes the resulting Closure* onto L->top.
    inline bool CompileAndLoadDirect(lua_State* L, const std::string& source, const char* chunkName, std::string* outError, std::vector<const Proto*>* outProtos = nullptr, LuaTable* envOverride = nullptr)
    {
        auto setError = [&](const char* msg) {
            if (outError) *outError = msg ? msg : "unknown error";
        };

        if (!L || !Roblox::LuaF_NewProto || !Roblox::LuaF_NewLClosure)
        {
            setError("LuaF_NewProto or LuaF_NewLClosure missing");
            return false;
        }

        static const char* mutableGlobals[] = {
            "Game", "Workspace", "game", "plugin", "script", "shared", "workspace", "_G", nullptr
        };
        Luau::CompileOptions options;
        options.optimizationLevel = 1;
        options.debugLevel = 1;
        options.vectorLib = "Vector3";
        options.vectorCtor = "new";
        options.vectorType = "Vector3";
        options.mutableGlobals = mutableGlobals;

        // Compile without GLBytecodeEncoder so instructions start as raw LuauOpcodes.
        std::string bc = Luau::compile(source, options, { true, true }, nullptr);
        if (bc.empty())
        {
            setError("compilation returned empty bytecode");
            return false;
        }
        if (bc[0] == '\0')
        {
            const char* err = bc.size() > 1 ? bc.c_str() + 1 : "compile error";
            setError(err);
            return false;
        }

        const uint8_t* opMap = Detail::GetRawToVmOpcodeMap(L);

        const uint8_t* data = reinterpret_cast<const uint8_t*>(bc.data());
        const size_t size = bc.size();
        size_t offset = 0;

        uint8_t version = 0;
        uint8_t typesversion = 0;
        if (!Detail::ReadRaw(data, size, offset, version) || version < LBC_VERSION_MIN || version > LBC_VERSION_MAX)
        {
            setError("unsupported bytecode version");
            return false;
        }
        if (version >= 4)
        {
            if (!Detail::ReadRaw(data, size, offset, typesversion) ||
                typesversion < LBC_TYPE_VERSION_MIN || typesversion > LBC_TYPE_VERSION_MAX)
            {
                setError("unsupported types version");
                return false;
            }
        }

        LuaTable* envt = envOverride ? envOverride : L->gt;
        TString* sourceTs = LuauApi::MakeTString(L, chunkName ? chunkName : "=GLInternal", std::strlen(chunkName ? chunkName : "=GLInternal"));

        uint32_t stringCount = 0;
        if (!Detail::ReadVarInt(data, size, offset, stringCount) || stringCount > 1000000)
        {
            setError("invalid string count");
            return false;
        }

        // Pin temporary strings/tables/closures on stack while building protos
        std::vector<TString*> strings(stringCount, nullptr);
        LuaTable* tempPinTbl = Roblox::LuaH_New(L, static_cast<int>(stringCount) + 64, 0);
        int tempPinCount = 0;
        LuauApi::EnsureStack(L, 4);
        LuauApi::PushTable(L, tempPinTbl);

        Detail::PinTempGc(L, tempPinTbl, tempPinCount, reinterpret_cast<GCObject*>(sourceTs));

        for (uint32_t i = 0; i < stringCount; ++i)
        {
            uint32_t len = 0;
            if (!Detail::ReadVarInt(data, size, offset, len) || offset + len > size)
            {
                LuauApi::Pop(L, 1);
                setError("truncated string table");
                return false;
            }
            TString* ts = LuauApi::MakeTString(L, reinterpret_cast<const char*>(data + offset), len);
            offset += len;
            strings[i] = ts;
            Detail::PinTempGc(L, tempPinTbl, tempPinCount, reinterpret_cast<GCObject*>(ts));
        }

        // Userdata type remapping (typesversion >= 3)
        if (typesversion >= 3)
        {
            for (;;)
            {
                uint8_t idx = 0;
                if (!Detail::ReadRaw(data, size, offset, idx))
                {
                    LuauApi::Pop(L, 1);
                    setError("truncated userdata type table");
                    return false;
                }
                if (idx == 0)
                    break;
                uint32_t nameRef = 0;
                if (!Detail::ReadVarInt(data, size, offset, nameRef))
                {
                    LuauApi::Pop(L, 1);
                    setError("truncated userdata type name");
                    return false;
                }
            }
        }

        uint32_t protoCount = 0;
        if (!Detail::ReadVarInt(data, size, offset, protoCount) || protoCount == 0 || protoCount > 100000)
        {
            LuauApi::Pop(L, 1);
            setError("invalid proto count");
            return false;
        }

        std::vector<Proto*> protos(protoCount, nullptr);
        for (uint32_t i = 0; i < protoCount; ++i)
        {
            Proto* p = Roblox::LuaF_NewProto(L);
            if (!p)
            {
                LuauApi::Pop(L, 1);
                setError("LuaF_NewProto returned null");
                return false;
            }
            p->marked |= LuauApi::kFixedBit;
            p->bytecodeid = static_cast<int>(i);
            protos[i] = p;
        }

        for (uint32_t i = 0; i < protoCount; ++i)
        {
            uint32_t protoSize = 0;
            if (version >= 12)
            {
                if (!Detail::ReadVarInt(data, size, offset, protoSize) || offset + protoSize > size)
                {
                    LuauApi::Pop(L, 1);
                    setError("truncated protoSize");
                    return false;
                }
            }
            const size_t protoStartOffset = offset;

            Proto* p = protos[i];
            if (!Detail::ReadRaw(data, size, offset, p->maxstacksize) ||
                !Detail::ReadRaw(data, size, offset, p->numparams) ||
                !Detail::ReadRaw(data, size, offset, p->nups) ||
                !Detail::ReadRaw(data, size, offset, p->is_vararg))
            {
                LuauApi::Pop(L, 1);
                setError("truncated proto header");
                return false;
            }

            if (version >= 4)
            {
                if (!Detail::ReadRaw(data, size, offset, p->flags))
                {
                    LuauApi::Pop(L, 1);
                    setError("truncated proto flags");
                    return false;
                }
                uint32_t typeSize = 0;
                if (!Detail::ReadVarInt(data, size, offset, typeSize) || offset + typeSize > size)
                {
                    LuauApi::Pop(L, 1);
                    setError("truncated proto typeinfo");
                    return false;
                }
                offset += typeSize;
            }

            uint32_t sizecode = 0;
            if (!Detail::ReadVarInt(data, size, offset, sizecode) || offset + sizecode * sizeof(uint32_t) > size)
            {
                LuauApi::Pop(L, 1);
                setError("truncated proto code");
                return false;
            }
            uint32_t* code = sizecode ? new uint32_t[sizecode]() : nullptr;
            if (sizecode)
            {
                std::memcpy(code, data + offset, sizecode * sizeof(uint32_t));
                offset += sizecode * sizeof(uint32_t);
                for (uint32_t pc = 0; pc < sizecode;)
                {
                    uint8_t rawOp = static_cast<uint8_t>(code[pc] & 0xFFu);
                    int len = Luau::getOpLength(LuauOpcode(rawOp));
                    uint8_t vmOp = opMap[rawOp];
                    code[pc] = (code[pc] & ~0xFFu) | vmOp;
                    pc += static_cast<uint32_t>(len);
                }
            }
            p->code = code;
            p->codeentry = code;
            p->sizecode = static_cast<int>(sizecode);

            uint32_t sizek = 0;
            if (!Detail::ReadVarInt(data, size, offset, sizek))
            {
                LuauApi::Pop(L, 1);
                setError("truncated sizek");
                return false;
            }
            TValue* k = sizek ? new TValue[sizek]() : nullptr;
            p->k = k;
            p->sizek = static_cast<int>(sizek);

            for (uint32_t j = 0; j < sizek; ++j)
            {
                uint8_t ctype = 0;
                if (!Detail::ReadRaw(data, size, offset, ctype))
                {
                    LuauApi::Pop(L, 1);
                    setError("truncated constant type");
                    return false;
                }
                k[j].tt = LUA_TNIL;

                switch (ctype)
                {
                case LBC_CONSTANT_NIL:
                    break;

                case LBC_CONSTANT_BOOLEAN:
                {
                    uint8_t b = 0;
                    if (!Detail::ReadRaw(data, size, offset, b)) { LuauApi::Pop(L, 1); return false; }
                    k[j].tt = LUA_TBOOLEAN;
                    k[j].value.b = b ? 1 : 0;
                    break;
                }

                case LBC_CONSTANT_NUMBER:
                {
                    double n = 0.0;
                    if (!Detail::ReadRaw(data, size, offset, n)) { LuauApi::Pop(L, 1); return false; }
                    k[j].tt = LUA_TNUMBER;
                    k[j].value.n = n;
                    break;
                }

                case LBC_CONSTANT_VECTOR:
                {
                    float x = 0, y = 0, z = 0, w = 0;
                    if (!Detail::ReadRaw(data, size, offset, x) || !Detail::ReadRaw(data, size, offset, y) ||
                        !Detail::ReadRaw(data, size, offset, z) || !Detail::ReadRaw(data, size, offset, w))
                    {
                        LuauApi::Pop(L, 1);
                        return false;
                    }
                    k[j].tt = LUA_TVECTOR;
                    k[j].value.v[0] = x;
                    k[j].value.v[1] = y;
                    std::memcpy(&k[j].extra[0], &z, sizeof(float));
                    break;
                }

                case LBC_CONSTANT_VECTORD:
                {
                    double x = 0, y = 0, z = 0, w = 0;
                    if (!Detail::ReadRaw(data, size, offset, x) || !Detail::ReadRaw(data, size, offset, y) ||
                        !Detail::ReadRaw(data, size, offset, z) || !Detail::ReadRaw(data, size, offset, w))
                    {
                        LuauApi::Pop(L, 1);
                        return false;
                    }
                    float fx = static_cast<float>(x), fy = static_cast<float>(y), fz = static_cast<float>(z);
                    k[j].tt = LUA_TVECTOR;
                    k[j].value.v[0] = fx;
                    k[j].value.v[1] = fy;
                    std::memcpy(&k[j].extra[0], &fz, sizeof(float));
                    break;
                }

                case LBC_CONSTANT_STRING:
                {
                    bool okStr = true;
                    TString* ts = Detail::ReadString(strings, data, size, offset, okStr);
                    if (!okStr) { LuauApi::Pop(L, 1); return false; }
                    if (ts)
                    {
                        k[j].tt = LUA_TSTRING;
                        k[j].value.gc = reinterpret_cast<GCObject*>(ts);
                        LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(p), reinterpret_cast<GCObject*>(ts));
                    }
                    break;
                }

                case LBC_CONSTANT_IMPORT:
                {
                    uint32_t iid = 0;
                    if (!Detail::ReadRaw(data, size, offset, iid)) { LuauApi::Pop(L, 1); return false; }
                    k[j] = Detail::ResolveImport(L, envt, k, iid);
                    if (k[j].tt >= LUA_TSTRING && k[j].value.gc)
                        LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(p), k[j].value.gc);
                    break;
                }

                case LBC_CONSTANT_TABLE:
                {
                    uint32_t keys = 0;
                    if (!Detail::ReadVarInt(data, size, offset, keys)) { LuauApi::Pop(L, 1); return false; }
                    LuaTable* h = Roblox::LuaH_New(L, 0, static_cast<int>(keys));
                    Detail::PinTempGc(L, tempPinTbl, tempPinCount, reinterpret_cast<GCObject*>(h));
                    for (uint32_t t = 0; t < keys; ++t)
                    {
                        uint32_t keyIdx = 0;
                        if (!Detail::ReadVarInt(data, size, offset, keyIdx) || keyIdx >= sizek) { LuauApi::Pop(L, 1); return false; }
                        TValue tblTv{}; tblTv.tt = LUA_TTABLE; tblTv.value.gc = reinterpret_cast<GCObject*>(h);
                        TValue zeroTv{}; zeroTv.tt = LUA_TNUMBER; zeroTv.value.n = 0.0;
                        TValue keyCopy = k[keyIdx];
                        Roblox::LuaV_SetTable(L, &tblTv, &keyCopy, &zeroTv);
                    }
                    k[j].tt = LUA_TTABLE;
                    k[j].value.gc = reinterpret_cast<GCObject*>(h);
                    LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(p), reinterpret_cast<GCObject*>(h));
                    break;
                }

                case LBC_CONSTANT_TABLE_WITH_CONSTANTS:
                {
                    uint32_t keys = 0;
                    if (!Detail::ReadVarInt(data, size, offset, keys)) { LuauApi::Pop(L, 1); return false; }
                    LuaTable* h = Roblox::LuaH_New(L, 0, static_cast<int>(keys));
                    Detail::PinTempGc(L, tempPinTbl, tempPinCount, reinterpret_cast<GCObject*>(h));
                    TValue tblTv{}; tblTv.tt = LUA_TTABLE; tblTv.value.gc = reinterpret_cast<GCObject*>(h);
                    std::vector<uint32_t> nilKeys;
                    for (uint32_t t = 0; t < keys; ++t)
                    {
                        uint32_t keyIdx = 0;
                        int32_t cIdx = -1;
                        if (!Detail::ReadVarInt(data, size, offset, keyIdx) || keyIdx >= sizek ||
                            !Detail::ReadRaw(data, size, offset, cIdx))
                        {
                            LuauApi::Pop(L, 1);
                            return false;
                        }
                        TValue keyCopy = k[keyIdx];
                        if (cIdx >= 0 && static_cast<uint32_t>(cIdx) < sizek)
                        {
                            if (k[cIdx].tt == LUA_TNIL)
                                nilKeys.push_back(keyIdx);
                            else
                            {
                                TValue valCopy = k[cIdx];
                                Roblox::LuaV_SetTable(L, &tblTv, &keyCopy, &valCopy);
                                if (valCopy.tt >= LUA_TSTRING && valCopy.value.gc)
                                    LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(h), valCopy.value.gc);
                                continue;
                            }
                        }
                        TValue zeroTv{}; zeroTv.tt = LUA_TNUMBER; zeroTv.value.n = 0.0;
                        Roblox::LuaV_SetTable(L, &tblTv, &keyCopy, &zeroTv);
                    }
                    for (uint32_t nk : nilKeys)
                    {
                        TValue keyCopy = k[nk];
                        TValue nilTv{}; nilTv.tt = LUA_TNIL;
                        Roblox::LuaV_SetTable(L, &tblTv, &keyCopy, &nilTv);
                    }
                    k[j] = tblTv;
                    LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(p), reinterpret_cast<GCObject*>(h));
                    break;
                }

                case LBC_CONSTANT_CLOSURE:
                {
                    uint32_t fid = 0;
                    if (!Detail::ReadVarInt(data, size, offset, fid) || fid >= protoCount) { LuauApi::Pop(L, 1); return false; }
                    Proto* cp = protos[fid];
                    Closure* ccl = Roblox::LuaF_NewLClosure(L, cp->nups, envt, cp);
                    if (ccl)
                    {
                        ccl->preload = (ccl->nupvalues > 0) ? 1 : 0;
                        Detail::PinTempGc(L, tempPinTbl, tempPinCount, reinterpret_cast<GCObject*>(ccl));
                        LuauApi::ObjBarrier(L, reinterpret_cast<GCObject*>(p), reinterpret_cast<GCObject*>(ccl));
                    }
                    k[j].tt = LUA_TFUNCTION;
                    k[j].value.gc = reinterpret_cast<GCObject*>(ccl);
                    break;
                }

                default:
                    LuauApi::Pop(L, 1);
                    setError("unsupported constant type in bytecode");
                    return false;
                }
            }

            uint32_t sizep = 0;
            if (!Detail::ReadVarInt(data, size, offset, sizep)) { LuauApi::Pop(L, 1); return false; }
            Proto** subps = sizep ? new Proto*[sizep]() : nullptr;
            for (uint32_t j = 0; j < sizep; ++j)
            {
                uint32_t fid = 0;
                if (!Detail::ReadVarInt(data, size, offset, fid) || fid >= protoCount) { LuauApi::Pop(L, 1); return false; }
                subps[j] = protos[fid];
            }
            p->p.Set(subps);
            p->sizep = static_cast<int>(sizep);

            uint32_t linedef = 0;
            if (!Detail::ReadVarInt(data, size, offset, linedef)) { LuauApi::Pop(L, 1); return false; }
            p->linedefined = static_cast<int>(linedef);

            bool okDbg = true;
            TString* dbgName = Detail::ReadString(strings, data, size, offset, okDbg);
            if (!okDbg) { LuauApi::Pop(L, 1); return false; }
            p->debugname.Set(dbgName);
            p->source.Set(sourceTs);

            uint8_t hasLineInfo = 0;
            if (!Detail::ReadRaw(data, size, offset, hasLineInfo)) { LuauApi::Pop(L, 1); return false; }
            if (hasLineInfo)
            {
                uint8_t gap = 0;
                if (!Detail::ReadRaw(data, size, offset, gap)) { LuauApi::Pop(L, 1); return false; }
                p->linegaplog2 = gap;
                uint32_t intervals = sizecode ? (((sizecode - 1) >> gap) + 1) : 0;
                if (offset + sizecode + intervals * sizeof(int32_t) > size) { LuauApi::Pop(L, 1); return false; }

                uint8_t* li = sizecode ? new uint8_t[sizecode]() : nullptr;
                if (sizecode)
                {
                    uint8_t lastOffset = 0;
                    for (uint32_t j = 0; j < sizecode; ++j)
                    {
                        lastOffset = static_cast<uint8_t>(lastOffset + data[offset++]);
                        li[j] = lastOffset;
                    }
                }
                int* ali = intervals ? new int[intervals]() : nullptr;
                if (intervals)
                {
                    int lastLine = 0;
                    for (uint32_t j = 0; j < intervals; ++j)
                    {
                        int32_t delta = 0;
                        std::memcpy(&delta, data + offset, sizeof(int32_t));
                        offset += sizeof(int32_t);
                        lastLine += delta;
                        ali[j] = lastLine;
                    }
                }
                p->lineinfo.Set(li);
                p->abslineinfo.Set(ali);
                p->sizelineinfo = static_cast<int>(sizecode);
            }

            uint8_t hasDebugInfo = 0;
            if (!Detail::ReadRaw(data, size, offset, hasDebugInfo)) { LuauApi::Pop(L, 1); return false; }
            if (hasDebugInfo)
            {
                uint32_t sizelocvars = 0;
                if (!Detail::ReadVarInt(data, size, offset, sizelocvars)) { LuauApi::Pop(L, 1); return false; }
                for (uint32_t j = 0; j < sizelocvars; ++j)
                {
                    bool okLv = true;
                    (void)Detail::ReadString(strings, data, size, offset, okLv);
                    uint32_t spc = 0, epc = 0;
                    uint8_t reg = 0;
                    if (!okLv || !Detail::ReadVarInt(data, size, offset, spc) ||
                        !Detail::ReadVarInt(data, size, offset, epc) ||
                        !Detail::ReadRaw(data, size, offset, reg))
                    {
                        LuauApi::Pop(L, 1);
                        return false;
                    }
                }
                uint32_t sizeupvals = 0;
                if (!Detail::ReadVarInt(data, size, offset, sizeupvals)) { LuauApi::Pop(L, 1); return false; }
                for (uint32_t j = 0; j < sizeupvals; ++j)
                {
                    bool okUv = true;
                    (void)Detail::ReadString(strings, data, size, offset, okUv);
                    if (!okUv) { LuauApi::Pop(L, 1); return false; }
                }
            }

            if (version >= 11)
            {
                uint32_t fbSize = 0;
                if (!Detail::ReadVarInt(data, size, offset, fbSize)) { LuauApi::Pop(L, 1); return false; }
                Detail::FeedbackSlot* fbSlots = fbSize ? new Detail::FeedbackSlot[fbSize]() : nullptr;
                for (uint32_t j = 0; j < fbSize; ++j)
                {
                    uint8_t st = 0;
                    uint32_t v = 0;
                    if (!Detail::ReadRaw(data, size, offset, st) || !Detail::ReadVarInt(data, size, offset, v))
                    {
                        delete[] fbSlots;
                        LuauApi::Pop(L, 1);
                        return false;
                    }
                    fbSlots[j].kind = st;
                    fbSlots[j].a = v;
                    fbSlots[j].b = 0;
                    fbSlots[j].c = (st == LFT_CONSTRUCT) ? 0u : 0u;
                }
                p->feedbackvec = reinterpret_cast<struct FeedbackVectorSlot*>(fbSlots);
                p->feedbackvecsize = static_cast<int>(fbSize);
            }

            if (version >= 12 && (p->flags & 0x04 /* LPF_INLINABLE */) != 0)
            {
                uint64_t cost = 0;
                if (!Detail::ReadVarInt64(data, size, offset, cost)) { LuauApi::Pop(L, 1); return false; }
                p->cost = cost;
            }

            if (version >= 12)
                offset = protoStartOffset + protoSize;
        }

        uint32_t mainId = 0;
        if (!Detail::ReadVarInt(data, size, offset, mainId) || mainId >= protoCount)
        {
            LuauApi::Pop(L, 1);
            setError("invalid mainId");
            return false;
        }

        Closure* mainCl = Roblox::LuaF_NewLClosure(L, protos[mainId]->nups, envt, protos[mainId]);
        if (!mainCl)
        {
            LuauApi::Pop(L, 1);
            setError("LuaF_NewLClosure returned null");
            return false;
        }

        // Pop tempPinTbl and pin mainCl so GC keeps everything alive
        LuauApi::Pop(L, 1);
        Detail::PinClosureInRegistry(L, mainCl);
        if (outProtos)
        {
            outProtos->reserve(outProtos->size() + protos.size());
            for (Proto* pr : protos)
                outProtos->push_back(pr);
        }
        LuauApi::PushClosure(L, mainCl);
        GLLog::Write("[CustomLoader] Loaded %zu bytes raw (%u protos) directly into Closure 0x%p",
            size, protoCount, mainCl);
        return true;
    }
}
