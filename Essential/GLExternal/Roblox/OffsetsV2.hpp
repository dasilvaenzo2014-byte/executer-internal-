#pragma once
#include <cstdint>

// Offset table supplied for Roblox client version-a6be0dc9d0dd480e.
// NOT wired into any code yet: nothing in GLExternal/GLInternal currently reads
// Humanoid/Camera/Workspace/Lighting/etc. These are staged here for future features.
//
// Every field below equal to 0x0 is a PLACEHOLDER, not a confirmed offset of 0 ("unset"
// kept distinguishable from a real zero, per project convention). Do not read/write through
// any OffsetsV2::*::* member that is still 0x0 until it has been found and confirmed
// (ReClass.NET against a live RobloxPlayerBeta.exe, or an xref from a known string/import)
// and this file has been updated. Unknown0x0 below documents exactly which ones those are.
namespace OffsetsV2
{
    inline constexpr const char* kRobloxVersion = "version-a6be0dc9d0dd480e";

    struct TaskScheduler {
        inline static constexpr uintptr_t Pointer = 0x8F17A58;
        inline static constexpr uintptr_t JobStart = 0xC8;
        inline static constexpr uintptr_t JobEnd = 0xD0;
        inline static constexpr uintptr_t JobName = 0x18;
        inline static constexpr uintptr_t MaxFPS = 0x1000;
    };

    struct VisualEngine {
        inline static constexpr uintptr_t Pointer = 0x8A07518;
        inline static constexpr uintptr_t Dimensions = 0xB10;
        inline static constexpr uintptr_t ViewMatrix = 0x1B0;
        inline static constexpr uintptr_t RenderView = 0xC50;
        inline static constexpr uintptr_t FakeDataModel = 0xAF0;
    };

    struct FakeDataModel {
        // Matches Offsets::FakeDataModelPointer / FakeDataModelToDataModel in Offsets.hpp exactly.
        inline static constexpr uintptr_t Pointer = 0x8F64F10;
        inline static constexpr uintptr_t RealDataModel = 0x1F8;
    };

    // UNRESOLVED (placeholder 0x0) — do not use as-is.
    struct RenderView {
        inline static constexpr uintptr_t LightingValid = 0x0;   // unresolved
        inline static constexpr uintptr_t SkyValid = 0x0;        // unresolved
        inline static constexpr uintptr_t VisualEngine = 0x0;    // unresolved
        inline static constexpr uintptr_t DeviceD3D11 = 0x0;     // unresolved
    };

    // UNRESOLVED (placeholder 0x0) — do not use as-is.
    struct ScriptContext {
        inline static constexpr uintptr_t RequireBypass = 0x0;   // unresolved (see Offsets::RequireBypass = 0xBC4, different offset meaning/value, not confirmed for this build)
    };

    // Partially UNRESOLVED — IsCoreScript/Hash/ByteCode are placeholders; GUID is real.
    struct ModuleScript {
        inline static constexpr uintptr_t IsCoreScript = 0x0;    // unresolved (current Offsets::IsCoreScript=0x1a0 is explicitly stale per Instance.cpp comment)
        inline static constexpr uintptr_t GUID = 0xB8;
        inline static constexpr uintptr_t Hash = 0x0;            // unresolved
        inline static constexpr uintptr_t ByteCode = 0x0;        // unresolved as a direct field; current project instead reads a ProtectedString pointer at Offsets::ModuleScriptByteCode=0x120, see ByteCode struct below for its internal layout
    };

    struct MouseService {
        inline static constexpr uintptr_t SensitivityPointer = 0x0; // unresolved
        inline static constexpr uintptr_t InputObject = 0xE8;
        inline static constexpr uintptr_t InputObject2 = 0xF8;
        inline static constexpr uintptr_t MousePosition = 0xBC;
    };

    // UNRESOLVED (placeholder 0x0) — do not use as-is.
    struct PlayerConfigurer {
        inline static constexpr uintptr_t Pointer = 0x0;         // unresolved
    };

