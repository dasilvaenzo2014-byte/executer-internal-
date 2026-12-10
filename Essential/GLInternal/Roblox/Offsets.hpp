#pragma once

#include <cstdint>
#include <cstddef>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>
#include <memory>
#include <string>
#include "Structs.hpp"

#define REBASE(Address) ((Address) == 0 ? uintptr_t{0} : ((Address) + reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr))))

typedef enum { SUCCESS, YIELD, ERR } CoroutineResult;

namespace Offsets
{
    // Build target: Roblox WinClient v0.750.0.7502041 (version-70bb79661b974de9)
    // Sources: hyperion_win_next.txt + live RoDumper dump.json (2026-12-08)
    const uintptr_t Print                                = REBASE(0x1D4F3E0);
    const uintptr_t RawScheduler                         = REBASE(0x9AAE938); // confirmed in both hyperion_win_next.txt & dump.json
    const uintptr_t OpcodeLookupTable                    = REBASE(0x76A9B20);
    const uintptr_t AppdataInfoState                     = 0x380;
    const uintptr_t AppdataInfo                          = REBASE(0x14E5F20);
    const uintptr_t SingleSurfaceApp                     = REBASE(0x86018F8);
    const uintptr_t SingleSurfaceAppVft                  = REBASE(0x0); // UNSET — not present in hyperion_win_next.txt / dump.json
    const uintptr_t LuaVMLoad                            = REBASE(0x1FA1560);
    const uintptr_t FireMouseClick                       = REBASE(0x4355DC0);
    const uintptr_t FireRightMouseClick                  = REBASE(0x4355F60);

    const uintptr_t FireMouseHoverEnter                  = REBASE(0x4357330);
    const uintptr_t FireMouseHoverLeave                  = REBASE(0x43574D0);
    const uintptr_t IsLegalSendEvent                     = REBASE(0x0); // UNSET

    const uintptr_t FireTouchInterest                    = REBASE(0x1527330);
    const uintptr_t FireProximityPrompt                  = REBASE(0x36E6440);

    const uintptr_t TaskTable                            = REBASE(0x99E13C0); // dump.bin open_task
    const uintptr_t TaskSynchronize                      = REBASE(0x213B540); // dump.json
    const uintptr_t TaskDesynchronize                    = REBASE(0x213BAA0); // dump.json
    const uintptr_t TaskDefer                            = REBASE(0x213C800); // hyperion_win_next.txt
    const uintptr_t TaskSpawn                            = REBASE(0x213CCE0); // dump.bin open_task "spawn"
    const uintptr_t TaskDelay                            = REBASE(0x213D1F0); // dump.bin open_task "delay"
    const uintptr_t TaskWait                             = REBASE(0x213D4F0); // dump.json
    const uintptr_t TaskCancel                           = REBASE(0x213D7C0); // dump.bin open_task "cancel"

    const uintptr_t ScriptContextResume                  = REBASE(0x207BFB0);
    const uintptr_t GetScriptVMState                     = REBASE(0x1FACE60);
    const uintptr_t CastArgs                             = REBASE(0x1EFBC30);
    const uintptr_t ConnectionDisconnect                 = REBASE(0x0); // UNSET

    namespace InstanceBridge {
        const uintptr_t Push                             = REBASE(0x1F91900);
        const uintptr_t UserdataIndex                    = REBASE(0x0); // UNSET
        const uintptr_t UserdataNewIndex                 = REBASE(0x0); // UNSET
        const uintptr_t Index                            = REBASE(0x0); // UNSET
        const uintptr_t NewIndex                         = REBASE(0x0); // UNSET
        const uintptr_t UserdataNamecall                 = REBASE(0x0); // UNSET
        const uintptr_t RegisterUserdata                 = REBASE(0x0); // UNSET
        const uintptr_t UserdataTag                      = REBASE(0x0); // UNSET
    }

    namespace RobloxProperty {
        const uintptr_t GetProperty                      = REBASE(0x1D8CEB0); // hyperion_win_next.txt
        const uintptr_t KTable                           = REBASE(0x88EFD30);
        const uintptr_t NameManagerPtr                   = REBASE(0x8975CF8);
        const uintptr_t InternPropertyName               = REBASE(0x30808E0);
        const uintptr_t LookupPropertyName               = REBASE(0x3080CF0);
        constexpr uintptr_t PropertyMapOffset            = 0x1E8;
        constexpr uintptr_t NameId                       = 0x20;
        constexpr uint32_t MaxNameId                     = 0x4000;
    }

    namespace RobloxThread {
        const uintptr_t IdentityPtr                      = REBASE(0x8920778); // confirmed in both hyperion_win_next.txt & dump.json
        const uintptr_t Impersonator                     = REBASE(0x0); // UNSET
        const uintptr_t GetTlsPointer                    = REBASE(0x8840);    // hyperion_win_next.txt + confirmed inside dump.json 0x2134930 trace
        const uintptr_t GetDataModelLockOwner            = REBASE(0x0);       // UNSET
        const uintptr_t GetCapabilities                  = REBASE(0x0);       // UNSET (probe removed; unused in runtime)
        const uintptr_t RealCapabilityCheck              = REBASE(0x4EC5090); // 2026-12-09, version-70bb79661b974de9: re-derived via GLCompat.cpp's
                                                                               // derive_real_capability_check_rva() after fixing its string-match fallback
                                                                               // (old "%s"-style fragments no longer resolve since Roblox moved to "{}"
                                                                               // formatting -- see RobloxDumper-main GLCompat.cpp history). Confirmed live:
                                                                               // gl_capability_call_site_names found 25180 real xrefs (was 0 before the fix),
                                                                               // gl_real_check_prologue produced real hook-safety data (was "out of .text
                                                                               // range"). Not wired into any runtime .text patch -- kExperimentalCapability-
                                                                               // HooksEnabled (TaskScheduler.cpp) stays false; the active capability bypass
                                                                               // is OverrideTlsCapabilities' resolver-null write, which doesn't need this RVA.
                                                                               // Previous value (0x1172940) was from an older dump; re-verify on every
                                                                               // Roblox update, addresses have been observed to shift between dumps.
        constexpr uintptr_t IdentityStructIdentity       = 0x0;
        constexpr uintptr_t IdentityStructCapabilities   = 0x28;
        constexpr uintptr_t IdentityStructCapabilityResolver = 0x30;
        constexpr uintptr_t IdentityStructResolverContext = 0x18;

