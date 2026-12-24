#include "render_opt.h"
#include "hook.h"
#include "net_budget.h"

#include <atomic>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

namespace RenderOpt
{
    static constexpr uint32_t kECVF_SetByConsole = 0x08000000u;

    static constexpr float kAltStartM = 15.0f;
    static constexpr float kAltFullM = 85.0f;
    static constexpr float kGroundBypassEnterM = 50.0f;
    static constexpr float kGroundBypassExitM = 46.0f;

    static constexpr float kSmallDecalRadiusCm = 250.0f;
    static constexpr float kLargeDecalRadiusCm = 600.0f;
    static constexpr float kSmallDecalMultLow = 1.00f;
    static constexpr float kSmallDecalMultHigh = 0.06f;
    static constexpr float kDefaultDecalBaseFade = 0.01f;
    static constexpr float kDecalFadeBandMult = 1.45f;

    static constexpr float kOccOffEnterM = 55.0f;
    static constexpr float kOccOffExitM = 45.0f;
    static constexpr float kCsmTrimEnterM = 65.0f;
    static constexpr float kCsmTrimExitM = 52.0f;

    static FnFindCVar g_FnFindCVar = nullptr;
    static bool g_Initialized = false;
    static std::atomic<bool> g_ShuttingDown{false};
    static std::atomic<float> g_SharedAglM{0.0f};
    static std::atomic<bool> g_SharedAirOptActive{false};
    static std::atomic<int32_t> g_DesiredHzbOcclusion{-1};
    static int32_t *g_HzbVarPtr = nullptr;
    static std::atomic<int32_t *> g_HzbShadowPtr{nullptr};
    static bool g_HzbShadowLookedUp = false;
    static int32_t g_OrigHzbValue = 0;
    static bool g_CapturedOrigHzb = false;
    static bool g_HasAppliedAny = false;

    static float g_SmoothedAglM = 0.0f;
    static bool g_HasSmoothedAgl = false;
    static bool g_AirOptActive = false;
    static bool g_HighAltOccOff = false;
    static bool g_HighAltCsmTrim = false;

    using FnRenderViewFamilyRT = void(__fastcall *)(void *rhiCmdList, void *sceneRenderer);
    static FnRenderViewFamilyRT Orig_RenderViewFamilyRT = nullptr;

    static const char *kSig_RenderViewFamilyRT =
        "48 89 5C 24 08 48 89 6C 24 18 56 57 41 54 41 56 41 57 48 83 EC 30 4C 8B F2 4C 8B F9 33 D2 48 8D 0D";

    static const char *kSig_GHZBOcclusionRef =
        "4C 8B F2 4D 8B F8 0F B6 55 58 48 8B D9 E8 ?? ?? ?? ?? 49 63 46 08 "
        "4C 8D 15 ?? ?? ?? ?? 4D 8B 6F 08 33 FF 44 8B 05 ?? ?? ?? ??";