    struct Instance {
        // Matches Offsets.hpp (Size/Name/Children/ParentPointer/ClassDescriptor) exactly.
        inline static constexpr uintptr_t This = 0x8;
        inline static constexpr uintptr_t NameContainer = 0x68;
        inline static constexpr uintptr_t Name = 0x0;            // relative: NameContainer+0x0 (std::string data ptr slot)
        inline static constexpr uintptr_t ChildrenStart = 0x70;
        inline static constexpr uintptr_t ChildrenEnd = 0x8;     // relative: ChildrenStart+0x8
        inline static constexpr uintptr_t Parent = 0x60;
        inline static constexpr uintptr_t ClassDescriptor = 0x18;
        inline static constexpr uintptr_t ClassName = 0x8;       // relative: ClassDescriptor+0x8
        inline static constexpr uintptr_t ClassBase = 0x1B8;
    };

    struct Misc {
        inline static constexpr uintptr_t StringLength = 0x10;
        inline static constexpr uintptr_t Adornee = 0xD8;
        inline static constexpr uintptr_t Value = 0xA0;          // matches Offsets::ValueBase
        inline static constexpr uintptr_t AnimationId = 0xA8;
    };

    struct HandleAdornment {
        inline static constexpr uintptr_t CFrame = 0x100;
    };

    // PlaceId/GameId/CreatorId are UNRESOLVED (placeholder 0x0).
    struct DataModel {
        inline static constexpr uintptr_t PlaceId = 0x0;         // unresolved
        inline static constexpr uintptr_t GameId = 0x0;          // unresolved
        inline static constexpr uintptr_t CreatorId = 0x0;       // unresolved
        inline static constexpr uintptr_t GameLoaded = 0x5B8;
        inline static constexpr uintptr_t JobId = 0x108;
        inline static constexpr uintptr_t Workspace = 0x168;
        inline static constexpr uintptr_t ScriptContext = 0x440;
        inline static constexpr uintptr_t PlaceVersion = 0x1BC;
        inline static constexpr uintptr_t ServerIP = 0x5A0;
        inline static constexpr uintptr_t ToRenderView1 = 0x1D8;
        inline static constexpr uintptr_t ToRenderView2 = 0x8;
        inline static constexpr uintptr_t ToRenderView3 = 0x28;
        inline static constexpr uintptr_t PrimitiveCount = 0x1A5;
    };

    struct RunService {
        inline static constexpr uintptr_t HeartbeatTask = 0x1F8;
        inline static constexpr uintptr_t HeartbeatFPS = 0xDC;
    };

    struct RenderJob {
        inline static constexpr uintptr_t RenderView = 0x1E0;
        inline static constexpr uintptr_t FakeDataModel = 0x38;
        inline static constexpr uintptr_t RealDataModel = 0x1F0;
    };

    struct Workspace {
        inline static constexpr uintptr_t World = 0x408;
        inline static constexpr uintptr_t ReadOnlyGravity = 0x9F8;
        inline static constexpr uintptr_t DistributedGameTime = 0x4C8;
        inline static constexpr uintptr_t CurrentCamera = 0x4A8;
    };

    struct World {
        inline static constexpr uintptr_t Gravity = 0x210;
        inline static constexpr uintptr_t worldStepsPerSec = 0x870;
        inline static constexpr uintptr_t FallenPartsDestroyHeight = 0x204;
        inline static constexpr uintptr_t AirProperties = 0x228;
        inline static constexpr uintptr_t Primitives = 0x298;
    };

    struct AirProperties {
        inline static constexpr uintptr_t AirDensity = 0x18;
        inline static constexpr uintptr_t GlobalWind = 0x3C;
    };

    struct Terrain {
        inline static constexpr uintptr_t GrassLength = 0x1D8;
        inline static constexpr uintptr_t WaterReflectance = 0x1E0;
        inline static constexpr uintptr_t WaterTransparency = 0x1E4;
        inline static constexpr uintptr_t WaterWaveSize = 0x1E8;
        inline static constexpr uintptr_t WaterWaveSpeed = 0x1EC;
        inline static constexpr uintptr_t WaterColor = 0x1C8;
        inline static constexpr uintptr_t MaterialColors = 0x4A8;
    };

