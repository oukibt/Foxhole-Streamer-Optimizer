#include "net_budget.h"
#include "hook.h"
#include <atomic>
#include <math.h>
#include <string.h>

namespace NetBudget
{
    static bool g_HooksInstalled = false;
    static std::atomic<bool> g_Enabled{true}; // TEMP F7 TOGGLE
    static std::atomic<bool> g_ShuttingDown{false};
    static DWORD g_GameThreadId = 0;
    static std::atomic<int32_t> g_ActiveProfile{0}; // 0=Settled, 1=FastPan, 2=Aircraft

    // Constant gameplay/world geometry tuning (identical across all PCs)
    static constexpr float kInstantLoadRadiusM = 50.0f;
    static constexpr float kInstantLoadRadiusCm = kInstantLoadRadiusM * 100.0f;
    static constexpr float kRetainAroundPlayerRadiusM = 85.0f;
    static constexpr float kRetainUnpinHysteresisM = 20.0f;
    static constexpr double kRetainRecentViewSec = 8.0;
    static constexpr double kRetainFarReleaseSec = 0.6;
    static constexpr float kFarReleaseCm = 9000.0f;
    static constexpr float kCameraBackAtPlayerCm = 2500.0f;
    static constexpr int32_t kMaxNonPlayerRetained = 384;
    static constexpr double kRetainPlayerMaxSec = 180.0;
    static constexpr double kRetainVerifyReturnSec = 2.5;
    static constexpr float kVerifyEnterCm = 4800.0f; // 48m: well inside server relevancy for all structures
    static constexpr float kVerifyExitCm = 5800.0f;  // 58m hysteresis

    // Dynamic hardware-scaled cache capacity (set at startup from system RAM & GPU VRAM)
    static constexpr int32_t kRetainedStorageCap = 1024;
    static int32_t g_MaxRetainedActors = 768;

    // High-resolution QPC timer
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
    static constexpr size_t kOff_DriverVtbl_IsServer = 0x350;
    static constexpr size_t kOff_DriverVtbl_ShouldQueue = 0x388;

    static constexpr size_t kOff_UObj_InternalIndex = 0x0C;
    static constexpr size_t kOff_UObj_ClassPrivate = 0x10;
    static constexpr size_t kOff_UObj_NamePrivate = 0x18;
    static constexpr size_t kOff_UStruct_SuperStruct = 0x40;

    static constexpr size_t kOff_Actor_Flags58 = 0x58;
    static constexpr size_t kOff_Actor_Flags5C = 0x5C;
    static constexpr size_t kOff_Actor_RootComponent = 0x130;
    static constexpr size_t kOff_ActorVtbl_GetWorld = 0x150;
    static constexpr size_t kOff_ActorVtbl_PreDestroyFromRep = 0x1F0;
    static constexpr size_t kOff_Controller_Pawn = 0x248;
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

    //

    static constexpr uint8_t kCloseReason_Dormancy = 1;
    static constexpr uint8_t kCloseReason_LevelUnloaded = 2;
    static constexpr uint8_t kCloseReason_Relevancy = 3;

    //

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

    //

    using FnTickDispatch = void(__fastcall *)(void *netDriver, float deltaTime);
    using FnReceivedBunch = void(__fastcall *)(void *actorChannel, void *inBunch);
    using FnProcessQueuedBunches = bool(__fastcall *)(void *actorChannel);
    using FnActorChannelCleanUp = bool(__fastcall *)(void *actorChannel, bool bForDestroy, uint8_t closeReason);
    using FnShouldQueueBunches = bool(__fastcall *)(void *netDriver, uint32_t actorNetGuid);
    using FnDriverIsServer = bool(__fastcall *)(void *netDriver);
    using FnExecuteIfSafeWorldTick = bool(__fastcall *)(void *delegateInst, void *world, int32_t tickType, float deltaSeconds);
    using FnActorDestroy = bool(__fastcall *)(void *actor, bool bNetForce, bool bShouldModifyLevel);
    using FnActorGetWorld = void *(__fastcall *)(void *actor);
    using FnPreDestroyFromRep = void(__fastcall *)(void *actor);

    static FnTickDispatch Orig_TickDispatch = nullptr;
    static FnReceivedBunch Orig_ReceivedBunch = nullptr;
    static FnProcessQueuedBunches Orig_ProcessQueuedBunches = nullptr;
    static FnActorChannelCleanUp Orig_ActorChannelCleanUp = nullptr;
    static FnExecuteIfSafeWorldTick Orig_ExecuteIfSafeWorldTick = nullptr;
    static FnActorDestroy Engine_ActorDestroy = nullptr;
    static void *g_AddrDeferredModUpdate = nullptr;

    //

    static FUObjectItem ***g_GUObjectChunksPtr = nullptr;
    static int32_t *g_GUObjectNumElementsPtr = nullptr;
    static uint8_t *g_FNamePoolBase = nullptr;

    //

    static void *g_ClassStructure = nullptr;
    static void *g_ClassBuildSite = nullptr;
    static void *g_ClassBuildGhost = nullptr;