    // Sync both GHZBOcclusion (InitViews) and ShadowedValue +0x40 (RenderHzb) at frame boundary
    static void ResolveHzbShadowPtrOnGameThreadSEH()
    {
        if (g_HzbShadowLookedUp || !g_HzbVarPtr || !g_FnFindCVar) return;
        __try
        {
            void *cvHzb = g_FnFindCVar(L"r.HZBOcclusion");
            if (!cvHzb) return;
            g_HzbShadowLookedUp = true;
            const auto *base = reinterpret_cast<const uint8_t *>(cvHzb);
            int32_t *const refPtr = *reinterpret_cast<int32_t *const *>(base + 0x38);
            if (refPtr == g_HzbVarPtr)
            {
                auto *shadowPtr = reinterpret_cast<int32_t *>(reinterpret_cast<uint8_t *>(cvHzb) + 0x40);
                g_HzbShadowPtr.store(shadowPtr, std::memory_order_release);
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            g_HzbShadowLookedUp = true;
        }
    }

    static void __fastcall Hook_RenderViewFamilyRT(void *rhiCmdList, void *sceneRenderer)
    {
        int32_t *const shadowPtr = g_HzbShadowPtr.load(std::memory_order_acquire);
        if (g_HzbVarPtr && shadowPtr)
        {
            if (!g_CapturedOrigHzb)
            {
                g_OrigHzbValue = *g_HzbVarPtr;
                g_CapturedOrigHzb = true;
            }

            int32_t target = g_OrigHzbValue;
            if (!g_ShuttingDown.load(std::memory_order_acquire))
            {
                const int32_t desired = g_DesiredHzbOcclusion.load(std::memory_order_acquire);
                if (desired >= 0) target = desired;
            }

            if (*g_HzbVarPtr != target || *shadowPtr != target)
            {
                *g_HzbVarPtr = target;
                *shadowPtr = target;
            }
        }

        Orig_RenderViewFamilyRT(rhiCmdList, sceneRenderer);
    }

    struct FTransientDecalRenderData
    {
        void *MaterialProxy;
        void *MaterialResource;
        const uint8_t *DecalProxy;
        float FadeAlpha;
        float ConservativeRadius;
        uint32_t DecalBlendMode;
        uint8_t bHasNormal;
        uint8_t Pad[3];
    };
    static_assert(sizeof(FTransientDecalRenderData) == 0x28, "FTransientDecalRenderData must be 40 bytes");

    struct FTransientDecalRenderDataArray
    {
        FTransientDecalRenderData *Data;
        int32_t ArrayNum;
        int32_t ArrayMax;
    };

    static constexpr size_t kOff_View_ViewLocation = 0x60C;
    static constexpr size_t kOff_DecalProxy_Translation = 0x20;
    static constexpr size_t kOff_DecalProxy_Scale3D = 0x30;
    static constexpr size_t kOff_DecalProxy_FadeScreenSize = 0x58;

    using FnBuildSortedDecalList = bool(__fastcall *)(
        void *scene,
        const void *view,
        uint32_t decalRenderStage,
        void *outSortedDecals);

    static FnBuildSortedDecalList Orig_BuildSortedDecalList = nullptr;

    static const char *kSig_BuildSortedDecalList =
        "48 8B C4 44 89 40 18 48 89 48 08 55 53 56 57 41 54 41 55 41 56 41 57 "
        "48 8D A8 28 FF FF FF 48 81 EC 98 01 00 00";

    // Cull small decals at altitude while protecting large decals (>= 6m, e.g. grass patches)
    static bool FilterSortedDecalsBySizeSEH(const void *view, void *outSortedDecals, float aglM)
    {
        __try
        {
            if (!view || !outSortedDecals) return true;

            auto *arr = reinterpret_cast<FTransientDecalRenderDataArray *>(outSortedDecals);
            const int32_t num = arr->ArrayNum;
            FTransientDecalRenderData *data = arr->Data;
            if (!data || num <= 0 || num > 65536) return (num > 0);

            const float *viewLoc = reinterpret_cast<const float *>(
                reinterpret_cast<const uint8_t *>(view) + kOff_View_ViewLocation);
            const float vx = viewLoc[0];
            const float vy = viewLoc[1];
            const float vz = viewLoc[2];
            if (!(fabsf(vx) < 1.0e8f && fabsf(vy) < 1.0e8f && fabsf(vz) < 1.0e8f))
            {
                return true;
            }

            float t = (aglM - kAltStartM) / (kAltFullM - kAltStartM);
            if (t <= 0.0f) return true;
            if (t > 1.0f) t = 1.0f;

            const float smallMult = kSmallDecalMultLow * powf(kSmallDecalMultHigh / kSmallDecalMultLow, t);
            const float invSpanCm = 1.0f / (kLargeDecalRadiusCm - kSmallDecalRadiusCm);

            int32_t writeIdx = 0;
            for (int32_t i = 0; i < num; ++i)
            {
                FTransientDecalRenderData &item = data[i];
                const float consRadiusCm = item.ConservativeRadius;
                const uint8_t *proxy = item.DecalProxy;

                if (proxy && consRadiusCm > 1.0f && consRadiusCm < 1.0e6f)
                {
                    const float *scale = reinterpret_cast<const float *>(proxy + kOff_DecalProxy_Scale3D);
                    const float sy = scale[1];
                    const float sz = scale[2];
                    const float faceRadSq = sy * sy + sz * sz;
                    float effRadiusCm = consRadiusCm;
                    if (faceRadSq > 1.0f && faceRadSq < (consRadiusCm * consRadiusCm))
                    {
                        effRadiusCm = sqrtf(faceRadSq);
                    }

                    if (effRadiusCm < kLargeDecalRadiusCm)
                    {
                        float sizeMult = smallMult;
                        if (effRadiusCm > kSmallDecalRadiusCm)
                        {
                            const float u = (effRadiusCm - kSmallDecalRadiusCm) * invSpanCm;
                            const float s = u * u * (3.0f - 2.0f * u);
                            sizeMult = smallMult + (1.0f - smallMult) * s;
                        }

                        if (sizeMult < 0.995f)
                        {
                            const float *pos = reinterpret_cast<const float *>(proxy + kOff_DecalProxy_Translation);
                            const float dx = pos[0] - vx;
                            const float dy = pos[1] - vy;
                            const float dz = pos[2] - vz;
                            const float distSq = dx * dx + dy * dy + dz * dz;

                            if (distSq > 100.0f)
                            {
                                const float proxyFade = *reinterpret_cast<const float *>(proxy + kOff_DecalProxy_FadeScreenSize);
                                const float baseFade = (proxyFade > 0.0005f && proxyFade < 0.5f)
                                                           ? proxyFade
                                                           : kDefaultDecalBaseFade;
                                const float cullThresh = baseFade / sizeMult;
                                const float fadeStartThresh = cullThresh * kDecalFadeBandMult;
                                const float radSq = effRadiusCm * effRadiusCm;

                                if (radSq <= distSq * (cullThresh * cullThresh))
                                {
                                    continue;
                                }

                                if (radSq < distSq * (fadeStartThresh * fadeStartThresh))
                                {
                                    const float angular = effRadiusCm / sqrtf(distSq);
                                    const float alpha = (angular - cullThresh) / (fadeStartThresh - cullThresh);
                                    if (alpha <= 0.002f)
                                    {
                                        continue;
                                    }
                                    if (alpha < 1.0f)
                                    {
                                        item.FadeAlpha *= alpha;
                                    }
                                }
                            }
                        }
                    }
                }

                if (writeIdx != i)
                {
                    data[writeIdx] = item;
                }
                ++writeIdx;
            }

            arr->ArrayNum = writeIdx;
            return (writeIdx > 0);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return true;
        }
    }

    static bool __fastcall Hook_BuildSortedDecalList(
        void *scene,
        const void *view,
        uint32_t decalRenderStage,
        void *outSortedDecals)
    {
        const bool anyDecals = Orig_BuildSortedDecalList(scene, view, decalRenderStage, outSortedDecals);
        if (!anyDecals || !outSortedDecals)
        {
            return anyDecals;
        }

        if (g_ShuttingDown.load(std::memory_order_acquire) ||
            !g_SharedAirOptActive.load(std::memory_order_acquire))
        {
            return anyDecals;
        }

        const float aglM = g_SharedAglM.load(std::memory_order_relaxed);
        if (aglM <= kAltStartM)
        {
            return anyDecals;
        }

        return FilterSortedDecalsBySizeSEH(view, outSortedDecals, aglM);
    }

    struct ManagedCVar
    {
        const wchar_t *Name;
        bool IsFloat;
        void *Handle;
        bool LookedUp;
        bool CapturedOrig;
        int32_t OrigInt;
        float OrigFloat;
        bool HasApplied;
        int32_t LastInt;
        float LastFloat;
    };

    enum CVarId : int32_t
    {
        kCV_DecalFadeMult = 0,
        kCV_DecalStencilThresh,
        kCV_MinRadiusDepthPrepass,
        kCV_ShadowMaxCascades,
        kCV_ShadowRadiusThresh,
        kCV_MinRadiusCSMDepth,
        kCV_AllowOcclusionQueries,
        kCV_CacheWholeSceneShadows,
        kCV_CachePreshadow,
        kCV_Count
    };

    static ManagedCVar g_CVars[kCV_Count] = {
        {L"r.Decal.FadeScreenSizeMult",       true,  nullptr, false, false, 0,  1.0f,   false, 0, 0.0f},
        {L"r.Decal.StencilSizeThreshold",     true,  nullptr, false, false, 0,  0.1f,   false, 0, 0.0f},
        {L"r.MinScreenRadiusForDepthPrepass", true,  nullptr, false, false, 0,  0.03f,  false, 0, 0.0f},
        {L"r.Shadow.CSM.MaxCascades",         false, nullptr, false, false, 10, 0.0f,   false, 0, 0.0f},
        {L"r.Shadow.RadiusThreshold",         true,  nullptr, false, false, 0,  0.015f, false, 0, 0.0f},
        {L"r.MinScreenRadiusForCSMDepth",     true,  nullptr, false, false, 0,  0.01f,  false, 0, 0.0f},
        {L"r.AllowOcclusionQueries",          false, nullptr, false, false, 1,  0.0f,   false, 0, 0.0f},
        {L"r.Shadow.CacheWholeSceneShadows",  false, nullptr, false, false, 1,  0.0f,   false, 0, 0.0f},
        {L"r.Shadow.CachePreshadow",          false, nullptr, false, false, 1,  0.0f,   false, 0, 0.0f},
    };

    static bool ResolveAndRefreshOrigSEH(ManagedCVar &cv)
    {
        __try
        {
            if (!cv.LookedUp)
            {
                cv.LookedUp = true;
                cv.Handle = g_FnFindCVar ? g_FnFindCVar(cv.Name) : nullptr;
            }
            if (!cv.Handle) return false;

            if (!cv.HasApplied)
            {
                void **vtbl = *reinterpret_cast<void ***>(cv.Handle);
                if (!vtbl || !vtbl[16] || !vtbl[18] || !vtbl[19])
                {
                    cv.Handle = nullptr;
                    return false;
                }
                auto fnGetInt = reinterpret_cast<int32_t(__fastcall *)(void *)>(vtbl[18]);
                auto fnGetFloat = reinterpret_cast<float(__fastcall *)(void *)>(vtbl[19]);
                cv.OrigInt = fnGetInt(cv.Handle);
                cv.OrigFloat = fnGetFloat(cv.Handle);
                cv.CapturedOrig = true;
            }
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            cv.Handle = nullptr;
            return false;
        }
    }

    static void WriteCVarStringSEH(void *cvarHandle, const wchar_t *valStr)
    {
        __try
        {
            if (!cvarHandle || !valStr) return;
            void **vtbl = *reinterpret_cast<void ***>(cvarHandle);
            if (!vtbl || !vtbl[16]) return;
            auto fnSet = reinterpret_cast<void(__fastcall *)(void *, const wchar_t *, uint32_t)>(vtbl[16]);
            fnSet(cvarHandle, valStr, kECVF_SetByConsole);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
        }
    }

    static void SetManagedInt(CVarId id, int32_t value)
    {
        ManagedCVar &cv = g_CVars[id];
        if (!ResolveAndRefreshOrigSEH(cv)) return;
        if (!cv.HasApplied && cv.OrigInt == value) return;
        if (cv.HasApplied && cv.LastInt == value) return;

        wchar_t buf[24];
        _snwprintf_s(buf, _countof(buf), _TRUNCATE, L"%d", value);
        WriteCVarStringSEH(cv.Handle, buf);
        cv.LastInt = value;
        cv.HasApplied = true;
        g_HasAppliedAny = true;
    }

    static void SetManagedFloat(CVarId id, float value, float minDelta)
    {
        ManagedCVar &cv = g_CVars[id];
        if (!ResolveAndRefreshOrigSEH(cv)) return;
        if (cv.HasApplied && fabsf(cv.LastFloat - value) < minDelta) return;

        wchar_t buf[32];
        _snwprintf_s(buf, _countof(buf), _TRUNCATE, L"%.4f", value);
        WriteCVarStringSEH(cv.Handle, buf);
        cv.LastFloat = value;
        cv.HasApplied = true;
        g_HasAppliedAny = true;
    }

    static void RestoreManagedCVar(CVarId id)
    {
        ManagedCVar &cv = g_CVars[id];
        if (!cv.Handle || !cv.CapturedOrig || !cv.HasApplied) return;

        wchar_t buf[32];
        if (cv.IsFloat)
        {
            _snwprintf_s(buf, _countof(buf), _TRUNCATE, L"%.4f", cv.OrigFloat);
            WriteCVarStringSEH(cv.Handle, buf);
            cv.LastFloat = cv.OrigFloat;
        }
        else
        {
            _snwprintf_s(buf, _countof(buf), _TRUNCATE, L"%d", cv.OrigInt);
            WriteCVarStringSEH(cv.Handle, buf);
            cv.LastInt = cv.OrigInt;
        }
        cv.HasApplied = false;
    }

    static void ApplyFloatMinBound(CVarId id, float target, float minDelta)
    {
        ManagedCVar &cv = g_CVars[id];
        if (!ResolveAndRefreshOrigSEH(cv)) return;
        if (target > cv.OrigFloat + minDelta)
        {
            SetManagedFloat(id, target, minDelta);
        }
        else
        {
            RestoreManagedCVar(id);
        }
    }

    static void ApplyFloatMaxBound(CVarId id, float target, float minDelta)
    {
        ManagedCVar &cv = g_CVars[id];
        if (!ResolveAndRefreshOrigSEH(cv)) return;
        if (target < cv.OrigFloat - minDelta)
        {
            SetManagedFloat(id, target, minDelta);
        }
        else
        {
            RestoreManagedCVar(id);
        }
    }

    static void RestoreAllVanillaInternal()
    {
        g_SharedAirOptActive.store(false, std::memory_order_release);
        g_AirOptActive = false;
        g_HighAltOccOff = false;
        g_HighAltCsmTrim = false;

        if (!g_HasAppliedAny) return;

        for (int i = 0; i < kCV_Count; ++i)
        {
            RestoreManagedCVar(static_cast<CVarId>(i));
        }
        g_HasAppliedAny = false;
    }

    static float ComputeHeightAboveTerrainM(float x, float y, float z)
    {
        float groundZ = 0.0f;
        if (NetBudget::EstimateTerrainGroundZ(x, y, &groundZ))
        {
            const float agl = (z - groundZ) * 0.01f;
            return (agl < 0.0f) ? 0.0f : agl;
        }

        const float fallback = z * 0.01f;
        return (fallback < 0.0f) ? 0.0f : fallback;
    }

    void Init(HMODULE exeModule, FnFindCVar fnFindCVar)
    {
        g_ShuttingDown.store(false, std::memory_order_release);
        g_FnFindCVar = fnFindCVar;
        g_Initialized = (fnFindCVar != nullptr);

        if (!exeModule) return;

        if (!Orig_RenderViewFamilyRT)
        {
            const uintptr_t addrHzbRef = HookEngine::PatternScanModule(exeModule, kSig_GHZBOcclusionRef);
            const uintptr_t addrRenderVF = HookEngine::PatternScanModule(exeModule, kSig_RenderViewFamilyRT);
            if (addrHzbRef && addrRenderVF)
            {
                const int32_t disp = *reinterpret_cast<const int32_t *>(addrHzbRef + 38);
                g_HzbVarPtr = reinterpret_cast<int32_t *>(addrHzbRef + 42 + static_cast<intptr_t>(disp));
                HookEngine::InstallHook(
                    reinterpret_cast<void *>(addrRenderVF),
                    reinterpret_cast<void *>(&Hook_RenderViewFamilyRT),
                    reinterpret_cast<void **>(&Orig_RenderViewFamilyRT));
            }
        }

        if (!Orig_BuildSortedDecalList)
        {
            const uintptr_t addrBuildDecals = HookEngine::PatternScanModule(exeModule, kSig_BuildSortedDecalList);
            if (addrBuildDecals)
            {
                HookEngine::InstallHook(
                    reinterpret_cast<void *>(addrBuildDecals),
                    reinterpret_cast<void *>(&Hook_BuildSortedDecalList),
                    reinterpret_cast<void **>(&Orig_BuildSortedDecalList));
            }
        }
    }

    void Shutdown()
    {
        g_ShuttingDown.store(true, std::memory_order_release);
        g_DesiredHzbOcclusion.store(-1, std::memory_order_release);
        RestoreAllVanillaInternal();
    }

    void UpdateOnGameThread(float camX, float camY, float camZ, float dtSec)
    {
        if (!g_Initialized || g_ShuttingDown.load(std::memory_order_acquire)) return;

        float px = 0.0f, py = 0.0f, pz = 0.0f;
        bool inAircraft = false;
        const bool hasPlayer = NetBudget::GetLocalPlayerState(&px, &py, &pz, &inAircraft);

        const float rawAglM = hasPlayer
                                  ? ComputeHeightAboveTerrainM(px, py, pz)
                                  : ComputeHeightAboveTerrainM(camX, camY, camZ);
        if (!g_HasSmoothedAgl || fabsf(rawAglM - g_SmoothedAglM) > 120.0f)
        {
            g_SmoothedAglM = rawAglM;
            g_HasSmoothedAgl = true;
        }
        else
        {
            const float clampedDt = (dtSec > 0.0005f && dtSec < 0.25f) ? dtSec : 0.016f;
            const float alpha = 1.0f - expf(-clampedDt / 0.14f);
            g_SmoothedAglM += (rawAglM - g_SmoothedAglM) * alpha;
        }
        g_SharedAglM.store(g_SmoothedAglM, std::memory_order_relaxed);

        // Ground mode (!inAircraft && < 50m): GPU HZB + CSM only
        if (inAircraft)
        {
            g_AirOptActive = true;
        }
        else if (!g_AirOptActive && g_SmoothedAglM >= kGroundBypassEnterM)
        {
            g_AirOptActive = true;
        }
        else if (g_AirOptActive && g_SmoothedAglM <= kGroundBypassExitM)
        {
            g_AirOptActive = false;
        }
        g_SharedAirOptActive.store(g_AirOptActive, std::memory_order_release);

        float t = (g_SmoothedAglM - kAltStartM) / (kAltFullM - kAltStartM);
        if (t < 0.0f) t = 0.0f;
        else if (t > 1.0f) t = 1.0f;

        if (g_AirOptActive && t > 0.0f)
        {
            SetManagedFloat(kCV_DecalStencilThresh, -1.0f, 0.01f);
            ApplyFloatMaxBound(kCV_DecalFadeMult, powf(0.50f, t), 0.015f);
            ApplyFloatMinBound(kCV_MinRadiusDepthPrepass, 0.03f + (0.180f - 0.03f) * t, 0.005f);
        }
        else
        {
            RestoreManagedCVar(kCV_DecalStencilThresh);
            RestoreManagedCVar(kCV_DecalFadeMult);
            RestoreManagedCVar(kCV_MinRadiusDepthPrepass);
        }

        SetManagedInt(kCV_CacheWholeSceneShadows, 1);
        SetManagedInt(kCV_CachePreshadow, 1);

        if (!g_HighAltCsmTrim && g_SmoothedAglM >= kCsmTrimEnterM)
        {
            g_HighAltCsmTrim = true;
        }
        else if (g_HighAltCsmTrim && g_SmoothedAglM <= kCsmTrimExitM)
        {
            g_HighAltCsmTrim = false;
        }

        if (g_HighAltCsmTrim)
        {
            ManagedCVar &cvCasc = g_CVars[kCV_ShadowMaxCascades];
            if (ResolveAndRefreshOrigSEH(cvCasc) && cvCasc.OrigInt > 3)
            {
                SetManagedInt(kCV_ShadowMaxCascades, 3);
            }
        }
        else
        {
            RestoreManagedCVar(kCV_ShadowMaxCascades);
        }

        if (t > 0.0f)
        {
            ApplyFloatMinBound(kCV_ShadowRadiusThresh, 0.015f + (0.022f - 0.015f) * t, 0.001f);
            ApplyFloatMinBound(kCV_MinRadiusCSMDepth, 0.010f + (0.018f - 0.010f) * t, 0.001f);
        }
        else
        {
            RestoreManagedCVar(kCV_ShadowRadiusThresh);
            RestoreManagedCVar(kCV_MinRadiusCSMDepth);
        }

        ResolveHzbShadowPtrOnGameThreadSEH();

        if (!g_AirOptActive)
        {
            g_HighAltOccOff = false;
        }
        else if (!g_HighAltOccOff && g_SmoothedAglM >= kOccOffEnterM)
        {
            g_HighAltOccOff = true;
        }
        else if (g_HighAltOccOff && g_SmoothedAglM <= kOccOffExitM)
        {
            g_HighAltOccOff = false;
        }

        if (g_HighAltOccOff)
        {
            SetManagedInt(kCV_AllowOcclusionQueries, 0);
            g_DesiredHzbOcclusion.store(0, std::memory_order_release);
        }
        else
        {
            RestoreManagedCVar(kCV_AllowOcclusionQueries);
            g_DesiredHzbOcclusion.store(1, std::memory_order_release);
        }
    }
} // namespace RenderOpt
