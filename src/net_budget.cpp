#include "net_budget.h"
#include "hook.h"
#include <atomic>
#include <math.h>
#include <string.h>

namespace NetBudget
{
    static bool g_HooksInstalled = false;
    static std::atomic<bool> g_ShuttingDown{false};
    static DWORD g_GameThreadId = 0;

    static constexpr float kInstantCamRadiusM = 50.0f;
    static constexpr float kInstantCharRadiusM = 50.0f;
    static constexpr float kInstantMaxSpeedMps = 28.0f;

    static constexpr float kBaseRadiusM = 60.0f;
    static constexpr float kForwardPitchGainM = 30.0f;
    static constexpr float kBackwardPitchShrinkM = 20.0f;
    static constexpr float kMinBackRadiusM = 25.0f;
    static constexpr float kPitchCurvePower = 1.0f;
    static constexpr float kInnerCoreFraction = 0.72f;

    static constexpr float kHeightBaselineM = 20.0f;
    static constexpr float kHeightScalePerMeter = 0.032f;
    static constexpr float kMaxHeightScale = 2.6f;
    static constexpr float kMaxRadiusCapM = 200.0f;

    static constexpr float kDownscaleHoldSec = 2.0f;
    static constexpr float kDownscaleDecaySec = 1.5f;
    static constexpr float kFarBufferHoldSec = 25.0f;
    static constexpr float kFarBufferMaxDistanceM = 550.0f;
    static constexpr int32_t kFarBufferMaxObjects = 1400;
    static constexpr bool kFarBufferSleepMode = true;
    static constexpr float kCharPinRadiusM = 50.0f;

    static constexpr float kSpawnBudgetMaxMs = 15.0f;
    static constexpr float kSpawnBudgetMinMs = 2.2f;
    static constexpr float kModRebuildBudgetMaxMs = 15.0f;
    static constexpr float kModRebuildBudgetMinMs = 2.0f;
    static constexpr float kCleanupBudgetIdleMs = 4.5f;
    static constexpr float kCleanupBudgetMovingMs = 0.65f;
    static constexpr float kDistUnloadBudgetMovingMs = 1.0f;
    static constexpr float kCollisionToggleBudgetIdleMs = 2.2f;
    static constexpr float kCollisionToggleBudgetMovingMs = 0.75f;
    static constexpr float kVehicleMovingMinSpeedMps = 0.75f;
    static constexpr float kSpeedScaleRefMps = 10.0f;
    static constexpr float kHeightBudgetRefM = 40.0f;

    static constexpr float kRetainUnpinHysteresisM = 15.0f;
    static constexpr double kRetainPlayerMaxSec = 180.0;
    static constexpr double kNearVerifyStructureSec = 1.25;
    static constexpr double kNearVerifyVolatileSec = 0.85;
    static constexpr double kFarVerifyStructureSec = 1.05;
    static constexpr double kFarVerifyVolatileSec = 0.75;
    static constexpr float kVerifyMarginCm = 450.0f;
    static constexpr float kMaxGuaranteedVerifyEnterCm = 4200.0f;
    static constexpr float kVerifyCloseMarginCm = 900.0f; 
    static constexpr float kVerifyHysteresisCm = 800.0f;

    static constexpr int32_t kNearBufferStorageCap = 512;
    static constexpr int32_t kFarBufferStorageCap = 2048;
    static constexpr uint8_t kMaxSavedTickComps = 16;
    static constexpr int32_t kMaxSleepHidePerFrame = 24;
    static constexpr int32_t kMaxPreWakePerFrame = 36;
    static constexpr float kSleepHideHysteresisM = 5.0f;
    static int32_t g_MaxNearPinnedActors = 512;
    static int32_t g_MaxFarRetainedActors = kFarBufferMaxObjects;

    static LARGE_INTEGER g_QpcFreq = {};
    static double g_MsPerTick = 0.0;

    static inline double NowMs()
    {
        if (g_MsPerTick == 0.0)
        {
            QueryPerformanceFrequency(&g_QpcFreq);
            g_MsPerTick = (g_QpcFreq.QuadPart > 0) ? (1000.0 / static_cast<double>(g_QpcFreq.QuadPart)) : 0.0;
        }
        LARGE_INTEGER q = {};
        QueryPerformanceCounter(&q);
        return static_cast<double>(q.QuadPart) * g_MsPerTick;
    }

    static inline double NowSec()
    {
        return NowMs() * 0.001;
    }

    static constexpr size_t kOff_Chan_Connection = 0x28;
    static constexpr size_t kOff_Chan_Flags30 = 0x30;
    static constexpr size_t kOff_Chan_ChIndex = 0x34;
    static constexpr size_t kOff_Chan_Actor = 0x70;
    static constexpr size_t kOff_Chan_ActorNetGuid = 0x78;
    static constexpr size_t kOff_Chan_QueuedNum = 0x100;

    static constexpr size_t kOff_Conn_PlayerController = 0x30;
    static constexpr size_t kOff_Conn_Driver = 0x58;
    static constexpr size_t kOff_Conn_EngineNetVer = 0x12F0;
    static constexpr size_t kOff_Conn_KeepMapData = 0x13B0;
    static constexpr size_t kOff_Conn_KeepMapAllocNum = 0x13B8;
    static constexpr size_t kOff_Conn_KeepMapNumFree = 0x13E4;
    static constexpr size_t kOff_Conn_KeepMapInlineHash = 0x13E8;
    static constexpr size_t kOff_Conn_KeepMapSecondaryHash = 0x13F0;
    static constexpr size_t kOff_Conn_KeepMapHashSize = 0x13F8;

    static constexpr size_t kOff_Driver_ServerConnection = 0x88;
    static constexpr size_t kOff_Driver_GuidCache = 0x150;
    static constexpr size_t kOff_DriverVtbl_IsServer = 0x350;
    static constexpr size_t kOff_DriverVtbl_ShouldQueue = 0x388;

    static constexpr size_t kOff_GuidCache_Data = 0x00;
    static constexpr size_t kOff_GuidCache_AllocNum = 0x08;
    static constexpr size_t kOff_GuidCache_NumFree = 0x34;
    static constexpr size_t kOff_GuidCache_InlineHash = 0x38;
    static constexpr size_t kOff_GuidCache_SecondaryHash = 0x40;
    static constexpr size_t kOff_GuidCache_HashSize = 0x48;
    static constexpr size_t kGuidCacheElemStride = 0x38;
    static constexpr size_t kOff_GuidElem_ObjIdx = 0x08;
    static constexpr size_t kOff_GuidElem_ObjSerial = 0x0C;
    static constexpr size_t kOff_GuidElem_NextId = 0x30;

    static constexpr size_t kOff_UObj_InternalIndex = 0x0C;
    static constexpr size_t kOff_UObj_ClassPrivate = 0x10;
    static constexpr size_t kOff_UObj_NamePrivate = 0x18;
    static constexpr size_t kOff_UObj_OuterPrivate = 0x20;
    static constexpr size_t kOff_UStruct_SuperStruct = 0x40;
    static constexpr size_t kOff_LocalPlayer_PlayerController = 0x30;
    static constexpr size_t kOff_LocalPlayer_ViewportClient = 0x70;

    static constexpr size_t kOff_Actor_PrimaryTickFlags = 0x32;
    static constexpr size_t kOff_Actor_PrimaryTickState = 0x33;
    static constexpr size_t kOff_Actor_Flags58 = 0x58;
    static constexpr size_t kOff_Actor_Flags5C = 0x5C;
    static constexpr size_t kOff_Actor_RepVelocity = 0x60;
    static constexpr size_t kOff_Actor_NetCullDistSq = 0x100;
    static constexpr size_t kOff_Actor_RootComponent = 0x130;
    static constexpr size_t kOff_Actor_OwnedCompsData = 0x198;
    static constexpr size_t kOff_Actor_OwnedCompsMax = 0x1A0;
    static constexpr size_t kOff_Actor_OwnedCompsInlineBits = 0x1A8;
    static constexpr size_t kOff_Actor_OwnedCompsSecondBits = 0x1B8;
    static constexpr size_t kOff_Actor_OwnedCompsNumBits = 0x1C0;
    static constexpr size_t kOff_ActorVtbl_GetWorld = 0x150;
    static constexpr size_t kOff_ActorVtbl_PreDestroyFromRep = 0x1F0;
    static constexpr size_t kOff_ActorVtbl_SetHiddenInGame = 0x2E0;
    static constexpr size_t kOff_Comp_PrimaryTickFlags = 0x3A;
    static constexpr size_t kOff_Comp_PrimaryTickState = 0x3B;
    static constexpr size_t kOff_CompVtbl_SetCompTickEnabled = 0x328;
    static constexpr size_t kOff_Controller_Pawn = 0x248;
    static constexpr size_t kOff_Controller_Character = 0x258;
    static constexpr size_t kOff_PC_AcknowledgedPawn = 0x298;
    static constexpr size_t kOff_PC_PlayerCameraManager = 0x2B0;
    static constexpr size_t kOff_PC_SpectatorPawn = 0x540;
    static constexpr size_t kOff_CamMgr_POV_Location = 0x1A20;
    static constexpr size_t kOff_CamMgr_POV_Rotation = 0x1A2C;
    static constexpr size_t kOff_Character_Movement = 0x288;
    static constexpr size_t kOff_Character_BasedMovementBase = 0x298;
    static constexpr size_t kOff_MoveComp_Velocity = 0x0C4;
    static constexpr size_t kOff_SimChar_MountComponent = 0x09E8;
    static constexpr size_t kOff_SimChar_OccupiedStructure = 0x09F0;
    static constexpr size_t kOff_SimChar_CurrentVehicle = 0x0A00;
    static constexpr size_t kOff_SimVehicle_FlagsB2A = 0x0B2A;
    static constexpr size_t kOff_SceneComp_AttachParent = 0x0C0;
    static constexpr size_t kOff_SceneComp_BoundsOrigin = 0x100;
    static constexpr size_t kOff_SceneComp_BoundsRadius = 0x118;
    static constexpr size_t kOff_SceneComp_WorldTrans = 0x1D0;

    static constexpr size_t kOff_Bunch_Flags28 = 0x28;
    static constexpr size_t kOff_Bunch_EngineNetVer = 0x54;
    static constexpr size_t kOff_Bunch_Pos = 0xA8;
    static constexpr size_t kOff_Bunch_Flags = 0xE4;
    static constexpr size_t kOff_Bunch_CloseReason = 0xE6;
    static constexpr size_t kOff_BunchVtbl_Serialize = 0x48;
    static constexpr size_t kOff_BunchVtbl_SerializeBits = 0x50;
    static constexpr size_t kOff_BunchVtbl_SerializeInt = 0x58;
    static constexpr size_t kOff_BunchVtbl_SerializeIntPacked = 0x60;
    static constexpr size_t kOff_Delegate_WeakObjIdx = 0x08;
    static constexpr size_t kOff_Delegate_WeakObjSerial = 0x0C;
    static constexpr size_t kOff_Delegate_MethodPtr = 0x10;

    static constexpr uint8_t kCloseReason_Dormancy = 1;
    static constexpr uint8_t kCloseReason_LevelUnloaded = 2;
    static constexpr uint8_t kCloseReason_Relevancy = 3;

    struct FUObjectItem
    {
        void *Object;
        int32_t Flags;
        int32_t ClusterRootIndex;
        int32_t SerialNumber;
        int32_t Pad;
    };
    static_assert(sizeof(FUObjectItem) == 24, "FUObjectItem must be 24 bytes");

    static constexpr int32_t kUObjFlag_UnreachableOrPendingKill = 0x21000000;

    using FnTickDispatch = void(__fastcall *)(void *netDriver, float deltaTime);
    using FnReceivedBunch = void(__fastcall *)(void *actorChannel, void *inBunch);
    using FnProcessQueuedBunches = bool(__fastcall *)(void *actorChannel);
    using FnActorChannelCleanUp = bool(__fastcall *)(void *actorChannel, bool bForDestroy, uint8_t closeReason);
    using FnShouldQueueBunches = bool(__fastcall *)(void *netDriver, uint32_t actorNetGuid);
    using FnDriverIsServer = bool(__fastcall *)(void *netDriver);
    using FnExecuteIfSafeWorldTick = bool(__fastcall *)(void *delegateInst, void *world, int32_t tickType, float deltaSeconds);
    using FnActorDestroy = bool(__fastcall *)(void *actor, bool bNetForce, bool bShouldModifyLevel);
    using FnActorSetEnableCollision = void(__fastcall *)(void *actor, bool bNewActorEnableCollision);
    using FnActorSetTickEnabled = void(__fastcall *)(void *actor, bool bEnabled);
    using FnActorSetHiddenInGame = void(__fastcall *)(void *actor, bool bNewHidden);
    using FnCompSetTickEnabled = void(__fastcall *)(void *comp, bool bEnabled);
    using FnActorGetWorld = void *(__fastcall *)(void *actor);
    using FnPreDestroyFromRep = void(__fastcall *)(void *actor);

    static FnTickDispatch Orig_TickDispatch = nullptr;
    static FnReceivedBunch Orig_ReceivedBunch = nullptr;
    static FnProcessQueuedBunches Orig_ProcessQueuedBunches = nullptr;
    static FnActorChannelCleanUp Orig_ActorChannelCleanUp = nullptr;
    static FnExecuteIfSafeWorldTick Orig_ExecuteIfSafeWorldTick = nullptr;
    static FnActorDestroy Engine_ActorDestroy = nullptr;
    static FnActorSetEnableCollision Engine_SetActorEnableCollision = nullptr;
    static FnActorSetTickEnabled Engine_SetActorTickEnabled = nullptr;
    static void *g_AddrDeferredModUpdate = nullptr;

    static FUObjectItem ***g_GUObjectChunksPtr = nullptr;
    static int32_t *g_GUObjectNumElementsPtr = nullptr;
    static uint8_t *g_FNamePoolBase = nullptr;

    enum class ActorKind : uint8_t
    {
        Unknown = 0,
        OtherActor = 1,
        PawnOrChar = 2,
        SimCharacter = 3,
        GroundVehicle = 4,
        AirVehicle = 5,
        PlayerImposter = 6,
        BuildGhost = 7,
        BuildSite = 8,
        Structure = 9,
        StaticWorldProp = 10,
        VolatileWorldProp = 11,
    };

    struct ClassKindCacheEntry
    {
        const void *Cls;
        ActorKind Kind;
    };

    static constexpr uint32_t kClassKindCacheMask = 255u;
    static ClassKindCacheEntry g_ClassKindCache[256] = {};

    static void *g_ClassActor = nullptr;
    static void *g_ClassPawn = nullptr;
    static void *g_ClassStructure = nullptr;
    static void *g_ClassBuildSite = nullptr;
    static void *g_ClassBuildGhost = nullptr;
    static void *g_ClassSimCharacter = nullptr;
    static void *g_ClassSimVehicle = nullptr;
    static void *g_ClassAirVehicle = nullptr;
    static void *g_ClassPlayerImposter = nullptr;

    struct PatchedVtableEntry
    {
        void **slotAddr;
        void *vtableBase;
        FnShouldQueueBunches origFn;
    };

    static constexpr int kMaxPatchedVtables = 4;
    static PatchedVtableEntry g_PatchedVtables[kMaxPatchedVtables] = {};
    static int g_PatchedVtableCount = 0;

    static thread_local uint8_t g_ForceQueueLatchMode = 0;
    static thread_local bool g_BypassedDeferInDispatch = false;
    static thread_local bool g_InstantNearBypassed = false;
    static thread_local bool g_ReclaimedRetainedInDispatch = false;
    static thread_local void *g_LatchBunch = nullptr;
    static thread_local void *g_LatchConn = nullptr;
    static thread_local void *g_LatchDriver = nullptr;

    struct alignas(16) QueuedPosEntry
    {
        uint32_t NetGuid;
        float PosX;
        float PosY;
        uint16_t Stamp;
        uint8_t HighPriority;
        uint8_t Pad;
    };
    static_assert(sizeof(QueuedPosEntry) == 16, "QueuedPosEntry must be 16 bytes");

    static constexpr uint32_t kQueuedPosSetMask = 511u;
    static constexpr uint32_t kQueuedPosWays = 4u;
    alignas(64) static QueuedPosEntry g_QueuedPosCache[2048] = {};
    static uint16_t g_QueuedPosClock = 1;

    static inline void CacheQueuedPos(uint32_t guid, float x, float y, bool highPriority)
    {
        if (guid == 0) return;
        const uint32_t base = ((guid >> 1u) & kQueuedPosSetMask) * kQueuedPosWays;
        const uint16_t stamp = ++g_QueuedPosClock;

        uint32_t targetIdx = base;
        uint16_t bestAge = 0;
        bool foundEmptyOrMatch = false;

        for (uint32_t w = 0; w < kQueuedPosWays; ++w)
        {
            const uint32_t idx = base + w;
            if (g_QueuedPosCache[idx].NetGuid == guid)
            {
                targetIdx = idx;
                foundEmptyOrMatch = true;
                break;
            }
            if (!foundEmptyOrMatch && g_QueuedPosCache[idx].NetGuid == 0)
            {
                targetIdx = idx;
                foundEmptyOrMatch = true;
            }
            else if (!foundEmptyOrMatch)
            {
                const uint16_t age = static_cast<uint16_t>(stamp - g_QueuedPosCache[idx].Stamp);
                if (w == 0 || age >= bestAge)
                {
                    bestAge = age;
                    targetIdx = idx;
                }
            }
        }

        QueuedPosEntry &e = g_QueuedPosCache[targetIdx];
        e.NetGuid = guid;
        e.PosX = x;
        e.PosY = y;
        e.Stamp = stamp;
        e.HighPriority = highPriority ? 1u : 0u;
    }

    static inline bool LookupQueuedPos(uint32_t guid, float *outX, float *outY, bool *outHighPriority)
    {
        if (guid == 0) return false;
        const uint32_t base = ((guid >> 1u) & kQueuedPosSetMask) * kQueuedPosWays;
        for (uint32_t w = 0; w < kQueuedPosWays; ++w)
        {
            const QueuedPosEntry &e = g_QueuedPosCache[base + w];
            if (e.NetGuid == guid)
            {
                *outX = e.PosX;
                *outY = e.PosY;
                if (outHighPriority) *outHighPriority = (e.HighPriority != 0u);
                return true;
            }
        }
        return false;
    }

    static inline void EraseQueuedPos(uint32_t guid)
    {
        if (guid == 0) return;
        const uint32_t base = ((guid >> 1u) & kQueuedPosSetMask) * kQueuedPosWays;
        for (uint32_t w = 0; w < kQueuedPosWays; ++w)
        {
            if (g_QueuedPosCache[base + w].NetGuid == guid)
            {
                g_QueuedPosCache[base + w].NetGuid = 0;
            }
        }
    }

