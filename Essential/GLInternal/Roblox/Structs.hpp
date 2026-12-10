#pragma once

#include <cstdint>
#include <cstddef>
#include <memory>
#include <vector>
#include "Encryptions.hpp"

struct lua_State;
struct global_State;
struct LuaTable;
struct TString;
struct Proto;
struct Closure;
struct CallInfo;
struct UpVal;
struct LocVar;
struct lua_Debug;
struct lua_Page;
struct GCObject;

using Instruction = uint32_t;
using lua_CFunction = int(*)(lua_State* L);
using lua_Continuation = int(*)(lua_State* L, int status);

namespace RBX
{
    struct Name;
    namespace Reflection
    {
        struct ClassDescriptor;
        struct DescribedBase;
    }

    struct LiveThreadRef
    {
        int _Refs;
        char Pad0[0x24];
        lua_State* thread;
        int32_t thread_ref;
        int32_t objectId;
    };

    struct debugger_result_t
    {
        std::int32_t result;
        std::int32_t unk[0x4];
    };
}

enum lua_Type
{
    LUA_TNONE = -1,
    LUA_TNIL = 0,
    LUA_TBOOLEAN = 1,
    LUA_TLIGHTUSERDATA = 2,
    LUA_TNUMBER = 3,
    LUA_TVECTOR = 4,
    LUA_TSTRING = 5,
    LUA_TTABLE = 6,
    LUA_TFUNCTION = 7,
    LUA_TUSERDATA = 8,
    LUA_TTHREAD = 9,
    LUA_TBUFFER = 10,
};

union Value
{
    GCObject* gc;
    void* p;
    double n;
    int b;
    float v[2];
};

// Reordered in 0.750.0.7502041 (hyperion_win_next.txt)
#define CommonHeader \
    uint8_t memcat; \
    uint8_t tt; \
    uint8_t marked

struct GCObject
{
    CommonHeader;
};

struct TValue
{
    Value value; // 0x0
    int32_t extra[1]; // 0x8
    int tt; // 0xC
};

struct LuaNode
{
    TValue val;
    TValue key;
};

struct LuaTable
{
    CommonHeader; // 0x0
    uint8_t nodemask8; // 0x3
    uint8_t lsizenode; // 0x4
    uint8_t safeenv; // 0x5
    uint8_t readonly; // 0x6
    uint8_t tmcache; // 0x7
    int sizearray; // 0x8
    union
    {
        int lastfree; // 0xC
        int aboundary; // 0xC
    }; // 0xC
    LuaNode* node; // 0x10
    TValue* array; // 0x18
    GCObject* gclist; // 0x20
    LuaTable* metatable; // 0x28
};

struct stringtable
{
    TString** hash; // 0x0
    int size; // 0x8
    uint32_t saltmult; // 0xC
    uint32_t saltadd; // 0x10
    uint8_t hashshift; // 0x14
    uint32_t nuse; // 0x18
};

struct UpVal
{
    CommonHeader; // 0x0
    uint8_t markedopen; // 0x3
    TValue* v; // 0x8
    struct
    {
        union
        {
            struct
            {
                UpVal* prev; // 0x10
                UpVal* next; // 0x18
                UpVal* threadnext; // 0x20
            } open; // 0x10
            TValue value; // 0x10
        }; // 0x10
    } u; // 0x10
};

struct lua_Callbacks
{
    void* userdata; // 0x0
    void (*interrupt)(lua_State* L, int gc); // 0x8
    void (*preresume)(lua_State* L); // 0x10
    void (*postresume)(lua_State* L); // 0x18
    void (*userfinalizer)(lua_State* L, lua_State* co); // 0x20
    void (*userthread)(lua_State* LP, lua_State* L); // 0x28
    void (*onfree)(lua_State* L, void* block); // 0x30
    void (*debuginterrupt)(lua_State* L, lua_Debug* ar); // 0x38
    int16_t (*useratom)(lua_State* L, const char* s, size_t l); // 0x40
    void (*onallocate)(lua_State* L, void* block, size_t osize, size_t nsize, uint8_t memcat, int tt, int tag); // 0x48
    void (*debugbreak)(lua_State* L, lua_Debug* ar); // 0x50
    void (*debugprotectederror)(lua_State* L); // 0x58
    void (*panic)(lua_State* L, int errcode); // 0x60
    void (*debugstep)(lua_State* L, lua_Debug* ar); // 0x68
};