        const uintptr_t GetScopeContext                  = REBASE(0x2EDC380); // dump.bin verified via +0x1C0/+0x1C2 readers
        constexpr uintptr_t ScopeContextDepth            = 0x1C0;
        constexpr uintptr_t ScopeContextThreshold        = 0x1C2;
    }

    namespace Flags {
        const uintptr_t LockViolationInstanceCrash       = REBASE(0x859EC70);
        const uintptr_t LockViolationScriptCrash         = REBASE(0x8551E58);
        const uintptr_t LuaStepIntervalMsOverrideEnabled = REBASE(0x0); // UNSET
        const uintptr_t TaskSchedulerTargetFps           = REBASE(0x8568BD0);
        const uintptr_t Registry                         = REBASE(0x897EB28);
        const uintptr_t ValueGetSetIntVftable            = REBASE(0x753ECD0);
        const uintptr_t ValueGetSetDynamicIntVftable     = REBASE(0x753EBB8);
        const uintptr_t ValueGetSetStringVftable         = REBASE(0x753EF00);
        const uintptr_t ValueGetSetBoolVftable           = REBASE(0x753F018);
        const uintptr_t ValueGetSetDynamicBoolVftable    = REBASE(0x753EAA0);
        const uintptr_t ValueGetSetChannelVftable        = REBASE(0x753EDE8);
        const uintptr_t UseRbxTransportClient            = REBASE(0x8581128);
        const uintptr_t RakNetFallbackToRbxTransport     = REBASE(0x8595498);
        namespace Reg {
            constexpr uintptr_t ListHead                 = 0x8;
            constexpr uintptr_t Buckets                  = 0x18;
            constexpr uintptr_t Mask                     = 0x30;
            constexpr uintptr_t NodePrevLink             = 0x8;
            constexpr uintptr_t NodeNext                 = 0x0;
            constexpr uintptr_t NodeKey                  = 0x10;
            constexpr uintptr_t NodeEntry                = 0x30;
            constexpr uintptr_t EntryStorage             = 0x20;
            constexpr uintptr_t EntrySnapshot            = 0x28;
            constexpr size_t    MaxFlags                 = 65536;
        }
    }

    namespace Bytecode {
        constexpr unsigned OpcodeWireMultiplier          = 227;
    }

    namespace Luau {
        const uintptr_t Luau_Execute                     = REBASE(0x247A490);
        const uintptr_t LuaO_NilObject                   = REBASE(0x6AE6FB8);
        const uintptr_t LuaH_DummyNode                   = REBASE(0x6AE6E70);
        const uintptr_t LuaC_Step                        = REBASE(0x2464BB0); // confirmed in hyperion_win_next.txt & dump.json trace
        const uintptr_t GcStep                           = REBASE(0x2464940);
        const uintptr_t Freeobj                          = REBASE(0x2463260);
        const uintptr_t Luau_Load                        = REBASE(0x24681C0);
        const uintptr_t LuaT_Eventnames                  = REBASE(0x6AE6F00); // dump.bin ltm.cpp ("__index".."__metatable")
        const uintptr_t LuaT_Typenames                   = REBASE(0x6AE6E90); // dump.bin ("nil".."object")
        const uintptr_t NewUserdataTagged                = REBASE(0x2448610);
        const uintptr_t Throw                            = REBASE(0x244A3F0);
        const uintptr_t CallInternal                     = REBASE(0x2446870);
        const uintptr_t CallYieldable                    = REBASE(0x244A4D0);
        const uintptr_t Execute                          = REBASE(0x2487990);
        const uintptr_t ExecuteSingleStep                = REBASE(0x247ACD0);
        const uintptr_t GetTypeName                      = REBASE(0x2445080); // confirmed in both hyperion_win_next.txt & dump.json
        const uintptr_t GetObjectTypeName                = REBASE(0x24E0570);
        const uintptr_t GetObjectTypeNameString          = REBASE(0x24E03E0);
        const uintptr_t GetLine                          = REBASE(0x2465260);