    // 


    struct PatchedVtableEntry
    {
        void **slotAddr;
        void *vtableBase;
        FnShouldQueueBunches origFn;
    };

    static constexpr int kMaxPatchedVtables = 4;
    static PatchedVtableEntry g_PatchedVtables[kMaxPatchedVtables] = {};
    static int g_PatchedVtableCount = 0;

    //

    static thread_local bool g_ForceQueueLatch = false;
    static thread_local bool g_BypassedDeferInDispatch = false;
    static thread_local bool g_InstantNearBypassed = false;
    static thread_local void *g_LatchBunch = nullptr;
    static thread_local void *g_LatchConn = nullptr;

    //

    struct QueuedPosEntry
    {
        uint32_t NetGuid;
        float PosX;
        float PosY;
    };

    static constexpr uint32_t kQueuedPosMask = 511u;
    static QueuedPosEntry g_QueuedPosCache[512] = {};

    static inline void CacheQueuedPos(uint32_t guid, float x, float y)
    {
        if (guid == 0) return;
        QueuedPosEntry &e = g_QueuedPosCache[guid & kQueuedPosMask];
        e.NetGuid = guid;
        e.PosX = x;
        e.PosY = y;
    }

    static inline bool LookupQueuedPos(uint32_t guid, float *outX, float *outY)
    {
        if (guid == 0) return false;
        const QueuedPosEntry &e = g_QueuedPosCache[guid & kQueuedPosMask];
        if (e.NetGuid != guid) return false;
        *outX = e.PosX;
        *outY = e.PosY;
        return true;
    }

    static inline void EraseQueuedPos(uint32_t guid)
    {
        if (guid == 0) return;
        QueuedPosEntry &e = g_QueuedPosCache[guid & kQueuedPosMask];
        if (e.NetGuid == guid) e.NetGuid = 0;
    }

    //

    struct RetainedActorEntry
    {
        uint32_t NetGuid;
        void *Actor;
        int32_t InternalIndex;
        int32_t SerialNumber;
        void *Driver;
        float PosX;
        float PosY;
        float PosZ;
        bool PinnedNearPlayer;
        double RetainStartSec;
        double UnverifiedSinceSec;
        double FarSinceSec;
    };

    static RetainedActorEntry g_Retained[kRetainedStorageCap] = {};
    static int32_t g_RetainedCount = 0;

    //

    static bool g_HasCameraPos = false;
    static float g_CamX = 0.0f;
    static float g_CamY = 0.0f;
    static float g_CamZ = 0.0f;
    static bool g_HasPlayerPos = false;
    static float g_PlayerX = 0.0f;
    static float g_PlayerY = 0.0f;
    static double g_BaseFrameMs = 6.0;
    static double g_LastFrameTotalNetMs = 0.0;

    //

    static double g_LastFrameResetMs = 0.0;
    static void *g_LastDriverPtr = nullptr;

    static bool g_PrevFrameHadBacklog = false;
    static bool g_PrevFrameHadMapBacklog = false;

    static double g_FrameNetSpawnMs = 0.0;
    static int32_t g_FrameNetSpawnCount = 0;
    static int32_t g_FrameMapSpawnCount = 0;
    static int32_t g_FrameQueueDeferredCount = 0;
    static int32_t g_FrameMapDeferredCount = 0;

    static double g_FrameModRebuildMs = 0.0;
    static int32_t g_FrameModRebuildCount = 0;

    static double GetActorSpawnBudgetMs(int32_t profile)
    {
        double ceilMs = 10.0;
        double targetFrameMs = 18.0;
        double floorMs = 4.0;
        if (profile == 2)
        {
            ceilMs = 3.5;
            targetFrameMs = 12.5;
            floorMs = 2.0;
        }
        else if (profile == 1)
        {
            ceilMs = 4.5;
            targetFrameMs = 13.0;
            floorMs = 2.5;
        }

        double headroomMs = targetFrameMs - g_BaseFrameMs;
        if (headroomMs < floorMs) headroomMs = floorMs;
        return (ceilMs < headroomMs) ? ceilMs : headroomMs;
    }