    struct NearPinnedEntry
    {
        uint32_t NetGuid;
        void *Actor;
        int32_t InternalIndex;
        int32_t SerialNumber;
        void *Driver;
        float PosX;
        float PosY;
        float VerifyEnterCm;
        float VerifyExitCm;
        float UnpinRadiusCm;
        bool FastVerify;
        bool IsVehicle;
        bool HadCollision;
        bool HadVisible;
        bool ActorTickDisabled;
        bool TicksProcessed;
        bool PendingUnpinDestroy;
        uint8_t SavedTickCompCount;
        int32_t SavedTickCompIdx[kMaxSavedTickComps];
        double RetainStartSec;
        double UnverifiedSinceSec;
    };

    alignas(64) static uint32_t g_NearGuids[kNearBufferStorageCap] = {};
    static NearPinnedEntry g_NearEntries[kNearBufferStorageCap] = {};
    static int32_t g_NearCount = 0;

    struct FarRetainedEntry
    {
        uint32_t NetGuid;
        void *Actor;
        int32_t InternalIndex;
        int32_t SerialNumber;
        void *Driver;
        float PosX;
        float PosY;
        float VerifyEnterCm;
        float VerifyExitCm;
        bool FastVerify;
        bool HadCollision;
        bool CollisionDisabled;
        bool HadVisible;
        bool HiddenDisabled;
        bool ActorTickDisabled;
        bool TicksProcessed;
        uint8_t SavedTickCompCount;
        int32_t SavedTickCompIdx[kMaxSavedTickComps];
        double RetainStartSec;
        double UnverifiedSinceSec;
    };

    alignas(64) static uint32_t g_FarGuids[kFarBufferStorageCap] = {};
    static FarRetainedEntry g_FarEntries[kFarBufferStorageCap] = {};
    static int32_t g_FarCount = 0;

    static bool g_HasCameraPos = false;
    static float g_CamX = 0.0f;
    static float g_CamY = 0.0f;
    static float g_CamZ = 0.0f;
    static float g_CamSpeed2DMps = 0.0f;
    static float g_CamTiltSin = 0.34202014f;
    static float g_CamFwd2DX = 1.0f;
    static float g_CamFwd2DY = 0.0f;

    static bool g_HasPlayerPos = false;
    static float g_PlayerX = 0.0f;
    static float g_PlayerY = 0.0f;
    static float g_PlayerZ = 0.0f;
    static bool g_HasPrevPlayerPos = false;
    static float g_PrevPlayerX = 0.0f;
    static float g_PrevPlayerY = 0.0f;
    static double g_PrevPlayerTimeSec = 0.0;
    static float g_PlayerSpeed2DMps = 0.0f;
    static void *g_LocalActiveVehicle = nullptr;
    static bool g_LocalInVehicle = false;
    static bool g_LocalInAircraft = false;
    static double g_LastNetDriverTickSec = -100.0;

    static void *g_CachedLocalPlayer = nullptr;
    static int32_t g_CachedLocalPlayerIdx = -1;
    static int32_t g_CachedLocalPlayerSerial = 0;
    static double g_LastLocalPlayerScanSec = -100.0;
    static const void *g_ClassLocalPlayer = nullptr;

    static float g_RawHeightScale = 1.0f;
    static float g_BufferedHeightScale = 1.0f;
    static float g_DownscalePeakScale = 1.0f;
    static double g_DownscaleHoldUntilSec = -100.0;
    static double g_LastFrustumUpdateSec = 0.0;

    static double g_BaseFrameMs = 5.0;
    static double g_LastFrameTotalNetMs = 0.0;
    static double g_TickDispatchStartMs = 0.0;

    static double g_LastFrameResetMs = 0.0;
    static void *g_LastDriverPtr = nullptr;

    static bool g_PrevFrameHadBacklog = false;
    static bool g_PrevFrameHadMapBacklog = false;
    static int32_t g_PrevFrameRing1Deferred = 0;
    static int32_t g_PrevFrameRing2Deferred = 0;

    static double g_FrameNetSpawnMs = 0.0;
    static int32_t g_FrameNetSpawnCount = 0;
    static int32_t g_FrameMapSpawnCount = 0;
    static int32_t g_FrameQueueDeferredCount = 0;
    static int32_t g_FrameMapDeferredCount = 0;
    static int32_t g_FrameRing1Deferred = 0;
    static int32_t g_FrameRing2Deferred = 0;
    static double g_FrameCleanupDestroyMs = 0.0;
    static double g_FrameCollisionToggleMs = 0.0;
    static int32_t g_FrameSleepHideCount = 0;
    static int32_t g_FramePreWakeCount = 0;

    static double g_FrameModRebuildMs = 0.0;
    static int32_t g_FrameModRebuildCount = 0;

    static inline float Dist2DSq(float ax, float ay, float bx, float by)
    {
        const float dx = ax - bx;
        const float dy = ay - by;
        return dx * dx + dy * dy;
    }

    static inline float GetEffectiveMoveSpeed2DMps()
    {
        return (g_PlayerSpeed2DMps > g_CamSpeed2DMps) ? g_PlayerSpeed2DMps : g_CamSpeed2DMps;
    }

    static inline bool IsRidingMovingVehicle()
    {
        return g_LocalInVehicle &&
               (g_CamSpeed2DMps >= kVehicleMovingMinSpeedMps || g_PlayerSpeed2DMps >= kVehicleMovingMinSpeedMps);
    }

    static inline float ComputeContinuousPressure()
    {
        const float speedRatio = GetEffectiveMoveSpeed2DMps() / kSpeedScaleRefMps;

        float excessHeightM = 0.0f;
        if (g_HasCameraPos && g_HasPlayerPos)
        {
            const float hM = (g_CamZ - g_PlayerZ) * 0.01f;
            if (hM > kHeightBaselineM)
            {
                excessHeightM = hM - kHeightBaselineM;
            }
        }
        const float heightRatio = excessHeightM / kHeightBudgetRefM;

        float p = (speedRatio > heightRatio) ? speedRatio : heightRatio;
        if (p < 0.0f) p = 0.0f;
        else if (p > 1.0f) p = 1.0f;
        return p;
    }

    static inline double GetCollisionToggleBudgetMs()
    {
        const float p = ComputeContinuousPressure();
        const double b = static_cast<double>(kCollisionToggleBudgetIdleMs + (kCollisionToggleBudgetMovingMs - kCollisionToggleBudgetIdleMs) * p);
        return (b < 0.25) ? 0.25 : b;
    }

    static double GetActorSpawnBudgetMs()
    {
        const float p = ComputeContinuousPressure();
        const double budgetMs = static_cast<double>(kSpawnBudgetMaxMs + (kSpawnBudgetMinMs - kSpawnBudgetMaxMs) * p);
        return (budgetMs < 0.1) ? 0.1 : budgetMs;
    }

    static double GetModRebuildBudgetMs()
    {
        const float p = ComputeContinuousPressure();
        const double budgetMs = static_cast<double>(kModRebuildBudgetMaxMs + (kModRebuildBudgetMinMs - kModRebuildBudgetMaxMs) * p);
        return (budgetMs < 0.1) ? 0.1 : budgetMs;
    }

    static inline bool IsWithinInstantRadius(float x, float y)
    {
        if (!g_HasCameraPos || !g_HasPlayerPos) return false;
        if (IsRidingMovingVehicle()) return false;
        if (kInstantMaxSpeedMps > 0.0f && g_CamSpeed2DMps > kInstantMaxSpeedMps) return false;

        constexpr float camRadCm = kInstantCamRadiusM * 100.0f;
        constexpr float charRadCm = kInstantCharRadiusM * 100.0f;

        return (Dist2DSq(x, y, g_CamX, g_CamY) <= camRadCm * camRadCm) &&
               (Dist2DSq(x, y, g_PlayerX, g_PlayerY) <= charRadCm * charRadCm);
    }

    static inline float EvalDirectionalRadiusM(float x, float y, float heightScale, float *outDist2DM)
    {
        const float dxCm = x - g_CamX;
        const float dyCm = y - g_CamY;
        const float distCm = sqrtf(dxCm * dxCm + dyCm * dyCm);
        const float distM = distCm * 0.01f;
        if (outDist2DM) *outDist2DM = distM;

        float dot2D = 1.0f;
        if (distCm > 1.0f)
        {
            const float invDist = 1.0f / distCm;
            dot2D = (dxCm * invDist) * g_CamFwd2DX + (dyCm * invDist) * g_CamFwd2DY;
            if (dot2D > 1.0f) dot2D = 1.0f;
            else if (dot2D < -1.0f) dot2D = -1.0f;
        }

        float tiltFactor = g_CamTiltSin;
        if constexpr (kPitchCurvePower != 1.0f)
        {
            if (tiltFactor > 0.0f && tiltFactor < 1.0f)
            {
                tiltFactor = powf(tiltFactor, kPitchCurvePower);
            }
        }

        const float fwdM = kBaseRadiusM + kForwardPitchGainM * tiltFactor;
        float backM = kBaseRadiusM - kBackwardPitchShrinkM * tiltFactor;
        if (backM < kMinBackRadiusM) backM = kMinBackRadiusM;
        if (backM > fwdM) backM = fwdM;

        const float midM = 0.5f * (fwdM + backM);
        const float halfSpanM = 0.5f * (fwdM - backM);

        float dirRadiusM = heightScale * (midM + halfSpanM * dot2D);
        if (dirRadiusM > kMaxRadiusCapM) dirRadiusM = kMaxRadiusCapM;
        if (dirRadiusM < 1.0f) dirRadiusM = 1.0f;
        return dirRadiusM;
    }

    static inline uint8_t ComputeDistanceRing(float x, float y)
    {
        if (IsWithinInstantRadius(x, y)) return 0u;
        if (!g_HasCameraPos) return 2u;

        float dist2DM = 0.0f;
        const float dirRadiusM = EvalDirectionalRadiusM(x, y, g_RawHeightScale, &dist2DM);
        const float rho = dist2DM / dirRadiusM;

        if (rho <= kInnerCoreFraction) return 1u;
        if (rho <= 1.0f) return 2u;
        return 3u;
    }