    struct MaterialColors {
        inline static constexpr uintptr_t Asphalt = 0x30;
        inline static constexpr uintptr_t Basalt = 0x27;
        inline static constexpr uintptr_t Brick = 0xF;
        inline static constexpr uintptr_t Cobblestone = 0x33;
        inline static constexpr uintptr_t Concrete = 0xC;
        inline static constexpr uintptr_t CrackedLava = 0x2D;
        inline static constexpr uintptr_t Glacier = 0x1B;
        inline static constexpr uintptr_t Grass = 0x6;
        inline static constexpr uintptr_t Ground = 0x2A;
        inline static constexpr uintptr_t Ice = 0x36;
        inline static constexpr uintptr_t LeafyGrass = 0x39;
        inline static constexpr uintptr_t Limestone = 0x3F;
        inline static constexpr uintptr_t Mud = 0x24;
        inline static constexpr uintptr_t Pavement = 0x42;
        inline static constexpr uintptr_t Rock = 0x18;
        inline static constexpr uintptr_t Salt = 0x3C;
        inline static constexpr uintptr_t Sand = 0x12;
        inline static constexpr uintptr_t Sandstone = 0x21;
        inline static constexpr uintptr_t Slate = 0x9;
        inline static constexpr uintptr_t Snow = 0x1E;
        inline static constexpr uintptr_t WoodPlanks = 0x15;
    };

    struct Sound {
        inline static constexpr uintptr_t SoundId = 0xB0;
        inline static constexpr uintptr_t RollOffMaxDistance = 0x100;
        inline static constexpr uintptr_t RollOffMinDistance = 0x104;
        inline static constexpr uintptr_t PlaybackSpeed = 0xFC;
        inline static constexpr uintptr_t Volume = 0x110;
        inline static constexpr uintptr_t SoundGroup = 0xD0;
        inline static constexpr uintptr_t IsPlaying = 0x118;
        inline static constexpr uintptr_t Looped = 0x115;
    };

    struct SpawnLocation {
        inline static constexpr uintptr_t AllowTeamChangeOnTouch = 0x3D;
        inline static constexpr uintptr_t Enabled = 0x1D9;
        inline static constexpr uintptr_t Neutral = 0x1DA;
        inline static constexpr uintptr_t ForcefieldDuration = 0x1D0;
        inline static constexpr uintptr_t TeamColor = 0x1D4;
    };

    struct SurfaceAppearance {
        inline static constexpr uintptr_t AlphaMode = 0x1D8;
        inline static constexpr uintptr_t Color = 0x1C0;
        inline static constexpr uintptr_t ColorMap = 0xB0;
        inline static constexpr uintptr_t EmissiveMaskContent = 0xE0;
        inline static constexpr uintptr_t EmissiveStrength = 0x1DC;
        inline static constexpr uintptr_t EmissiveTint = 0x1CC;
        inline static constexpr uintptr_t MetalnessMap = 0x110;
        inline static constexpr uintptr_t NormalMap = 0x140;
        inline static constexpr uintptr_t RoughnessMap = 0x170;
    };

    struct ParticleEmitter {
        inline static constexpr uintptr_t Brightness = 0x544;
        inline static constexpr uintptr_t LightEmission = 0x560;
        inline static constexpr uintptr_t LightInfluence = 0x564;
        inline static constexpr uintptr_t Texture = 0x498;
        inline static constexpr uintptr_t ZOffset = 0x58C;
        inline static constexpr uintptr_t Lifetime = 0x50C;
        inline static constexpr uintptr_t Rate = 0x570;
        inline static constexpr uintptr_t Rotation = 0x51C;
        inline static constexpr uintptr_t RotSpeed = 0x514;
        inline static constexpr uintptr_t Speed = 0x524;
        inline static constexpr uintptr_t SpreadAngle = 0x52C;
        inline static constexpr uintptr_t Acceleration = 0x4E8;
        inline static constexpr uintptr_t Drag = 0x548;
        inline static constexpr uintptr_t TimeScale = 0x584;
        inline static constexpr uintptr_t VelocityInheritance = 0x588;
    };

