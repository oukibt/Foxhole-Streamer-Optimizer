#include <Windows.h>
#include <dxgi.h>
#include <stdint.h>
#include <math.h>
#include <atomic>

#include "hook.h"
#include "net_budget.h"
// #include "map_opt.h"

static constexpr float kAnchorRetentionSec = 10.0f;
static constexpr float kAnchorBoost = 0.85f;
static constexpr float kFastPanSpeedMps = 18.0f;
static constexpr float kPanSettleDelayMs = 80.0f;
static constexpr float kAircraftAltitudeDeltaM = 30.0f;
static constexpr float kAircraftSustainedSpeedMps = 26.0f;
static constexpr float kAircraftExitDelaySec = 2.0f;
static constexpr float kMaxGCDeferSec = 10.0f;

struct HardwareProfile
{
    int32_t StreamingPoolSizeMB = 2560;
    int32_t MaxTempMemoryMB = 256;
    int32_t MaxRetainedActors = 768;
};

static HardwareProfile g_HwProfile = {};

enum StreamProfile : int32_t
{
    kProfileSettled = 0,
    kProfileFastPan = 1,
    kProfileAircraft = 2
};

static std::atomic<int32_t> g_ActiveProfile{kProfileSettled};

static bool QueryBestGpuVramMB(uint64_t &outEffectiveVramMB)
{
    outEffectiveVramMB = 0;

    bool loadedByUs = false;
    HMODULE hDxgi = GetModuleHandleW(L"dxgi.dll");
    if (!hDxgi)
    {
        hDxgi = LoadLibraryW(L"dxgi.dll");
        loadedByUs = (hDxgi != nullptr);
    }
    if (!hDxgi) return false;

    using FnCreateDXGIFactory1 = HRESULT(WINAPI *)(REFIID, void **);
    auto fnCreate = reinterpret_cast<FnCreateDXGIFactory1>(GetProcAddress(hDxgi, "CreateDXGIFactory1"));
    if (!fnCreate)
    {
        if (loadedByUs) FreeLibrary(hDxgi);
        return false;
    }

    static const GUID kIID_IDXGIFactory1 = {
        0x770aae78, 0xf26f, 0x4dba, {0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87}};

    IDXGIFactory1 *factory = nullptr;
    if (FAILED(fnCreate(kIID_IDXGIFactory1, reinterpret_cast<void **>(&factory))) || !factory)
    {
        if (loadedByUs) FreeLibrary(hDxgi);
        return false;
    }

    uint64_t maxDedicatedMB = 0;
    uint64_t maxSharedMB = 0;
    bool foundHardwareAdapter = false;

    for (UINT i = 0;; ++i)
    {
        IDXGIAdapter1 *adapter = nullptr;
        if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND) break;
        if (!adapter) continue;

        DXGI_ADAPTER_DESC1 desc = {};
        if (SUCCEEDED(adapter->GetDesc1(&desc)))
        {
            if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0)
            {
                foundHardwareAdapter = true;
                const uint64_t dedMB = static_cast<uint64_t>(desc.DedicatedVideoMemory) / (1024ULL * 1024ULL);
                const uint64_t shdMB = static_cast<uint64_t>(desc.SharedSystemMemory) / (1024ULL * 1024ULL);
                if (dedMB > maxDedicatedMB) maxDedicatedMB = dedMB;
                if (shdMB > maxSharedMB) maxSharedMB = shdMB;
            }
        }
        adapter->Release();
    }

    factory->Release();
    if (loadedByUs) FreeLibrary(hDxgi);

    if (!foundHardwareAdapter) return false;

    if (maxDedicatedMB >= 1024ULL)
    {
        outEffectiveVramMB = maxDedicatedMB;
    }
    else
    {
        const uint64_t estIgpu = maxSharedMB / 2ULL;
        outEffectiveVramMB = (estIgpu > 2048ULL) ? 2048ULL : estIgpu;
    }
    return true;
}