        // Verified for v0.750.0.7502041 from unpacked dump.bin disassembly
        const uintptr_t LuaA_PushObject                  = REBASE(0x24444C0);
        const uintptr_t Lua_CheckStack                   = REBASE(0x2444530);
        const uintptr_t Lua_XMove                        = REBASE(0x2444CE0);
        const uintptr_t Lua_PushValueTo                  = REBASE(0x2444DC0);
        const uintptr_t Lua_Replace                      = REBASE(0x2444ED0);
        const uintptr_t Lua_IsNumber                     = REBASE(0x24450A0);
        const uintptr_t Lua_IsString                     = REBASE(0x2445120);
        const uintptr_t Lua_Equal                        = REBASE(0x0); // partial CC at 0x2445279 in lobby dump.bin; unused
        const uintptr_t Lua_RawEqual                     = REBASE(0x2445190);
        const uintptr_t Lua_ToIntegerX                   = REBASE(0x24454A0);
        const uintptr_t Lua_ToVector                     = REBASE(0x2445550);
        const uintptr_t Lua_ToUserdataTagged             = REBASE(0x24455C0);
        const uintptr_t Lua_UserdataTag                  = REBASE(0x0); // CC at 0x2445636 in lobby dump.bin; unused
        const uintptr_t Lua_ToThread                     = REBASE(0x24456A0);
        const uintptr_t Lua_PushInteger                  = REBASE(0x2445700);
        const uintptr_t Lua_PushUnsigned                 = REBASE(0x2445770);
        const uintptr_t Lua_PushVector                   = REBASE(0x24457E0);
        const uintptr_t Lua_PushFStringL                 = REBASE(0x24458E0);
        const uintptr_t Lua_PushLightUserdata            = REBASE(0x2445950);
        const uintptr_t Lua_PushThread                   = REBASE(0x24459C0);
        const uintptr_t Lua_GetFenvTop                   = REBASE(0x2445A50);
        const uintptr_t Lua_SetFenvTop                   = REBASE(0x2445B00);
        const uintptr_t Lua_CallYieldable                = REBASE(0x2445BC0);
        const uintptr_t Lua_PCallYieldable               = REBASE(0x0); // 0x2446xxx encrypted CC in lobby dump.bin; Lua_PCall uses LuaD_RawRunProtected + LuaD_FCall
        const uintptr_t LuaD_FCall                       = REBASE(0x2446870); // CallInternal (hyperion_win_next.txt)
        const uintptr_t LuaD_CallInt                     = REBASE(0x244A4D0); // CallYieldable (hyperion_win_next.txt)
        const uintptr_t LuaD_SetErrorObj                 = REBASE(0x244AD50);
        const uintptr_t Lua_Call                         = Lua_CallYieldable;
        const uintptr_t Lua_PCall                        = Lua_PCallYieldable;
        const uintptr_t Lua_CoStatus                     = REBASE(0x2447240);
        const uintptr_t Lua_Resume                       = REBASE(0x0); // 0x244BE00 encrypted CC in lobby dump.bin; unused
        const uintptr_t Lua_GC                           = REBASE(0x2448390);
        const uintptr_t LuaL_TypeErrorL                  = REBASE(0x2452BC0);
        const uintptr_t LuaL_ErrorL                      = REBASE(0x2453B30);
        const uintptr_t LuaL_NewMetatable                = REBASE(0x0); // UNSET (unused in GLInternal)
        const uintptr_t LuaL_CheckStack                  = REBASE(0x2455EC0);
        const uintptr_t LuaL_CheckLString                = REBASE(0x2455F90);
        const uintptr_t LuaL_OptLString                  = REBASE(0x24560E0);
        const uintptr_t LuaL_CheckNumber                 = REBASE(0x24561A0);
        const uintptr_t LuaL_CheckInteger                = REBASE(0x2456250);
        const uintptr_t LuaL_OptInteger                  = REBASE(0x2456300);
        const uintptr_t LuaL_CheckUnsigned               = REBASE(0x2456380);
        const uintptr_t LuaL_GetMetafield                = REBASE(0x2456430);
        const uintptr_t LuaI_OpenLib                     = REBASE(0x2457E30);
        const uintptr_t LuaL_FindTable                   = REBASE(0x0); // 0x245A760 page encrypted CC in lobby dump.bin; unused
        const uintptr_t LuaL_AddLString                  = REBASE(0x245D480);
        const uintptr_t LuaL_PushResult                  = REBASE(0x245D940);
        const uintptr_t LuaH_New                         = REBASE(0x24D2BF0);
        const uintptr_t LuaH_GetP                        = REBASE(0x24D3680);
        const uintptr_t LuaH_SetNum                      = REBASE(0x24D3710);
        const uintptr_t LuaH_SetStr                      = REBASE(0x24D3840);
        const uintptr_t LuaH_SetP                        = REBASE(0x24D38F0);
        const uintptr_t LuaH_GetN                        = REBASE(0x24D3960);
        const uintptr_t LuaH_Clear                       = REBASE(0x24D3E80);
        const uintptr_t LuaH_SetReadOnly                 = REBASE(0x24D3F00);
        const uintptr_t LuaH_Clone                       = REBASE(0x24D3AE0);
        const uintptr_t LuaF_NewLClosure                 = REBASE(0x24D6150);
        const uintptr_t LuaF_Close                       = REBASE(0x24D6510);
        const uintptr_t LuaV_SetTable                    = REBASE(0x24DAA70);
        const uintptr_t LuaT_GetTmByObj                  = REBASE(0x24DDD50);
        const uintptr_t LuaV_Concat                      = REBASE(0x0); // UNSET (unused in GLInternal)
        const uintptr_t ReallyMarkObject                 = REBASE(0x2461730);

        // Verified from hyperion_win_next.txt global_State layout
        constexpr uintptr_t GlobalStateCurrentWhite      = 0x2A;
        constexpr uintptr_t GlobalStateGcState           = 0x29;
        constexpr uintptr_t GlobalStateAllGcoPages       = 0x330;
        constexpr uintptr_t GlobalStateMtArray           = 0x448;
    }

    const uintptr_t LuaD_throw                           = REBASE(0x244A3F0);
    const uintptr_t luaF_freeproto                       = REBASE(0x24D6600);
    const uintptr_t luaF_newproto                        = REBASE(0x24D5780);
    const uintptr_t luaL_argerrorL                       = REBASE(0x2452B40);
    const uintptr_t currfuncname                         = REBASE(0x2452AC0);
    const uintptr_t luaG_runerrorL                       = REBASE(0x2466370);
    const uintptr_t luaO_pushvfstring                    = REBASE(0x24EC910);
    const uintptr_t luaD_rawrunprotected                 = REBASE(0x244A3C0);
    const uintptr_t luaA_toobject                        = REBASE(0x2444450);
    const uintptr_t lua_pushvfstring                     = REBASE(0x2445870);
    const uintptr_t pseudo2addr                          = REBASE(0x2444390);
    const uintptr_t get_capabilites                      = REBASE(0x0); // UNSET
    const uintptr_t lua_clock                            = REBASE(0x24D0AA0);

    namespace LuaError {
        const uintptr_t readonlyerror                    = REBASE(0x24658A0);
        const uintptr_t methoderror                      = REBASE(0x2465860);
        const uintptr_t indexerror                       = REBASE(0x2465760);
        const uintptr_t ordererror                       = REBASE(0x24656E0);
        const uintptr_t forerrorL                        = REBASE(0x24655B0);
    }

    const uintptr_t newpage                              = REBASE(0x24D1340);
    const uintptr_t newclasspage                         = REBASE(0x24D1CB0);
    const uintptr_t freeclasspage                        = REBASE(0x24D1160);
    const uintptr_t freeblock                            = REBASE(0x24D0B70);
    const uintptr_t luaM_free                            = REBASE(0x24D0C30);
    const uintptr_t luaM_freegco                         = REBASE(0x24D0CE0);
    const uintptr_t luaM_visitgco                        = REBASE(0x24D0ED0);
    const uintptr_t luaM_toobig                          = REBASE(0x24D0B40);

    namespace MemberKind {
        constexpr uint32_t Property                      = 0;
        constexpr uint32_t Callback                      = 4;
    }