    struct Beam {
        inline static constexpr uintptr_t Brightness = 0x168;
        inline static constexpr uintptr_t LightEmission = 0x174;
        inline static constexpr uintptr_t LightInfluence = 0x178;
        inline static constexpr uintptr_t Texture = 0x128;
        inline static constexpr uintptr_t TextureLength = 0x184;
        inline static constexpr uintptr_t TextureSpeed = 0x18C;
        inline static constexpr uintptr_t ZOffset = 0x198;
        inline static constexpr uintptr_t Attachment0 = 0x148;
        inline static constexpr uintptr_t Attachment1 = 0x158;
        inline static constexpr uintptr_t CurveSize0 = 0x16C;
        inline static constexpr uintptr_t CurveSize1 = 0x170;
        inline static constexpr uintptr_t Width0 = 0x190;
        inline static constexpr uintptr_t Width1 = 0x194;
    };

    // LocaleId is UNRESOLVED (placeholder 0x0).
    struct Player {
        inline static constexpr uintptr_t LocalPlayer = 0x118;
        inline static constexpr uintptr_t UserId = 0xB8;
        inline static constexpr uintptr_t DisplayName = 0x120;
        inline static constexpr uintptr_t HealthDisplayDistance = 0x3C0;
        inline static constexpr uintptr_t NameDisplayDistance = 0x3D0;
        inline static constexpr uintptr_t ModelInstance = 0x2C0;
        inline static constexpr uintptr_t Team = 0x300;
        inline static constexpr uintptr_t TeamColor = 0x3D8;
        inline static constexpr uintptr_t LocaleId = 0x0;        // unresolved
        inline static constexpr uintptr_t AccountAge = 0x384;
        inline static constexpr uintptr_t MinZoomDistance = 0x394;
        inline static constexpr uintptr_t MaxZoomDistance = 0x390;
        inline static constexpr uintptr_t CameraMode = 0x398;
        inline static constexpr uintptr_t Mouse = 0x1330;
    };

    struct Team {
        inline static constexpr uintptr_t BrickColor = 0xA0;
    };

    // HipHeight/WalkTimer are UNRESOLVED (placeholder 0x0).
    struct Humanoid {
        inline static constexpr uintptr_t Health = 0x184;
        inline static constexpr uintptr_t MaxHealth = 0x1A0;
        inline static constexpr uintptr_t Walkspeed = 0x1C8;
        inline static constexpr uintptr_t WalkspeedCheck = 0x39C;
        inline static constexpr uintptr_t JumpPower = 0x19C;
        inline static constexpr uintptr_t JumpHeight = 0x198;
        inline static constexpr uintptr_t HipHeight = 0x0;       // unresolved
        inline static constexpr uintptr_t MaxSlopeAngle = 0x1A4;
        inline static constexpr uintptr_t SeatPart = 0xF0;
        inline static constexpr uintptr_t HumanoidRootPart = 0x460;
        inline static constexpr uintptr_t CameraOffset = 0x110;
        inline static constexpr uintptr_t HealthDisplayDistance = 0x17C;
        inline static constexpr uintptr_t NameDisplayDistance = 0x1A8;
        inline static constexpr uintptr_t DisplayDistanceType = 0x174;
        inline static constexpr uintptr_t HealthDisplayType = 0x180;
        inline static constexpr uintptr_t NameOcclusion = 0x1AC;
        inline static constexpr uintptr_t DisplayName = 0xA0;
        inline static constexpr uintptr_t MoveDirection = 0x134;
        inline static constexpr uintptr_t RigType = 0x1B8;
        inline static constexpr uintptr_t Jump = 0x1D4;
        inline static constexpr uintptr_t Sit = 0x1D6;
        inline static constexpr uintptr_t PlatformStand = 0x1D5;
        inline static constexpr uintptr_t UseJumpPower = 0x1D9;
        inline static constexpr uintptr_t AutomaticScalingEnabled = 0x1CE;
        inline static constexpr uintptr_t BreakJointsOnDeath = 0x1D0;
        inline static constexpr uintptr_t EvaluateStateMachine = 0x1D1;
        inline static constexpr uintptr_t RequiresNeck = 0x1D6;
        inline static constexpr uintptr_t AutoJumpEnabled = 0x1CC;
        inline static constexpr uintptr_t AutoRotate = 0x1CD;
        inline static constexpr uintptr_t IsWalking = 0xA3E;
        inline static constexpr uintptr_t MoveToPoint = 0x158;
        inline static constexpr uintptr_t MoveToPart = 0x100;
        inline static constexpr uintptr_t WalkTimer = 0x0;       // unresolved
        inline static constexpr uintptr_t HumanoidState = 0x8A8;
        inline static constexpr uintptr_t HumanoidStateID = 0x20;
        inline static constexpr uintptr_t FloorMaterial = 0x178;
        inline static constexpr uintptr_t TargetPoint = 0x140;
        // NOTE: this does not look like a struct offset (far too large / looks like an
        // absolute pointer or a different unit). Flagged as suspicious, not corrected —
        // verify before using it for anything.
        inline static constexpr uintptr_t PlatformStatePointer = 0x9387705E; // SUSPECT VALUE, unverified
    };

