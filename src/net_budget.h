#pragma once
#include <Windows.h>
#include <stdint.h>

namespace NetBudget
{
    bool InstallHooks(HMODULE exeModule, int32_t maxRetainedActors);
    void Shutdown();

    void SetGameThreadId(DWORD tid);
    void NotifyCameraAndFrame(float camX, float camY, float camZ, float camSpeed2DMps, float lastFrameMs);
    bool GetLocalPlayerPos(float *outX, float *outY, float *outZ);
    bool IsActive();
} // namespace NetBudget