struct Udata
{
    CommonHeader; // 0x0
    unsigned char tag; // 0x3
    int len; // 0x4
    UDATA_META_ENC<struct LuaTable*> metatable; // 0x8
    char data[1]; // 0x10
};

struct TString
{
    CommonHeader; // 0x0
    uint16_t lowBits; // 0x4
    int16_t atom; // 0x6
    TString* next; // 0x8
    TSTRING_HASH_ENC<unsigned int> hash; // 0x10
    unsigned int len; // 0x14
    char data[1]; // 0x18
};
static_assert(offsetof(TString, data) == 0x18, "TString::data offset mismatch for v0.750.0.7502041");

struct Proto
{
    CommonHeader; // 0x0
    unsigned char maxstacksize; // 0x3
    unsigned char numparams; // 0x4
    unsigned char is_vararg; // 0x5
    unsigned char nups; // 0x6
    unsigned char flags; // 0x7
    PROTO_SOURCE_ENC<TString*> source; // 0x8
    PROTO_LINEINFO_ENC<unsigned char*> lineinfo; // 0x10
    PROTO_DEBUGINSN_ENC<unsigned char*> debuginsn; // 0x18
    uint32_t execcount; // 0x20
    PROTO_USERDATA_ENC<uint64_t*> userdata; // 0x28
    PROTO_TYPEINFO_ENC<unsigned char*> typeinfo; // 0x30
    uint8_t execflags; // 0x38
    uint8_t pad_39[7]; // 0x39
    PROTO_LOCVARS_ENC<struct LocVar*> locvars; // 0x40
    PROTO_DEBUGNAME_ENC<TString*> debugname; // 0x48
    void* execdata; // 0x50
    uintptr_t exectarget; // 0x58
    TValue* k; // 0x60
    unsigned int* code; // 0x68
    PROTO_ABSLINEINFO_ENC<int*> abslineinfo; // 0x70
    PROTO_UPVALUES_ENC<TString**> upvalues; // 0x78
    unsigned int* codeentry; // 0x80
    GCObject* gclist; // 0x88
    PROTO_P_ENC<Proto**> p; // 0x90
    int bytecodeid; // 0x98
    int sizep; // 0x9C
    int sizeupvalues; // 0xA0
    int linegaplog2; // 0xA4
    int sizek; // 0xA8
    int sizelineinfo; // 0xAC
    int linedefined; // 0xB0
    int sizecode; // 0xB4
    int sizetypeinfo; // 0xB8
    int sizelocvars; // 0xBC
    struct FeedbackVectorSlot* feedbackvec; // 0xC0
    int feedbackvecsize; // 0xC8
    int funid; // 0xCC
    Proto* optimized; // 0xD0
    Proto* deoptimized; // 0xD8
    uint64_t cost; // 0xE0
    void* lazyctx; // 0xE8
};
static_assert(sizeof(Proto) == 0xF0, "Proto size mismatch for v0.750.0.7502041");

struct Closure
{
    CommonHeader; // 0x0
    unsigned char isC; // 0x3
    unsigned char stacksize; // 0x4
    unsigned char nupvalues; // 0x5
    unsigned char preload; // 0x6
    GCObject* gclist; // 0x8
    LuaTable* env; // 0x10
    union
    {
        struct
        {
            CLOSURE_DEBUGNAME_ENC<TString*> debugname; // 0x18
            CLOSURE_CONT_ENC<lua_Continuation> cont; // 0x20
            lua_CFunction f; // 0x28
            TValue upvals[1]; // 0x30
        } c; // 0x18
        struct
        {
            Proto* p; // 0x18
            TValue uprefs[1]; // 0x20
        } l; // 0x18
    }; // 0x18
};