    struct Seat {
        inline static constexpr uintptr_t Occupant = 0x200;
    };

    struct VehicleSeat {
        inline static constexpr uintptr_t MaxSpeed = 0x210;
        inline static constexpr uintptr_t SteerFloat = 0x214;
        inline static constexpr uintptr_t ThrottleFloat = 0x218;
        inline static constexpr uintptr_t Torque = 0x21C;
        inline static constexpr uintptr_t TurnSpeed = 0x220;
    };

    struct StatsItem {
        inline static constexpr uintptr_t Value = 0x98;
    };

    struct Tool {
        inline static constexpr uintptr_t Tooltip = 0x458;
        inline static constexpr uintptr_t TextureId = 0x350;
        inline static constexpr uintptr_t Grip = 0x49C;
        inline static constexpr uintptr_t Enabled = 0x4A9;
        inline static constexpr uintptr_t CanBeDropped = 0x4A8;
        inline static constexpr uintptr_t ManualActivationOnly = 0x4AA;
        inline static constexpr uintptr_t RequiresHandle = 0x95;
    };

    struct Clothing {
        inline static constexpr uintptr_t Template = 0xE8;
        inline static constexpr uintptr_t Color3 = 0x108;
    };

    struct CharacterMesh {
        inline static constexpr uintptr_t BaseTextureId = 0xB0;
        inline static constexpr uintptr_t OverlayTextureId = 0x110;
        inline static constexpr uintptr_t MeshId = 0xE0;
        inline static constexpr uintptr_t BodyPart = 0x130;
    };

    // Position/Rotation are UNRESOLVED (placeholder 0x0) — Camera world transform is
    // usually read through CFrame/RenderView matrices, not a flat field; confirm layout
    // in ReClass before assuming a direct offset exists here.
    struct Camera {
        inline static constexpr uintptr_t Position = 0x0;        // unresolved
        inline static constexpr uintptr_t Rotation = 0x0;        // unresolved
        inline static constexpr uintptr_t CameraSubject = 0xB0;
        inline static constexpr uintptr_t FieldOfView = 0x128;
        inline static constexpr uintptr_t ImagePlaneDepth = 0x2D4;
        inline static constexpr uintptr_t CameraType = 0x120;
        inline static constexpr uintptr_t Viewport = 0x284;
        inline static constexpr uintptr_t ViewportSize = 0x2C4;
    };

    struct BasePart {
        inline static constexpr uintptr_t Primitive = 0x178;
        inline static constexpr uintptr_t Transparency = 0x118;
        inline static constexpr uintptr_t Color3 = 0x11C;
        inline static constexpr uintptr_t Shape = 0x1C0;
        inline static constexpr uintptr_t Massless = 0x122;
        inline static constexpr uintptr_t CastShadow = 0x120;
        inline static constexpr uintptr_t Locked = 0x121;
        inline static constexpr uintptr_t Reflectance = 0xF4;
    };

    struct Primitive {
        inline static constexpr uintptr_t Position = 0xD4;
        inline static constexpr uintptr_t Validate = 0x6;
        inline static constexpr uintptr_t Owner = 0x220;
        inline static constexpr uintptr_t Size = 0x1C4;
        inline static constexpr uintptr_t Rotation = 0xB0;
        inline static constexpr uintptr_t Flags = 0x1BE;
        inline static constexpr uintptr_t Material = 0x256;
        inline static constexpr uintptr_t AssemblyLinearVelocity = 0xE0;
        inline static constexpr uintptr_t AssemblyAngularVelocity = 0xEC;
    };

