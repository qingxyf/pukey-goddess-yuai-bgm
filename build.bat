@echo off
setlocal

where cl >nul 2>nul
if errorlevel 1 (
    set "VCVARS="
    if exist "E:\VSBuildTools\VC\Auxiliary\Build\vcvars64.bat" (
        set "VCVARS=E:\VSBuildTools\VC\Auxiliary\Build\vcvars64.bat"
    )
    if not defined VCVARS if exist "%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" (
        for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
            if exist "%%i\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%%i\VC\Auxiliary\Build\vcvars64.bat"
        )
    )
    if not defined VCVARS (
        echo ERROR: MSVC x64 toolchain not found. Please run from "x64 Native Tools Command Prompt for VS".
        exit /b 1
    )
    call "%VCVARS%"
    if errorlevel 1 exit /b 1
)

if not exist build mkdir build

echo [1/5] Compiling resources (yuai.asi + version.dll)...
rc /nologo /fo build\bgm_resource.res src\bgm_resource.rc
if errorlevel 1 exit /b 1
rc /nologo /fo build\loader_resource.res src\loader_resource.rc
if errorlevel 1 exit /b 1

echo [2/5] Assembling version_proxy.asm...
ml64 /nologo /c /Fo build\version_proxy.obj src\version_proxy.asm
if errorlevel 1 exit /b 1

echo [3/5] Building lightweight ASI Loader: build\version.dll...
cl /nologo /O2 /MT /EHsc /std:c++17 /W3 /DUNICODE /D_UNICODE ^
    src\loader_main.cpp ^
    build\version_proxy.obj build\loader_resource.res ^
    /LD /Fe:build\version.dll /Fo:build\ ^
    /link /DEF:src\version.def
if errorlevel 1 exit /b 1

echo [4/5] Compiling MinHook C sources...
cl /nologo /c /O2 /MT /W3 /I third_party\minhook\include /I third_party\minhook\src ^
    third_party\minhook\src\buffer.c ^
    third_party\minhook\src\hook.c ^
    third_party\minhook\src\trampoline.c ^
    third_party\minhook\src\hde\hde64.c ^
    /Fo:build\
if errorlevel 1 exit /b 1

echo [5/5] Building standalone plugin: build\yuai.asi...
cl /nologo /O2 /MT /EHsc /std:c++17 /W3 /DUNICODE /D_UNICODE ^
    /I third_party\minhook\include ^
    /I third_party\miniaudio ^
    src\audio_player.cpp src\yuai_main.cpp ^
    build\buffer.obj build\hook.obj build\trampoline.obj build\hde64.obj build\bgm_resource.res ^
    /LD /Fe:build\yuai.asi /Fo:build\ ^
    /link ole32.lib user32.lib advapi32.lib
if errorlevel 1 exit /b 1

echo === BUILD SUCCESS: build\version.dll + build\yuai.asi ===
endlocal