static HardwareProfile DetectHardwareProfile()
{
    HardwareProfile hw = {};

    uint64_t vramMB = 0;
    if (QueryBestGpuVramMB(vramMB))
    {
        if (vramMB >= 15000ULL) // 16 GB+ VRAM
        {
            hw.StreamingPoolSizeMB = 8192;
            hw.MaxTempMemoryMB = 512;
            hw.MaxRetainedActors = 1024;
        }
        else if (vramMB >= 10500ULL) // 10-12 GB VRAM
        {
            hw.StreamingPoolSizeMB = 6144;
            hw.MaxTempMemoryMB = 384;
            hw.MaxRetainedActors = 1024;
        }
        else if (vramMB >= 7200ULL) // 8 GB VRAM
        {
            hw.StreamingPoolSizeMB = 4096;
            hw.MaxTempMemoryMB = 320;
            hw.MaxRetainedActors = 1024;
        }
        else if (vramMB >= 5200ULL) // 6 GB VRAM
        {
            hw.StreamingPoolSizeMB = 2560;
            hw.MaxTempMemoryMB = 256;
            hw.MaxRetainedActors = 768;
        }
        else if (vramMB >= 3500ULL) // 4 GB VRAM
        {
            hw.StreamingPoolSizeMB = 1536;
            hw.MaxTempMemoryMB = 192;
            hw.MaxRetainedActors = 512;
        }
        else // <= 3 GB VRAM / iGPU
        {
            hw.StreamingPoolSizeMB = 1024;
            hw.MaxTempMemoryMB = 128;
            hw.MaxRetainedActors = 512;
        }
    }

    // 2. System RAM safety clamps (prevents OS paging on 8-16 GB RAM PCs)
    MEMORYSTATUSEX ms = {};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms))
    {
        const uint64_t ramMB = ms.ullTotalPhys / (1024ULL * 1024ULL);
        if (ramMB < 10240ULL) // <= 8 GB RAM
        {
            if (hw.StreamingPoolSizeMB > 2048) hw.StreamingPoolSizeMB = 2048;
            if (hw.MaxTempMemoryMB > 192) hw.MaxTempMemoryMB = 192;
            if (hw.MaxRetainedActors > 512) hw.MaxRetainedActors = 512;
        }
        else if (ramMB < 18432ULL) // 12-16 GB RAM
        {
            if (hw.StreamingPoolSizeMB > 4096) hw.StreamingPoolSizeMB = 4096;
            if (hw.MaxTempMemoryMB > 320) hw.MaxTempMemoryMB = 320;
            if (hw.MaxRetainedActors > 768) hw.MaxRetainedActors = 768;
        }
    }

    return hw;
}

static constexpr uint32_t kECVF_SetByConsole = 0x0A000000u;
static constexpr uint64_t kNullWeakObjectPtr = 0x00000000FFFFFFFFULL; // FWeakObjectPtr{ INDEX_NONE (-1), 0 }

using FnSetupConsoleSingleton = void(__fastcall *)();
static FnSetupConsoleSingleton Engine_SetupConsoleSingleton = nullptr;
static void **g_ConsoleManagerSingletonPtr = nullptr;

static void *GetEngineConsoleManager()
{
    if (!g_ConsoleManagerSingletonPtr) return nullptr;
    void *mgr = *g_ConsoleManagerSingletonPtr;
    if (!mgr && Engine_SetupConsoleSingleton)
    {
        Engine_SetupConsoleSingleton();
        mgr = *g_ConsoleManagerSingletonPtr;
    }
    return mgr;
}

static void *FindEngineCVar(const wchar_t *name)
{
    if (!name) return nullptr;
    __try
    {
        void *mgr = GetEngineConsoleManager();
        if (!mgr) return nullptr;

        void **vtbl = *reinterpret_cast<void ***>(mgr);
        if (!vtbl || !vtbl[22]) return nullptr; // +0xB0: FindConsoleVariable

        auto fnFind = reinterpret_cast<void *(__fastcall *)(void *, const wchar_t *, bool)>(vtbl[22]);
        return fnFind(mgr, name, true);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return nullptr;
    }
}