    struct PrimitiveFlags {
        inline static constexpr uintptr_t Anchored = 0x2;
        inline static constexpr uintptr_t CanCollide = 0x8;
        inline static constexpr uintptr_t CanTouch = 0x10;
        inline static constexpr uintptr_t CanQuery = 0x20;
    };

    struct MeshPart {
        inline static constexpr uintptr_t MeshId = 0x310;
        inline static constexpr uintptr_t Texture = 0x340;
        inline static constexpr uintptr_t MeshSize = 0x208;
    };

    struct Model {
        inline static constexpr uintptr_t PrimaryPart = 0x248;
        inline static constexpr uintptr_t Scale = 0x134;
    };

    struct SpecialMesh {
        inline static constexpr uintptr_t Scale = 0xAC;
        inline static constexpr uintptr_t MeshId = 0xE0;
    };

    struct Attachment {
        inline static constexpr uintptr_t Position = 0xAC;
    };

    struct JointInstance {
        inline static constexpr uintptr_t Part0 = 0x100;
        inline static constexpr uintptr_t Part1 = 0x110;
    };

    struct WeldConstraint {
        inline static constexpr uintptr_t Part0 = 0xA0;
        inline static constexpr uintptr_t Part1 = 0xB0;
    };

    struct UnionOperation {
        inline static constexpr uintptr_t AssetId = 0x310;
    };

    struct PlayerMouse {
        inline static constexpr uintptr_t Workspace = 0x138;
        inline static constexpr uintptr_t Icon = 0xB0;
    };

    // ScreenGui_Enabled is UNRESOLVED (placeholder 0x0).
    struct GuiObject {
        inline static constexpr uintptr_t ScreenGui_Enabled = 0x0; // unresolved
        inline static constexpr uintptr_t Position = 0x2A8;
        inline static constexpr uintptr_t Size = 0x2C8;
        inline static constexpr uintptr_t Visible = 0x72D;
        inline static constexpr uintptr_t Image = 0x670;
        inline static constexpr uintptr_t Text = 0xA30;
        inline static constexpr uintptr_t RichText = 0x7C8;
        inline static constexpr uintptr_t BackgroundColor3 = 0x2D8;
        inline static constexpr uintptr_t BorderColor3 = 0x2E4;
        inline static constexpr uintptr_t TextColor3 = 0xAE0;
        inline static constexpr uintptr_t LayoutOrder = 0x314;
        inline static constexpr uintptr_t ZIndex = 0x33C;
        inline static constexpr uintptr_t BackgroundTransparency = 0x2E4;
        inline static constexpr uintptr_t Rotation = 0xD0;
    };

    // AbsoluteSize is UNRESOLVED (placeholder 0x0).
    struct GuiBase2D {
        inline static constexpr uintptr_t AbsoluteSize = 0x0;    // unresolved
        inline static constexpr uintptr_t AbsolutePosition = 0xF4;
        inline static constexpr uintptr_t AbsoluteRotation = 0xD0;
    };

    struct UserInputService {
        inline static constexpr uintptr_t WindowInputState = 0x288;
    };

    struct WindowInputState {
        inline static constexpr uintptr_t CurrentTextBox = 0x48;
        inline static constexpr uintptr_t CapsLock = 0x40;
    };

    struct Textures {
        inline static constexpr uintptr_t Decal_Texture = 0x1C8;
        inline static constexpr uintptr_t Texture_Texture = 0x1C8;
    };