    namespace MemberMap {
        constexpr uintptr_t Capacity                     = 0x1EC;
        constexpr uintptr_t Mask                         = 0x1F0;
    }

    namespace CallbackDesc {
        constexpr uintptr_t IsAsync                      = 0x80;
        constexpr uintptr_t InstanceOffset               = 0x88;
    }

    namespace CallbackChain {
        constexpr uintptr_t HolderObject                 = 0x0;
        constexpr uintptr_t FunctionImpl                 = 0x18;
        constexpr uintptr_t LambdaLiveRef                = 0x10;
        constexpr uintptr_t LiveRefAlive                 = 0x10;
        constexpr uintptr_t LiveRefThread                = 0x28;
        constexpr uintptr_t LiveRefValueRef              = 0x34;
    }

    namespace Signal {
        const uintptr_t FunctionSlotVftable              = REBASE(0x742B288);
        const uintptr_t FunctionSlotAlternateVftable     = REBASE(0x742B130);
        const uintptr_t WaitSlotVftable                  = REBASE(0x742B010);

        namespace SignalSlot {
            constexpr uintptr_t disconnected             = 0x20;
            constexpr uintptr_t engineDisconnect         = 0x20;
            constexpr uintptr_t isSubmitTask             = 0xB4;
            constexpr uintptr_t isOnce                   = 0xB5;
            constexpr uintptr_t onceFired                = 0xB6;
            namespace Refs {
                constexpr uintptr_t luaThreadRefId       = 0x30;
                constexpr uintptr_t functionRefId        = 0x34;
            }
        }
    }

    namespace Slot_wrapper {
        constexpr uintptr_t weak_object_ref              = 0x68;
        constexpr uintptr_t thread                       = 0x28;
    }

    namespace Connection {
        constexpr uintptr_t next                         = 0x10;
        constexpr uintptr_t enabled                      = 0x20;
        constexpr uintptr_t slot_wrapper                 = 0x30;
    }

    namespace RunService {
        constexpr uintptr_t RenderStepBindings           = 0x110;

        namespace BindingTree {
            constexpr uintptr_t left                     = 0x0;
            constexpr uintptr_t parent                   = 0x8;
            constexpr uintptr_t right                    = 0x10;
            constexpr uintptr_t isNil                    = 0x19;
            constexpr uintptr_t priority                 = 0x20;
            constexpr uintptr_t vecFirst                 = 0x28;
            constexpr uintptr_t vecLast                  = 0x30;
        }

        namespace Binding {
            constexpr uintptr_t stride                   = 0x50;
            constexpr uintptr_t name                     = 0x0;
            constexpr uintptr_t nameSize                 = 0x10;
            constexpr uintptr_t nameCaps                 = 0x18;
            constexpr uintptr_t callbackObject           = 0x30;
        }

        namespace CallbackRef {
            constexpr uintptr_t owner                    = 0x10;
            constexpr uintptr_t thread                   = 0x28;
            constexpr uintptr_t threadRefId              = 0x30;
            constexpr uintptr_t functionRefId            = 0x34;
        }

        constexpr uintptr_t MaxNameLength                = 0x400;
        constexpr int       MaxPriorityBuckets           = 4096;
        constexpr int       MaxBindingsPerNode           = 4096;
        constexpr uint32_t  MaxRefId                     = 0x00FFFFFF;
    }

    namespace StartedModuleSet {
        constexpr uintptr_t Head                         = 0x0;
        constexpr uintptr_t Count                        = 0x8;
        constexpr uintptr_t NodeLeft                     = 0x0;
        constexpr uintptr_t NodeParent                   = 0x8;
        constexpr uintptr_t NodeRight                    = 0x10;
        constexpr uintptr_t NodeIsNil                    = 0x19;
        constexpr uintptr_t NodeWeakPtr                  = 0x20;
        constexpr uintptr_t NodeWeakCtrl                 = 0x28;
    }

    namespace BasePart {
        const uintptr_t Primitive                        = 0x178;
        namespace PrimitiveStructure {
            const uintptr_t Overlap                      = 0x200;
        }
    }

    namespace Property {
        const uintptr_t Name                             = 0x8;
        const uintptr_t LockSlot                         = 0x44;
        const uintptr_t TypeInfo                         = 0x70;
        const uintptr_t Flags                            = 0xB4;
        const uintptr_t GetSet                           = 0xB8;
        const uintptr_t GetSetRef                        = 0xC0;
        const uintptr_t GetSetVftGetter                  = 0x18;
        const uintptr_t GetSetVftSetter                  = 0x20;
        const uintptr_t RefDescriptorVftGetValue         = 0x100;
        const uintptr_t ValueGetUnavailable              = REBASE(0xAC0B50);
        const uintptr_t ValueSetUnavailable              = REBASE(0x7FAFD0);
        const uintptr_t OptionalCoordinateFrameDtor      = REBASE(0x1D722D0);
        const uintptr_t IdentityCoordinateFrame          = REBASE(0x6A845A8);
        const uintptr_t OptionalCoordinateFrameEngaged   = 0x2;
        const uintptr_t OptionalCoordinateFrameTagMask   = 0x3;
        const uintptr_t NetAssetRefRelease               = REBASE(0x1D81160);
        const uintptr_t NetAssetRefHandleGuid            = 0x10;
        const uintptr_t NetAssetRefHandleType            = 0x20;
        const uintptr_t NetAssetManagerGet               = REBASE(0x1D816C0);
        const uintptr_t NetAssetProxyHolder              = 0x8;
        const uintptr_t NetAssetProxyVftSolidMesh        = REBASE(0x736FD60);
        const uintptr_t SolidMeshSize                    = REBASE(0x320F340);
        const uintptr_t SolidMeshWrite                   = REBASE(0x320F420);
        const uintptr_t SharedRepWeakCount               = 0xC;
        const uintptr_t PushContent                      = REBASE(0x1F5B8C0);
        constexpr uint32_t ContentSourceTypeMax          = 4;
        constexpr uint32_t FlagScriptable                = 0x10;
    }

    namespace TypeInfo {
        const uintptr_t Name                             = 0x8;
        const uintptr_t TypeNum                          = 0x30;
    }

