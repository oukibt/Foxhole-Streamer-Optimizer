#include <Windows.h>
#include <dxgi.h>
#include <math.h>
#include <stdint.h>

#include "hook.h"
#include "net_budget.h"
#include "render_opt.h"

static constexpr float kAnchorRetentionSec = 10.0f;
static constexpr float kAnchorBoost = 0.85f;
static constexpr float kGCDeferSpeedMps = 7.0f;
static constexpr float kGCDeferExitSpeedMps = 4.5f;
static constexpr float kMaxGCDeferSec = 3.5f;
static constexpr float kGCDeferBonusSec = 3.5f;
static constexpr float kGCDeferCooldownSec = 8.0f;

struct HardwareProfile
{
    int32_t StreamingPoolSizeMB = 2560;
    int32_t MaxTempMemoryMB = 256;
    int32_t MaxRetainedActors = 768;
};

static HardwareProfile g_HwProfile = {};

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
        if (vramMB >= 10500ULL)
        {
            hw.StreamingPoolSizeMB = 4096;
            hw.MaxTempMemoryMB = 384;
            hw.MaxRetainedActors = 1400;
        }
        else if (vramMB >= 7200ULL)
        {
            hw.StreamingPoolSizeMB = 2400;
            hw.MaxTempMemoryMB = 256;
            hw.MaxRetainedActors = 960;
        }
        else if (vramMB >= 5200ULL)
        {
            hw.StreamingPoolSizeMB = 1920;
            hw.MaxTempMemoryMB = 192;
            hw.MaxRetainedActors = 768;
        }
        else if (vramMB >= 3500ULL)
        {
            hw.StreamingPoolSizeMB = 1536;
            hw.MaxTempMemoryMB = 192;
            hw.MaxRetainedActors = 512;
        }
        else
        {
            hw.StreamingPoolSizeMB = 1024;
            hw.MaxTempMemoryMB = 128;
            hw.MaxRetainedActors = 512;
        }
    }

    MEMORYSTATUSEX ms = {};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms))
    {
        const uint64_t ramMB = ms.ullTotalPhys / (1024ULL * 1024ULL);
        if (ramMB < 10240ULL)
        {
            if (hw.StreamingPoolSizeMB > 2048) hw.StreamingPoolSizeMB = 2048;
            if (hw.MaxTempMemoryMB > 192) hw.MaxTempMemoryMB = 192;
            if (hw.MaxRetainedActors > 512) hw.MaxRetainedActors = 512;
        }
        else if (ramMB < 18432ULL)
        {
            if (hw.StreamingPoolSizeMB > 4096) hw.StreamingPoolSizeMB = 4096;
            if (hw.MaxTempMemoryMB > 320) hw.MaxTempMemoryMB = 320;
            if (hw.MaxRetainedActors > 768) hw.MaxRetainedActors = 768;
        }
    }

    return hw;
}

static constexpr uint32_t kECVF_SetByConsole = 0x08000000u;
static constexpr uint64_t kNullWeakObjectPtr = 0x00000000FFFFFFFFULL;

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
        if (!vtbl || !vtbl[22]) return nullptr;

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
    if (!vtbl || !vtbl[16]) return;

    reinterpret_cast<void(__fastcall *)(void *, const wchar_t *, uint32_t)>(vtbl[16])(cvar, valStr, kECVF_SetByConsole);
}

static void ApplyCVarInt(const wchar_t *name, int32_t value)
{
    void *cv = FindEngineCVar(name);
    if (!cv) return;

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

    while (dlen > 0)
    {
        buf[pos++] = digits[--dlen];
    }
    buf[pos] = L'\0';

    CVarSetString(cv, buf);
}

static bool g_CVarsApplied = false;

static void ApplyEngineCVarsOnceImpl()
{
    if (g_CVarsApplied) return;
    g_CVarsApplied = true;

    ApplyCVarInt(L"r.Streaming.PoolSize", g_HwProfile.StreamingPoolSizeMB);
    ApplyCVarInt(L"r.Streaming.LimitPoolSizeToVRAM", 1);
    ApplyCVarInt(L"r.Streaming.MaxTempMemoryAllowed", g_HwProfile.MaxTempMemoryMB);
    ApplyCVarInt(L"r.Streaming.PrioritizeMeshLODRetention", 1);

    if (NetBudget::IsActive())
    {
        ApplyCVarInt(L"net.ProcessQueuedBunchesMillisecondLimit", 500);
    }
    ApplyCVarInt(L"net.ActorChannelPool", 1);

    ApplyCVarInt(L"s.ForceGCAfterLevelStreamedOut", 0);
    ApplyCVarInt(L"s.ContinuouslyIncrementalGCWhileLevelsPendingPurge", 1);
    ApplyCVarInt(L"gc.IncrementalBeginDestroyEnabled", 1);
    ApplyCVarInt(L"gc.FlushStreamingOnGC", 0);
}