struct CallInfo
{
    TValue* base; // 0x0
    Proto* p; // 0x8
    TValue* func; // 0x10
    TValue* top; // 0x18
    union
    {
        const Instruction* savedpc; // 0x20
        int errfunc; // 0x20
    }; // 0x20
    int nresults; // 0x28
    unsigned int flags; // 0x2C
};

struct RobloxExtraSpace
{
    char gap_0[0x18];
    std::shared_ptr<void> shared; // 0x18
    char gap_1[0x18];
    uint64_t Capabilities; // 0x40
    std::weak_ptr<uintptr_t> identity_script_context; // 0x48
    char gap_2[0x10];
    std::weak_ptr<uintptr_t> Script; // 0x68
    uint32_t Identity; // 0x78
    char gap_3[0x14];
    std::weak_ptr<uintptr_t> Actor; // 0x90
    char gap_4[0x18];
};

struct lua_State
{
    CommonHeader; // 0x0
    uint8_t status; // 0x3
    bool singlestep; // 0x4
    bool isactive; // 0x5
    uint8_t activememcat; // 0x6
    TString* namecall; // 0x8
    GCObject* gclist; // 0x10
    global_State* global; // 0x18
    TValue* base; // 0x20
    TValue* stack_last; // 0x28
    CallInfo* ci; // 0x30
    TValue* top; // 0x38
    TValue* stack; // 0x40
    CallInfo* end_ci; // 0x48
    CallInfo* base_ci; // 0x50
    LuaTable* finalizers; // 0x58
    struct RobloxExtraSpace* userdata; // 0x60
    LuaTable* gt; // 0x68
    UpVal* openupval; // 0x70
    unsigned short nCcalls; // 0x78
    unsigned short baseCcalls; // 0x7A
    unsigned int cachedslot; // 0x7C
    LSTATE_STACKSIZE_ENC<int> stacksize; // 0x80
    int size_ci; // 0x84
};
static_assert(sizeof(lua_State) == 0x88, "lua_State size mismatch for v0.750.0.7502041");

struct lua_Page
{
    lua_Page* listprev; // 0x0
    lua_Page* listnext; // 0x8
    lua_Page* prev; // 0x10
    lua_Page* next; // 0x18
    int pageSize; // 0x20
    int blockSize; // 0x24
    void* freeList; // 0x28
    int freeNext; // 0x30
    int busyBlocks; // 0x34
    int flags; // 0x38
    char gap_0[0x4];
    union
    {
        char* dataptr; // 0x40
        char data[1]; // 0x40
    }; // 0x40
};

struct lua_Debug
{
    const char* name; // 0x0
    const char* short_src; // 0x8
    const char* source; // 0x10
    const char* what; // 0x18
    void* userdata; // 0x20
    int linedefined; // 0x28
    int protoid; // 0x2C
    int bytecodeid; // 0x30
    int currentline; // 0x34
    uint8_t isvararg; // 0x38
    uint8_t nparams; // 0x39
    uint8_t nupvals; // 0x3A
    char ssbuf[256]; // 0x3B
};

struct LocVar
{
    TString* varname; // 0x0
    int startpc; // 0x8
    int endpc; // 0xC
    uint8_t reg; // 0x10
};

struct Instance
{
    void** __vftable; // 0x0
    std::weak_ptr<RBX::Reflection::DescribedBase> _weak_this; // 0x8
    RBX::Reflection::ClassDescriptor* classDescriptor; // 0x18
    char Pad1[0x40];
    Instance* parent; // 0x60
    RBX::Name* name; // 0x68
    std::vector<std::shared_ptr<Instance>>* children; // 0x70
    std::_Ref_count_base* childrenControl; // 0x78
    char Pad2[0x18];
};