    static bool SafeReadPtr(const void *base, size_t offset, void **outPtr)
    {
        __try
        {
            if (!base) return false;
            *outPtr = *reinterpret_cast<void *const *>(reinterpret_cast<const uint8_t *>(base) + offset);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    static bool SafeReadI32(const void *base, size_t offset, int32_t *outVal)
    {
        __try
        {
            if (!base) return false;
            *outVal = *reinterpret_cast<const int32_t *>(reinterpret_cast<const uint8_t *>(base) + offset);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    static bool SafeReadU32(const void *base, size_t offset, uint32_t *outVal)
    {
        __try
        {
            if (!base) return false;
            *outVal = *reinterpret_cast<const uint32_t *>(reinterpret_cast<const uint8_t *>(base) + offset);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    static bool SafeReadU8(const void *base, size_t offset, uint8_t *outVal)
    {
        __try
        {
            if (!base) return false;
            *outVal = *(reinterpret_cast<const uint8_t *>(base) + offset);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    static bool SafeSetBitU8(void *base, size_t offset, uint8_t mask)
    {
        __try
        {
            if (!base) return false;
            *(reinterpret_cast<uint8_t *>(base) + offset) |= mask;
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    static bool SafeReadActorWorldPos(const void *actor, float *outX, float *outY, float *outZ)
    {
        __try
        {
            if (!actor) return false;
            const uint8_t *root = *reinterpret_cast<const uint8_t *const *>(
                reinterpret_cast<const uint8_t *>(actor) + kOff_Actor_RootComponent);
            if (!root) return false;
            const float *pos = reinterpret_cast<const float *>(root + kOff_SceneComp_WorldTrans);
            const float x = pos[0], y = pos[1], z = pos[2];
            if (!(fabsf(x) < 1.0e8f && fabsf(y) < 1.0e8f && fabsf(z) < 1.0e8f)) return false;
            *outX = x;
            *outY = y;
            *outZ = z;
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    static bool SafeCallDriverIsServer(void *netDriver)
    {
        __try
        {
            if (!netDriver) return true;
            uint8_t *vtbl = *reinterpret_cast<uint8_t **>(netDriver);
            if (!vtbl) return true;
            auto fn = *reinterpret_cast<FnDriverIsServer *>(vtbl + kOff_DriverVtbl_IsServer);
            if (!fn) return true;
            return fn(netDriver);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return true;
        }
    }

    static bool SafeReadUObjectItem(int32_t internalIndex, FUObjectItem *outItem)
    {
        __try
        {
            if (!g_GUObjectChunksPtr || !g_GUObjectNumElementsPtr || internalIndex < 0) return false;
            const int32_t numElems = *g_GUObjectNumElementsPtr;
            if (internalIndex >= numElems) return false;
            FUObjectItem **chunks = *g_GUObjectChunksPtr;
            if (!chunks) return false;
            const int32_t chunkIdx = internalIndex >> 16;
            const int32_t withinIdx = internalIndex & 0xFFFF;
            FUObjectItem *chunk = chunks[chunkIdx];
            if (!chunk) return false;
            *outItem = chunk[withinIdx];
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    static bool IsUObjectAlive(void *obj, int32_t internalIndex, int32_t expectedSerial)
    {
        if (!obj || internalIndex < 0) return false;
        FUObjectItem item = {};
        if (!SafeReadUObjectItem(internalIndex, &item)) return false;
        if (item.Object != obj) return false;
        if (expectedSerial != 0 && item.SerialNumber != expectedSerial) return false;
        if ((item.Flags & kUObjFlag_UnreachableOrPendingKill) != 0) return false;
        return true;
    }

    static bool SafeReadFNameAscii(uint32_t compIdx, char *outBuf, size_t bufSize)
    {
        __try
        {
            if (!g_FNamePoolBase || bufSize < 2) return false;
            const uint32_t blockIdx = compIdx >> 16;
            const uint32_t byteOff = (compIdx & 0xFFFFu) * 2u;
            if (blockIdx >= 8192u) return false;
            const uint8_t *const *blocks = reinterpret_cast<const uint8_t *const *>(g_FNamePoolBase + 0x10);
            const uint8_t *block = blocks[blockIdx];
            if (!block) return false;
            const uint8_t *entry = block + byteOff;
            const uint16_t header = *reinterpret_cast<const uint16_t *>(entry);
            const bool isWide = (header & 1u) != 0;
            const uint32_t len = static_cast<uint32_t>(header >> 6);
            if (isWide || len == 0 || len >= bufSize) return false;
            memcpy(outBuf, entry + 2, len);
            outBuf[len] = '\0';
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    static ActorKind ClassifyUClass(const void *leafCls)
    {
        __try
        {
            if (!leafCls) return ActorKind::Unknown;

            const uint32_t slot = static_cast<uint32_t>((reinterpret_cast<uintptr_t>(leafCls) >> 4) & kClassKindCacheMask);
            if (g_ClassKindCache[slot].Cls == leafCls)
            {
                return g_ClassKindCache[slot].Kind;
            }

            ActorKind kind = ActorKind::Unknown;
            const void *cls = leafCls;
            for (int hop = 0; cls && hop < 24; ++hop)
            {
                if (g_ClassAirVehicle && cls == g_ClassAirVehicle) { kind = ActorKind::AirVehicle; break; }
                if (g_ClassPlayerImposter && cls == g_ClassPlayerImposter) { kind = ActorKind::PlayerImposter; break; }
                if (g_ClassSimVehicle && cls == g_ClassSimVehicle) { kind = ActorKind::GroundVehicle; break; }
                if (g_ClassSimCharacter && cls == g_ClassSimCharacter) { kind = ActorKind::SimCharacter; break; }
                if (g_ClassPawn && cls == g_ClassPawn) { kind = ActorKind::PawnOrChar; break; }
                if (g_ClassBuildGhost && cls == g_ClassBuildGhost) { kind = ActorKind::BuildGhost; break; }
                if (g_ClassBuildSite && cls == g_ClassBuildSite) { kind = ActorKind::BuildSite; break; }
                if (g_ClassStructure && cls == g_ClassStructure) { kind = ActorKind::Structure; break; }
                if (g_ClassActor && cls == g_ClassActor) { kind = ActorKind::OtherActor; break; }

                const uint32_t compIdx = *reinterpret_cast<const uint32_t *>(
                    reinterpret_cast<const uint8_t *>(cls) + kOff_UObj_NamePrivate);
                char nameBuf[64];
                if (SafeReadFNameAscii(compIdx, nameBuf, sizeof(nameBuf)))
                {
                    if (strcmp(nameBuf, "AirVehicle") == 0)
                    {
                        g_ClassAirVehicle = const_cast<void *>(cls);
                        kind = ActorKind::AirVehicle;
                        break;
                    }
                    if (strcmp(nameBuf, "PlayerImposter") == 0)
                    {
                        g_ClassPlayerImposter = const_cast<void *>(cls);
                        kind = ActorKind::PlayerImposter;
                        break;
                    }
                    if (strcmp(nameBuf, "SimVehicle") == 0)
                    {
                        g_ClassSimVehicle = const_cast<void *>(cls);
                        kind = ActorKind::GroundVehicle;
                        break;
                    }
                    if (strcmp(nameBuf, "SimCharacter") == 0)
                    {
                        g_ClassSimCharacter = const_cast<void *>(cls);
                        kind = ActorKind::SimCharacter;
                        break;
                    }
                    if (strcmp(nameBuf, "Pawn") == 0)
                    {
                        g_ClassPawn = const_cast<void *>(cls);
                        kind = ActorKind::PawnOrChar;
                        break;
                    }
                    if (strcmp(nameBuf, "BuildGhost") == 0)
                    {
                        g_ClassBuildGhost = const_cast<void *>(cls);
                        kind = ActorKind::BuildGhost;
                        break;
                    }
                    if (strcmp(nameBuf, "BuildSite") == 0)
                    {
                        g_ClassBuildSite = const_cast<void *>(cls);
                        kind = ActorKind::BuildSite;
                        break;
                    }
                    if (strcmp(nameBuf, "Structure") == 0)
                    {
                        g_ClassStructure = const_cast<void *>(cls);
                        kind = ActorKind::Structure;
                        break;
                    }
                    if (strcmp(nameBuf, "Resource") == 0 ||
                        strcmp(nameBuf, "DestructibleProp") == 0 ||
                        strcmp(nameBuf, "ClientFoliageReplacement") == 0 ||
                        strcmp(nameBuf, "EnvironmentModification") == 0)
                    {
                        kind = ActorKind::StaticWorldProp;
                        break;
                    }
                    if (strcmp(nameBuf, "ItemPickup") == 0 ||
                        strcmp(nameBuf, "OfflineCharacter") == 0)
                    {
                        kind = ActorKind::VolatileWorldProp;
                        break;
                    }
                    if (strcmp(nameBuf, "Actor") == 0)
                    {
                        g_ClassActor = const_cast<void *>(cls);
                        kind = ActorKind::OtherActor;
                        break;
                    }
                    if (strcmp(nameBuf, "Object") == 0)
                    {
                        break;
                    }
                }

                cls = *reinterpret_cast<const void *const *>(
                    reinterpret_cast<const uint8_t *>(cls) + kOff_UStruct_SuperStruct);
            }

            if (kind != ActorKind::Unknown)
            {
                g_ClassKindCache[slot].Cls = leafCls;
                g_ClassKindCache[slot].Kind = kind;
            }
            return kind;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return ActorKind::Unknown;
        }
    }

    static ActorKind ClassifyObjectOrArchetype(const void *obj)
    {
        __try
        {
            if (!obj) return ActorKind::Unknown;
            const void *cls = *reinterpret_cast<const void *const *>(
                reinterpret_cast<const uint8_t *>(obj) + kOff_UObj_ClassPrivate);
            if (!cls) return ActorKind::Unknown;

            const ActorKind k = ClassifyUClass(cls);
            if (k != ActorKind::Unknown) return k;

            const uint32_t compIdx = *reinterpret_cast<const uint32_t *>(
                reinterpret_cast<const uint8_t *>(cls) + kOff_UObj_NamePrivate);
            char nameBuf[64];
            if (SafeReadFNameAscii(compIdx, nameBuf, sizeof(nameBuf)))
            {
                if (strcmp(nameBuf, "Class") == 0 || strcmp(nameBuf, "BlueprintGeneratedClass") == 0)
                {
                    return ClassifyUClass(obj);
                }
            }
            return ActorKind::Unknown;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return ActorKind::Unknown;
        }
    }

    static ActorKind LookupArchetypeKind(const void *driver, uint32_t archGuid)
    {
        __try
        {
            if (!driver || archGuid < 2u) return ActorKind::Unknown;

            const uint8_t *gc = *reinterpret_cast<const uint8_t *const *>(
                reinterpret_cast<const uint8_t *>(driver) + kOff_Driver_GuidCache);
            if (!gc) return ActorKind::Unknown;

            const int32_t allocNum = *reinterpret_cast<const int32_t *>(gc + kOff_GuidCache_AllocNum);
            const int32_t numFree = *reinterpret_cast<const int32_t *>(gc + kOff_GuidCache_NumFree);
            if (allocNum <= numFree) return ActorKind::Unknown;

            const int32_t hashSize = *reinterpret_cast<const int32_t *>(gc + kOff_GuidCache_HashSize);
            if (hashSize <= 0 || (hashSize & (hashSize - 1)) != 0) return ActorKind::Unknown;

            const int32_t *secondaryHash = *reinterpret_cast<const int32_t *const *>(gc + kOff_GuidCache_SecondaryHash);
            const int32_t *hashTable = secondaryHash
                                           ? secondaryHash
                                           : reinterpret_cast<const int32_t *>(gc + kOff_GuidCache_InlineHash);

            const uint32_t bucket = archGuid & static_cast<uint32_t>(hashSize - 1);
            int32_t idx = hashTable[bucket];
            if (idx < 0) return ActorKind::Unknown;

            const uint8_t *elementsData = *reinterpret_cast<const uint8_t *const *>(gc + kOff_GuidCache_Data);
            if (!elementsData) return ActorKind::Unknown;

            for (int step = 0; step < 64 && idx >= 0 && idx < allocNum; ++step)
            {
                const uint8_t *elem = elementsData + (static_cast<size_t>(idx) * kGuidCacheElemStride);
                const uint32_t key = *reinterpret_cast<const uint32_t *>(elem);
                if (key == archGuid)
                {
                    const int32_t objIdx = *reinterpret_cast<const int32_t *>(elem + kOff_GuidElem_ObjIdx);
                    const int32_t objSerial = *reinterpret_cast<const int32_t *>(elem + kOff_GuidElem_ObjSerial);
                    if (objIdx <= 0) return ActorKind::Unknown;

                    FUObjectItem item = {};
                    if (!SafeReadUObjectItem(objIdx, &item) || !item.Object) return ActorKind::Unknown;
                    if (objSerial != 0 && item.SerialNumber != objSerial) return ActorKind::Unknown;
                    if ((item.Flags & kUObjFlag_UnreachableOrPendingKill) != 0) return ActorKind::Unknown;

                    return ClassifyObjectOrArchetype(item.Object);
                }
                idx = *reinterpret_cast<const int32_t *>(elem + kOff_GuidElem_NextId);
            }
            return ActorKind::Unknown;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return ActorKind::Unknown;
        }
    }

    static bool IsParkedGroundVehicle(const void *actor)
    {
        __try
        {
            if (!actor || actor == g_LocalActiveVehicle) return false;
            const uint8_t *a = reinterpret_cast<const uint8_t *>(actor);

            if ((a[kOff_SimVehicle_FlagsB2A] & 0x20u) != 0) return false;

            const float *repVel = reinterpret_cast<const float *>(a + kOff_Actor_RepVelocity);
            const float repSpeedSq = repVel[0] * repVel[0] + repVel[1] * repVel[1] + repVel[2] * repVel[2];
            if (!(repSpeedSq <= 25.0f)) return false;

            const uint8_t *moveComp = *reinterpret_cast<const uint8_t *const *>(a + kOff_Character_Movement);
            if (moveComp)
            {
                const float *vel = reinterpret_cast<const float *>(moveComp + kOff_MoveComp_Velocity);
                const float moveSpeedSq = vel[0] * vel[0] + vel[1] * vel[1] + vel[2] * vel[2];
                if (!(moveSpeedSq <= 25.0f)) return false;
            }
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    static bool ReadActorVerifyRadii(const void *actor, float charPinCapM, float closeCamDistCm, float *outVerifyEnterCm, float *outVerifyExitCm, float *outPinRadiusCm, float *outUnpinRadiusCm)
    {
        __try
        {
            if (!actor) return false;
            const uint8_t *a = reinterpret_cast<const uint8_t *>(actor);
            const uint8_t f58 = a[kOff_Actor_Flags58];
            const float cullDistSq = *reinterpret_cast<const float *>(a + kOff_Actor_NetCullDistSq);

            float cullDistCm = 6000.0f;
            if ((f58 & 0x10u) != 0)
            {
                cullDistCm = 15000.0f;
            }
            else if (cullDistSq >= 1.0e6f && cullDistSq <= 4.0e8f)
            {
                cullDistCm = sqrtf(cullDistSq);
            }
            if (cullDistCm < 3000.0f) cullDistCm = 3000.0f;
            if (cullDistCm > 15000.0f) cullDistCm = 15000.0f;

            float verifyEnter = cullDistCm - kVerifyMarginCm;
            if (verifyEnter > kMaxGuaranteedVerifyEnterCm)
            {
                verifyEnter = kMaxGuaranteedVerifyEnterCm;
            }
            if (closeCamDistCm > 2800.0f)
            {
                float closeCap = closeCamDistCm - kVerifyCloseMarginCm;
                if (closeCap < 2500.0f) closeCap = 2500.0f;
                if (verifyEnter > closeCap) verifyEnter = closeCap;
            }
            if (verifyEnter < 2200.0f) verifyEnter = 2200.0f;

            const float verifyExit = verifyEnter + kVerifyHysteresisCm;
            const float maxPin = charPinCapM * 100.0f;
            const float maxUnpin = (charPinCapM + kRetainUnpinHysteresisM) * 100.0f;

            *outVerifyEnterCm = verifyEnter;
            *outVerifyExitCm = verifyExit;
            *outPinRadiusCm = (maxPin <= 0.0f) ? 0.0f : ((maxPin < cullDistCm) ? maxPin : cullDistCm);
            *outUnpinRadiusCm = (maxPin <= 0.0f) ? 0.0f : ((maxUnpin < (cullDistCm + 1500.0f)) ? maxUnpin : (cullDistCm + 1500.0f));
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    static inline bool IsLiveUObjectPtr(void *obj)
    {
        if (!obj) return false;
        int32_t idx = -1;
        return SafeReadI32(obj, kOff_UObj_InternalIndex, &idx) && IsUObjectAlive(obj, idx, 0);
    }

    static bool SafeReadCameraManagerPOV(const void *pc, float *outX, float *outY, float *outZ, float *outTiltSin, float *outFwdX, float *outFwdY)
    {
        __try
        {
            if (!pc) return false;
            void *camMgr = nullptr;
            if (!SafeReadPtr(pc, kOff_PC_PlayerCameraManager, &camMgr) || !IsLiveUObjectPtr(camMgr)) return false;

            const uint8_t *cm = reinterpret_cast<const uint8_t *>(camMgr);
            const float *loc = reinterpret_cast<const float *>(cm + kOff_CamMgr_POV_Location);
            const float *rot = reinterpret_cast<const float *>(cm + kOff_CamMgr_POV_Rotation);

            const float cx = loc[0], cy = loc[1], cz = loc[2];
            const float pitchDeg = rot[0], yawDeg = rot[1];

            if (!(fabsf(cx) < 1.0e8f && fabsf(cy) < 1.0e8f && fabsf(cz) < 1.0e8f)) return false;
            if (!(fabsf(pitchDeg) < 10000.0f && fabsf(yawDeg) < 10000.0f)) return false;
            if (cx == 0.0f && cy == 0.0f && cz == 0.0f && pitchDeg == 0.0f && yawDeg == 0.0f) return false;

            float normPitch = fmodf(pitchDeg, 360.0f);
            if (normPitch > 180.0f) normPitch -= 360.0f;
            if (normPitch < -180.0f) normPitch += 360.0f;

            float tiltDeg = 20.0f;
            if (normPitch <= -90.0f) tiltDeg = 0.0f;
            else if (normPitch >= 0.0f) tiltDeg = 90.0f;
            else tiltDeg = 90.0f + normPitch;

            constexpr float kDegToRad = 0.017453292519943295f;
            float tiltSin = sinf(tiltDeg * kDegToRad);
            if (tiltSin < 0.0f) tiltSin = 0.0f;
            else if (tiltSin > 1.0f) tiltSin = 1.0f;

            const float yawRad = yawDeg * kDegToRad;
            *outX = cx;
            *outY = cy;
            *outZ = cz;
            *outTiltSin = tiltSin;
            *outFwdX = cosf(yawRad);
            *outFwdY = sinf(yawRad);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    static inline bool IsAnyVehicleKind(ActorKind kind)
    {
        return (kind == ActorKind::GroundVehicle || kind == ActorKind::AirVehicle);
    }

    static bool FindPawnVehicle(void *pawn, void **outVehicleActor, bool *outInAircraft, bool *outUseVehiclePos)
    {
        if (outVehicleActor) *outVehicleActor = nullptr;
        if (outInAircraft) *outInAircraft = false;
        if (outUseVehiclePos) *outUseVehiclePos = false;
        if (!pawn || !IsLiveUObjectPtr(pawn)) return false;

        const ActorKind pk = ClassifyObjectOrArchetype(pawn);
        if (IsAnyVehicleKind(pk))
        {
            if (outVehicleActor) *outVehicleActor = pawn;
            if (outInAircraft) *outInAircraft = (pk == ActorKind::AirVehicle);
            if (outUseVehiclePos) *outUseVehiclePos = true;
            return true;
        }

        if (pk == ActorKind::SimCharacter)
        {
            void *veh = nullptr;
            if (SafeReadPtr(pawn, kOff_SimChar_CurrentVehicle, &veh) && IsLiveUObjectPtr(veh))
            {
                const ActorKind vk = ClassifyObjectOrArchetype(veh);
                if (IsAnyVehicleKind(vk))
                {
                    if (outVehicleActor) *outVehicleActor = veh;
                    if (outInAircraft) *outInAircraft = (vk == ActorKind::AirVehicle);
                    if (outUseVehiclePos) *outUseVehiclePos = true;
                    return true;
                }
            }

            void *mountComp = nullptr;
            if (SafeReadPtr(pawn, kOff_SimChar_MountComponent, &mountComp) && IsLiveUObjectPtr(mountComp))
            {
                void *owner = nullptr;
                if (SafeReadPtr(mountComp, kOff_UObj_OuterPrivate, &owner) && IsLiveUObjectPtr(owner))
                {
                    const ActorKind ok = ClassifyObjectOrArchetype(owner);
                    if (IsAnyVehicleKind(ok))
                    {
                        if (outVehicleActor) *outVehicleActor = owner;
                        if (outInAircraft) *outInAircraft = (ok == ActorKind::AirVehicle);
                        if (outUseVehiclePos) *outUseVehiclePos = true;
                        return true;
                    }
                }
            }

            void *moveBase = nullptr;
            if (SafeReadPtr(pawn, kOff_Character_BasedMovementBase, &moveBase) && IsLiveUObjectPtr(moveBase))
            {
                void *owner = nullptr;
                if (SafeReadPtr(moveBase, kOff_UObj_OuterPrivate, &owner) && IsLiveUObjectPtr(owner))
                {
                    const ActorKind ok = ClassifyObjectOrArchetype(owner);
                    if (IsAnyVehicleKind(ok))
                    {
                        if (outVehicleActor) *outVehicleActor = owner;
                        if (outInAircraft) *outInAircraft = (ok == ActorKind::AirVehicle);
                        if (outUseVehiclePos) *outUseVehiclePos = (ok == ActorKind::AirVehicle);
                        return true;
                    }
                }
            }
        }

        void *comp = nullptr;
        if (SafeReadPtr(pawn, kOff_Actor_RootComponent, &comp) && IsLiveUObjectPtr(comp))
        {
            for (int hop = 0; hop < 4; ++hop)
            {
                void *parent = nullptr;
                if (!SafeReadPtr(comp, kOff_SceneComp_AttachParent, &parent) || !IsLiveUObjectPtr(parent)) break;

                void *owner = nullptr;
                if (SafeReadPtr(parent, kOff_UObj_OuterPrivate, &owner) && IsLiveUObjectPtr(owner) && owner != pawn)
                {
                    const ActorKind ok = ClassifyObjectOrArchetype(owner);
                    if (IsAnyVehicleKind(ok))
                    {
                        if (outVehicleActor) *outVehicleActor = owner;
                        if (outInAircraft) *outInAircraft = (ok == ActorKind::AirVehicle);
                        if (outUseVehiclePos) *outUseVehiclePos = (ok == ActorKind::AirVehicle);
                        return true;
                    }
                }
                comp = parent;
            }
        }

        return false;
    }

    static bool SafeQueryPlayerFromController(
        void *pc,
        float *outPx,
        float *outPy,
        float *outPz,
        void **outActiveVehicle,
        bool *outInAircraft)
    {
        if (outActiveVehicle) *outActiveVehicle = nullptr;
        if (outInAircraft) *outInAircraft = false;
        if (!pc || !IsLiveUObjectPtr(pc)) return false;

        void *specPawn = nullptr;
        SafeReadPtr(pc, kOff_PC_SpectatorPawn, &specPawn);

        void *pawn = nullptr;
        if (!SafeReadPtr(pc, kOff_Controller_Pawn, &pawn) || !IsLiveUObjectPtr(pawn))
        {
            pawn = nullptr;
            if (!SafeReadPtr(pc, kOff_PC_AcknowledgedPawn, &pawn) || !IsLiveUObjectPtr(pawn))
            {
                pawn = nullptr;
                if (!SafeReadPtr(pc, kOff_Controller_Character, &pawn) || !IsLiveUObjectPtr(pawn))
                {
                    pawn = nullptr;
                }
            }
        }

        if (!pawn || (specPawn && pawn == specPawn))
        {
            return false;
        }

        void *vehActor = nullptr;
        bool inAircraft = false;
        bool useVehPos = false;
        if (FindPawnVehicle(pawn, &vehActor, &inAircraft, &useVehPos))
        {
            if (outInAircraft) *outInAircraft = inAircraft;
            if (outActiveVehicle) *outActiveVehicle = vehActor;
            if (useVehPos && vehActor && SafeReadActorWorldPos(vehActor, outPx, outPy, outPz))
            {
                return true;
            }
            if (SafeReadActorWorldPos(pawn, outPx, outPy, outPz))
            {
                return true;
            }
            if (vehActor && SafeReadActorWorldPos(vehActor, outPx, outPy, outPz))
            {
                return true;
            }
        }

        const ActorKind pk = ClassifyObjectOrArchetype(pawn);
        if (pk == ActorKind::SimCharacter)
        {
            void *occStruct = nullptr;
            if (SafeReadPtr(pawn, kOff_SimChar_OccupiedStructure, &occStruct) && IsLiveUObjectPtr(occStruct))
            {
                if (SafeReadActorWorldPos(occStruct, outPx, outPy, outPz)) return true;
            }

            return SafeReadActorWorldPos(pawn, outPx, outPy, outPz);
        }
        if (pk == ActorKind::PawnOrChar)
        {
            return false;
        }

        return SafeReadActorWorldPos(pawn, outPx, outPy, outPz);
    }

    static bool SafeQueryPlayerAndCamera(
        const void *conn,
        float *outPx,
        float *outPy,
        float *outPz,
        void **outActiveVehicle,
        bool *outInAircraft)
    {
        if (outActiveVehicle) *outActiveVehicle = nullptr;
        if (outInAircraft) *outInAircraft = false;
        if (!conn) return false;

        void *pc = nullptr;
        if (!SafeReadPtr(conn, kOff_Conn_PlayerController, &pc) || !IsLiveUObjectPtr(pc)) return false;

        float cx = 0.0f, cy = 0.0f, cz = 0.0f, tiltSin = 0.34202014f, fwdX = 1.0f, fwdY = 0.0f;
        if (SafeReadCameraManagerPOV(pc, &cx, &cy, &cz, &tiltSin, &fwdX, &fwdY))
        {
            g_CamX = cx;
            g_CamY = cy;
            g_CamZ = cz;
            g_CamTiltSin = tiltSin;
            g_CamFwd2DX = fwdX;
            g_CamFwd2DY = fwdY;
            g_HasCameraPos = true;
        }

        return SafeQueryPlayerFromController(pc, outPx, outPy, outPz, outActiveVehicle, outInAircraft);
    }

    static void UpdateDynamicFrustumAndPlayer(void *netDriver)
    {
        const double nowSec = NowSec();
        g_LastNetDriverTickSec = nowSec;

        bool gotPlayer = false;
        void *serverConn = nullptr;
        if (netDriver && SafeReadPtr(netDriver, kOff_Driver_ServerConnection, &serverConn) && serverConn)
        {
            float px = 0.0f, py = 0.0f, pz = 0.0f;
            void *activeVeh = nullptr;
            bool inAircraft = false;
            if (SafeQueryPlayerAndCamera(serverConn, &px, &py, &pz, &activeVeh, &inAircraft))
            {
                if (g_HasPrevPlayerPos && nowSec > g_PrevPlayerTimeSec)
                {
                    const float dtP = static_cast<float>(nowSec - g_PrevPlayerTimeSec);
                    if (dtP > 0.0002f && dtP < 1.0f)
                    {
                        const float step2DM = sqrtf(Dist2DSq(px, py, g_PrevPlayerX, g_PrevPlayerY)) * 0.01f;
                        if (step2DM > 250.0f)
                        {
                            g_PlayerSpeed2DMps = 0.0f;
                        }
                        else
                        {
                            const float rawMps = step2DM / dtP;
                            g_PlayerSpeed2DMps = g_PlayerSpeed2DMps * 0.65f + rawMps * 0.35f;
                        }
                    }
                }
                g_PrevPlayerX = px;
                g_PrevPlayerY = py;
                g_PrevPlayerTimeSec = nowSec;
                g_HasPrevPlayerPos = true;

                g_PlayerX = px;
                g_PlayerY = py;
                g_PlayerZ = pz;
                g_LocalActiveVehicle = activeVeh;
                g_LocalInVehicle = (activeVeh != nullptr);
                g_LocalInAircraft = inAircraft;
                g_HasPlayerPos = true;
                gotPlayer = true;
            }
        }

        if (!gotPlayer)
        {
            g_HasPlayerPos = false;
            g_HasPrevPlayerPos = false;
            g_PlayerSpeed2DMps = 0.0f;
            g_LocalActiveVehicle = nullptr;
            g_LocalInVehicle = false;
            g_LocalInAircraft = false;
        }

        float rawScale = 1.0f;
        if (g_HasCameraPos && g_HasPlayerPos)
        {
            const float camAboveCharM = (g_CamZ - g_PlayerZ) * 0.01f;
            if (camAboveCharM > kHeightBaselineM)
            {
                rawScale = 1.0f + (camAboveCharM - kHeightBaselineM) * kHeightScalePerMeter;
            }
            if (rawScale > kMaxHeightScale) rawScale = kMaxHeightScale;
            if (rawScale < 1.0f) rawScale = 1.0f;
        }
        g_RawHeightScale = rawScale;

        float dtSec = (g_LastFrustumUpdateSec > 0.0) ? static_cast<float>(nowSec - g_LastFrustumUpdateSec) : 0.016f;
        if (dtSec < 0.0f || dtSec > 0.5f) dtSec = 0.016f;
        g_LastFrustumUpdateSec = nowSec;

        if (rawScale >= g_BufferedHeightScale - 0.01f)
        {
            if (rawScale > g_BufferedHeightScale)
            {
                g_BufferedHeightScale = rawScale;
            }
            g_DownscalePeakScale = g_BufferedHeightScale;
            g_DownscaleHoldUntilSec = nowSec + static_cast<double>(kDownscaleHoldSec);
        }
        else if (nowSec >= g_DownscaleHoldUntilSec)
        {
            const float span = (g_DownscalePeakScale > rawScale) ? (g_DownscalePeakScale - rawScale) : 1.0f;
            const float step = (span / kDownscaleDecaySec) * dtSec;
            g_BufferedHeightScale -= step;
            if (g_BufferedHeightScale < rawScale) g_BufferedHeightScale = rawScale;
        }
    }

    static bool SafeDestroyActorFromRep(void *actor)
    {
        __try
        {
            if (!actor || !Engine_ActorDestroy) return false;
            const uint8_t f5c = *(reinterpret_cast<const uint8_t *>(actor) + kOff_Actor_Flags5C);
            if ((f5c & 0x08u) != 0) return false;

            uint8_t *vtbl = *reinterpret_cast<uint8_t **>(actor);
            if (!vtbl) return false;

            auto fnGetWorld = *reinterpret_cast<FnActorGetWorld *>(vtbl + kOff_ActorVtbl_GetWorld);
            if (!fnGetWorld || !fnGetWorld(actor)) return false;

            auto fnPre = *reinterpret_cast<FnPreDestroyFromRep *>(vtbl + kOff_ActorVtbl_PreDestroyFromRep);
            if (fnPre) fnPre(actor);

            return Engine_ActorDestroy(actor, true, true);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    static bool SafeSetActorCollision(void *actor, bool enable)
    {
        __try
        {
            if (!actor || !Engine_SetActorEnableCollision) return false;
            const uint8_t f5c = *(reinterpret_cast<const uint8_t *>(actor) + kOff_Actor_Flags5C);
            if ((f5c & 0x08u) != 0) return false;
            const bool curEnabled = ((f5c & 0x04u) != 0);
            if (curEnabled == enable) return true;

            uint8_t *vtbl = *reinterpret_cast<uint8_t **>(actor);
            if (!vtbl) return false;

            auto fnGetWorld = *reinterpret_cast<FnActorGetWorld *>(vtbl + kOff_ActorVtbl_GetWorld);
            if (!fnGetWorld || !fnGetWorld(actor)) return false;

            Engine_SetActorEnableCollision(actor, enable);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    static bool SafeSetActorHidden(void *actor, bool hidden)
    {
        __try
        {
            if (!actor) return false;
            const uint8_t f58 = *(reinterpret_cast<const uint8_t *>(actor) + kOff_Actor_Flags58);
            const uint8_t f5c = *(reinterpret_cast<const uint8_t *>(actor) + kOff_Actor_Flags5C);
            if ((f5c & 0x08u) != 0) return false;
            const bool curHidden = ((f58 & 0x01u) != 0);
            if (curHidden == hidden) return true;

            uint8_t *vtbl = *reinterpret_cast<uint8_t **>(actor);
            if (!vtbl) return false;

            auto fnGetWorld = *reinterpret_cast<FnActorGetWorld *>(vtbl + kOff_ActorVtbl_GetWorld);
            if (!fnGetWorld || !fnGetWorld(actor)) return false;

            auto fnSetHidden = *reinterpret_cast<FnActorSetHiddenInGame *>(vtbl + kOff_ActorVtbl_SetHiddenInGame);
            if (!fnSetHidden) return false;

            fnSetHidden(actor, hidden);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    static void SafeSleepActorAndComponentTicks(
        void *actor,
        bool *outActorTickDisabled,
        int32_t *outSavedCompIdx,
        uint8_t *outSavedCompCount)
    {
        *outActorTickDisabled = false;
        *outSavedCompCount = 0;
        __try
        {
            if (!actor) return;
            const uint8_t *a = reinterpret_cast<const uint8_t *>(actor);
            if ((a[kOff_Actor_Flags5C] & 0x08u) != 0) return;

            uint8_t *actorVtbl = *reinterpret_cast<uint8_t **>(actor);
            if (!actorVtbl) return;
            auto fnGetWorld = *reinterpret_cast<FnActorGetWorld *>(actorVtbl + kOff_ActorVtbl_GetWorld);
            if (!fnGetWorld || !fnGetWorld(actor)) return;

            if (Engine_SetActorTickEnabled &&
                (a[kOff_Actor_PrimaryTickFlags] & 0x02u) != 0 &&
                a[kOff_Actor_PrimaryTickState] != 0)
            {
                Engine_SetActorTickEnabled(actor, false);
                *outActorTickDisabled = true;
            }

            const uint8_t *elemsData = *reinterpret_cast<const uint8_t *const *>(a + kOff_Actor_OwnedCompsData);
            const int32_t maxElems = *reinterpret_cast<const int32_t *>(a + kOff_Actor_OwnedCompsMax);
            const int32_t numBits = *reinterpret_cast<const int32_t *>(a + kOff_Actor_OwnedCompsNumBits);
            if (!elemsData || numBits <= 0 || maxElems < numBits || numBits > 512) return;

            const uint32_t *secBits = *reinterpret_cast<const uint32_t *const *>(a + kOff_Actor_OwnedCompsSecondBits);
            const uint32_t *bitWords = secBits
                                           ? secBits
                                           : reinterpret_cast<const uint32_t *>(a + kOff_Actor_OwnedCompsInlineBits);
            if (!secBits && numBits > 128) return;

            uint8_t savedCount = 0;
            for (int32_t bitIdx = 0; bitIdx < numBits && savedCount < kMaxSavedTickComps; ++bitIdx)
            {
                if ((bitWords[bitIdx >> 5] & (1u << (bitIdx & 31))) == 0) continue;

                void *comp = *reinterpret_cast<void *const *>(elemsData + static_cast<size_t>(bitIdx) * 16u);
                if (!comp) continue;

                int32_t compObjIdx = -1;
                if (!SafeReadI32(comp, kOff_UObj_InternalIndex, &compObjIdx) || !IsUObjectAlive(comp, compObjIdx, 0))
                {
                    continue;
                }

                const uint8_t *c = reinterpret_cast<const uint8_t *>(comp);
                if ((c[kOff_Comp_PrimaryTickFlags] & 0x02u) == 0 || c[kOff_Comp_PrimaryTickState] == 0)
                {
                    continue;
                }

                uint8_t *compVtbl = *reinterpret_cast<uint8_t **>(comp);
                if (!compVtbl) continue;
                auto fnSetCompTick = *reinterpret_cast<FnCompSetTickEnabled *>(compVtbl + kOff_CompVtbl_SetCompTickEnabled);
                if (!fnSetCompTick) continue;

                fnSetCompTick(comp, false);
                outSavedCompIdx[savedCount++] = compObjIdx;
            }
            *outSavedCompCount = savedCount;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
        }
    }

    static void SafeRestoreActorAndComponentTicks(
        void *actor,
        bool actorTickDisabled,
        const int32_t *savedCompIdx,
        uint8_t savedCompCount)
    {
        if (!actor || (!actorTickDisabled && savedCompCount == 0)) return;
        __try
        {
            const uint8_t *a = reinterpret_cast<const uint8_t *>(actor);
            if ((a[kOff_Actor_Flags5C] & 0x08u) != 0) return;

            uint8_t *actorVtbl = *reinterpret_cast<uint8_t **>(actor);
            if (!actorVtbl) return;
            auto fnGetWorld = *reinterpret_cast<FnActorGetWorld *>(actorVtbl + kOff_ActorVtbl_GetWorld);
            if (!fnGetWorld || !fnGetWorld(actor)) return;

            if (actorTickDisabled && Engine_SetActorTickEnabled)
            {
                Engine_SetActorTickEnabled(actor, true);
            }

            if (savedCompCount == 0 || !savedCompIdx) return;

            const uint8_t *elemsData = *reinterpret_cast<const uint8_t *const *>(a + kOff_Actor_OwnedCompsData);
            const int32_t maxElems = *reinterpret_cast<const int32_t *>(a + kOff_Actor_OwnedCompsMax);
            const int32_t numBits = *reinterpret_cast<const int32_t *>(a + kOff_Actor_OwnedCompsNumBits);
            if (!elemsData || numBits <= 0 || maxElems < numBits || numBits > 512) return;

            const uint32_t *secBits = *reinterpret_cast<const uint32_t *const *>(a + kOff_Actor_OwnedCompsSecondBits);
            const uint32_t *bitWords = secBits
                                           ? secBits
                                           : reinterpret_cast<const uint32_t *>(a + kOff_Actor_OwnedCompsInlineBits);
            if (!secBits && numBits > 128) return;

            uint8_t remaining = savedCompCount;
            for (int32_t bitIdx = 0; bitIdx < numBits && remaining > 0; ++bitIdx)
            {
                if ((bitWords[bitIdx >> 5] & (1u << (bitIdx & 31))) == 0) continue;

                void *comp = *reinterpret_cast<void *const *>(elemsData + static_cast<size_t>(bitIdx) * 16u);
                if (!comp) continue;

                int32_t compObjIdx = -1;
                if (!SafeReadI32(comp, kOff_UObj_InternalIndex, &compObjIdx)) continue;

                bool matched = false;
                for (uint8_t k = 0; k < savedCompCount; ++k)
                {
                    if (savedCompIdx[k] == compObjIdx)
                    {
                        matched = true;
                        break;
                    }
                }
                if (!matched) continue;
                --remaining;

                if (!IsUObjectAlive(comp, compObjIdx, 0)) continue;
                uint8_t *compVtbl = *reinterpret_cast<uint8_t **>(comp);
                if (!compVtbl) continue;
                auto fnSetCompTick = *reinterpret_cast<FnCompSetTickEnabled *>(compVtbl + kOff_CompVtbl_SetCompTickEnabled);
                if (fnSetCompTick)
                {
                    fnSetCompTick(comp, true);
                }
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
        }
    }

    static inline float EvalOffscreenSleepRadiusM(float x, float y, float *outDist2DM)
    {
        const float dxCm = x - g_CamX;
        const float dyCm = y - g_CamY;
        const float distCm = sqrtf(dxCm * dxCm + dyCm * dyCm);
        const float distM = distCm * 0.01f;
        if (outDist2DM) *outDist2DM = distM;

        float dot2D = 1.0f;
        if (distCm > 1.0f)
        {
            const float invDist = 1.0f / distCm;
            dot2D = (dxCm * invDist) * g_CamFwd2DX + (dyCm * invDist) * g_CamFwd2DY;
            if (dot2D > 1.0f) dot2D = 1.0f;
            else if (dot2D < -1.0f) dot2D = -1.0f;
        }

        const float fwdVisM = 44.0f + 46.0f * g_CamTiltSin;
        const float backVisM = 38.0f;
        const float midM = 0.5f * (fwdVisM + backVisM);
        const float halfSpanM = 0.5f * (fwdVisM - backVisM);

        float visRadiusM = g_BufferedHeightScale * (midM + halfSpanM * dot2D);
        if (visRadiusM < 36.0f) visRadiusM = 36.0f;
        return visRadiusM;
    }

    static inline bool IsImmediateCombatOrGameplayKind(ActorKind kind)
    {
        return (kind != ActorKind::Unknown &&
                kind != ActorKind::Structure &&
                kind != ActorKind::BuildSite &&
                kind != ActorKind::StaticWorldProp &&
                kind != ActorKind::VolatileWorldProp);
    }

    using FnBunchSerialize = void(__fastcall *)(void *ar, void *data, int64_t lenBytes);
    using FnBunchSerializeBits = void(__fastcall *)(void *ar, void *dst, int64_t lenBits);
    using FnBunchSerializeInt = void(__fastcall *)(void *ar, uint32_t *val, uint32_t maxVal);
    using FnBunchSerializeIntPacked = void(__fastcall *)(void *ar, uint32_t *val);

    static bool PeekSpawnBunchInner(void *inBunch, void *conn, uint32_t expectedNetGuid, uint32_t *outArchGuid, bool *outHasLoc, float *outX, float *outY, float *outZ)
    {
        *outArchGuid = 0;
        *outHasLoc = false;

        uint8_t *vtbl = *reinterpret_cast<uint8_t **>(inBunch);
        if (!vtbl) return false;

        auto fnSerBytes = *reinterpret_cast<FnBunchSerialize *>(vtbl + kOff_BunchVtbl_Serialize);
        auto fnSerBits = *reinterpret_cast<FnBunchSerializeBits *>(vtbl + kOff_BunchVtbl_SerializeBits);
        auto fnSerInt = *reinterpret_cast<FnBunchSerializeInt *>(vtbl + kOff_BunchVtbl_SerializeInt);
        auto fnSerPacked = *reinterpret_cast<FnBunchSerializeIntPacked *>(vtbl + kOff_BunchVtbl_SerializeIntPacked);
        if (!fnSerBytes || !fnSerBits || !fnSerInt || !fnSerPacked) return false;

        uint8_t *b = reinterpret_cast<uint8_t *>(inBunch);

        uint32_t netGuid = 0;
        fnSerPacked(inBunch, &netGuid);
        if ((b[kOff_Bunch_Flags28] & 0x80u) != 0) return false;
        if (netGuid != expectedNetGuid || netGuid < 2u || (netGuid & 1u) != 0u) return false;

        uint32_t archGuid = 0;
        fnSerPacked(inBunch, &archGuid);
        if ((b[kOff_Bunch_Flags28] & 0x80u) != 0 || archGuid == 1u) return false;
        *outArchGuid = archGuid;

        if (conn)
        {
            const uint32_t connNetVer = *reinterpret_cast<const uint32_t *>(reinterpret_cast<const uint8_t *>(conn) + kOff_Conn_EngineNetVer);
            if (connNetVer >= 5u)
            {
                uint32_t levelGuid = 0;
                fnSerPacked(inBunch, &levelGuid);
                if ((b[kOff_Bunch_Flags28] & 0x80u) != 0 || levelGuid == 1u) return true;
            }
        }

        uint8_t bSerLoc = 0;
        fnSerBits(inBunch, &bSerLoc, 1);
        if ((b[kOff_Bunch_Flags28] & 0x80u) != 0 || (bSerLoc & 1u) == 0u) return true;

        const uint32_t bunchNetVer = *reinterpret_cast<const uint32_t *>(b + kOff_Bunch_EngineNetVer);
        uint8_t bQuantized = 1;
        if (bunchNetVer >= 13u)
        {
            fnSerBits(inBunch, &bQuantized, 1);
            if ((b[kOff_Bunch_Flags28] & 0x80u) != 0) return true;
        }

        float x = 0.0f, y = 0.0f, z = 0.0f;
        if ((bQuantized & 1u) != 0u)
        {
            uint32_t bits = 0;
            fnSerInt(inBunch, &bits, 24u);
            if ((b[kOff_Bunch_Flags28] & 0x80u) != 0 || bits >= 24u) return true;

            const uint32_t bias = 1u << (bits + 1u);
            const uint32_t maxVal = 1u << (bits + 2u);
            uint32_t rx = 0, ry = 0, rz = 0;
            fnSerInt(inBunch, &rx, maxVal);
            fnSerInt(inBunch, &ry, maxVal);
            fnSerInt(inBunch, &rz, maxVal);
            if ((b[kOff_Bunch_Flags28] & 0x80u) != 0) return true;

            x = static_cast<float>(static_cast<int32_t>(rx) - static_cast<int32_t>(bias)) * 0.1f;
            y = static_cast<float>(static_cast<int32_t>(ry) - static_cast<int32_t>(bias)) * 0.1f;
            z = static_cast<float>(static_cast<int32_t>(rz) - static_cast<int32_t>(bias)) * 0.1f;
        }
        else
        {
            float xyz[3] = {};
            fnSerBytes(inBunch, xyz, 12);
            if ((b[kOff_Bunch_Flags28] & 0x80u) != 0) return true;
            x = xyz[0];
            y = xyz[1];
            z = xyz[2];
        }

        if (fabsf(x) < 1.0e7f && fabsf(y) < 1.0e7f && fabsf(z) < 1.0e7f)
        {
            *outX = x;
            *outY = y;
            *outZ = z;
            *outHasLoc = true;
        }
        return true;
    }

    static bool TryPeekSpawnBunch(void *inBunch, void *conn, uint32_t expectedNetGuid, uint32_t *outArchGuid, bool *outHasLoc, float *outX, float *outY, float *outZ)
    {
        *outArchGuid = 0;
        *outHasLoc = false;
        if (!inBunch) return false;

        int64_t savedPos = 0;
        uint8_t savedFlags28 = 0;
        bool savedOk = false;

        __try
        {
            uint8_t *b = reinterpret_cast<uint8_t *>(inBunch);
            savedPos = *reinterpret_cast<int64_t *>(b + kOff_Bunch_Pos);
            savedFlags28 = b[kOff_Bunch_Flags28];
            savedOk = true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }

        if (!savedOk) return false;

        bool result = false;
        __try
        {
            result = PeekSpawnBunchInner(inBunch, conn, expectedNetGuid, outArchGuid, outHasLoc, outX, outY, outZ);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            result = false;
            *outArchGuid = 0;
            *outHasLoc = false;
        }

        __try
        {
            uint8_t *b = reinterpret_cast<uint8_t *>(inBunch);
            *reinterpret_cast<int64_t *>(b + kOff_Bunch_Pos) = savedPos;
            b[kOff_Bunch_Flags28] = savedFlags28;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
        }

        return result;
    }

    static inline bool HasAnyRetained()
    {
        return (g_FarCount + g_NearCount) > 0;
    }

    static int32_t FindFarByGuid(uint32_t netGuid)
    {
        if (netGuid == 0) return -1;
        for (int32_t i = 0; i < g_FarCount; ++i)
        {
            if (g_FarGuids[i] == netGuid) return i;
        }
        return -1;
    }

    static int32_t FindNearByGuid(uint32_t netGuid)
    {
        if (netGuid == 0) return -1;
        for (int32_t i = 0; i < g_NearCount; ++i)
        {
            if (g_NearGuids[i] == netGuid) return i;
        }
        return -1;
    }

    static inline bool IsRetainedByGuid(uint32_t netGuid)
    {
        return (FindFarByGuid(netGuid) >= 0) || (FindNearByGuid(netGuid) >= 0);
    }

    static void RemoveFarAt(int32_t idx)
    {
        if (idx < 0 || idx >= g_FarCount) return;
        const int32_t last = g_FarCount - 1;
        if (idx != last)
        {
            g_FarGuids[idx] = g_FarGuids[last];
            g_FarEntries[idx] = g_FarEntries[last];
        }
        --g_FarCount;
    }

    static void RemoveNearAt(int32_t idx)
    {
        if (idx < 0 || idx >= g_NearCount) return;
        const int32_t last = g_NearCount - 1;
        if (idx != last)
        {
            g_NearGuids[idx] = g_NearGuids[last];
            g_NearEntries[idx] = g_NearEntries[last];
        }
        --g_NearCount;
    }

    static int32_t FindOldestFarIndex()
    {
        if (g_FarCount <= 0) return -1;
        int32_t oldestIdx = 0;
        double oldestSec = g_FarEntries[0].RetainStartSec;
        for (int32_t i = 1; i < g_FarCount; ++i)
        {
            if (g_FarEntries[i].RetainStartSec < oldestSec)
            {
                oldestSec = g_FarEntries[i].RetainStartSec;
                oldestIdx = i;
            }
        }
        return oldestIdx;
    }

    static int32_t FindOldestNearIndex()
    {
        if (g_NearCount <= 0) return -1;
        int32_t oldestIdx = 0;
        double oldestSec = g_NearEntries[0].RetainStartSec;
        for (int32_t i = 1; i < g_NearCount; ++i)
        {
            if (g_NearEntries[i].RetainStartSec < oldestSec)
            {
                oldestSec = g_NearEntries[i].RetainStartSec;
                oldestIdx = i;
            }
        }
        return oldestIdx;
    }

    static void WakeFarEntry(FarRetainedEntry &e)
    {
        const double t0 = NowMs();
        if (e.HiddenDisabled)
        {
            SafeSetActorHidden(e.Actor, false);
            e.HiddenDisabled = false;
        }
        if (e.CollisionDisabled)
        {
            SafeSetActorCollision(e.Actor, true);
            e.CollisionDisabled = false;
        }
        if (e.ActorTickDisabled || e.SavedTickCompCount > 0)
        {
            SafeRestoreActorAndComponentTicks(e.Actor, e.ActorTickDisabled, e.SavedTickCompIdx, e.SavedTickCompCount);
            e.ActorTickDisabled = false;
            e.SavedTickCompCount = 0;
        }
        e.TicksProcessed = false;

        const double wakeElapsedMs = NowMs() - t0;
        g_FrameCollisionToggleMs += wakeElapsedMs;
        if (IsRidingMovingVehicle() && wakeElapsedMs >= 0.05)
        {
            g_FrameNetSpawnMs += wakeElapsedMs;
        }
    }

    static void WakeNearEntryTicks(NearPinnedEntry &ne)
    {
        if (ne.ActorTickDisabled || ne.SavedTickCompCount > 0)
        {
            SafeRestoreActorAndComponentTicks(ne.Actor, ne.ActorTickDisabled, ne.SavedTickCompIdx, ne.SavedTickCompCount);
            ne.ActorTickDisabled = false;
            ne.SavedTickCompCount = 0;
        }
        ne.TicksProcessed = false;
    }

    static bool TryReclaimRetainedByGuid(uint32_t netGuid)
    {
        if (netGuid == 0) return false;
        bool reclaimedAlive = false;

        const int32_t farIdx = FindFarByGuid(netGuid);
        if (farIdx >= 0)
        {
            FarRetainedEntry e = g_FarEntries[farIdx];
            RemoveFarAt(farIdx);
            if (IsUObjectAlive(e.Actor, e.InternalIndex, e.SerialNumber))
            {
                WakeFarEntry(e);
                reclaimedAlive = true;
            }
        }

        const int32_t nearIdx = FindNearByGuid(netGuid);
        if (nearIdx >= 0)
        {
            NearPinnedEntry ne = g_NearEntries[nearIdx];
            RemoveNearAt(nearIdx);
            if (IsUObjectAlive(ne.Actor, ne.InternalIndex, ne.SerialNumber))
            {
                WakeNearEntryTicks(ne);
                reclaimedAlive = true;
            }
        }

        return reclaimedAlive;
    }

    static void DestroyAndRemoveFarAt(int32_t idx)
    {
        if (idx < 0 || idx >= g_FarCount) return;
        const FarRetainedEntry e = g_FarEntries[idx];
        RemoveFarAt(idx);

        if (IsUObjectAlive(e.Actor, e.InternalIndex, e.SerialNumber))
        {
            SafeDestroyActorFromRep(e.Actor);
        }
    }

    static void DestroyAndRemoveNearAt(int32_t idx)
    {
        if (idx < 0 || idx >= g_NearCount) return;
        const NearPinnedEntry e = g_NearEntries[idx];
        RemoveNearAt(idx);

        if (IsUObjectAlive(e.Actor, e.InternalIndex, e.SerialNumber))
        {
            SafeDestroyActorFromRep(e.Actor);
        }
    }

    static void RemoveOrDestroyRetainedOnExplicitClose(uint32_t closingGuid, bool destroyIfAlive)
    {
        const int32_t farIdx = FindFarByGuid(closingGuid);
        if (farIdx >= 0)
        {
            if (destroyIfAlive)
            {
                DestroyAndRemoveFarAt(farIdx);
            }
            else
            {
                RemoveFarAt(farIdx);
            }
        }

        const int32_t nearIdx = FindNearByGuid(closingGuid);
        if (nearIdx >= 0)
        {
            if (destroyIfAlive)
            {
                DestroyAndRemoveNearAt(nearIdx);
            }
            else
            {
                RemoveNearAt(nearIdx);
            }
        }
    }

    static bool InsertOrUpdateFarBuffer(
        uint32_t actorGuid,
        void *actor,
        int32_t internalIndex,
        int32_t serialNumber,
        void *driver,
        float ax,
        float ay,
        float verifyEnterCm,
        float verifyExitCm,
        bool fastVerify,
        bool hadCollision,
        bool hadVisible,
        double nowSec)
    {
        const int32_t maxFar = (g_MaxFarRetainedActors > kFarBufferStorageCap) ? kFarBufferStorageCap : g_MaxFarRetainedActors;
        if (maxFar <= 0 || kFarBufferHoldSec <= 0.0f)
        {
            return false;
        }

        const float pressure = ComputeContinuousPressure();
        double syncEvictBudgetMs = static_cast<double>(kCleanupBudgetIdleMs + (kCleanupBudgetMovingMs - kCleanupBudgetIdleMs) * pressure);
        if (syncEvictBudgetMs < 0.25) syncEvictBudgetMs = 0.25;

        if constexpr (kFarBufferMaxDistanceM > 0.0f)
        {
            if (g_HasCameraPos)
            {
                constexpr float maxDistCm = kFarBufferMaxDistanceM * 100.0f;
                if (Dist2DSq(ax, ay, g_CamX, g_CamY) > maxDistCm * maxDistCm)
                {
                    const double distRejectBudgetMs = static_cast<double>(kCleanupBudgetIdleMs + (kDistUnloadBudgetMovingMs - kCleanupBudgetIdleMs) * pressure);
                    if (g_FrameCleanupDestroyMs < distRejectBudgetMs)
                    {
                        return false;
                    }
                }
            }
        }

        const int32_t nearIdx = FindNearByGuid(actorGuid);
        if (nearIdx >= 0)
        {
            NearPinnedEntry ne = g_NearEntries[nearIdx];
            RemoveNearAt(nearIdx);
            if (IsUObjectAlive(ne.Actor, ne.InternalIndex, ne.SerialNumber))
            {
                WakeNearEntryTicks(ne);
            }
        }

        int32_t slot = FindFarByGuid(actorGuid);
        const bool isExistingSlot = (slot >= 0);
        if (!isExistingSlot)
        {
            while (g_FarCount >= maxFar)
            {
                if (g_FarCount < kFarBufferStorageCap && g_FrameCleanupDestroyMs >= syncEvictBudgetMs)
                {
                    break;
                }
                const int32_t oldestIdx = FindOldestFarIndex();
                if (oldestIdx < 0) return false;
                const double t0 = NowMs();
                DestroyAndRemoveFarAt(oldestIdx);
                g_FrameCleanupDestroyMs += (NowMs() - t0);
            }

            if (g_FarCount >= kFarBufferStorageCap)
            {
                return false;
            }
            slot = g_FarCount++;
        }

        g_FarGuids[slot] = actorGuid;
        FarRetainedEntry &e = g_FarEntries[slot];
        if (!isExistingSlot)
        {
            e.HadCollision = hadCollision;
            e.CollisionDisabled = false;
            e.HadVisible = hadVisible;
            e.HiddenDisabled = false;
            e.ActorTickDisabled = false;
            e.TicksProcessed = false;
            e.SavedTickCompCount = 0;
        }
        else
        {
            if (hadCollision) e.HadCollision = true;
            if (hadVisible) e.HadVisible = true;
        }

        e.NetGuid = actorGuid;
        e.Actor = actor;
        e.InternalIndex = internalIndex;
        e.SerialNumber = serialNumber;
        e.Driver = driver;
        e.PosX = ax;
        e.PosY = ay;
        e.VerifyEnterCm = verifyEnterCm;
        e.VerifyExitCm = verifyExitCm;
        e.FastVerify = fastVerify;
        e.RetainStartSec = nowSec;
        e.UnverifiedSinceSec = -1.0;

        const double collToggleBudgetMs = GetCollisionToggleBudgetMs();
        if (e.HadCollision && !e.CollisionDisabled && g_FrameCollisionToggleMs < collToggleBudgetMs * 0.85)
        {
            const double tc0 = NowMs();
            e.CollisionDisabled = SafeSetActorCollision(actor, false);
            g_FrameCollisionToggleMs += (NowMs() - tc0);
        }

        if constexpr (kFarBufferSleepMode)
        {
            if (!e.TicksProcessed && g_FrameCollisionToggleMs < collToggleBudgetMs)
            {
                const double tt0 = NowMs();
                SafeSleepActorAndComponentTicks(actor, &e.ActorTickDisabled, e.SavedTickCompIdx, &e.SavedTickCompCount);
                e.TicksProcessed = true;
                g_FrameCollisionToggleMs += (NowMs() - tt0);
            }

            if (e.HadVisible && !e.HiddenDisabled && g_HasCameraPos && g_FrameSleepHideCount < kMaxSleepHidePerFrame)
            {
                float dist2DM = 0.0f;
                const float visRadiusM = EvalOffscreenSleepRadiusM(ax, ay, &dist2DM);
                if (dist2DM > (visRadiusM + kSleepHideHysteresisM))
                {
                    if (SafeSetActorHidden(actor, true))
                    {
                        e.HiddenDisabled = true;
                        ++g_FrameSleepHideCount;
                    }
                }
            }
        }

        return true;
    }

    static void TickRetainedCacheCleanup(void *netDriver)
    {
        if (!HasAnyRetained()) return;

        const bool hasPlayer = g_HasPlayerPos;
        const float playerX = g_PlayerX;
        const float playerY = g_PlayerY;

        const double nowSec = NowSec();
        const float pressure = ComputeContinuousPressure();
        const int32_t maxFar = (g_MaxFarRetainedActors > kFarBufferStorageCap) ? kFarBufferStorageCap : g_MaxFarRetainedActors;

        for (int32_t i = g_FarCount - 1; i >= 0; --i)
        {
            const FarRetainedEntry &e = g_FarEntries[i];
            if (e.Driver != netDriver || !IsUObjectAlive(e.Actor, e.InternalIndex, e.SerialNumber))
            {
                RemoveFarAt(i);
            }
        }
        for (int32_t i = g_NearCount - 1; i >= 0; --i)
        {
            const NearPinnedEntry &e = g_NearEntries[i];
            if (e.Driver != netDriver || !IsUObjectAlive(e.Actor, e.InternalIndex, e.SerialNumber))
            {
                RemoveNearAt(i);
            }
        }

        if (!HasAnyRetained()) return;

        if constexpr (kFarBufferMaxDistanceM > 0.0f)
        {
            if (g_FarCount > 0 && g_HasCameraPos)
            {
                constexpr float maxFarDistCm = kFarBufferMaxDistanceM * 100.0f;
                constexpr float maxFarDistSq = maxFarDistCm * maxFarDistCm;
                double distUnloadBudgetMs = static_cast<double>(kCleanupBudgetIdleMs + (kDistUnloadBudgetMovingMs - kCleanupBudgetIdleMs) * pressure);
                if (distUnloadBudgetMs < 0.35) distUnloadBudgetMs = 0.35;
                const double distUnloadStartMs = NowMs();
                int distDestroyed = 0;

                int32_t i = 0;
                while (i < g_FarCount)
                {
                    const FarRetainedEntry &e = g_FarEntries[i];
                    if (Dist2DSq(e.PosX, e.PosY, g_CamX, g_CamY) > maxFarDistSq)
                    {
                        DestroyAndRemoveFarAt(i);
                        ++distDestroyed;
                        if (distDestroyed >= 1 && (g_FrameCleanupDestroyMs + (NowMs() - distUnloadStartMs)) >= distUnloadBudgetMs)
                        {
                            break;
                        }
                        continue;
                    }
                    ++i;
                }
                g_FrameCleanupDestroyMs += (NowMs() - distUnloadStartMs);
                if (!HasAnyRetained()) return;
            }
        }

        const double collToggleBudgetMs = GetCollisionToggleBudgetMs();
        for (int32_t i = 0; i < g_FarCount; ++i)
        {
            FarRetainedEntry &e = g_FarEntries[i];

            if (e.HadCollision && !e.CollisionDisabled && g_FrameCollisionToggleMs < collToggleBudgetMs * 0.70)
            {
                const double tc0 = NowMs();
                e.CollisionDisabled = SafeSetActorCollision(e.Actor, false);
                g_FrameCollisionToggleMs += (NowMs() - tc0);
            }

            if constexpr (kFarBufferSleepMode)
            {
                if (!e.TicksProcessed && g_FrameCollisionToggleMs < collToggleBudgetMs * 0.90)
                {
                    const double tt0 = NowMs();
                    SafeSleepActorAndComponentTicks(e.Actor, &e.ActorTickDisabled, e.SavedTickCompIdx, &e.SavedTickCompCount);
                    e.TicksProcessed = true;
                    g_FrameCollisionToggleMs += (NowMs() - tt0);
                }

                if (g_HasCameraPos)
                {
                    float dist2DM = 0.0f;
                    const float visRadiusM = EvalOffscreenSleepRadiusM(e.PosX, e.PosY, &dist2DM);

                    if (e.HiddenDisabled && dist2DM <= visRadiusM)
                    {
                        if (g_FramePreWakeCount < kMaxPreWakePerFrame)
                        {
                            SafeSetActorHidden(e.Actor, false);
                            e.HiddenDisabled = false;
                            ++g_FramePreWakeCount;
                        }
                    }
                    else if (!e.HiddenDisabled && e.HadVisible && dist2DM > (visRadiusM + kSleepHideHysteresisM))
                    {
                        if (g_FrameSleepHideCount < kMaxSleepHidePerFrame)
                        {
                            if (SafeSetActorHidden(e.Actor, true))
                            {
                                e.HiddenDisabled = true;
                                ++g_FrameSleepHideCount;
                            }
                        }
                    }
                }
            }
        }

        if constexpr (kFarBufferSleepMode)
        {
            for (int32_t ni = 0; ni < g_NearCount; ++ni)
            {
                NearPinnedEntry &ne = g_NearEntries[ni];
                if (!ne.TicksProcessed && g_FrameCollisionToggleMs < collToggleBudgetMs)
                {
                    const double tt0 = NowMs();
                    SafeSleepActorAndComponentTicks(ne.Actor, &ne.ActorTickDisabled, ne.SavedTickCompIdx, &ne.SavedTickCompCount);
                    ne.TicksProcessed = true;
                    g_FrameCollisionToggleMs += (NowMs() - tt0);
                }
            }
        }

        double maxCleanupMs = static_cast<double>(kCleanupBudgetIdleMs + (kCleanupBudgetMovingMs - kCleanupBudgetIdleMs) * pressure);
        if (g_FarCount > maxFar && GetEffectiveMoveSpeed2DMps() < 2.0f && maxCleanupMs < static_cast<double>(kCleanupBudgetIdleMs))
        {
            maxCleanupMs = static_cast<double>(kCleanupBudgetIdleMs);
        }
        if (maxCleanupMs < 0.15) maxCleanupMs = 0.15;

        const double cleanupStartMs = NowMs();
        int destroyedThisFrame = 0;

        while (g_FarCount > maxFar)
        {
            if (destroyedThisFrame >= 1 && (NowMs() - cleanupStartMs) >= maxCleanupMs)
            {
                break;
            }
            const int32_t oldestIdx = FindOldestFarIndex();
            if (oldestIdx < 0) break;
            DestroyAndRemoveFarAt(oldestIdx);
            ++destroyedThisFrame;
        }

        constexpr double farHoldSec = static_cast<double>(kFarBufferHoldSec);
        int32_t i = 0;
        while (i < g_FarCount)
        {
            FarRetainedEntry &e = g_FarEntries[i];
            bool shouldDestroy = ((nowSec - e.RetainStartSec) >= farHoldSec);

            if (!shouldDestroy && g_HasCameraPos)
            {
                const float camDistSq = Dist2DSq(e.PosX, e.PosY, g_CamX, g_CamY);
                const float verifyEnterSq = e.VerifyEnterCm * e.VerifyEnterCm;
                const float verifyExitSq = e.VerifyExitCm * e.VerifyExitCm;
                const double verifyTimeoutSec = e.FastVerify ? kFarVerifyVolatileSec : kFarVerifyStructureSec;

                if (camDistSq <= verifyEnterSq)
                {
                    if (e.UnverifiedSinceSec < 0.0)
                    {
                        e.UnverifiedSinceSec = nowSec;
                    }
                    else if ((nowSec - e.UnverifiedSinceSec) >= verifyTimeoutSec)
                    {
                        shouldDestroy = true;
                    }
                }
                else if (camDistSq >= verifyExitSq)
                {
                    e.UnverifiedSinceSec = -1.0;
                }
            }

            if (shouldDestroy)
            {
                if (destroyedThisFrame >= 1 && (NowMs() - cleanupStartMs) >= maxCleanupMs)
                {
                    break;
                }
                DestroyAndRemoveFarAt(i);
                ++destroyedThisFrame;
                continue;
            }
            ++i;
        }

        int32_t ni = 0;
        while (ni < g_NearCount)
        {
            NearPinnedEntry &ne = g_NearEntries[ni];

            bool unpinned = ne.PendingUnpinDestroy;
            if (!unpinned)
            {
                if (!hasPlayer || g_PlayerSpeed2DMps >= 22.0f)
                {
                    if ((nowSec - ne.RetainStartSec) > 2.5)
                    {
                        unpinned = true;
                    }
                }
                else
                {
                    const float unpinSq = ne.UnpinRadiusCm * ne.UnpinRadiusCm;
                    if (Dist2DSq(ne.PosX, ne.PosY, playerX, playerY) > unpinSq)
                    {
                        unpinned = true;
                    }
                }
            }

            if (unpinned && !ne.PendingUnpinDestroy && !ne.IsVehicle)
            {
                NearPinnedEntry copy = ne;
                RemoveNearAt(ni);
                WakeNearEntryTicks(copy);
                if (!InsertOrUpdateFarBuffer(
                        copy.NetGuid,
                        copy.Actor,
                        copy.InternalIndex,
                        copy.SerialNumber,
                        copy.Driver,
                        copy.PosX,
                        copy.PosY,
                        copy.VerifyEnterCm,
                        copy.VerifyExitCm,
                        copy.FastVerify,
                        copy.HadCollision,
                        copy.HadVisible,
                        nowSec))
                {
                    if (IsUObjectAlive(copy.Actor, copy.InternalIndex, copy.SerialNumber))
                    {
                        SafeDestroyActorFromRep(copy.Actor);
                        ++destroyedThisFrame;
                    }
                }
                continue;
            }

            bool shouldDestroy = unpinned || ((nowSec - ne.RetainStartSec) >= kRetainPlayerMaxSec);
            if (!shouldDestroy && g_HasCameraPos)
            {
                const float camDistSq = Dist2DSq(ne.PosX, ne.PosY, g_CamX, g_CamY);
                const float verifyEnterSq = ne.VerifyEnterCm * ne.VerifyEnterCm;
                const float verifyExitSq = ne.VerifyExitCm * ne.VerifyExitCm;
                const double verifyTimeoutSec = ne.FastVerify ? kNearVerifyVolatileSec : kNearVerifyStructureSec;

                if (camDistSq <= verifyEnterSq)
                {
                    if (ne.UnverifiedSinceSec < 0.0)
                    {
                        ne.UnverifiedSinceSec = nowSec;
                    }
                    else if ((nowSec - ne.UnverifiedSinceSec) >= verifyTimeoutSec)
                    {
                        shouldDestroy = true;
                    }
                }
                else if (camDistSq >= verifyExitSq)
                {
                    ne.UnverifiedSinceSec = -1.0;
                }
            }

            if (shouldDestroy)
            {
                if (destroyedThisFrame >= 1 && (NowMs() - cleanupStartMs) >= maxCleanupMs)
                {
                    ne.PendingUnpinDestroy = true;
                    ++ni;
                    continue;
                }
                DestroyAndRemoveNearAt(ni);
                ++destroyedThisFrame;
                continue;
            }
            ++ni;
        }

        g_FrameCleanupDestroyMs += (NowMs() - cleanupStartMs);
    }

    static bool KeepProcessingMapContains(const void *conn, uint32_t actorNetGuid)
    {
        __try
        {
            if (!conn) return true;
            const uint8_t *c = reinterpret_cast<const uint8_t *>(conn);

            const int32_t allocNum = *reinterpret_cast<const int32_t *>(c + kOff_Conn_KeepMapAllocNum);
            const int32_t numFree = *reinterpret_cast<const int32_t *>(c + kOff_Conn_KeepMapNumFree);
            if (allocNum <= numFree) return false;

            const int32_t hashSize = *reinterpret_cast<const int32_t *>(c + kOff_Conn_KeepMapHashSize);
            if (hashSize <= 0 || (hashSize & (hashSize - 1)) != 0) return true;

            const int32_t *secondaryHash = *reinterpret_cast<const int32_t *const *>(c + kOff_Conn_KeepMapSecondaryHash);
            const int32_t *hashTable = secondaryHash
                                           ? secondaryHash
                                           : reinterpret_cast<const int32_t *>(c + kOff_Conn_KeepMapInlineHash);

            const uint32_t bucket = actorNetGuid & static_cast<uint32_t>(hashSize - 1);
            int32_t idx = hashTable[bucket];
            if (idx < 0) return false;

            const uint8_t *elementsData = *reinterpret_cast<const uint8_t *const *>(c + kOff_Conn_KeepMapData);
            if (!elementsData) return true;

            for (int step = 0; step < 64 && idx >= 0 && idx < allocNum; ++step)
            {
                const uint8_t *elem = elementsData + (static_cast<size_t>(idx) << 5);
                const uint32_t key = *reinterpret_cast<const uint32_t *>(elem);
                if (key == actorNetGuid)
                {
                    return true;
                }
                idx = *reinterpret_cast<const int32_t *>(elem + 0x18);
            }
            return (idx >= 0);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return true;
        }
    }

    static bool CallOrigShouldQueue(void *netDriver, uint32_t actorNetGuid)
    {
        void *vtbl = nullptr;
        if (SafeReadPtr(netDriver, 0, &vtbl) && vtbl)
        {
            for (int i = 0; i < g_PatchedVtableCount; ++i)
            {
                if (g_PatchedVtables[i].vtableBase == vtbl && g_PatchedVtables[i].origFn)
                {
                    return g_PatchedVtables[i].origFn(netDriver, actorNetGuid);
                }
            }
        }
        return false;
    }

    static bool __fastcall Hook_ShouldQueueBunchesForActorGUID(void *netDriver, uint32_t actorNetGuid)
    {
        const bool onGameThread = (g_GameThreadId == 0 || GetCurrentThreadId() == g_GameThreadId);
        if (onGameThread &&
            !g_ShuttingDown.load(std::memory_order_acquire) &&
            HasAnyRetained() &&
            TryReclaimRetainedByGuid(actorNetGuid))
        {
            g_ReclaimedRetainedInDispatch = true;
            if (g_ForceQueueLatchMode != 0)
            {
                g_ForceQueueLatchMode = 0;
                if (CallOrigShouldQueue(netDriver, actorNetGuid)) return true;
                g_BypassedDeferInDispatch = true;
                return false;
            }
            return CallOrigShouldQueue(netDriver, actorNetGuid);
        }

        if (g_ForceQueueLatchMode != 0)
        {
            const uint8_t latchMode = g_ForceQueueLatchMode;
            g_ForceQueueLatchMode = 0;

            if ((actorNetGuid & 1u) != 0u)
            {
                if (CallOrigShouldQueue(netDriver, actorNetGuid)) return true;
                g_BypassedDeferInDispatch = true;
                return false;
            }

            uint32_t archGuid = 0;
            bool hasLoc = false;
            float sx = 0.0f, sy = 0.0f, sz = 0.0f;

            if (TryPeekSpawnBunch(g_LatchBunch, g_LatchConn, actorNetGuid, &archGuid, &hasLoc, &sx, &sy, &sz))
            {
                const ActorKind kind = LookupArchetypeKind(g_LatchDriver ? g_LatchDriver : netDriver, archGuid);
                const bool isCombatUnit = IsImmediateCombatOrGameplayKind(kind);
                const bool blockInstant50m = IsRidingMovingVehicle();

                if (isCombatUnit && !(blockInstant50m && latchMode == 2u))
                {
                    if (CallOrigShouldQueue(netDriver, actorNetGuid))
                    {
                        if (hasLoc) CacheQueuedPos(actorNetGuid, sx, sy, true);
                        return true;
                    }
                    g_BypassedDeferInDispatch = true;
                    g_InstantNearBypassed = true;
                    return false;
                }

                if (isCombatUnit)
                {
                    if (hasLoc) CacheQueuedPos(actorNetGuid, sx, sy, true);
                    return true;
                }

                const uint8_t ring = hasLoc ? ComputeDistanceRing(sx, sy) : 3u;

                const bool allowImmediate =
                    (ring == 0u) ||
                    (latchMode == 1u && (ring == 1u || (ring == 2u && g_PrevFrameRing1Deferred == 0 && g_FrameRing1Deferred == 0)));

                if (allowImmediate)
                {
                    if (CallOrigShouldQueue(netDriver, actorNetGuid))
                    {
                        if (hasLoc)
                        {
                            CacheQueuedPos(actorNetGuid, sx, sy, false);
                            if (ring == 1u) ++g_PrevFrameRing1Deferred;
                            else if (ring == 2u) ++g_PrevFrameRing2Deferred;
                        }
                        return true;
                    }
                    g_BypassedDeferInDispatch = true;
                    g_InstantNearBypassed = true;
                    return false;
                }

                if (hasLoc)
                {
                    CacheQueuedPos(actorNetGuid, sx, sy, false);
                    if (ring == 1u) ++g_PrevFrameRing1Deferred;
                    else if (ring == 2u) ++g_PrevFrameRing2Deferred;
                }
            }

            return true;
        }

        return CallOrigShouldQueue(netDriver, actorNetGuid);
    }

    static bool EnsureDriverVtableHooked(void *netDriver)
    {
        if (!netDriver || g_ShuttingDown.load(std::memory_order_acquire)) return false;

        void *vtblPtr = nullptr;
        if (!SafeReadPtr(netDriver, 0, &vtblPtr) || !vtblPtr) return false;

        for (int i = 0; i < g_PatchedVtableCount; ++i)
        {
            if (g_PatchedVtables[i].vtableBase == vtblPtr) return true;
        }

        if (g_PatchedVtableCount >= kMaxPatchedVtables) return false;

        void **slotAddr = reinterpret_cast<void **>(
            reinterpret_cast<uint8_t *>(vtblPtr) + kOff_DriverVtbl_ShouldQueue);

        void *origPtr = nullptr;
        if (!SafeReadPtr(slotAddr, 0, &origPtr) || !origPtr) return false;

        if (origPtr == reinterpret_cast<void *>(&Hook_ShouldQueueBunchesForActorGUID))
        {
            return true;
        }

        DWORD oldProt = 0;
        if (!VirtualProtect(slotAddr, sizeof(void *), PAGE_READWRITE, &oldProt))
        {
            return false;
        }

        g_PatchedVtables[g_PatchedVtableCount].slotAddr = slotAddr;
        g_PatchedVtables[g_PatchedVtableCount].vtableBase = vtblPtr;
        g_PatchedVtables[g_PatchedVtableCount].origFn = reinterpret_cast<FnShouldQueueBunches>(origPtr);
        ++g_PatchedVtableCount;
        MemoryBarrier();

        *slotAddr = reinterpret_cast<void *>(&Hook_ShouldQueueBunchesForActorGUID);

        DWORD dummy = 0;
        VirtualProtect(slotAddr, sizeof(void *), oldProt, &dummy);
        return true;
    }

    static void ResetFrameBudgetsNow(double now)
    {
        g_LastFrameTotalNetMs = g_FrameNetSpawnMs + g_FrameModRebuildMs + g_FrameCleanupDestroyMs + g_FrameCollisionToggleMs;
        g_LastFrameResetMs = now;
        g_PrevFrameHadBacklog = (g_FrameQueueDeferredCount > 0);
        g_PrevFrameHadMapBacklog = (g_FrameMapDeferredCount > 0);
        g_PrevFrameRing1Deferred = g_FrameRing1Deferred;
        g_PrevFrameRing2Deferred = g_FrameRing2Deferred;

        g_FrameNetSpawnMs = 0.0;
        g_FrameNetSpawnCount = 0;
        g_FrameMapSpawnCount = 0;
        g_FrameQueueDeferredCount = 0;
        g_FrameMapDeferredCount = 0;
        g_FrameRing1Deferred = 0;
        g_FrameRing2Deferred = 0;
        g_FrameCleanupDestroyMs = 0.0;
        g_FrameCollisionToggleMs = 0.0;
        g_FrameSleepHideCount = 0;
        g_FramePreWakeCount = 0;

        g_FrameModRebuildMs = 0.0;
        g_FrameModRebuildCount = 0;
    }

    static void ResetLandscapeTileCache();

    static void ResetFrameBudgetsIfNeeded(void *netDriver)
    {
        const double now = NowMs();
        if (netDriver != g_LastDriverPtr)
        {
            g_LastDriverPtr = netDriver;
            g_NearCount = 0;
            g_FarCount = 0;
            memset(g_ClassKindCache, 0, sizeof(g_ClassKindCache));
            memset(g_QueuedPosCache, 0, sizeof(g_QueuedPosCache));
            g_ClassActor = nullptr;
            g_ClassPawn = nullptr;
            g_ClassStructure = nullptr;
            g_ClassBuildSite = nullptr;
            g_ClassBuildGhost = nullptr;
            g_ClassSimCharacter = nullptr;
            g_ClassSimVehicle = nullptr;
            g_ClassAirVehicle = nullptr;
            g_ClassPlayerImposter = nullptr;
            g_LocalActiveVehicle = nullptr;
            g_LocalInVehicle = false;
            g_LocalInAircraft = false;
            g_CachedLocalPlayer = nullptr;
            g_CachedLocalPlayerIdx = -1;
            g_CachedLocalPlayerSerial = 0;
            g_ClassLocalPlayer = nullptr;
            ResetLandscapeTileCache();
            g_RawHeightScale = 1.0f;
            g_BufferedHeightScale = 1.0f;
            g_DownscalePeakScale = 1.0f;
            g_DownscaleHoldUntilSec = -100.0;
            g_LastFrustumUpdateSec = 0.0;
            g_FrameQueueDeferredCount = 0;
            g_FrameMapDeferredCount = 0;
            g_FrameRing1Deferred = 0;
            g_FrameRing2Deferred = 0;
            ResetFrameBudgetsNow(now);
            g_TickDispatchStartMs = now;
            return;
        }

        if ((now - g_LastFrameResetMs) < 0.4)
        {
            return;
        }

        ResetFrameBudgetsNow(now);
        g_TickDispatchStartMs = now;
    }

    static void __fastcall Hook_TickDispatch(void *netDriver, float deltaTime)
    {
        if (g_GameThreadId == 0)
        {
            g_GameThreadId = GetCurrentThreadId();
        }
        if (!g_ShuttingDown.load(std::memory_order_acquire) && GetCurrentThreadId() == g_GameThreadId)
        {
            ResetFrameBudgetsIfNeeded(netDriver);
            UpdateDynamicFrustumAndPlayer(netDriver);
            TickRetainedCacheCleanup(netDriver);
            EnsureDriverVtableHooked(netDriver);
        }
        Orig_TickDispatch(netDriver, deltaTime);
    }

    static void __fastcall Hook_ReceivedBunch(void *actorChannel, void *inBunch)
    {
        const bool onGameThread = (g_GameThreadId == 0 || GetCurrentThreadId() == g_GameThreadId);
        if (g_ShuttingDown.load(std::memory_order_acquire) || !onGameThread)
        {
            Orig_ReceivedBunch(actorChannel, inBunch);
            return;
        }

        void *actorBefore = nullptr;
        int32_t queuedBefore = 0;
        uint8_t bunchFlags = 0;
        uint8_t bunchCloseReason = 0;
        if (!SafeReadPtr(actorChannel, kOff_Chan_Actor, &actorBefore) ||
            !SafeReadI32(actorChannel, kOff_Chan_QueuedNum, &queuedBefore) ||
            !SafeReadU8(inBunch, kOff_Bunch_Flags, &bunchFlags) ||
            !SafeReadU8(inBunch, kOff_Bunch_CloseReason, &bunchCloseReason))
        {
            Orig_ReceivedBunch(actorChannel, inBunch);
            return;
        }

        const bool isNonDormantClose = ((bunchFlags & 2u) != 0) && (bunchCloseReason != kCloseReason_Dormancy);
        const bool isNewActorOpen = (actorBefore == nullptr) && ((bunchFlags & 1u) != 0) && !isNonDormantClose && (queuedBefore == 0);
        if (!isNewActorOpen)
        {
            Orig_ReceivedBunch(actorChannel, inBunch);
            return;
        }

        void *conn = nullptr;
        void *driver = nullptr;
        if (SafeReadPtr(actorChannel, kOff_Chan_Connection, &conn) && conn)
        {
            SafeReadPtr(conn, kOff_Conn_Driver, &driver);
        }

        const double budgetMs = GetActorSpawnBudgetMs();
        const double dispatchBudgetMs = g_PrevFrameHadBacklog ? (budgetMs * 0.40) : budgetMs;

        uint8_t latchMode = 0;
        if (g_FrameNetSpawnCount >= 1 && EnsureDriverVtableHooked(driver))
        {
            if (g_FrameNetSpawnMs >= dispatchBudgetMs)
            {
                latchMode = 2u;
            }
            else if (g_FrameNetSpawnMs >= dispatchBudgetMs * 0.35 || g_PrevFrameRing1Deferred > 0)
            {
                latchMode = 1u;
            }
        }

        g_ReclaimedRetainedInDispatch = false;

        if (latchMode != 0u)
        {
            g_BypassedDeferInDispatch = false;
            g_InstantNearBypassed = false;
            g_LatchBunch = inBunch;
            g_LatchConn = conn;
            g_LatchDriver = driver;
            g_ForceQueueLatchMode = latchMode;
            const double t0 = NowMs();
            Orig_ReceivedBunch(actorChannel, inBunch);
            const double elapsedMs = NowMs() - t0;
            g_ForceQueueLatchMode = 0;
            g_LatchBunch = nullptr;
            g_LatchConn = nullptr;
            g_LatchDriver = nullptr;

            if (g_ReclaimedRetainedInDispatch)
            {
                g_ReclaimedRetainedInDispatch = false;
                return;
            }
            if (!g_BypassedDeferInDispatch)
            {
                ++g_FrameQueueDeferredCount;
            }
            else if (g_InstantNearBypassed)
            {
                g_FrameNetSpawnMs += elapsedMs;
                ++g_FrameNetSpawnCount;
            }
            return;
        }

        const double t0 = NowMs();
        Orig_ReceivedBunch(actorChannel, inBunch);
        const double elapsedMs = NowMs() - t0;

        if (g_ReclaimedRetainedInDispatch)
        {
            g_ReclaimedRetainedInDispatch = false;
            return;
        }

        if (HasAnyRetained())
        {
            uint32_t guidAfter = 0;
            if (SafeReadU32(actorChannel, kOff_Chan_ActorNetGuid, &guidAfter) &&
                TryReclaimRetainedByGuid(guidAfter))
            {
                return;
            }
        }

        void *actorAfter = nullptr;
        SafeReadPtr(actorChannel, kOff_Chan_Actor, &actorAfter);
        if (actorAfter != nullptr || elapsedMs >= 0.15)
        {
            g_FrameNetSpawnMs += elapsedMs;
            ++g_FrameNetSpawnCount;
        }
    }

    static bool __fastcall Hook_ProcessQueuedBunches(void *actorChannel)
    {
        if (g_ShuttingDown.load(std::memory_order_acquire) ||
            (g_GameThreadId != 0 && GetCurrentThreadId() != g_GameThreadId))
        {
            return Orig_ProcessQueuedBunches(actorChannel);
        }

        int32_t queuedBefore = 0;
        if (!SafeReadI32(actorChannel, kOff_Chan_QueuedNum, &queuedBefore) || queuedBefore <= 0)
        {
            return Orig_ProcessQueuedBunches(actorChannel);
        }

        uint32_t guid = 0;
        SafeReadU32(actorChannel, kOff_Chan_ActorNetGuid, &guid);

        if (HasAnyRetained() && guid != 0 && IsRetainedByGuid(guid))
        {
            TryReclaimRetainedByGuid(guid);
            EraseQueuedPos(guid);
            return Orig_ProcessQueuedBunches(actorChannel);
        }

        float qx = 0.0f, qy = 0.0f;
        bool highPriority = false;
        const bool hasQueuedPos = (guid != 0) && LookupQueuedPos(guid, &qx, &qy, &highPriority);
        const uint8_t ring = hasQueuedPos ? ComputeDistanceRing(qx, qy) : 3u;
        const double budgetMs = GetActorSpawnBudgetMs();
        const bool blockInstant50m = IsRidingMovingVehicle();

        if (!blockInstant50m && (highPriority || (hasQueuedPos && ring == 0u)))
        {
            EraseQueuedPos(guid);
            const double t0 = NowMs();
            const bool res = Orig_ProcessQueuedBunches(actorChannel);
            g_FrameNetSpawnMs += (NowMs() - t0);
            ++g_FrameNetSpawnCount;
            return res;
        }

        if (blockInstant50m && highPriority)
        {
            if (g_FrameNetSpawnCount >= 1 && g_FrameNetSpawnMs >= budgetMs)
            {
                ++g_FrameQueueDeferredCount;
                return false;
            }
            const double t0 = NowMs();
            const bool res = Orig_ProcessQueuedBunches(actorChannel);
            const double elapsedMs = NowMs() - t0;
            int32_t queuedAfter = queuedBefore;
            SafeReadI32(actorChannel, kOff_Chan_QueuedNum, &queuedAfter);
            if (queuedAfter < queuedBefore)
            {
                if (queuedAfter == 0 && guid != 0) EraseQueuedPos(guid);
                g_FrameNetSpawnMs += elapsedMs;
                ++g_FrameNetSpawnCount;
            }
            return res;
        }

        int32_t chIndex = 0;
        SafeReadI32(actorChannel, kOff_Chan_ChIndex, &chIndex);
        const bool isKeepMapChannel = (chIndex < 0);

        const bool isUrgent = (queuedBefore >= 16);

        const uint8_t activeTopRing =
            (g_PrevFrameRing1Deferred > 0 || g_FrameRing1Deferred > 0)
                ? 1u
                : ((g_PrevFrameRing2Deferred > 0 || g_FrameRing2Deferred > 0) ? 2u : 3u);

        bool shouldDefer = false;
        if (!isUrgent)
        {
            if (ring > activeTopRing)
            {
                shouldDefer = true;
            }
            else if (isKeepMapChannel)
            {
                const bool withinTotalBudget = (g_FrameNetSpawnMs < budgetMs);
                const bool needGuaranteedProgress = (g_FrameMapSpawnCount < 1);
                if (!withinTotalBudget && !needGuaranteedProgress)
                {
                    shouldDefer = true;
                }
            }
            else
            {
                const bool overTotal = (g_FrameNetSpawnMs >= budgetMs);
                const bool overOpen = g_PrevFrameHadMapBacklog && (g_FrameNetSpawnMs >= budgetMs * 0.60);
                if (g_FrameNetSpawnCount >= 1 && (overTotal || overOpen))
                {
                    shouldDefer = true;
                }
            }
        }

        if (shouldDefer)
        {
            ++g_FrameQueueDeferredCount;
            if (isKeepMapChannel)
            {
                ++g_FrameMapDeferredCount;
            }
            if (ring == 1u) ++g_FrameRing1Deferred;
            else if (ring == 2u) ++g_FrameRing2Deferred;
            return false;
        }

        const double t0 = NowMs();
        const bool res = Orig_ProcessQueuedBunches(actorChannel);
        const double elapsedMs = NowMs() - t0;

        int32_t queuedAfter = queuedBefore;
        SafeReadI32(actorChannel, kOff_Chan_QueuedNum, &queuedAfter);
        if (queuedAfter < queuedBefore)
        {
            if (queuedAfter == 0)
            {
                if (guid != 0) EraseQueuedPos(guid);
                if (ring == 1u && g_PrevFrameRing1Deferred > 0) --g_PrevFrameRing1Deferred;
                else if (ring == 2u && g_PrevFrameRing2Deferred > 0) --g_PrevFrameRing2Deferred;
            }
            g_FrameNetSpawnMs += elapsedMs;
            ++g_FrameNetSpawnCount;
            if (isKeepMapChannel)
            {
                ++g_FrameMapSpawnCount;
            }
        }

        return res;
    }

    static bool TryRetainActorOnRelevancyClose(void *actorChannel, void *actor, void *driver, uint32_t actorGuid)
    {
        if (!Engine_ActorDestroy || !g_GUObjectChunksPtr || !g_GUObjectNumElementsPtr || !g_FNamePoolBase)
        {
            return false;
        }
        if (!actor || actorGuid == 0)
        {
            return false;
        }

        uint8_t f58 = 0, f5c = 0;
        if (!SafeReadU8(actor, kOff_Actor_Flags58, &f58) || !SafeReadU8(actor, kOff_Actor_Flags5C, &f5c))
        {
            return false;
        }
        if ((f58 & 0x52u) != 0 || (f5c & 0x08u) != 0)
        {
            return false;
        }

        const ActorKind kind = ClassifyObjectOrArchetype(actor);
        if (kind != ActorKind::Structure &&
            kind != ActorKind::BuildSite &&
            kind != ActorKind::StaticWorldProp &&
            kind != ActorKind::GroundVehicle)
        {
            return false;
        }
        if (kind == ActorKind::GroundVehicle && !IsParkedGroundVehicle(actor))
        {
            return false;
        }

        int32_t internalIndex = -1;
        if (!SafeReadI32(actor, kOff_UObj_InternalIndex, &internalIndex)) return false;
        FUObjectItem item = {};
        if (!SafeReadUObjectItem(internalIndex, &item) || item.Object != actor ||
            (item.Flags & kUObjFlag_UnreachableOrPendingKill) != 0)
        {
            return false;
        }

        float ax = 0.0f, ay = 0.0f, az = 0.0f;
        if (!SafeReadActorWorldPos(actor, &ax, &ay, &az)) return false;

        float closeCamDistCm = 0.0f;
        if (g_HasCameraPos)
        {
            closeCamDistCm = sqrtf(Dist2DSq(ax, ay, g_CamX, g_CamY));
        }

        float verifyEnterCm = 4200.0f, verifyExitCm = 5000.0f, pinRadiusCm = 6000.0f, unpinRadiusCm = 7500.0f;
        if (!ReadActorVerifyRadii(actor, kCharPinRadiusM, closeCamDistCm, &verifyEnterCm, &verifyExitCm, &pinRadiusCm, &unpinRadiusCm))
        {
            return false;
        }

        const bool hasPlayer = g_HasPlayerPos;
        const bool nearPlayer =
            hasPlayer &&
            (pinRadiusCm > 0.0f) &&
            (g_PlayerSpeed2DMps < 22.0f) &&
            (Dist2DSq(ax, ay, g_PlayerX, g_PlayerY) <= pinRadiusCm * pinRadiusCm);

        const bool hadCollision = ((f5c & 0x04u) != 0);
        const bool hadVisible = ((f58 & 0x01u) == 0);
        const bool fastVerify = (kind != ActorKind::Structure);
        const double nowSec = NowSec();

        if (nearPlayer)
        {
            const int32_t farIdx = FindFarByGuid(actorGuid);
            if (farIdx >= 0)
            {
                FarRetainedEntry fe = g_FarEntries[farIdx];
                RemoveFarAt(farIdx);
                WakeFarEntry(fe);
            }

            int32_t nearSlot = FindNearByGuid(actorGuid);
            const bool existingNear = (nearSlot >= 0);
            if (!existingNear)
            {
                while (g_NearCount >= g_MaxNearPinnedActors || g_NearCount >= kNearBufferStorageCap)
                {
                    const int32_t oldestNear = FindOldestNearIndex();
                    if (oldestNear < 0) return false;
                    const double t0 = NowMs();
                    DestroyAndRemoveNearAt(oldestNear);
                    g_FrameCleanupDestroyMs += (NowMs() - t0);
                }
                nearSlot = g_NearCount++;
            }

            g_NearGuids[nearSlot] = actorGuid;
            NearPinnedEntry &ne = g_NearEntries[nearSlot];
            if (!existingNear)
            {
                ne.ActorTickDisabled = false;
                ne.TicksProcessed = false;
                ne.SavedTickCompCount = 0;
                ne.HadCollision = hadCollision;
                ne.HadVisible = hadVisible;
            }
            else
            {
                if (hadCollision) ne.HadCollision = true;
                if (hadVisible) ne.HadVisible = true;
            }
            ne.NetGuid = actorGuid;
            ne.Actor = actor;
            ne.InternalIndex = internalIndex;
            ne.SerialNumber = item.SerialNumber;
            ne.Driver = driver;
            ne.PosX = ax;
            ne.PosY = ay;
            ne.VerifyEnterCm = verifyEnterCm;
            ne.VerifyExitCm = verifyExitCm;
            ne.UnpinRadiusCm = unpinRadiusCm;
            ne.FastVerify = fastVerify;
            ne.IsVehicle = (kind == ActorKind::GroundVehicle);
            ne.PendingUnpinDestroy = false;
            ne.RetainStartSec = nowSec;
            ne.UnverifiedSinceSec = -1.0;

            if constexpr (kFarBufferSleepMode)
            {
                if (!ne.TicksProcessed && g_FrameCollisionToggleMs < GetCollisionToggleBudgetMs())
                {
                    const double tt0 = NowMs();
                    SafeSleepActorAndComponentTicks(actor, &ne.ActorTickDisabled, ne.SavedTickCompIdx, &ne.SavedTickCompCount);
                    ne.TicksProcessed = true;
                    g_FrameCollisionToggleMs += (NowMs() - tt0);
                }
            }

            SafeSetBitU8(actorChannel, kOff_Chan_Flags30, 0x04u);
            return true;
        }

        if (kind == ActorKind::GroundVehicle)
        {
            return false;
        }

        if (!InsertOrUpdateFarBuffer(
                actorGuid,
                actor,
                internalIndex,
                item.SerialNumber,
                driver,
                ax,
                ay,
                verifyEnterCm,
                verifyExitCm,
                fastVerify,
                hadCollision,
                hadVisible,
                nowSec))
        {
            return false;
        }

        SafeSetBitU8(actorChannel, kOff_Chan_Flags30, 0x04u);
        return true;
    }

    static bool __fastcall Hook_ActorChannelCleanUp(void *actorChannel, bool bForDestroy, uint8_t closeReason)
    {
        const bool onGameThread = (g_GameThreadId == 0 || GetCurrentThreadId() == g_GameThreadId);

        if (onGameThread &&
            (bForDestroy || (closeReason != kCloseReason_Relevancy && closeReason != kCloseReason_Dormancy)))
        {
            uint32_t closingGuid = 0;
            if (SafeReadU32(actorChannel, kOff_Chan_ActorNetGuid, &closingGuid) && closingGuid != 0)
            {
                EraseQueuedPos(closingGuid);
                if (HasAnyRetained() && IsRetainedByGuid(closingGuid))
                {
                    void *chanActor = nullptr;
                    SafeReadPtr(actorChannel, kOff_Chan_Actor, &chanActor);
                    const bool destroyIfAlive = (chanActor == nullptr && closeReason != kCloseReason_LevelUnloaded);
                    RemoveOrDestroyRetainedOnExplicitClose(closingGuid, destroyIfAlive);
                }
            }
        }

        if (!bForDestroy && onGameThread && !g_ShuttingDown.load(std::memory_order_acquire))
        {
            void *actor = nullptr;
            int32_t chIndex = -1;
            int32_t queuedNum = 0;
            uint32_t actorGuid = 0;
            void *conn = nullptr;
            void *driver = nullptr;

            if (SafeReadPtr(actorChannel, kOff_Chan_Actor, &actor) &&
                SafeReadI32(actorChannel, kOff_Chan_ChIndex, &chIndex) && chIndex >= 0 &&
                SafeReadI32(actorChannel, kOff_Chan_QueuedNum, &queuedNum) &&
                SafeReadU32(actorChannel, kOff_Chan_ActorNetGuid, &actorGuid) &&
                SafeReadPtr(actorChannel, kOff_Chan_Connection, &conn) && conn != nullptr &&
                SafeReadPtr(conn, kOff_Conn_Driver, &driver) && driver != nullptr &&
                !SafeCallDriverIsServer(driver))
            {
                if (actor == nullptr && queuedNum > 0 &&
                    (closeReason == kCloseReason_Relevancy || closeReason == kCloseReason_LevelUnloaded))
                {
                    EraseQueuedPos(actorGuid);
                    if (!KeepProcessingMapContains(conn, actorGuid))
                    {
                        return Orig_ActorChannelCleanUp(actorChannel, true, closeReason);
                    }
                }

                if (actor != nullptr && queuedNum == 0 && closeReason == kCloseReason_Relevancy)
                {
                    if (TryRetainActorOnRelevancyClose(actorChannel, actor, driver, actorGuid))
                    {
                        return Orig_ActorChannelCleanUp(actorChannel, false, kCloseReason_Dormancy);
                    }
                    const double t0 = NowMs();
                    const bool res = Orig_ActorChannelCleanUp(actorChannel, bForDestroy, closeReason);
                    g_FrameCleanupDestroyMs += (NowMs() - t0);
                    return res;
                }
            }
        }

        return Orig_ActorChannelCleanUp(actorChannel, bForDestroy, closeReason);
    }

    static bool __fastcall Hook_ExecuteIfSafeWorldTick(void *delegateInst, void *world, int32_t tickType, float deltaSeconds)
    {
        if (g_ShuttingDown.load(std::memory_order_acquire) ||
            !g_AddrDeferredModUpdate ||
            (g_GameThreadId != 0 && GetCurrentThreadId() != g_GameThreadId))
        {
            return Orig_ExecuteIfSafeWorldTick(delegateInst, world, tickType, deltaSeconds);
        }

        void *methodPtr = nullptr;
        if (!SafeReadPtr(delegateInst, kOff_Delegate_MethodPtr, &methodPtr) ||
            methodPtr != g_AddrDeferredModUpdate)
        {
            return Orig_ExecuteIfSafeWorldTick(delegateInst, world, tickType, deltaSeconds);
        }

        bool isNearActor = false;
        int32_t weakIdx = -1;
        int32_t weakSerial = 0;
        if (SafeReadI32(delegateInst, kOff_Delegate_WeakObjIdx, &weakIdx) &&
            SafeReadI32(delegateInst, kOff_Delegate_WeakObjSerial, &weakSerial))
        {
            FUObjectItem item = {};
            if (SafeReadUObjectItem(weakIdx, &item) && item.Object && item.SerialNumber == weakSerial &&
                (item.Flags & kUObjFlag_UnreachableOrPendingKill) == 0)
            {
                float ax = 0.0f, ay = 0.0f, az = 0.0f;
                if (SafeReadActorWorldPos(item.Object, &ax, &ay, &az) && IsWithinInstantRadius(ax, ay))
                {
                    isNearActor = true;
                }
            }
        }

        const double modBudgetMs = GetModRebuildBudgetMs();

        if (!isNearActor && g_FrameModRebuildCount >= 1 && g_FrameModRebuildMs >= modBudgetMs)
        {
            return true;
        }

        const double t0 = NowMs();
        const bool res = Orig_ExecuteIfSafeWorldTick(delegateInst, world, tickType, deltaSeconds);
        const double elapsedMs = NowMs() - t0;

        g_FrameModRebuildMs += elapsedMs;
        ++g_FrameModRebuildCount;
        return res;
    }

    static const char *kSig_SteamSocketsTickDispatch =
        "40 55 56 41 56 41 57 48 8D 6C 24 B8 48 81 EC 48 01 00 00 48 8B F1 E8 ?? ?? ?? ?? 48 8B 06 48 8B CE 4C 8B B6 88 00 00 00";

    static const char *kSig_ActorChannelReceivedBunch =
        "48 8B C4 55 56 57 48 8D 68 A1 48 81 EC D0 00 00 00 F6 41 30 60 48 8B F2 48 8B F9 0F 85 ?? ?? ?? ?? 48 8B 49 28";

    static const char *kSig_ActorChannelProcessQueuedBunches =
        "40 55 53 57 41 54 41 55 41 56 41 57 48 8D 6C 24 D9 48 81 EC F0 00 00 00 45 33 E4 48 8B F9 44 89 65 67";

    static const char *kSig_ActorChannelCleanUp =
        "48 89 5C 24 10 48 89 74 24 18 57 41 56 41 57 48 83 EC 50 48 8B 41 28 48 8B F9 44 0F B6 FA 45 0F B6 F0 48 8B";

    static const char *kSig_WorldDelegateExecuteIfSafe =
        "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 48 83 EC 30 48 8B D9 0F 29 74 24 20 48 83 C1 08 0F 28 F3 41 8B F0 48 8B EA E8";

    static const char *kSig_BuildableDeferredModUpdate =
        "48 89 5C 24 20 55 56 57 41 56 41 57 48 8D AC 24 E0 F7 FF FF 48 81 EC 20 09 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 85 10 08 00 00 48 8B 99 90 08 00 00";

    static const char *kSig_ActorDestroy =
        "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 48 83 EC 40 33 FF 41 0F B6 F0 F6 41 5C 08 0F B6 EA 48 8B D9 0F 85 ?? ?? ?? ?? 8B 41 0C 3B 05";

    static const char *kSig_ActorSetEnableCollision =
        "4C 8B DC 56 48 81 EC 00 01 00 00 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 84 24 F0 00 00 00 44 0F B6 41 5C 48 8B F1 41 0F B6 C0 C0 E8 02 24 01 3A C2";

    static const char *kSig_ActorSetTickEnabled =
        "48 89 5C 24 08 57 48 83 EC 20 F6 41 32 02 0F B6 FA 48 8B D9 74 1B BA 30 00 00 00 E8 ?? ?? ?? ?? 84 C0 75 0D 48 8D 4B 28";

    static const char *kSig_FNameToString =
        "48 89 5C 24 18 48 89 74 24 20 57 48 83 EC 30 8B 01 48 8B F1 44 8B 49 04 8B F8 C1 EF 10 48 8B DA 0F B7 C8 89 4C 24 44";

    bool InstallHooks(HMODULE exeModule, int32_t maxRetainedActors)
    {
        if (g_HooksInstalled || !exeModule) return g_HooksInstalled;

        int32_t nearCap = maxRetainedActors / 2;
        if (nearCap < 256) nearCap = 256;
        if (nearCap > kNearBufferStorageCap) nearCap = kNearBufferStorageCap;
        g_MaxNearPinnedActors = nearCap;

        int32_t farCap = maxRetainedActors;
        if (farCap < 512) farCap = 512;
        if (farCap > kFarBufferMaxObjects) farCap = kFarBufferMaxObjects;
        g_MaxFarRetainedActors = farCap;

        NowMs();

        const uintptr_t addrTickDispatch = HookEngine::PatternScanModule(exeModule, kSig_SteamSocketsTickDispatch);
        const uintptr_t addrReceivedBunch = HookEngine::PatternScanModule(exeModule, kSig_ActorChannelReceivedBunch);
        const uintptr_t addrProcessQueued = HookEngine::PatternScanModule(exeModule, kSig_ActorChannelProcessQueuedBunches);
        const uintptr_t addrCleanUp = HookEngine::PatternScanModule(exeModule, kSig_ActorChannelCleanUp);
        const uintptr_t addrWorldExecIfSafe = HookEngine::PatternScanModule(exeModule, kSig_WorldDelegateExecuteIfSafe);
        const uintptr_t addrModUpdate = HookEngine::PatternScanModule(exeModule, kSig_BuildableDeferredModUpdate);
        const uintptr_t addrActorDestroy = HookEngine::PatternScanModule(exeModule, kSig_ActorDestroy);
        const uintptr_t addrSetCollision = HookEngine::PatternScanModule(exeModule, kSig_ActorSetEnableCollision);
        const uintptr_t addrSetActorTick = HookEngine::PatternScanModule(exeModule, kSig_ActorSetTickEnabled);
        const uintptr_t addrFNameToString = HookEngine::PatternScanModule(exeModule, kSig_FNameToString);

        if (addrSetCollision)
        {
            Engine_SetActorEnableCollision = reinterpret_cast<FnActorSetEnableCollision>(addrSetCollision);
        }
        if (addrSetActorTick)
        {
            Engine_SetActorTickEnabled = reinterpret_cast<FnActorSetTickEnabled>(addrSetActorTick);
        }

        if (addrActorDestroy)
        {
            const uint8_t *p = reinterpret_cast<const uint8_t *>(addrActorDestroy);
            if (p[0x2D] == 0x3B && p[0x2E] == 0x05 &&
                p[0x4E] == 0x48 && p[0x4F] == 0x8B && p[0x50] == 0x05)
            {
                const int32_t dispNum = *reinterpret_cast<const int32_t *>(p + 0x2F);
                const int32_t dispObj = *reinterpret_cast<const int32_t *>(p + 0x51);
                g_GUObjectNumElementsPtr = reinterpret_cast<int32_t *>(addrActorDestroy + 0x33 + static_cast<intptr_t>(dispNum));
                g_GUObjectChunksPtr = reinterpret_cast<FUObjectItem ***>(addrActorDestroy + 0x55 + static_cast<intptr_t>(dispObj));
                Engine_ActorDestroy = reinterpret_cast<FnActorDestroy>(addrActorDestroy);
            }
        }

        if (addrFNameToString)
        {
            const uint8_t *p = reinterpret_cast<const uint8_t *>(addrFNameToString);
            if (p[0x39] == 0x4C && p[0x3A] == 0x8D && p[0x3B] == 0x05)
            {
                const int32_t dispPool = *reinterpret_cast<const int32_t *>(p + 0x3C);
                g_FNamePoolBase = reinterpret_cast<uint8_t *>(addrFNameToString + 0x40 + static_cast<intptr_t>(dispPool));
            }
        }

        if (!addrTickDispatch || !addrReceivedBunch || !addrProcessQueued)
        {
            return false;
        }

        const bool okTD = HookEngine::InstallHook(
            reinterpret_cast<void *>(addrTickDispatch),
            reinterpret_cast<void *>(&Hook_TickDispatch),
            reinterpret_cast<void **>(&Orig_TickDispatch));
        const bool okRB = HookEngine::InstallHook(
            reinterpret_cast<void *>(addrReceivedBunch),
            reinterpret_cast<void *>(&Hook_ReceivedBunch),
            reinterpret_cast<void **>(&Orig_ReceivedBunch));
        const bool okPQ = HookEngine::InstallHook(
            reinterpret_cast<void *>(addrProcessQueued),
            reinterpret_cast<void *>(&Hook_ProcessQueuedBunches),
            reinterpret_cast<void **>(&Orig_ProcessQueuedBunches));

        if (addrCleanUp)
        {
            HookEngine::InstallHook(
                reinterpret_cast<void *>(addrCleanUp),
                reinterpret_cast<void *>(&Hook_ActorChannelCleanUp),
                reinterpret_cast<void **>(&Orig_ActorChannelCleanUp));
        }

        if (addrWorldExecIfSafe && addrModUpdate)
        {
            g_AddrDeferredModUpdate = reinterpret_cast<void *>(addrModUpdate);
            HookEngine::InstallHook(
                reinterpret_cast<void *>(addrWorldExecIfSafe),
                reinterpret_cast<void *>(&Hook_ExecuteIfSafeWorldTick),
                reinterpret_cast<void **>(&Orig_ExecuteIfSafeWorldTick));
        }

        g_HooksInstalled = okTD && okRB && okPQ;
        return g_HooksInstalled;
    }

    void Shutdown()
    {
        g_ShuttingDown.store(true, std::memory_order_release);
        for (int i = 0; i < g_PatchedVtableCount; ++i)
        {
            if (g_PatchedVtables[i].slotAddr && g_PatchedVtables[i].origFn)
            {
                DWORD oldProt = 0;
                if (VirtualProtect(g_PatchedVtables[i].slotAddr, sizeof(void *), PAGE_READWRITE, &oldProt))
                {
                    *(g_PatchedVtables[i].slotAddr) = reinterpret_cast<void *>(g_PatchedVtables[i].origFn);
                    DWORD dummy = 0;
                    VirtualProtect(g_PatchedVtables[i].slotAddr, sizeof(void *), oldProt, &dummy);
                }
            }
        }
        g_PatchedVtableCount = 0;
        g_NearCount = 0;
        g_FarCount = 0;
    }

    void SetGameThreadId(DWORD tid)
    {
        if (tid != 0 && g_GameThreadId == 0)
        {
            g_GameThreadId = tid;
        }
    }

    void NotifyCameraAndFrame(float camX, float camY, float camZ, float camSpeed2DMps, float lastFrameMs)
    {
        if (g_GameThreadId != 0 && GetCurrentThreadId() != g_GameThreadId)
        {
            return;
        }

        g_CamX = camX;
        g_CamY = camY;
        g_CamZ = camZ;
        g_CamSpeed2DMps = camSpeed2DMps;
        g_HasCameraPos = true;

        const double now = NowMs();

        if (g_TickDispatchStartMs > 0.0)
        {
            const double activeTickMs = now - g_TickDispatchStartMs;
            g_TickDispatchStartMs = 0.0;

            if (activeTickMs >= 0.2 && activeTickMs < 50.0)
            {
                const double thisFrameModMs = g_FrameNetSpawnMs + g_FrameModRebuildMs + g_FrameCleanupDestroyMs;
                double estBase = (activeTickMs - thisFrameModMs) + 1.2;

                if (lastFrameMs > 19.5f && lastFrameMs < 80.0f)
                {
                    const double gpuBoundBase = static_cast<double>(lastFrameMs) - thisFrameModMs - 4.0;
                    if (gpuBoundBase > estBase) estBase = gpuBoundBase;
                }

                if (estBase < 2.0) estBase = 2.0;
                if (estBase > 14.0) estBase = 14.0;
                g_BaseFrameMs = g_BaseFrameMs * 0.88 + estBase * 0.12;
            }
        }
        else if (lastFrameMs > 1.0f && lastFrameMs < 50.0f)
        {
            double estBase = static_cast<double>(lastFrameMs) - g_LastFrameTotalNetMs;
            if (estBase < 2.0) estBase = 2.0;
            if (estBase > 14.0) estBase = 14.0;
            g_BaseFrameMs = g_BaseFrameMs * 0.90 + estBase * 0.10;
        }

        if ((now - g_LastFrameResetMs) >= 50.0)
        {
            ResetFrameBudgetsNow(now);
        }
    }

    static bool IsLocalPlayerClass(const void *leafCls)
    {
        const void *cls = leafCls;
        for (int hop = 0; cls && hop < 8; ++hop)
        {
            if (g_ClassLocalPlayer && cls == g_ClassLocalPlayer) return true;

            const uint32_t compIdx = *reinterpret_cast<const uint32_t *>(
                reinterpret_cast<const uint8_t *>(cls) + kOff_UObj_NamePrivate);
            char nameBuf[40];
            if (SafeReadFNameAscii(compIdx, nameBuf, sizeof(nameBuf)))
            {
                if (strcmp(nameBuf, "LocalPlayer") == 0)
                {
                    g_ClassLocalPlayer = cls;
                    return true;
                }
                if (strcmp(nameBuf, "Object") == 0) return false;
            }

            cls = *reinterpret_cast<const void *const *>(
                reinterpret_cast<const uint8_t *>(cls) + kOff_UStruct_SuperStruct);
        }
        return false;
    }

    static void *FindLocalPlayerControllerSEH()
    {
        __try
        {
            if (g_CachedLocalPlayer &&
                IsUObjectAlive(g_CachedLocalPlayer, g_CachedLocalPlayerIdx, g_CachedLocalPlayerSerial))
            {
                void *vp = nullptr;
                void *pc = nullptr;
                if (SafeReadPtr(g_CachedLocalPlayer, kOff_LocalPlayer_ViewportClient, &vp) && vp &&
                    SafeReadPtr(g_CachedLocalPlayer, kOff_LocalPlayer_PlayerController, &pc) && IsLiveUObjectPtr(pc))
                {
                    return pc;
                }
            }

            const double nowSec = NowSec();
            if ((nowSec - g_LastLocalPlayerScanSec) < 1.0) return nullptr;
            g_LastLocalPlayerScanSec = nowSec;

            if (!g_GUObjectChunksPtr || !g_GUObjectNumElementsPtr) return nullptr;
            const int32_t numElems = *g_GUObjectNumElementsPtr;
            FUObjectItem **chunks = *g_GUObjectChunksPtr;
            if (!chunks || numElems <= 0 || numElems > 8000000) return nullptr;

            for (int32_t idx = 0; idx < numElems; ++idx)
            {
                FUObjectItem *chunk = chunks[idx >> 16];
                if (!chunk) continue;
                const FUObjectItem &item = chunk[idx & 0xFFFF];
                void *obj = item.Object;
                if (!obj || (item.Flags & kUObjFlag_UnreachableOrPendingKill) != 0) continue;

                const void *cls = *reinterpret_cast<const void *const *>(
                    reinterpret_cast<const uint8_t *>(obj) + kOff_UObj_ClassPrivate);
                if (!cls || !IsLocalPlayerClass(cls)) continue;

                void *vp = nullptr;
                void *pc = nullptr;
                if (!SafeReadPtr(obj, kOff_LocalPlayer_ViewportClient, &vp) || !vp) continue;
                if (!SafeReadPtr(obj, kOff_LocalPlayer_PlayerController, &pc) || !IsLiveUObjectPtr(pc)) continue;

                g_CachedLocalPlayer = obj;
                g_CachedLocalPlayerIdx = idx;
                g_CachedLocalPlayerSerial = item.SerialNumber;
                return pc;
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
        }
        return nullptr;
    }

    bool GetLocalPlayerPos(float *outX, float *outY, float *outZ)
    {
        if (!g_HasPlayerPos)
        {
            return false;
        }
        if (outX) *outX = g_PlayerX;
        if (outY) *outY = g_PlayerY;
        if (outZ) *outZ = g_PlayerZ;
        return true;
    }

    bool GetLocalPlayerState(float *outX, float *outY, float *outZ, bool *outInAircraft)
    {
        if (outInAircraft) *outInAircraft = false;
        if (g_ShuttingDown.load(std::memory_order_acquire)) return false;

        const double nowSec = NowSec();
        if ((nowSec - g_LastNetDriverTickSec) <= 0.35)
        {
            if (!g_HasPlayerPos) return false;
            if (outX) *outX = g_PlayerX;
            if (outY) *outY = g_PlayerY;
            if (outZ) *outZ = g_PlayerZ;
            if (outInAircraft) *outInAircraft = g_LocalInAircraft;
            return true;
        }

        // Offline / Sandbox fallback when UNetDriver is not ticking
        void *pc = FindLocalPlayerControllerSEH();
        if (!pc) return false;

        float px = 0.0f, py = 0.0f, pz = 0.0f;
        bool inAircraft = false;
        if (!SafeQueryPlayerFromController(pc, &px, &py, &pz, nullptr, &inAircraft))
        {
            return false;
        }

        if (outX) *outX = px;
        if (outY) *outY = py;
        if (outZ) *outZ = pz;
        if (outInAircraft) *outInAircraft = inAircraft;
        return true;
    }

    bool IsActive()
    {
        return g_HooksInstalled && !g_ShuttingDown.load(std::memory_order_acquire);
    }

    struct LandscapeTilePos
    {
        float X;
        float Y;
        float Z;
    };

    static constexpr int32_t kMaxLandscapeTiles = 1024;
    static LandscapeTilePos g_LandscapeTiles[kMaxLandscapeTiles] = {};
    static int32_t g_LandscapeTileCount = 0;
    static double g_LastLandscapeScanSec = -100.0;
    static int32_t g_LastLandscapeObjSlots = 0;
    static const void *g_ClassLandscapeComponent = nullptr;

    static void ResetLandscapeTileCache()
    {
        g_LandscapeTileCount = 0;
        g_LastLandscapeScanSec = -100.0;
        g_LastLandscapeObjSlots = 0;
        g_ClassLandscapeComponent = nullptr;
    }

    static void RefreshLandscapeTileCacheSEH()
    {
        __try
        {
            if (!g_GUObjectChunksPtr || !g_GUObjectNumElementsPtr) return;
            const int32_t numElems = *g_GUObjectNumElementsPtr;
            FUObjectItem **chunks = *g_GUObjectChunksPtr;
            if (!chunks || numElems <= 0 || numElems > 8000000) return;

            g_LastLandscapeObjSlots = numElems;

            int32_t count = 0;
            for (int32_t idx = 0; idx < numElems; ++idx)
            {
                FUObjectItem *chunk = chunks[idx >> 16];
                if (!chunk) continue;
                const FUObjectItem &item = chunk[idx & 0xFFFF];
                void *obj = item.Object;
                if (!obj || (item.Flags & kUObjFlag_UnreachableOrPendingKill) != 0) continue;

                const void *cls = *reinterpret_cast<const void *const *>(
                    reinterpret_cast<const uint8_t *>(obj) + kOff_UObj_ClassPrivate);
                if (!cls) continue;

                if (g_ClassLandscapeComponent)
                {
                    if (cls != g_ClassLandscapeComponent) continue;
                }
                else
                {
                    const uint32_t compIdx = *reinterpret_cast<const uint32_t *>(
                        reinterpret_cast<const uint8_t *>(cls) + kOff_UObj_NamePrivate);
                    char nameBuf[40];
                    if (!SafeReadFNameAscii(compIdx, nameBuf, sizeof(nameBuf))) continue;
                    if (strcmp(nameBuf, "LandscapeComponent") != 0) continue;
                    g_ClassLandscapeComponent = cls;
                }

                const uint8_t *comp = reinterpret_cast<const uint8_t *>(obj);
                const float sphereRad = *reinterpret_cast<const float *>(comp + kOff_SceneComp_BoundsRadius);
                if (!(sphereRad > 100.0f && sphereRad < 5.0e6f)) continue;

                const float *orig = reinterpret_cast<const float *>(comp + kOff_SceneComp_BoundsOrigin);
                const float ox = orig[0], oy = orig[1], oz = orig[2];
                if (!(fabsf(ox) < 1.0e7f && fabsf(oy) < 1.0e7f && fabsf(oz) < 1.0e6f)) continue;
                if (ox == 0.0f && oy == 0.0f && oz == 0.0f) continue;

                if (count < kMaxLandscapeTiles)
                {
                    g_LandscapeTiles[count].X = ox;
                    g_LandscapeTiles[count].Y = oy;
                    g_LandscapeTiles[count].Z = oz;
                    ++count;
                }
            }

            g_LandscapeTileCount = count;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
        }
    }

    bool EstimateTerrainGroundZ(float camX, float camY, float *outGroundZ)
    {
        if (!outGroundZ || g_ShuttingDown.load(std::memory_order_acquire)) return false;
        if (!g_GUObjectChunksPtr || !g_GUObjectNumElementsPtr) return false;

        const double nowSec = NowSec();
        int32_t curSlots = 0;
        SafeReadI32(g_GUObjectNumElementsPtr, 0, &curSlots);

        const int32_t slotDiff = curSlots - g_LastLandscapeObjSlots;
        const bool needScan =
            (g_LandscapeTileCount == 0 && (nowSec - g_LastLandscapeScanSec) >= 2.0) ||
            ((nowSec - g_LastLandscapeScanSec) >= 5.0 && (slotDiff > 512 || slotDiff < -512)) ||
            ((nowSec - g_LastLandscapeScanSec) >= 15.0);

        if (needScan)
        {
            g_LastLandscapeScanSec = nowSec;
            RefreshLandscapeTileCacheSEH();
        }

        if (g_LandscapeTileCount <= 0) return false;

        float bestDistSq = 1.0e30f;
        int32_t bestIdx = -1;
        for (int32_t i = 0; i < g_LandscapeTileCount; ++i)
        {
            const float dx = g_LandscapeTiles[i].X - camX;
            const float dy = g_LandscapeTiles[i].Y - camY;
            const float dsq = dx * dx + dy * dy;
            if (dsq < bestDistSq)
            {
                bestDistSq = dsq;
                bestIdx = i;
            }
        }

        if (bestIdx < 0 || bestDistSq > (60000.0f * 60000.0f))
        {
            return false;
        }

        const float blendThreshSq = bestDistSq * 2.25f + (2500.0f * 2500.0f);
        float wSum = 0.0f;
        float zSum = 0.0f;
        for (int32_t i = 0; i < g_LandscapeTileCount; ++i)
        {
            const float dx = g_LandscapeTiles[i].X - camX;
            const float dy = g_LandscapeTiles[i].Y - camY;
            const float dsq = dx * dx + dy * dy;
            if (dsq <= blendThreshSq)
            {
                const float w = 1.0f / (dsq + (500.0f * 500.0f));
                wSum += w;
                zSum += w * g_LandscapeTiles[i].Z;
            }
        }

        *outGroundZ = (wSum > 0.0f) ? (zSum / wSum) : g_LandscapeTiles[bestIdx].Z;
        return true;
    }
} // namespace NetBudget