    static double GetModRebuildBudgetMs(int32_t profile)
    {
        double ceilMs = 6.5;
        double targetFrameMs = 18.0;
        double floorMs = 2.5;
        if (profile == 2)
        {
            ceilMs = 2.5;
            targetFrameMs = 12.5;
            floorMs = 1.0;
        }
        else if (profile == 1)
        {
            ceilMs = 3.0;
            targetFrameMs = 13.0;
            floorMs = 1.5;
        }

        // Account for actor spawn time already spent in this frame so Spawn + ModRebuild never stack into a spike.
        double headroomMs = targetFrameMs - g_BaseFrameMs - (g_FrameNetSpawnMs * 0.65);
        if (headroomMs < floorMs) headroomMs = floorMs;
        return (ceilMs < headroomMs) ? ceilMs : headroomMs;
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

    static bool IsRetainableStructure(const void *actor)
    {
        __try
        {
            if (!actor) return false;
            const uint8_t *a = reinterpret_cast<const uint8_t *>(actor);

            const uint8_t f58 = a[kOff_Actor_Flags58];
            const uint8_t f5c = a[kOff_Actor_Flags5C];
            if ((f58 & 0x42u) != 0 || (f5c & 0x08u) != 0) return false;

            const void *cls = *reinterpret_cast<const void *const *>(a + kOff_UObj_ClassPrivate);
            for (int hop = 0; cls && hop < 24; ++hop)
            {
                if (g_ClassBuildSite && cls == g_ClassBuildSite) return false;
                if (g_ClassBuildGhost && cls == g_ClassBuildGhost) return false;
                if (g_ClassStructure && cls == g_ClassStructure) return true;

                if (!g_ClassStructure || !g_ClassBuildSite || !g_ClassBuildGhost)
                {
                    const uint32_t compIdx = *reinterpret_cast<const uint32_t *>(
                        reinterpret_cast<const uint8_t *>(cls) + kOff_UObj_NamePrivate);
                    char nameBuf[64];
                    if (SafeReadFNameAscii(compIdx, nameBuf, sizeof(nameBuf)))
                    {
                        if (strcmp(nameBuf, "BuildSite") == 0)
                        {
                            g_ClassBuildSite = const_cast<void *>(cls);
                            return false;
                        }
                        if (strcmp(nameBuf, "BuildGhost") == 0)
                        {
                            g_ClassBuildGhost = const_cast<void *>(cls);
                            return false;
                        }
                        if (strcmp(nameBuf, "Structure") == 0)
                        {
                            g_ClassStructure = const_cast<void *>(cls);
                            return true;
                        }
                    }
                }

                cls = *reinterpret_cast<const void *const *>(
                    reinterpret_cast<const uint8_t *>(cls) + kOff_UStruct_SuperStruct);
            }
            return false;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    static bool SafeGetLocalPlayerPos(const void *conn, float *outX, float *outY, float *outZ)
    {
        if (!conn) return false;
        void *pc = nullptr;
        if (!SafeReadPtr(conn, kOff_Conn_PlayerController, &pc) || !pc) return false;
        void *pawn = nullptr;
        if (!SafeReadPtr(pc, kOff_Controller_Pawn, &pawn) || !pawn) return false;

        int32_t idx = -1;
        if (!SafeReadI32(pawn, kOff_UObj_InternalIndex, &idx) || !IsUObjectAlive(pawn, idx, 0)) return false;

        return SafeReadActorWorldPos(pawn, outX, outY, outZ);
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

            // Match UActorChannel::CleanUp: only destroy actors that still belong to a valid UWorld.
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

    static inline float Dist2DSq(float ax, float ay, float bx, float by)
    {
        const float dx = ax - bx;
        const float dy = ay - by;
        return dx * dx + dy * dy;
    }

    static inline bool IsWithinInstantRadius(float x, float y, int32_t profile)
    {
        const float maxSq = kInstantLoadRadiusCm * kInstantLoadRadiusCm;
        // Objects within 50m of the player character ALWAYS load instantly in 1 frame.
        if (g_HasPlayerPos && Dist2DSq(x, y, g_PlayerX, g_PlayerY) <= maxSq) return true;
        // Objects within 50m of the camera load instantly in 1 frame once settled (not while flying fast in binoculars/aircraft).
        if (profile == 0 && g_HasCameraPos && Dist2DSq(x, y, g_CamX, g_CamY) <= maxSq) return true;
        return false;
    }

    using FnBunchSerialize = void(__fastcall *)(void *ar, void *data, int64_t lenBytes);
    using FnBunchSerializeBits = void(__fastcall *)(void *ar, void *dst, int64_t lenBits);
    using FnBunchSerializeInt = void(__fastcall *)(void *ar, uint32_t *val, uint32_t maxVal);
    using FnBunchSerializeIntPacked = void(__fastcall *)(void *ar, uint32_t *val);

    // Non-destructive peek of spawn Location from an open FInBunch positioned at SerializeNewActor.
    static bool PeekSpawnLocInner(void *inBunch, void *conn, uint32_t expectedNetGuid, float *outX, float *outY, float *outZ)
    {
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

        if (conn)
        {
            const uint32_t connNetVer = *reinterpret_cast<const uint32_t *>(reinterpret_cast<const uint8_t *>(conn) + kOff_Conn_EngineNetVer);
            if (connNetVer >= 5u)
            {
                uint32_t levelGuid = 0;
                fnSerPacked(inBunch, &levelGuid);
                if ((b[kOff_Bunch_Flags28] & 0x80u) != 0 || levelGuid == 1u) return false;
            }
        }

        uint8_t bSerLoc = 0;
        fnSerBits(inBunch, &bSerLoc, 1);
        if ((b[kOff_Bunch_Flags28] & 0x80u) != 0 || (bSerLoc & 1u) == 0u) return false;

        const uint32_t bunchNetVer = *reinterpret_cast<const uint32_t *>(b + kOff_Bunch_EngineNetVer);
        uint8_t bQuantized = 1;
        if (bunchNetVer >= 13u)
        {
            fnSerBits(inBunch, &bQuantized, 1);
            if ((b[kOff_Bunch_Flags28] & 0x80u) != 0) return false;
        }

        float x = 0.0f, y = 0.0f, z = 0.0f;
        if ((bQuantized & 1u) != 0u)
        {
            uint32_t bits = 0;
            fnSerInt(inBunch, &bits, 24u);
            if ((b[kOff_Bunch_Flags28] & 0x80u) != 0 || bits >= 24u) return false;

            const uint32_t bias = 1u << (bits + 1u);
            const uint32_t maxVal = 1u << (bits + 2u);
            uint32_t rx = 0, ry = 0, rz = 0;
            fnSerInt(inBunch, &rx, maxVal);
            fnSerInt(inBunch, &ry, maxVal);
            fnSerInt(inBunch, &rz, maxVal);
            if ((b[kOff_Bunch_Flags28] & 0x80u) != 0) return false;

            x = static_cast<float>(static_cast<int32_t>(rx) - static_cast<int32_t>(bias)) * 0.1f;
            y = static_cast<float>(static_cast<int32_t>(ry) - static_cast<int32_t>(bias)) * 0.1f;
            z = static_cast<float>(static_cast<int32_t>(rz) - static_cast<int32_t>(bias)) * 0.1f;
        }
        else
        {
            float xyz[3] = {};
            fnSerBytes(inBunch, xyz, 12);
            if ((b[kOff_Bunch_Flags28] & 0x80u) != 0) return false;
            x = xyz[0];
            y = xyz[1];
            z = xyz[2];
        }

        if (!(fabsf(x) < 1.0e7f && fabsf(y) < 1.0e7f && fabsf(z) < 1.0e7f)) return false;
        *outX = x;
        *outY = y;
        *outZ = z;
        return true;
    }

    static bool TryPeekSpawnLocationFromBunch(void *inBunch, void *conn, uint32_t expectedNetGuid, float *outX, float *outY, float *outZ)
    {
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
            result = PeekSpawnLocInner(inBunch, conn, expectedNetGuid, outX, outY, outZ);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            result = false;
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

    static int32_t FindRetainedByGuid(uint32_t netGuid)
    {
        if (netGuid == 0) return -1;
        for (int32_t i = 0; i < g_RetainedCount; ++i)
        {
            if (g_Retained[i].NetGuid == netGuid) return i;
        }
        return -1;
    }

    static void RemoveRetainedAt(int32_t idx)
    {
        if (idx < 0 || idx >= g_RetainedCount) return;
        const int32_t last = g_RetainedCount - 1;
        if (idx != last)
        {
            g_Retained[idx] = g_Retained[last];
        }
        --g_RetainedCount;
    }

    static bool TryReclaimRetainedByGuid(uint32_t netGuid)
    {
        const int32_t idx = FindRetainedByGuid(netGuid);
        if (idx < 0) return false;

        const RetainedActorEntry e = g_Retained[idx];
        RemoveRetainedAt(idx);
        return IsUObjectAlive(e.Actor, e.InternalIndex, e.SerialNumber);
    }

    static void DestroyAndRemoveRetainedAt(int32_t idx)
    {
        const RetainedActorEntry e = g_Retained[idx];
        RemoveRetainedAt(idx);

        if (IsUObjectAlive(e.Actor, e.InternalIndex, e.SerialNumber))
        {
            SafeDestroyActorFromRep(e.Actor);
        }
    }

    static void TickRetainedCacheCleanup(void *netDriver)
    {
        if (g_RetainedCount <= 0) return;
        const bool enabled = g_Enabled.load(std::memory_order_acquire); // TEMP F7 TOGGLE

        void *serverConn = nullptr;
        SafeReadPtr(netDriver, kOff_Driver_ServerConnection, &serverConn);

        float playerX = 0.0f, playerY = 0.0f, playerZ = 0.0f;
        const bool hasPlayer = SafeGetLocalPlayerPos(serverConn, &playerX, &playerY, &playerZ);

        const float unpinRadiusCm = (kRetainAroundPlayerRadiusM + kRetainUnpinHysteresisM) * 100.0f;
        const float unpinRadiusSq = unpinRadiusCm * unpinRadiusCm;
        const float verifyEnterSq = kVerifyEnterCm * kVerifyEnterCm;
        const float verifyExitSq = kVerifyExitCm * kVerifyExitCm;
        const float farReleaseSq = kFarReleaseCm * kFarReleaseCm;
        const float camBackAtPlayerSq = kCameraBackAtPlayerCm * kCameraBackAtPlayerCm;

        const int32_t profile = g_ActiveProfile.load(std::memory_order_relaxed);
        const bool cameraBackAtPlayer =
            (profile == 0) && hasPlayer && g_HasCameraPos &&
            (Dist2DSq(g_CamX, g_CamY, playerX, playerY) <= camBackAtPlayerSq);

        // Keep destroy budget tiny during FastPan/Aircraft (0.8ms) so cleanup never spikes panning;
        // once camera resets back to player, smoothly drain distant binocular structures at 1.8ms/frame (~1.5-2s).
        const double maxCleanupMs = !enabled ? 4.0 : ((profile == 0) ? 1.8 : 0.8); // TEMP F7 TOGGLE

        const double nowSec = NowSec();
        const double cleanupStartMs = NowMs();
        int destroyedThisFrame = 0;

        for (int32_t i = g_RetainedCount - 1; i >= 0; --i)
        {
            RetainedActorEntry &e = g_Retained[i];

            if (e.Driver != netDriver)
            {
                RemoveRetainedAt(i);
                continue;
            }

            if (!IsUObjectAlive(e.Actor, e.InternalIndex, e.SerialNumber))
            {
                RemoveRetainedAt(i);
                continue;
            }

            bool shouldDestroy = !enabled; // TEMP F7 TOGGLE
            if (enabled)
            {
                if (e.PinnedNearPlayer)
                {
                    if (!hasPlayer)
                    {
                        if ((nowSec - e.RetainStartSec) > 3.0)
                        {
                            e.PinnedNearPlayer = false;
                        }
                    }
                    else if (Dist2DSq(e.PosX, e.PosY, playerX, playerY) > unpinRadiusSq)
                    {
                        e.PinnedNearPlayer = false;
                    }
                }

                if (g_HasCameraPos)
                {
                    const float camDistSq = Dist2DSq(e.PosX, e.PosY, g_CamX, g_CamY);
                    if (camDistSq <= verifyEnterSq)
                    {
                        if (e.UnverifiedSinceSec < 0.0)
                        {
                            e.UnverifiedSinceSec = nowSec;
                        }
                        else if ((nowSec - e.UnverifiedSinceSec) >= kRetainVerifyReturnSec)
                        {
                            shouldDestroy = true;
                        }
                    }
                    else if (camDistSq >= verifyExitSq)
                    {
                        e.UnverifiedSinceSec = -1.0;
                    }

                    // Fast-release distant binocular structures ONLY after the camera returns to the player character
                    // (while actively panning binoculars Left<->Right, keep them cached for full kRetainRecentViewSec!).
                    if (!e.PinnedNearPlayer)
                    {
                        if (cameraBackAtPlayer && camDistSq > farReleaseSq)
                        {
                            if (e.FarSinceSec < 0.0)
                            {
                                e.FarSinceSec = nowSec;
                            }
                            else if ((nowSec - e.FarSinceSec) >= kRetainFarReleaseSec)
                            {
                                shouldDestroy = true;
                            }
                        }
                        else
                        {
                            e.FarSinceSec = -1.0;
                        }
                    }
                }

                const double ageSec = nowSec - e.RetainStartSec;
                const double ttl = e.PinnedNearPlayer ? kRetainPlayerMaxSec : kRetainRecentViewSec;
                if (ageSec >= ttl)
                {
                    shouldDestroy = true;
                }
            }

            if (shouldDestroy)
            {
                if (destroyedThisFrame >= 1 && (NowMs() - cleanupStartMs) >= maxCleanupMs)
                {
                    break;
                }
                DestroyAndRemoveRetainedAt(i);
                ++destroyedThisFrame;
            }
        }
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

    static bool __fastcall Hook_ShouldQueueBunchesForActorGUID(void *netDriver, uint32_t actorNetGuid)
    {
        if (g_ForceQueueLatch)
        {
            g_ForceQueueLatch = false;

            if (g_RetainedCount > 0 && TryReclaimRetainedByGuid(actorNetGuid))
            {
                g_BypassedDeferInDispatch = true;
                return false;
            }

            // Static level-placed actors (odd NetGUID) don't call SpawnActor: never defer.
            if ((actorNetGuid & 1u) != 0u)
            {
                g_BypassedDeferInDispatch = true;
                return false;
            }

            // Peek exact spawn coordinates from the FInBunch bitstream:
            // Any object within 50m of the local character (always) or camera (when settled) loads in 1 frame.
            const int32_t profile = g_ActiveProfile.load(std::memory_order_relaxed);
            float sx = 0.0f, sy = 0.0f, sz = 0.0f;
            if (TryPeekSpawnLocationFromBunch(g_LatchBunch, g_LatchConn, actorNetGuid, &sx, &sy, &sz))
            {
                if (IsWithinInstantRadius(sx, sy, profile))
                {
                    g_BypassedDeferInDispatch = true;
                    g_InstantNearBypassed = true;
                    return false;
                }
                CacheQueuedPos(actorNetGuid, sx, sy);
            }

            return true;
        }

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

        *slotAddr = reinterpret_cast<void *>(&Hook_ShouldQueueBunchesForActorGUID);

        DWORD dummy = 0;
        VirtualProtect(slotAddr, sizeof(void *), oldProt, &dummy);
        return true;
    }

    static void ResetFrameBudgetsNow(double now)
    {
        g_LastFrameTotalNetMs = g_FrameNetSpawnMs + g_FrameModRebuildMs;
        g_LastFrameResetMs = now;
        g_PrevFrameHadBacklog = (g_FrameQueueDeferredCount > 0);
        g_PrevFrameHadMapBacklog = (g_FrameMapDeferredCount > 0);

        g_FrameNetSpawnMs = 0.0;
        g_FrameNetSpawnCount = 0;
        g_FrameMapSpawnCount = 0;
        g_FrameQueueDeferredCount = 0;
        g_FrameMapDeferredCount = 0;

        g_FrameModRebuildMs = 0.0;
        g_FrameModRebuildCount = 0;
    }

    static void ResetFrameBudgetsIfNeeded(void *netDriver)
    {
        const double now = NowMs();
        if (netDriver != g_LastDriverPtr)
        {
            g_LastDriverPtr = netDriver;
            g_FrameQueueDeferredCount = 0;
            g_FrameMapDeferredCount = 0;
            ResetFrameBudgetsNow(now);
            return;
        }

        if ((now - g_LastFrameResetMs) < 0.4)
        {
            return;
        }

        ResetFrameBudgetsNow(now);
    }

    static void __fastcall Hook_TickDispatch(void *netDriver, float deltaTime)
    {
        if (g_GameThreadId == 0)
        {
            g_GameThreadId = GetCurrentThreadId();
        }
        if (!g_ShuttingDown.load(std::memory_order_acquire) && GetCurrentThreadId() == g_GameThreadId)
        {
            void *serverConn = nullptr;
            if (SafeReadPtr(netDriver, kOff_Driver_ServerConnection, &serverConn) && serverConn)
            {
                float px = 0.0f, py = 0.0f, pz = 0.0f;
                if (SafeGetLocalPlayerPos(serverConn, &px, &py, &pz))
                {
                    g_PlayerX = px;
                    g_PlayerY = py;
                    g_HasPlayerPos = true;
                }
                else
                {
                    g_HasPlayerPos = false;
                }
            }
            ResetFrameBudgetsIfNeeded(netDriver);
            TickRetainedCacheCleanup(netDriver);
            if (g_Enabled.load(std::memory_order_acquire)) // TEMP F7 TOGGLE
            {
                EnsureDriverVtableHooked(netDriver);
            }
        }
        Orig_TickDispatch(netDriver, deltaTime);
    }

    static void __fastcall Hook_ReceivedBunch(void *actorChannel, void *inBunch)
    {
        if (!g_Enabled.load(std::memory_order_acquire) || // TEMP F7 TOGGLE
            g_ShuttingDown.load(std::memory_order_acquire) ||
            (g_GameThreadId != 0 && GetCurrentThreadId() != g_GameThreadId))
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

        const int32_t profile = g_ActiveProfile.load(std::memory_order_relaxed);
        const double budgetMs = GetActorSpawnBudgetMs(profile);
        const double dispatchBudgetMs = g_PrevFrameHadBacklog ? (budgetMs * 0.40) : budgetMs;

        const bool shouldDefer =
            (g_FrameNetSpawnCount >= 1 && g_FrameNetSpawnMs >= dispatchBudgetMs) &&
            EnsureDriverVtableHooked(driver);

        if (shouldDefer)
        {
            g_BypassedDeferInDispatch = false;
            g_InstantNearBypassed = false;
            g_LatchBunch = inBunch;
            g_LatchConn = conn;
            g_ForceQueueLatch = true;
            const double t0 = NowMs();
            Orig_ReceivedBunch(actorChannel, inBunch);
            const double elapsedMs = NowMs() - t0;
            g_ForceQueueLatch = false;
            g_LatchBunch = nullptr;
            g_LatchConn = nullptr;

            if (!g_BypassedDeferInDispatch)
            {
                ++g_FrameQueueDeferredCount;
            }
            else if (g_InstantNearBypassed)
            {
                // Charge instant nearby spawns to frame time so distant >50m spawns wait cleanly for next frame.
                g_FrameNetSpawnMs += elapsedMs;
                ++g_FrameNetSpawnCount;
            }
            return;
        }

        const double t0 = NowMs();
        Orig_ReceivedBunch(actorChannel, inBunch);
        const double elapsedMs = NowMs() - t0;

        if (g_RetainedCount > 0)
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
        if (!g_Enabled.load(std::memory_order_acquire) || // TEMP F7 TOGGLE
            g_ShuttingDown.load(std::memory_order_acquire) ||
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

        if (g_RetainedCount > 0 && guid != 0 && FindRetainedByGuid(guid) >= 0)
        {
            TryReclaimRetainedByGuid(guid);
            EraseQueuedPos(guid);
            return Orig_ProcessQueuedBunches(actorChannel);
        }

        // Force instant 1-frame loading if this queued object is now within 50m (player always, camera when settled).
        const int32_t profile = g_ActiveProfile.load(std::memory_order_relaxed);
        float qx = 0.0f, qy = 0.0f;
        if (guid != 0 && LookupQueuedPos(guid, &qx, &qy) && IsWithinInstantRadius(qx, qy, profile))
        {
            EraseQueuedPos(guid);
            const double t0 = NowMs();
            const bool res = Orig_ProcessQueuedBunches(actorChannel);
            g_FrameNetSpawnMs += (NowMs() - t0);
            ++g_FrameNetSpawnCount;
            return res;
        }

        int32_t chIndex = 0;
        SafeReadI32(actorChannel, kOff_Chan_ChIndex, &chIndex);
        const bool isKeepMapChannel = (chIndex < 0);

        const double budgetMs = GetActorSpawnBudgetMs(profile);
        const bool isUrgent = (queuedBefore >= 16);

        bool shouldDefer = false;
        if (!isUrgent)
        {
            if (isKeepMapChannel)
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
            if (isKeepMapChannel)
            {
                ++g_FrameMapSpawnCount;
            }
        }

        return res;
    }

    static bool TryRetainStructureOnRelevancyClose(void *actorChannel, void *actor, void *conn, void *driver, uint32_t actorGuid)
    {
        if (!Engine_ActorDestroy || !g_GUObjectChunksPtr || !g_GUObjectNumElementsPtr || !g_FNamePoolBase)
        {
            return false;
        }
        if (!actor || actorGuid == 0 || !IsRetainableStructure(actor))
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

        float px = 0.0f, py = 0.0f, pz = 0.0f;
        const bool hasPlayer = SafeGetLocalPlayerPos(conn, &px, &py, &pz);
        const float retainRadCm = kRetainAroundPlayerRadiusM * 100.0f;
        const bool nearPlayer = hasPlayer && (Dist2DSq(ax, ay, px, py) <= retainRadCm * retainRadCm);

        // If camera is already back at the player character, skip caching newly-closing distant structures.
        const bool cameraBackAtPlayer =
            (g_ActiveProfile.load(std::memory_order_relaxed) == 0) && hasPlayer && g_HasCameraPos &&
            (Dist2DSq(g_CamX, g_CamY, px, py) <= kCameraBackAtPlayerCm * kCameraBackAtPlayerCm);
        if (!nearPlayer && cameraBackAtPlayer && g_HasCameraPos &&
            Dist2DSq(ax, ay, g_CamX, g_CamY) > kFarReleaseCm * kFarReleaseCm)
        {
            return false;
        }

        const double nowSec = NowSec();
        int32_t slot = FindRetainedByGuid(actorGuid);
        if (slot < 0)
        {
            int32_t nonPlayerCount = 0;
            int32_t oldestNonPlayerIdx = -1;
            double oldestNonPlayerTime = 1.0e30;
            for (int32_t i = 0; i < g_RetainedCount; ++i)
            {
                if (!g_Retained[i].PinnedNearPlayer)
                {
                    ++nonPlayerCount;
                    if (g_Retained[i].RetainStartSec < oldestNonPlayerTime)
                    {
                        oldestNonPlayerTime = g_Retained[i].RetainStartSec;
                        oldestNonPlayerIdx = i;
                    }
                }
            }

            if (!nearPlayer && nonPlayerCount >= kMaxNonPlayerRetained)
            {
                if (oldestNonPlayerIdx < 0) return false;
                DestroyAndRemoveRetainedAt(oldestNonPlayerIdx);
                slot = g_RetainedCount++;
            }
            else if (g_RetainedCount < g_MaxRetainedActors)
            {
                slot = g_RetainedCount++;
            }
            else
            {
                if (oldestNonPlayerIdx < 0) return false;
                DestroyAndRemoveRetainedAt(oldestNonPlayerIdx);
                slot = g_RetainedCount++;
            }
        }

        RetainedActorEntry &e = g_Retained[slot];
        e.NetGuid = actorGuid;
        e.Actor = actor;
        e.InternalIndex = internalIndex;
        e.SerialNumber = item.SerialNumber;
        e.Driver = driver;
        e.PosX = ax;
        e.PosY = ay;
        e.PosZ = az;
        e.PinnedNearPlayer = nearPlayer;
        e.RetainStartSec = nowSec;
        e.UnverifiedSinceSec = -1.0;
        e.FarSinceSec = -1.0;

        SafeSetBitU8(actorChannel, kOff_Chan_Flags30, 0x04u);
        return true;
    }

    static bool __fastcall Hook_ActorChannelCleanUp(void *actorChannel, bool bForDestroy, uint8_t closeReason)
    {
        const bool onGameThread = (g_GameThreadId == 0 || GetCurrentThreadId() == g_GameThreadId);

        // Immediately drop from retention cache if server closed for Destroyed / LevelUnloaded / TearOff.
        if (onGameThread && g_RetainedCount > 0 &&
            (bForDestroy || (closeReason != kCloseReason_Relevancy && closeReason != kCloseReason_Dormancy)))
        {
            uint32_t closingGuid = 0;
            if (SafeReadU32(actorChannel, kOff_Chan_ActorNetGuid, &closingGuid) && closingGuid != 0)
            {
                const int32_t idx = FindRetainedByGuid(closingGuid);
                if (idx >= 0)
                {
                    RemoveRetainedAt(idx);
                }
            }
        }

        if (!bForDestroy && onGameThread &&
            g_Enabled.load(std::memory_order_acquire) && // TEMP F7 TOGGLE
            !g_ShuttingDown.load(std::memory_order_acquire))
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
                    (closeReason == kCloseReason_Relevancy || closeReason == kCloseReason_LevelUnloaded) &&
                    !KeepProcessingMapContains(conn, actorGuid))
                {
                    EraseQueuedPos(actorGuid);
                    return Orig_ActorChannelCleanUp(actorChannel, true, closeReason);
                }

                if (actor != nullptr && queuedNum == 0 &&
                    closeReason == kCloseReason_Relevancy &&
                    TryRetainStructureOnRelevancyClose(actorChannel, actor, conn, driver, actorGuid))
                {
                    return Orig_ActorChannelCleanUp(actorChannel, false, kCloseReason_Dormancy);
                }
            }
        }

        return Orig_ActorChannelCleanUp(actorChannel, bForDestroy, closeReason);
    }

    static bool __fastcall Hook_ExecuteIfSafeWorldTick(void *delegateInst, void *world, int32_t tickType, float deltaSeconds)
    {
        if (!g_Enabled.load(std::memory_order_acquire) || // TEMP F7 TOGGLE
            g_ShuttingDown.load(std::memory_order_acquire) ||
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

        const int32_t profile = g_ActiveProfile.load(std::memory_order_relaxed);

        // Instant 1-frame modification rebuild for nearby structures (<= 50m from player always, or camera when settled)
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
                if (SafeReadActorWorldPos(item.Object, &ax, &ay, &az) && IsWithinInstantRadius(ax, ay, profile))
                {
                    isNearActor = true;
                }
            }
        }

        const double modBudgetMs = GetModRebuildBudgetMs(profile);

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

    static const char *kSig_FNameToString =
        "48 89 5C 24 18 48 89 74 24 20 57 48 83 EC 30 8B 01 48 8B F1 44 8B 49 04 8B F8 C1 EF 10 48 8B DA 0F B7 C8 89 4C 24 44";

    bool InstallHooks(HMODULE exeModule, int32_t maxRetainedActors)
    {
        if (g_HooksInstalled || !exeModule) return g_HooksInstalled;

        if (maxRetainedActors < 256) maxRetainedActors = 256;
        if (maxRetainedActors > kRetainedStorageCap) maxRetainedActors = kRetainedStorageCap;
        g_MaxRetainedActors = maxRetainedActors;

        NowMs();

        const uintptr_t addrTickDispatch = HookEngine::PatternScanModule(exeModule, kSig_SteamSocketsTickDispatch);
        const uintptr_t addrReceivedBunch = HookEngine::PatternScanModule(exeModule, kSig_ActorChannelReceivedBunch);
        const uintptr_t addrProcessQueued = HookEngine::PatternScanModule(exeModule, kSig_ActorChannelProcessQueuedBunches);
        const uintptr_t addrCleanUp = HookEngine::PatternScanModule(exeModule, kSig_ActorChannelCleanUp);
        const uintptr_t addrWorldExecIfSafe = HookEngine::PatternScanModule(exeModule, kSig_WorldDelegateExecuteIfSafe);
        const uintptr_t addrModUpdate = HookEngine::PatternScanModule(exeModule, kSig_BuildableDeferredModUpdate);
        const uintptr_t addrActorDestroy = HookEngine::PatternScanModule(exeModule, kSig_ActorDestroy);
        const uintptr_t addrFNameToString = HookEngine::PatternScanModule(exeModule, kSig_FNameToString);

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
        g_RetainedCount = 0;
    }

    void SetEnabled(bool enabled) // TEMP F7 TOGGLE
    {
        g_Enabled.store(enabled, std::memory_order_release);
    }

    void SetActiveProfile(int32_t activeProfile)
    {
        g_ActiveProfile.store(activeProfile, std::memory_order_release);
    }

    void SetGameThreadId(DWORD tid)
    {
        if (tid != 0 && g_GameThreadId == 0)
        {
            g_GameThreadId = tid;
        }
    }

    void NotifyCameraAndFrame(float camX, float camY, float camZ, float lastFrameMs)
    {
        if (g_GameThreadId != 0 && GetCurrentThreadId() != g_GameThreadId)
        {
            return;
        }

        g_CamX = camX;
        g_CamY = camY;
        g_CamZ = camZ;
        g_HasCameraPos = true;

        if (lastFrameMs > 1.0f && lastFrameMs < 50.0f)
        {
            double estBase = static_cast<double>(lastFrameMs) - g_LastFrameTotalNetMs;
            if (estBase < 2.0) estBase = 2.0;
            if (estBase > 14.0) estBase = 14.0;
            g_BaseFrameMs = g_BaseFrameMs * 0.90 + estBase * 0.10;
        }

        const double now = NowMs();
        if ((now - g_LastFrameResetMs) >= 50.0)
        {
            ResetFrameBudgetsNow(now);
        }
    }

    bool IsActive()
    {
        return g_HooksInstalled && g_Enabled.load(std::memory_order_acquire) && !g_ShuttingDown.load(std::memory_order_acquire);
    }
} // namespace NetBudget