static void ApplyEngineCVarsOnceOnGameThread()
{
    if (g_CVarsApplied) return;
    __try
    {
        ApplyEngineCVarsOnceImpl();
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
}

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
static float g_SmoothedCamSpeed2DMps = 0.0f;
static double g_FastMoveStartSec = -100.0;
static double g_GCDeferCooldownUntilSec = -100.0;
static bool g_WasFastMoving = false;

static inline float Dist2D(const FVector3f &a, const FVector3f &b)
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
        g_LastFrameQpc = nowQpc;
        if (dtSec > 0.0f && dtSec < 5.0f)
        {
            g_TotalTimeSec += dtSec;
        }

        if (g_HasPrevView && dtSec > 0.0002f && dtSec < 1.0f)
        {
            const float stepMeters2D = Dist2D(*viewOrigin, g_PrevViewOrigin) * 0.01f;
            if (stepMeters2D > 350.0f)
            {
                g_SmoothedCamSpeed2DMps = 0.0f;
                g_HomeAnchorOrigin = *viewOrigin;
                g_HasHomeAnchor = true;
                g_LastHomeAnchorTimeSec = -100.0;
                g_WasFastMoving = false;
            }
            else
            {
                const float raw2DMps = stepMeters2D / dtSec;
                const float alpha = (raw2DMps > g_SmoothedCamSpeed2DMps) ? 0.52f : 0.42f;
                g_SmoothedCamSpeed2DMps += (raw2DMps - g_SmoothedCamSpeed2DMps) * alpha;
            }
        }
        g_PrevViewOrigin = *viewOrigin;
        g_HasPrevView = true;

        if (!g_WasFastMoving)
        {
            if (g_SmoothedCamSpeed2DMps >= kGCDeferSpeedMps &&
                g_TotalTimeSec >= g_GCDeferCooldownUntilSec)
            {
                g_FastMoveStartSec = g_TotalTimeSec;
                g_WasFastMoving = true;
            }
        }
        else
        {
            if (g_SmoothedCamSpeed2DMps < kGCDeferExitSpeedMps)
            {
                g_WasFastMoving = false;
            }
            else if ((g_TotalTimeSec - g_FastMoveStartSec) >= static_cast<double>(kMaxGCDeferSec))
            {
                g_WasFastMoving = false;
                g_GCDeferCooldownUntilSec = g_TotalTimeSec + static_cast<double>(kGCDeferCooldownSec);
            }
        }

        NetBudget::SetGameThreadId(GetCurrentThreadId());
        NetBudget::NotifyCameraAndFrame(viewOrigin->X, viewOrigin->Y, viewOrigin->Z, g_SmoothedCamSpeed2DMps, dtSec * 1000.0f);
        ApplyEngineCVarsOnceOnGameThread();
        RenderOpt::UpdateOnGameThread(viewOrigin->X, viewOrigin->Y, viewOrigin->Z, dtSec);

        float px = 0.0f, py = 0.0f, pz = 0.0f;
        if (NetBudget::GetLocalPlayerPos(&px, &py, &pz))
        {
            g_HomeAnchorOrigin = {px, py, pz};
            g_HasHomeAnchor = true;
        }
        else if (!g_HasHomeAnchor)
        {
            g_HomeAnchorOrigin = *viewOrigin;
            g_HasHomeAnchor = true;
        }

        const float distHome2DM = g_HasHomeAnchor ? (Dist2D(*viewOrigin, g_HomeAnchorOrigin) * 0.01f) : 0.0f;
        if (g_HasHomeAnchor &&
            distHome2DM >= 25.0f &&
            distHome2DM <= 220.0f &&
            (g_TotalTimeSec - g_LastHomeAnchorTimeSec) >= 9.0)
        {
            Orig_AddViewInformation(thisCollection, &g_HomeAnchorOrigin, screenSize, fovScreenSize,
                                    boostFactor * kAnchorBoost, false, kAnchorRetentionSec, kNullWeakObjectPtr);
            g_LastHomeAnchorTimeSec = g_TotalTimeSec;
        }
    }

    s_InHook = false;
    Orig_AddViewInformation(thisCollection, viewOrigin, screenSize, fovScreenSize, boostFactor, bOverrideLocation, duration, actorToBoostPtr);
}

static float __fastcall Hook_GetTimeBetweenGCPasses(void *thisEngine)
{
    const float baseInterval = Orig_GetTimeBetweenGCPasses(thisEngine);

    if (!g_WasFastMoving || g_SmoothedCamSpeed2DMps < kGCDeferExitSpeedMps)
    {
        return baseInterval;
    }

    const double continuousMoveSec = g_TotalTimeSec - g_FastMoveStartSec;
    if (continuousMoveSec >= 0.0 && continuousMoveSec < static_cast<double>(kMaxGCDeferSec))
    {
        return baseInterval + kGCDeferBonusSec;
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

    RenderOpt::Init(exe, &FindEngineCVar);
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
        RenderOpt::Shutdown();
        NetBudget::Shutdown();
        HookEngine::RemoveAllHooks();
    }
    return TRUE;
}