    namespace EnumItem {
        const uintptr_t Name                             = 0x8;
        const uintptr_t Value                            = 0x30;
    }

    namespace AssetContentMap {
        const uintptr_t Size                             = 0x0;
        const uintptr_t Capacity                         = 0x4;
        const uintptr_t Control                          = 0x8;
        const uintptr_t Slots                            = 0x10;
        const uintptr_t BucketShift                      = 0x1C;
        const uintptr_t HeaderHighWater                  = 0x4;
        const uintptr_t HeaderLeafWordBase               = 0x10;
        const uintptr_t HeaderBitmap                     = 0x18;
        const uintptr_t SlotStride                       = 0x50;
        const uintptr_t SlotKey                          = 0x0;
        const uintptr_t SlotValue                        = 0x20;
        const uintptr_t Destroy                          = REBASE(0xAD2E60);
    }

    namespace RemoteEvent {
        const uintptr_t OwningInstance                   = 0x18;
        const uintptr_t SignatureFromDescriptor          = 0x60;
        const uintptr_t SignatureEndFromDescriptor       = 0x68;
        const uintptr_t SignatureTypesStart              = 0x8;
        const uintptr_t SignatureNameStart               = 0x0;
        const uintptr_t SignatureTypeStride              = 0x70;
        const uintptr_t RaiseEventVftSlot                = 0x18;
    }

    namespace LocalScript {
        const uintptr_t Actor                            = 0x60;
        const uintptr_t ProtectedString                  = 0x178;
    }

    namespace ModuleState {
        constexpr uintptr_t State                        = 0x0;
        constexpr uintptr_t Vm                           = 0x10;
        constexpr uintptr_t ResultRef                    = 0x18;
        constexpr uintptr_t WeakRef                      = 0x1C;
        constexpr uintptr_t Size                         = 0x28;
        constexpr uint8_t   Loaded                       = 3;
    }

    namespace ModuleStateMap {
        constexpr uintptr_t ListHead                     = 0x8;
        constexpr uintptr_t Count                        = 0x10;
        constexpr uintptr_t NodeNext                     = 0x0;
        constexpr uintptr_t NodeKey                      = 0x10;
        constexpr uintptr_t NodeRecord                   = 0x18;
    }

    namespace ProtectedString {
        const uintptr_t Data                             = 0x18;
        const uintptr_t Size                             = 0x28;
        const uintptr_t Kind                             = 0x10;
        const uintptr_t Holder                           = 0x20;
        const uintptr_t HolderData                       = 0x10;
        const uintptr_t HolderSize                       = 0x18;
    }

    namespace RenderView {
        const uintptr_t RenderJobToView                  = 0x1E0;
        const uintptr_t ViewToDevice                     = 0x10;
        const uintptr_t DeviceToSwapChain                = 0x80;
    }

    namespace RakNet {
        const uintptr_t PeerVTable                       = REBASE(0x744FDF0);
        const uint32_t  JobToPeerOff                     = 0x1E0;
    }

    namespace RbxTransport {
        const uintptr_t ConnVTable                       = REBASE(0x74B6E80);
        const int       VTableSlotCount                  = 28;
        const int       SendSlot                         = 7;
        const int       SendRawSlot                      = 6;
        const uintptr_t Send                             = REBASE(0x418A150);
        const uintptr_t SendRaw                          = REBASE(0x4189E70);
        const int       ConnShadowSlots                  = 29;
        const int       PayloadDataSlot                  = 1;
        const uint32_t  PayloadLenOff                    = 0x030;
        const uint32_t  RawPayloadDataOff                = 0x010;
        const uint32_t  RawPayloadLenOff                 = 0x030;

        namespace Client {
            const uintptr_t MainVTable                   = REBASE(0x7535908);
            const uintptr_t InterfaceVTable              = REBASE(0x7535B98);
            const uint32_t  InterfaceVPtrOff             = 0x98;
            const int       InterfaceSlotCount           = 11;
            const int       OnReceiveSlot                = 2;
            const uintptr_t OnReceive                    = REBASE(0x4C584C0);
            const uint32_t  OwnerConnOff                 = 0xF78;
            const uint32_t  OwnerConnScanLimit           = 0x1200;
        }
    }

    namespace SharedString {
        const uintptr_t NodeString                       = 0x18;
        const uintptr_t NodeRefCount                     = 0x40;
    }

    namespace jobs_offsets {
        const uintptr_t start         = 0xC8;
        const uintptr_t end           = 0xD0;
        const uintptr_t scriptContext = 0x1C0;
        const uintptr_t job_name      = 0x18;
    }

    namespace DataModel {
        const uintptr_t Children                         = 0x70;
        const uintptr_t PlaceId                          = 0x1A8; // hyperion_win_next.txt (dump.json static scan reported 0x1A0)
        const uintptr_t FakeDataModelToDataModel         = 0x1F8;
        const uintptr_t FakeDataModelPointer             = REBASE(0x9B1EF88);
        const uintptr_t InParallelPhase                  = 0x58D;
    }

    namespace ScriptContext {
        const uintptr_t Face                             = 0xA60;
        const uintptr_t RequireBypass                    = 0xBE0; // hyperion_win_next.txt
        const uintptr_t DataModel                        = 0x100;
        const uintptr_t ModuleLoader                     = 0xA90;
        const uintptr_t StartedModules                   = 0xAC8;
        const uintptr_t ExtraSpaceLink                   = 0x28;
    }

    namespace Instance {
        const uintptr_t ClassDescriptor                  = 0x18;
        const uintptr_t SharedRefControl                 = 0x10;
        const uintptr_t SharedRefUseCount                = 0x8;
        const uintptr_t Parent                           = 0x60;
        const uintptr_t DestroyedFlags                   = 0x92;
    }

    namespace ClassDescriptor {
        const uintptr_t Name                             = 0x8;
    }

    namespace ModuleScript {
        const uintptr_t ProtectedString                  = 0x120;
        const uintptr_t VmSlotKey                        = 0x130;
        const uintptr_t VmSlotRecord                     = 0x138;
        const uintptr_t VmSlotMap                        = 0x160;
        const uintptr_t Size                             = 0x168;
        const uintptr_t Vftable                          = REBASE(0x0); // UNSET for 0.750.0.7502041
        constexpr uintptr_t SlotTagMask                  = 0x7;
    }

