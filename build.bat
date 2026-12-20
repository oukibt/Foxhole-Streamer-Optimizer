@echo off
setlocal

set "VCVARS=C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat"
if not exist "%VCVARS%" (
    for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -property installationPath`) do (
        set "VCVARS=%%i\VC\Auxiliary\Build\vcvars64.bat"
    )
)

if not exist "%VCVARS%" (
    echo [ERROR] Visual Studio vcvars64.bat not found!
    exit /b 1
)

call "%VCVARS%" >nul
if errorlevel 1 exit /b 1

cd /d "%~dp0"
if not exist "build" mkdir "build"

echo Building FoxholeStreamingOptimizer.dll (x64 Release)...
cl.exe /nologo /MP /O2 /Ob3 /Oi /Ot /GL /Gy /Gw /GF /GR- /GS- /fp:fast /MD /EHs-c- ^
    /std:c++20 /Zc:inline /Zc:threadSafeInit- /W3 ^
    /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /DNOMINMAX /D_HAS_EXCEPTIONS=0 /DNDEBUG ^
    src\dllmain.cpp src\hook.cpp src\net_budget.cpp ^
    /Fo"build\\" /LD ^
    /link /NOLOGO /RELEASE /LTCG /INCREMENTAL:NO /DEBUG:NONE /MANIFEST:NO ^
    /OPT:REF /OPT:ICF=10 ^
    /IMPLIB:"build\FoxholeStreamingOptimizer.lib" ^
    /OUT:"build\FoxholeStreamingOptimizer.dll" ^
    kernel32.lib

if errorlevel 1 (
    echo [ERROR] Build failed!
    exit /b 1
)

del /q "build\*.obj" "build\*.lib" "build\*.exp" 2>nul

for %%F in ("build\FoxholeStreamingOptimizer.dll") do (
    echo [SUCCESS] Built "%%~fF" ^(%%~zF bytes^)
)
exit /b 0