static void CVarSetString(void *cvar, const wchar_t *valStr)
{
    if (!cvar) return;

    void **vtbl = *reinterpret_cast<void ***>(cvar);
    if (!vtbl || !vtbl[16]) return; // +0x80: Set(const TCHAR*, EConsoleVariableFlags)

    reinterpret_cast<void(__fastcall *)(void *, const wchar_t *, uint32_t)>(vtbl[16])(cvar, valStr, kECVF_SetByConsole);
}

// --- TEMP F7 TOGGLE ---
static std::atomic<bool> g_Enabled{true};

static void PollF7Toggle()
{
    static bool s_PrevDown = false;
    const bool down = (GetAsyncKeyState(VK_F7) & 0x8000) != 0;
    if (down && !s_PrevDown)
    {
        HWND fg = GetForegroundWindow();
        DWORD pid = 0;
        if (fg) GetWindowThreadProcessId(fg, &pid);
        if (pid == GetCurrentProcessId())
        {
            const bool next = !g_Enabled.load(std::memory_order_acquire);
            g_Enabled.store(next, std::memory_order_release);
            NetBudget::SetEnabled(next);
        }
    }
    s_PrevDown = down;
}

static int32_t CVarGetInt(void *cvar)
{
    void **vtbl = *reinterpret_cast<void ***>(cvar);
    return reinterpret_cast<int32_t(__fastcall *)(void *)>(vtbl[18])(cvar);
}

static void CVarSetInt(void *cvar, int32_t value)
{
    if (!cvar) return;
    wchar_t buf[16];
    int pos = 0;
    uint32_t v = 0;
    if (value < 0)
    {
        buf[pos++] = L'-';
        v = static_cast<uint32_t>(-value);
    }
    else
    {
        v = static_cast<uint32_t>(value);
    }
    wchar_t digits[12];
    int dlen = 0;
    do
    {
        digits[dlen++] = static_cast<wchar_t>(L'0' + (v % 10u));
        v /= 10u;
    } while (v > 0);
    while (dlen > 0) buf[pos++] = digits[--dlen];
    buf[pos] = L'\0';
    CVarSetString(cvar, buf);
}

struct ToggleCVar
{
    void *Ptr;
    int32_t OrigInt;
    int32_t ModInt;
};

static ToggleCVar g_CVars[20] = {};
static int g_CVarCount = 0;
static bool g_CVarsCaptured = false;
static int g_LastCVarState = -1; // -1=init, 0=vanilla, 1=mod

static void AddCVarInt(const wchar_t *name, int32_t modVal)
{
    if (g_CVarCount >= 20) return;
    void *p = FindEngineCVar(name);
    if (!p) return;
    g_CVars[g_CVarCount++] = {p, CVarGetInt(p), modVal};
}

static void SyncEngineCVarsImpl(bool enabled)
{
    if (!g_CVarsCaptured)
    {
        g_CVarsCaptured = true;
        AddCVarInt(L"r.Streaming.PoolSize", g_HwProfile.StreamingPoolSizeMB);
        AddCVarInt(L"r.Streaming.LimitPoolSizeToVRAM", 1);
        AddCVarInt(L"r.Streaming.MaxTempMemoryAllowed", g_HwProfile.MaxTempMemoryMB);
        AddCVarInt(L"r.Streaming.PrioritizeMeshLODRetention", 1);
        if (NetBudget::IsActive()) AddCVarInt(L"net.ProcessQueuedBunchesMillisecondLimit", 60);
        AddCVarInt(L"net.ActorChannelPool", 1);
        AddCVarInt(L"s.ForceGCAfterLevelStreamedOut", 0);
        AddCVarInt(L"s.ContinuouslyIncrementalGCWhileLevelsPendingPurge", 1);
        AddCVarInt(L"gc.IncrementalBeginDestroyEnabled", 1);
        AddCVarInt(L"gc.FlushStreamingOnGC", 0);
    }

    const int target = enabled ? 1 : 0;
    if (g_LastCVarState == target) return;
    g_LastCVarState = target;

    for (int i = 0; i < g_CVarCount; ++i)
    {
        CVarSetInt(g_CVars[i].Ptr, enabled ? g_CVars[i].ModInt : g_CVars[i].OrigInt);
    }
}