    struct Lighting {
        inline static constexpr uintptr_t ClockTime = 0xB0;
        inline static constexpr uintptr_t Brightness = 0x100;
        inline static constexpr uintptr_t EnvironmentDiffuseScale = 0x104;
        inline static constexpr uintptr_t EnvironmentSpecularScale = 0x108;
        inline static constexpr uintptr_t FogStart = 0x118;
        inline static constexpr uintptr_t FogEnd = 0x114;
        inline static constexpr uintptr_t FogColor = 0xDC;
        inline static constexpr uintptr_t Ambient = 0xB8;
        inline static constexpr uintptr_t OutdoorAmbient = 0xE8;
        inline static constexpr uintptr_t ColorShift_Bottom = 0xC4;
        inline static constexpr uintptr_t ColorShift_Top = 0xD0;
        inline static constexpr uintptr_t ExposureCompensation = 0x10C;
        inline static constexpr uintptr_t GeographicLatitude = 0x11C;
        inline static constexpr uintptr_t LightColor = 0x14C;
        inline static constexpr uintptr_t GradientTop = 0x140;
        inline static constexpr uintptr_t LightDirection = 0x158;
        inline static constexpr uintptr_t GradientBottom = 0x180;
        inline static constexpr uintptr_t GlobalShadows = 0x132;
        inline static constexpr uintptr_t MoonPosition = 0x174;
        inline static constexpr uintptr_t SunPosition = 0x168;
        inline static constexpr uintptr_t Source = 0x164;
        inline static constexpr uintptr_t Sky = 0x1B8;
    };

    struct Sky {
        inline static constexpr uintptr_t SkyboxBk = 0xE0;
        inline static constexpr uintptr_t SkyboxDn = 0x110;
        inline static constexpr uintptr_t SkyboxFt = 0x140;
        inline static constexpr uintptr_t SkyboxLf = 0x170;
        inline static constexpr uintptr_t SkyboxRt = 0x1A0;
        inline static constexpr uintptr_t SkyboxUp = 0x1D0;
        inline static constexpr uintptr_t SunAngularSize = 0x224;
        inline static constexpr uintptr_t MoonAngularSize = 0x22C;
        inline static constexpr uintptr_t SunTextureId = 0x200;
        inline static constexpr uintptr_t MoonTextureId = 0xB0;
        inline static constexpr uintptr_t SkyboxOrientation = 0x220;
        inline static constexpr uintptr_t StarCount = 0x230;
    };

    struct Atmosphere {
        inline static constexpr uintptr_t Density = 0xB8;
        inline static constexpr uintptr_t Offset = 0xC4;
        inline static constexpr uintptr_t Color = 0xA0;
        inline static constexpr uintptr_t Decay = 0xAC;
        inline static constexpr uintptr_t Glare = 0xBC;
        inline static constexpr uintptr_t Haze = 0xC0;
    };

    struct BloomEffect {
        inline static constexpr uintptr_t Intensity = 0xA0;
        inline static constexpr uintptr_t Size = 0xA4;
        inline static constexpr uintptr_t Threshold = 0xA8;
        inline static constexpr uintptr_t Enabled = 0x98;
    };

    struct DepthOfFieldEffect {
        inline static constexpr uintptr_t FocusDistance = 0xA4;
        inline static constexpr uintptr_t FarIntensity = 0xA0;
        inline static constexpr uintptr_t NearIntensity = 0xAC;
        inline static constexpr uintptr_t InFocusRadius = 0xA8;
        inline static constexpr uintptr_t Enabled = 0x98;
    };

    struct SunRaysEffect {
        inline static constexpr uintptr_t Intensity = 0xA0;
        inline static constexpr uintptr_t Spread = 0xA4;
        inline static constexpr uintptr_t Enabled = 0x98;
    };

    struct ColorCorrectionEffect {
        inline static constexpr uintptr_t Brightness = 0xDC;
        inline static constexpr uintptr_t Contrast = 0xE4;
        inline static constexpr uintptr_t TintColor = 0xD0;
        inline static constexpr uintptr_t Enabled = 0x98;
    };

    struct ColorGradingEffect {
        inline static constexpr uintptr_t TonemapperPreset = 0xA0;
        inline static constexpr uintptr_t Enabled = 0x98;
    };

    struct BlurEffect {
        inline static constexpr uintptr_t Size = 0xA0;
        inline static constexpr uintptr_t Enabled = 0x98;
    };

    struct ProximityPrompt {
        inline static constexpr uintptr_t ActionText = 0x98;
        inline static constexpr uintptr_t ObjectText = 0xB8;
        inline static constexpr uintptr_t HoldDuration = 0x108;
        inline static constexpr uintptr_t MaxActivationDistance = 0x110;
        inline static constexpr uintptr_t KeyCode = 0x10C;
        inline static constexpr uintptr_t GamepadKeyCode = 0x104;
        inline static constexpr uintptr_t Enabled = 0x11E;
        inline static constexpr uintptr_t RequiresLineOfSight = 0x11F;
    };

