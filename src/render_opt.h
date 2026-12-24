#pragma once
#include <Windows.h>
#include <stdint.h>

namespace RenderOpt
{
    using FnFindCVar = void *(*)(const wchar_t *name);

    void Init(HMODULE exeModule, FnFindCVar fnFindCVar);
    void Shutdown();
    void UpdateOnGameThread(float camX, float camY, float camZ, float dtSec);
} // namespace RenderOpt