    namespace Scheduler {
        const uintptr_t StepWaitingHybridScripts         = REBASE(0x2073270); // dump.bin WaitingHybridScriptsVftable @ 0x7433F08[8]
        constexpr int   StepWaitingHybridScriptsSlot     = 8;
    }

    namespace FakeDataModel {
        const uintptr_t DataModelDeleterPointer          = REBASE(0x0); // UNSET
        const uintptr_t Pointer                          = REBASE(0x9B1EF88);
    }
}

namespace Roblox
{
    inline auto Print = (uintptr_t(__fastcall*)(int, const char*, ...))Offsets::Print;
    inline auto LuaD_throw = (void(__fastcall*)(lua_State* L, int errcode))Offsets::LuaD_throw;

    struct alignas(16) LuauLoadArgs
    {
        uint8_t reserved[0x30]{}; // +0x00..+0x2F zeroed
        const char* chunkName{};  // +0x30
        const char* data{};       // +0x38
        size_t size{};            // +0x40
        int32_t env{};            // +0x48
        int32_t status{};         // +0x4C (output written by Luau_Load)
    };
    static_assert(sizeof(LuauLoadArgs) == 0x50, "LuauLoadArgs size mismatch for v0.750.0.7502041");

    inline auto TaskDefer = (int(__fastcall*)(lua_State*))Offsets::TaskDefer;
    inline auto TaskSpawn = (int(__fastcall*)(lua_State*))Offsets::TaskSpawn;
    inline auto Luau_Execute = (void(__fastcall*)(lua_State*))Offsets::Luau::Luau_Execute;
    inline auto Luau_Load = (void(__fastcall*)(lua_State*, LuauLoadArgs*))Offsets::Luau::Luau_Load;
    inline auto GetTlsPointer = (void* (__fastcall*)(uintptr_t identityData, uint32_t ensure))Offsets::RobloxThread::GetTlsPointer;
    inline auto GetCapabilities = (uint64_t(__fastcall*)(void* identityStruct))Offsets::RobloxThread::GetCapabilities;
    inline auto GetScopeContext = (void* (__fastcall*)())Offsets::RobloxThread::GetScopeContext;
    inline auto GetScriptVMState = (lua_State* (__fastcall*)(uint64_t, uint64_t*, uint64_t*))Offsets::GetScriptVMState;
    inline auto Impersonator = (void(__fastcall*)(void* identityPtr, uint32_t* identity, uint64_t capabilities))Offsets::RobloxThread::Impersonator;

    inline auto GetProperty = (uintptr_t(__fastcall*)(uintptr_t, uintptr_t*, uintptr_t*, uintptr_t))Offsets::RobloxProperty::GetProperty;
    inline auto KTable = reinterpret_cast<uintptr_t*>(Offsets::RobloxProperty::KTable);
    inline auto InternPropertyName = (uintptr_t(__fastcall*)(uintptr_t, const char*))Offsets::RobloxProperty::InternPropertyName;
    inline auto LookupPropertyName = (uintptr_t(__fastcall*)(const char*, size_t))Offsets::RobloxProperty::LookupPropertyName;
    inline auto NameManager = reinterpret_cast<uintptr_t*>(Offsets::RobloxProperty::NameManagerPtr);

    namespace InstanceBridge {
        inline auto UintPtr = (void(__fastcall*)(lua_State*, std::uintptr_t))Offsets::InstanceBridge::Push;
        inline auto Shared  = (void(__fastcall*)(lua_State*, std::shared_ptr<std::uintptr_t*>))Offsets::InstanceBridge::Push;
        inline auto Void    = (void(__fastcall*)(lua_State*, void**))Offsets::InstanceBridge::Push;
        inline auto Void2   = (void(__fastcall*)(lua_State*, void*))Offsets::InstanceBridge::Push;
        inline auto Weak    = (void(__fastcall*)(lua_State*, std::weak_ptr<std::uintptr_t>))Offsets::InstanceBridge::Push;
    }

    struct alignas(16) BytecodeSpan
    {
        const char* data;
        std::size_t size;
    };

    inline auto LuaVM_Load       = (int32_t(__fastcall*)(lua_State*, const BytecodeSpan*, const char*, int32_t))Offsets::LuaVMLoad;
    inline auto CastArgs         = (uintptr_t(__fastcall*)(lua_State*, int, void*, bool, int))Offsets::CastArgs;
    inline auto isLegalSendEvent = (bool(__fastcall*)(uintptr_t*, uintptr_t*, uintptr_t))Offsets::IsLegalSendEvent;
    inline auto DisconnectConnection = (void(__fastcall*)(uintptr_t*))Offsets::ConnectionDisconnect;

    namespace Signals {
        inline auto FireProximityPrompt = (uintptr_t* (__thiscall*)(uintptr_t))Offsets::FireProximityPrompt;
        inline auto FireMouseClick      = (void(__fastcall*)(__int64, float, __int64))Offsets::FireMouseClick;
        inline auto FireRightMouseClick = (void(__fastcall*)(__int64, float, __int64))Offsets::FireRightMouseClick;
        inline auto FireMouseHoverEnter = (void(__fastcall*)(__int64, __int64))Offsets::FireMouseHoverEnter;
        inline auto FireMouseHoverLeave = (void(__fastcall*)(__int64, __int64))Offsets::FireMouseHoverLeave;
        inline auto FireTouchInterest   = (void(__fastcall*)(uintptr_t, uintptr_t, uintptr_t, bool, bool))Offsets::FireTouchInterest;
    }

    inline auto SCResume = (int(__fastcall*)(uintptr_t scriptContext, RBX::debugger_result_t*,
        RBX::LiveThreadRef**, int32_t nRet, bool isError,
        const std::string* errorMessage))Offsets::ScriptContextResume;

    inline lua_State* GetState(std::uintptr_t ScriptContext)
    {
        std::uintptr_t a2 = 2;
        std::uintptr_t a3 = 0;
        return Roblox::GetScriptVMState(ScriptContext, &a2, &a3);
    }