static void SyncEngineCVarsOnGameThread(bool enabled)
{
    if (g_LastCVarState == (enabled ? 1 : 0)) return;
    __try
    {
        SyncEngineCVarsImpl(enabled);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
}
// --- END TEMP F7 TOGGLE ---

struct FVector3f
{
    float X;
    float Y;
    float Z;
};

using FnAddViewInformation = void(__fastcall *)(
    void *thisCollection,
    const FVector3f *viewOrigin,
    float screenSize,
    float fovScreenSize,
    float boostFactor,
    bool bOverrideLocation,
    float duration,
    uint64_t actorToBoostPtr);

using FnGetTimeBetweenGCPasses = float(__fastcall *)(void *thisEngine);

static FnAddViewInformation Orig_AddViewInformation = nullptr;
static FnGetTimeBetweenGCPasses Orig_GetTimeBetweenGCPasses = nullptr;

static LARGE_INTEGER g_QpcFreq = {};
static LARGE_INTEGER g_LastFrameQpc = {};
static bool g_HasPrevView = false;
static FVector3f g_PrevViewOrigin = {};
static FVector3f g_HomeAnchorOrigin = {};
static bool g_HasHomeAnchor = false;
static double g_LastHomeAnchorTimeSec = -100.0;
static double g_TotalTimeSec = 0.0;
static double g_LastFastPanTimeSec = -100.0;
static double g_FastPanStartSec = -100.0;
static float g_SmoothedSpeedMps = 0.0f;
static float g_SmoothedHorizSpeedMps = 0.0f;

static bool g_HasGroundBaselineZ = false;
static float g_GroundBaselineZ = 0.0f;
static double g_StationaryHighSec = 0.0;
static double g_SustainedFlightSec = 0.0;
static double g_LastAircraftTriggerSec = -100.0;
static bool g_WasInAircraftMode = false;

static float Dist3D(const FVector3f &a, const FVector3f &b)
{
    const float dx = a.X - b.X;
    const float dy = a.Y - b.Y;
    const float dz = a.Z - b.Z;
    return sqrtf(dx * dx + dy * dy + dz * dz);
}

static float Dist2D(const FVector3f &a, const FVector3f &b)
{
    const float dx = a.X - b.X;
    const float dy = a.Y - b.Y;
    return sqrtf(dx * dx + dy * dy);
}

static bool IsValidOrigin(const FVector3f *v)
{
    if (!v) return false;
    return (fabsf(v->X) < 1.0e8f) && (fabsf(v->Y) < 1.0e8f) && (fabsf(v->Z) < 1.0e8f);
}

static void __fastcall Hook_AddViewInformation(
    void *thisCollection,
    const FVector3f *viewOrigin,
    float screenSize,
    float fovScreenSize,
    float boostFactor,
    bool bOverrideLocation,
    float duration,
    uint64_t actorToBoostPtr)
{
    static thread_local bool s_InHook = false;
    if (s_InHook || bOverrideLocation || duration > 0.0f || !IsValidOrigin(viewOrigin))
    {
        Orig_AddViewInformation(thisCollection, viewOrigin, screenSize, fovScreenSize, boostFactor, bOverrideLocation, duration, actorToBoostPtr);
        return;
    }

    s_InHook = true;

    LARGE_INTEGER nowQpc = {};
    QueryPerformanceCounter(&nowQpc);
    if (g_QpcFreq.QuadPart == 0)
    {
        QueryPerformanceFrequency(&g_QpcFreq);
    }

    float dtSec = 0.0f;
    if (g_LastFrameQpc.QuadPart != 0 && g_QpcFreq.QuadPart > 0)
    {
        dtSec = static_cast<float>(static_cast<double>(nowQpc.QuadPart - g_LastFrameQpc.QuadPart) / static_cast<double>(g_QpcFreq.QuadPart));
    }

    const bool isNewFrame = (g_LastFrameQpc.QuadPart == 0) || (dtSec >= 0.00025f);
    if (isNewFrame)
    {
        PollF7Toggle(); // TEMP F7 TOGGLE
        const bool enabled = g_Enabled.load(std::memory_order_acquire); // TEMP F7 TOGGLE

        NetBudget::SetGameThreadId(GetCurrentThreadId());
        NetBudget::NotifyCameraAndFrame(viewOrigin->X, viewOrigin->Y, viewOrigin->Z, dtSec * 1000.0f);

        g_LastFrameQpc = nowQpc;
        if (dtSec > 0.0f && dtSec < 5.0f)
        {
            g_TotalTimeSec += dtSec;
        }

        if (!enabled) // TEMP F7 TOGGLE
        {
            SyncEngineCVarsOnGameThread(false);
            s_InHook = false;
            Orig_AddViewInformation(thisCollection, viewOrigin, screenSize, fovScreenSize, boostFactor, bOverrideLocation, duration, actorToBoostPtr);
            return;
        }

        float rawSpeedMps = 0.0f;
        float rawHorizMps = 0.0f;
        float vertSpeedMps = 0.0f;
        bool teleported = false;

        if (g_HasPrevView && dtSec > 0.0002f && dtSec < 1.0f)
        {
            const float stepMeters = Dist3D(*viewOrigin, g_PrevViewOrigin) * 0.01f;
            if (stepMeters > 350.0f)
            {
                teleported = true;
                g_SmoothedSpeedMps = 0.0f;
                g_SmoothedHorizSpeedMps = 0.0f;
                g_HomeAnchorOrigin = *viewOrigin;
                g_HasHomeAnchor = true;
                g_LastHomeAnchorTimeSec = -100.0;
                g_GroundBaselineZ = viewOrigin->Z;
                g_HasGroundBaselineZ = true;
                g_SustainedFlightSec = 0.0;
                g_StationaryHighSec = 0.0;
            }
            else
            {
                rawSpeedMps = stepMeters / dtSec;
                rawHorizMps = (Dist2D(*viewOrigin, g_PrevViewOrigin) * 0.01f) / dtSec;
                vertSpeedMps = ((viewOrigin->Z - g_PrevViewOrigin.Z) * 0.01f) / dtSec;

                const float alpha = (rawSpeedMps > g_SmoothedSpeedMps) ? 0.55f : 0.45f;
                g_SmoothedSpeedMps = g_SmoothedSpeedMps + (rawSpeedMps - g_SmoothedSpeedMps) * alpha;
                const float alphaH = (rawHorizMps > g_SmoothedHorizSpeedMps) ? 0.50f : 0.42f;
                g_SmoothedHorizSpeedMps = g_SmoothedHorizSpeedMps + (rawHorizMps - g_SmoothedHorizSpeedMps) * alphaH;
            }
        }
        g_PrevViewOrigin = *viewOrigin;
        g_HasPrevView = true;

        if (!g_HasGroundBaselineZ)
        {
            g_GroundBaselineZ = viewOrigin->Z;
            g_HasGroundBaselineZ = true;
        }
        else if (!teleported && dtSec > 0.0f && dtSec < 1.0f)
        {
            const float deltaZcm = viewOrigin->Z - g_GroundBaselineZ;
            if (deltaZcm < 0.0f)
            {
                const float downAlpha = fminf(1.0f, dtSec * 3.0f);
                g_GroundBaselineZ += deltaZcm * downAlpha;
                g_StationaryHighSec = 0.0;
            }
            else if (g_SmoothedHorizSpeedMps < 14.0f && vertSpeedMps < 2.5f && deltaZcm < 1800.0f)
            {
                const float upAlpha = fminf(1.0f, dtSec * 0.65f);
                g_GroundBaselineZ += deltaZcm * upAlpha;
                g_StationaryHighSec = 0.0;
            }
            else if (g_SmoothedHorizSpeedMps < 8.0f && fabsf(vertSpeedMps) < 0.8f)
            {
                g_StationaryHighSec += dtSec;
                if (g_StationaryHighSec >= 3.5)
                {
                    const float settleAlpha = fminf(1.0f, dtSec * 0.8f);
                    g_GroundBaselineZ += deltaZcm * settleAlpha;
                }
            }
            else
            {
                g_StationaryHighSec = 0.0;
            }
        }

        const float altAboveGroundM = (viewOrigin->Z - g_GroundBaselineZ) * 0.01f;

        if (!teleported && dtSec > 0.0f && dtSec < 1.0f)
        {
            if (g_SmoothedHorizSpeedMps >= kAircraftSustainedSpeedMps)
            {
                g_SustainedFlightSec += dtSec;
            }
            else
            {
                g_SustainedFlightSec = fmax(0.0, g_SustainedFlightSec - dtSec * 1.5);
            }
        }

        const float distFromHomeM = g_HasHomeAnchor ? (Dist2D(*viewOrigin, g_HomeAnchorOrigin) * 0.01f) : 0.0f;
        const bool highAltitudeNow = (altAboveGroundM >= kAircraftAltitudeDeltaM);
        const bool sustainedFlightNow = (g_SustainedFlightSec >= 1.8 && distFromHomeM >= 160.0f);

        bool inAircraft = g_WasInAircraftMode;
        if (highAltitudeNow || sustainedFlightNow)
        {
            g_LastAircraftTriggerSec = g_TotalTimeSec;
            inAircraft = true;
        }
        else if (inAircraft)
        {
            if ((g_TotalTimeSec - g_LastAircraftTriggerSec) >= static_cast<double>(kAircraftExitDelaySec))
            {
                inAircraft = false;
                g_HomeAnchorOrigin = *viewOrigin;
                g_HasHomeAnchor = true;
                g_LastHomeAnchorTimeSec = -100.0;
            }
        }
        g_WasInAircraftMode = inAircraft;

        int32_t nextProfile = kProfileSettled;
        if (inAircraft)
        {
            nextProfile = kProfileAircraft;
        }
        else
        {
            const bool prevFastPan = (g_ActiveProfile.load(std::memory_order_relaxed) == kProfileFastPan);
            if (g_SmoothedSpeedMps >= kFastPanSpeedMps)
            {
                if (!prevFastPan)
                {
                    g_FastPanStartSec = g_TotalTimeSec;
                }
                g_LastFastPanTimeSec = g_TotalTimeSec;
                nextProfile = kProfileFastPan;
            }
            else if (prevFastPan)
            {
                if ((g_TotalTimeSec - g_LastFastPanTimeSec) < static_cast<double>(kPanSettleDelayMs) * 0.001)
                {
                    nextProfile = kProfileFastPan;
                }
                else
                {
                    nextProfile = kProfileSettled;
                }
            }
        }

        g_ActiveProfile.store(nextProfile, std::memory_order_release);
        NetBudget::SetActiveProfile(nextProfile);
        SyncEngineCVarsOnGameThread(true); // TEMP F7 TOGGLE

        if (!inAircraft)
        {
            if (g_SmoothedSpeedMps < kFastPanSpeedMps * 0.95f &&
                (!g_HasHomeAnchor || Dist3D(*viewOrigin, g_HomeAnchorOrigin) * 0.01f < 35.0f))
            {
                g_HomeAnchorOrigin = *viewOrigin;
                g_HasHomeAnchor = true;
            }
            else if (!g_HasHomeAnchor)
            {
                g_HomeAnchorOrigin = *viewOrigin;
                g_HasHomeAnchor = true;
            }

            // Only drop a single non-stacking home VRAM anchor while actually looking away from home
            // (0 anchors while standing still -> zero idle streaming overhead!).
            const float distHome3D = g_HasHomeAnchor ? (Dist3D(*viewOrigin, g_HomeAnchorOrigin) * 0.01f) : 0.0f;
            if (g_HasHomeAnchor &&
                (nextProfile == kProfileFastPan || distHome3D >= 25.0f) &&
                (g_TotalTimeSec - g_LastHomeAnchorTimeSec) >= 9.0)
            {
                Orig_AddViewInformation(thisCollection, &g_HomeAnchorOrigin, screenSize, fovScreenSize,
                                        boostFactor * kAnchorBoost, false, kAnchorRetentionSec, kNullWeakObjectPtr);
                g_LastHomeAnchorTimeSec = g_TotalTimeSec;
            }
        }
    }

    s_InHook = false;
    Orig_AddViewInformation(thisCollection, viewOrigin, screenSize, fovScreenSize, boostFactor, bOverrideLocation, duration, actorToBoostPtr);
}

static float __fastcall Hook_GetTimeBetweenGCPasses(void *thisEngine)
{
    const float baseInterval = Orig_GetTimeBetweenGCPasses(thisEngine);

    if (!g_Enabled.load(std::memory_order_acquire) || // TEMP F7 TOGGLE
        g_ActiveProfile.load(std::memory_order_acquire) != kProfileFastPan)
    {
        return baseInterval;
    }

    const double continuousPanSec = g_TotalTimeSec - g_FastPanStartSec;
    if (continuousPanSec >= 0.0 && continuousPanSec < static_cast<double>(kMaxGCDeferSec))
    {
        return baseInterval + kMaxGCDeferSec;
    }

    return baseInterval;
}

static const char *kSig_ConsoleManagerGet =
    "48 83 EC 38 48 83 3D ?? ?? ?? ?? 00 0F 85 3A 01 00 00 B9 F8 00 00 00 48 89 7C 24 30";

static const char *kSig_AddViewInformation =
    "48 8B C4 56 48 81 EC A0 00 00 00 F3 0F 10 02 48 8B F2 F3 0F 10 0D ?? ?? ?? ?? 0F 29 70 E8";

static const char *kSig_GetTimeBetweenGCPasses =
    "48 81 EC C8 00 00 00 F3 0F 10 05 ?? ?? ?? ?? 0F 57 C9 0F 2F C1 0F 29 BC 24 A0 00 00 00";

static DWORD WINAPI ModInitThread(LPVOID)
{
    g_HwProfile = DetectHardwareProfile();

    HMODULE exe = GetModuleHandleW(nullptr);
    if (!exe) return 0;

    const uintptr_t addrSetupSingleton = HookEngine::PatternScanModule(exe, kSig_ConsoleManagerGet);
    const uintptr_t addrAddViewInfo = HookEngine::PatternScanModule(exe, kSig_AddViewInformation);
    const uintptr_t addrGetGCInterval = HookEngine::PatternScanModule(exe, kSig_GetTimeBetweenGCPasses);

    if (!addrSetupSingleton || !addrAddViewInfo)
    {
        return 1;
    }

    const int32_t singletonDisp = *reinterpret_cast<const int32_t *>(addrSetupSingleton + 7);
    g_ConsoleManagerSingletonPtr = reinterpret_cast<void **>(addrSetupSingleton + 12 + static_cast<intptr_t>(singletonDisp));
    Engine_SetupConsoleSingleton = reinterpret_cast<FnSetupConsoleSingleton>(addrSetupSingleton);

    NetBudget::InstallHooks(exe, g_HwProfile.MaxRetainedActors);

    if (addrGetGCInterval)
    {
        HookEngine::InstallHook(
            reinterpret_cast<void *>(addrGetGCInterval),
            reinterpret_cast<void *>(&Hook_GetTimeBetweenGCPasses),
            reinterpret_cast<void **>(&Orig_GetTimeBetweenGCPasses));
    }

    HookEngine::InstallHook(
        reinterpret_cast<void *>(addrAddViewInfo),
        reinterpret_cast<void *>(&Hook_AddViewInformation),
        reinterpret_cast<void **>(&Orig_AddViewInformation));

    return 0;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID reserved)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        DisableThreadLibraryCalls(hModule);
        HANDLE hThread = CreateThread(nullptr, 0, &ModInitThread, nullptr, 0, nullptr);
        if (hThread) CloseHandle(hThread);
    }
    else if (reason == DLL_PROCESS_DETACH && reserved == nullptr)
    {
        NetBudget::Shutdown();
        HookEngine::RemoveAllHooks();
    }
    return TRUE;
}