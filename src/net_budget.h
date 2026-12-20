#pragma once
#include <Windows.h>
#include <stdint.h>

namespace NetBudget
{
    bool InstallHooks(HMODULE exeModule, int32_t maxRetainedActors);
    void Shutdown();

    void SetEnabled(bool enabled); // TEMP F7 TOGGLE
    void SetActiveProfile(int32_t activeProfile);
    void SetGameThreadId(DWORD tid);
    void NotifyCameraAndFrame(float camX, float camY, float camZ, float lastFrameMs);
    bool IsActive();
} // namespace NetBudget