    struct luaL_Reg
    {
        const char* name;
        lua_CFunction func;
    };

    struct luaL_Strbuf
    {
        char* p;
        char* end;
        lua_State* L;
        TString* storage;
        char buff[512];
    };
    static_assert(offsetof(luaL_Strbuf, buff) == 0x20, "luaL_Strbuf::buff offset mismatch");

    inline auto Pseudo2Addr          = (TValue*(__fastcall*)(lua_State*, int))Offsets::pseudo2addr;
    inline auto LuaA_ToObject        = (const TValue*(__fastcall*)(lua_State*, int))Offsets::luaA_toobject;
    inline auto LuaA_PushObject      = (void(__fastcall*)(lua_State*, const TValue*))Offsets::Luau::LuaA_PushObject;
    inline auto Lua_CheckStack       = (int(__fastcall*)(lua_State*, int))Offsets::Luau::Lua_CheckStack;
    inline auto Lua_XMove            = (void(__fastcall*)(lua_State*, lua_State*, int))Offsets::Luau::Lua_XMove;
    inline auto Lua_PushValueTo      = (void(__fastcall*)(lua_State*, lua_State*, int))Offsets::Luau::Lua_PushValueTo;
    inline auto Lua_Replace          = (void(__fastcall*)(lua_State*, int))Offsets::Luau::Lua_Replace;
    inline auto Lua_TypeName         = (const char*(__fastcall*)(lua_State*, int))Offsets::Luau::GetTypeName;
    inline auto Lua_IsNumber         = (int(__fastcall*)(lua_State*, int))Offsets::Luau::Lua_IsNumber;
    inline auto Lua_IsString         = (int(__fastcall*)(lua_State*, int))Offsets::Luau::Lua_IsString;
    inline auto Lua_Equal            = (int(__fastcall*)(lua_State*, int, int))Offsets::Luau::Lua_Equal;
    inline auto Lua_RawEqual         = (int(__fastcall*)(lua_State*, int, int))Offsets::Luau::Lua_RawEqual;
    inline auto Lua_ToIntegerX       = (int(__fastcall*)(lua_State*, int, int*))Offsets::Luau::Lua_ToIntegerX;
    inline auto Lua_ToVector         = (const float*(__fastcall*)(lua_State*, int))Offsets::Luau::Lua_ToVector;
    inline auto Lua_ToUserdataTagged = (void*(__fastcall*)(lua_State*, int, int))Offsets::Luau::Lua_ToUserdataTagged;
    inline auto Lua_UserdataTag      = (int(__fastcall*)(lua_State*, int))Offsets::Luau::Lua_UserdataTag;
    inline auto Lua_ToThread         = (lua_State*(__fastcall*)(lua_State*, int))Offsets::Luau::Lua_ToThread;
    inline auto Lua_PushInteger      = (void(__fastcall*)(lua_State*, int))Offsets::Luau::Lua_PushInteger;
    inline auto Lua_PushUnsigned     = (void(__fastcall*)(lua_State*, unsigned int))Offsets::Luau::Lua_PushUnsigned;
    inline auto Lua_PushVector       = (void(__fastcall*)(lua_State*, float, float, float))Offsets::Luau::Lua_PushVector;
    inline auto Lua_PushFStringL     = (const char*(__cdecl*)(lua_State*, const char*, ...))Offsets::Luau::Lua_PushFStringL;
    inline auto Lua_PushLightUserdata= (void(__fastcall*)(lua_State*, void*))Offsets::Luau::Lua_PushLightUserdata;
    inline auto Lua_PushThread       = (int(__fastcall*)(lua_State*))Offsets::Luau::Lua_PushThread;
    inline auto Lua_GetFenvTop       = (void(__fastcall*)(lua_State*))Offsets::Luau::Lua_GetFenvTop;
    inline auto Lua_SetFenvTop       = (int(__fastcall*)(lua_State*))Offsets::Luau::Lua_SetFenvTop;
    inline auto Lua_CallYieldable    = (void(__fastcall*)(lua_State*, int, int))Offsets::Luau::Lua_CallYieldable;
    inline auto Lua_PCallYieldable   = (int(__fastcall*)(lua_State*, int, int, int))Offsets::Luau::Lua_PCallYieldable;
    inline auto LuaD_CallInt         = (bool(__fastcall*)(lua_State*, TValue*, int, bool))Offsets::Luau::LuaD_CallInt;
    inline auto LuaD_SetErrorObj     = (void(__fastcall*)(lua_State*, int, TValue*))Offsets::Luau::LuaD_SetErrorObj;
    inline auto LuaD_RawRunProtected = (int(__fastcall*)(lua_State*, void(__fastcall*)(lua_State*, void*), void*))Offsets::luaD_rawrunprotected;
    inline auto LuaF_Close           = (void(__fastcall*)(lua_State*, TValue*))Offsets::Luau::LuaF_Close;

    inline void __fastcall Lua_Call(lua_State* L, int nargs, int nresults)
    {
        if (!L || !L->top || !LuaD_CallInt)
            return;
        TValue* func = L->top - (nargs + 1);
        LuaD_CallInt(L, func, nresults, false);
        if (nresults == -1 && L->ci && L->top > L->ci->top)
            L->ci->top = L->top;
    }

    inline int __fastcall Lua_PCall(lua_State* L, int nargs, int nresults, int /*errfunc*/)
    {
        if (!L || !L->top || !L->stack || !L->ci || !L->base_ci ||
            !LuaD_RawRunProtected || !Offsets::Luau::LuaD_FCall || !LuaD_SetErrorObj)
            return 2;

        struct CallS
        {
            TValue* func;
            int nresults;
        };

        const ptrdiff_t oldTopOff = reinterpret_cast<uint8_t*>(L->top - (nargs + 1)) - reinterpret_cast<uint8_t*>(L->stack);
        const ptrdiff_t oldCiOff = reinterpret_cast<uint8_t*>(L->ci) - reinterpret_cast<uint8_t*>(L->base_ci);
        const unsigned short oldNCcalls = L->nCcalls;
        const unsigned short oldBaseCcalls = L->baseCcalls;
        const bool oldIsActive = L->isactive;

        CallS cs{ L->top - (nargs + 1), nresults };
        const int status = LuaD_RawRunProtected(
            L,
            reinterpret_cast<void(__fastcall*)(lua_State*, void*)>(Offsets::Luau::LuaD_FCall),
            &cs);

        if (status != 0)
        {
            TValue* oldTop = reinterpret_cast<TValue*>(reinterpret_cast<uint8_t*>(L->stack) + oldTopOff);
            if (!oldIsActive)
                L->isactive = false;
            L->nCcalls = oldNCcalls;
            L->baseCcalls = oldBaseCcalls;
            if (L->openupval && LuaF_Close)
                LuaF_Close(L, oldTop);
            LuaD_SetErrorObj(L, status, oldTop);
            L->ci = reinterpret_cast<CallInfo*>(reinterpret_cast<uint8_t*>(L->base_ci) + oldCiOff);
            L->base = L->ci->base;
        }

        if (L->ci && L->top > L->ci->top)
            L->ci->top = L->top;
        return status;
    }