    struct ClickDetector {
        inline static constexpr uintptr_t MaxActivationDistance = 0xD0;
        inline static constexpr uintptr_t MouseIcon = 0xB0;
    };

    struct DragDetector {
        inline static constexpr uintptr_t ReferenceInstance = 0x1B8;
        inline static constexpr uintptr_t MaxActivationDistance = 0xD0;
        inline static constexpr uintptr_t MaxDragAngle = 0x270;
        inline static constexpr uintptr_t MaxDragTranslation = 0x234;
        inline static constexpr uintptr_t MinDragAngle = 0x27C;
        inline static constexpr uintptr_t MinDragTranslation = 0x240;
        inline static constexpr uintptr_t ActivatedCursorIcon = 0x188;
        inline static constexpr uintptr_t CursorIcon = 0xB0;
        inline static constexpr uintptr_t MaxForce = 0x274;
        inline static constexpr uintptr_t MaxTorque = 0x278;
        inline static constexpr uintptr_t Responsiveness = 0x288;
    };

    struct AnimationTrack {
        inline static constexpr uintptr_t Animation = 0xA0;
        inline static constexpr uintptr_t Animator = 0xF8;
        inline static constexpr uintptr_t Speed = 0xBC;
        inline static constexpr uintptr_t TimePosition = 0xC0;
        inline static constexpr uintptr_t Looped = 0xCD;
        inline static constexpr uintptr_t IsPlaying = 0xA48;
    };

    struct Animator {
        inline static constexpr uintptr_t ActiveAnimations = 0x920;
    };

    // ByteCode is UNRESOLVED (placeholder 0x0) for LocalScript specifically — do not
    // assume it equals Offsets::ModuleScriptByteCode (0x120); that offset was only
    // confirmed for ModuleScript.
    struct LocalScript {
        inline static constexpr uintptr_t GUID = 0xB8;
        inline static constexpr uintptr_t Hash = 0x188;
        inline static constexpr uintptr_t ByteCode = 0x0;        // unresolved
    };

    // Internal layout of the ProtectedString blob pointed to by
    // Offsets::ModuleScriptByteCode. Matches the default (non auto-detected) layout
    // already hardcoded in Instance.cpp SetBytecode() (ptrOff=0x18, szOff=0x28).
    struct ByteCode {
        inline static constexpr uintptr_t Pointer = 0x18;
        inline static constexpr uintptr_t Size = 0x28;
    };

    // ByteCode is UNRESOLVED (placeholder 0x0) for Script specifically.
    struct Script {
        inline static constexpr uintptr_t GUID = 0xB8;
        inline static constexpr uintptr_t Hash = 0x188;
        inline static constexpr uintptr_t ByteCode = 0x0;        // unresolved
    };

    struct MeshContentProvider {
        inline static constexpr uintptr_t LRUHolder = 0xC0;
    };

    struct LRUHolder {
        inline static constexpr uintptr_t MemEnforcedLRUCache = 0x20;
    };

    struct MemEnforcedLRUCache {
        inline static constexpr uintptr_t Head = 0x8;
    };

    struct LRUNode {
        inline static constexpr uintptr_t Next = 0x0;            // relative: node base +0x0 (next ptr), real value, not a placeholder
        inline static constexpr uintptr_t AssetID = 0x10;
        inline static constexpr uintptr_t CachedItem = 0x38;
    };

    struct CachedItem {
        inline static constexpr uintptr_t FileMeshData = 0x28;
    };

    struct FileMeshData {
        inline static constexpr uintptr_t AABBMin = 0x180;
        inline static constexpr uintptr_t AABBMax = 0x18C;
        inline static constexpr uintptr_t Vertices = 0x0;        // relative: struct base +0x0, real value
        inline static constexpr uintptr_t VerticesEnd = 0x8;
        inline static constexpr uintptr_t Faces = 0x30;
        inline static constexpr uintptr_t FacesEnd = 0x38;
    };
}