    inline auto Lua_CoStatus         = (int(__fastcall*)(lua_State*, lua_State*))Offsets::Luau::Lua_CoStatus;
    inline auto Lua_GC               = (int(__fastcall*)(lua_State*, int, int))Offsets::Luau::Lua_GC;
    inline auto Lua_NewUserdataTagged= (void*(__fastcall*)(lua_State*, size_t, int))Offsets::Luau::NewUserdataTagged;
    inline auto LuaL_TypeError       = (void(__fastcall*)(lua_State*, int, const char*))Offsets::Luau::LuaL_TypeErrorL;
    inline auto LuaL_Error           = (void(__cdecl*)(lua_State*, const char*, ...))Offsets::Luau::LuaL_ErrorL;
    inline auto LuaL_NewMetatable    = (int(__fastcall*)(lua_State*, const char*))Offsets::Luau::LuaL_NewMetatable;
    inline auto LuaL_CheckStack      = (void(__fastcall*)(lua_State*, int, const char*))Offsets::Luau::LuaL_CheckStack;
    inline auto LuaL_CheckLString    = (const char*(__fastcall*)(lua_State*, int, size_t*))Offsets::Luau::LuaL_CheckLString;
    inline auto LuaL_OptLString      = (const char*(__fastcall*)(lua_State*, int, const char*, size_t*))Offsets::Luau::LuaL_OptLString;
    inline auto LuaL_CheckInteger    = (int(__fastcall*)(lua_State*, int))Offsets::Luau::LuaL_CheckInteger;
    inline auto LuaL_CheckNumber     = (double(__fastcall*)(lua_State*, int))Offsets::Luau::LuaL_CheckNumber;
    inline auto LuaL_GetMetafield    = (int(__fastcall*)(lua_State*, int, const char*))Offsets::Luau::LuaL_GetMetafield;
    inline auto LuaI_OpenLib         = (void(__fastcall*)(lua_State*, const char*, const luaL_Reg*))Offsets::Luau::LuaI_OpenLib;
    inline auto LuaL_FindTable       = (const char*(__fastcall*)(lua_State*, int, const char*, int))Offsets::Luau::LuaL_FindTable;
    inline auto LuaL_AddLString      = (void(__fastcall*)(luaL_Strbuf*, const char*, size_t))Offsets::Luau::LuaL_AddLString;
    inline auto LuaL_PushResult      = (void(__fastcall*)(luaL_Strbuf*))Offsets::Luau::LuaL_PushResult;
    inline auto LuaH_New             = (LuaTable*(__fastcall*)(lua_State*, int, int))Offsets::Luau::LuaH_New;
    inline auto LuaH_GetP_Raw        = (const TValue*(__fastcall*)(LuaTable*, void*, int))Offsets::Luau::LuaH_GetP;
    inline auto LuaH_SetNum          = (TValue*(__fastcall*)(lua_State*, LuaTable*, int))Offsets::Luau::LuaH_SetNum;
    inline auto LuaH_SetStr          = (TValue*(__fastcall*)(lua_State*, LuaTable*, TString*))Offsets::Luau::LuaH_SetStr;
    inline auto LuaH_SetP_Raw        = (TValue*(__fastcall*)(lua_State*, LuaTable*, void*, int))Offsets::Luau::LuaH_SetP;
    inline const TValue* LuaH_GetP(LuaTable* t, void* key, int tag = 0) { return LuaH_GetP_Raw ? LuaH_GetP_Raw(t, key, tag) : nullptr; }
    inline TValue* LuaH_SetP(lua_State* L, LuaTable* t, void* key, int tag = 0) { return LuaH_SetP_Raw ? LuaH_SetP_Raw(L, t, key, tag) : nullptr; }
    inline auto LuaH_GetN            = (int(__fastcall*)(LuaTable*))Offsets::Luau::LuaH_GetN;
    inline auto LuaH_Clear           = (void(__fastcall*)(LuaTable*))Offsets::Luau::LuaH_Clear;
    inline auto LuaH_SetReadOnly     = (void(__fastcall*)(lua_State*, LuaTable*, int))Offsets::Luau::LuaH_SetReadOnly;
    inline auto LuaH_Clone           = (LuaTable*(__fastcall*)(lua_State*, LuaTable*))Offsets::Luau::LuaH_Clone;
    inline auto LuaF_NewLClosure     = (Closure*(__fastcall*)(lua_State*, int, LuaTable*, Proto*))Offsets::Luau::LuaF_NewLClosure;
    inline auto LuaF_NewProto        = (Proto*(__fastcall*)(lua_State*))Offsets::luaF_newproto;
    inline auto LuaV_SetTable        = (void(__fastcall*)(lua_State*, const TValue*, TValue*, TValue*))Offsets::Luau::LuaV_SetTable;
    inline auto LuaT_GetTmByObj      = (const TValue*(__fastcall*)(lua_State*, const TValue*, int))Offsets::Luau::LuaT_GetTmByObj;
    inline auto ReallyMarkObject     = (void(__fastcall*)(global_State*, GCObject*))Offsets::Luau::ReallyMarkObject;
    inline auto LuaM_VisitGCO        = (void(__fastcall*)(lua_State*, void*, bool(__fastcall*)(void*, lua_Page*, GCObject*)))Offsets::luaM_visitgco;
}
