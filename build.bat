@echo off
setlocal enabledelayedexpansion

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
    call "!VCVARS!"
    if errorlevel 1 exit /b 1
)

if not exist build mkdir build

echo [1/6] Compiling resources (4 embedded BGM tracks + version info)...
rc /nologo /fo build\bgm_resource.res src\bgm_resource.rc
if errorlevel 1 exit /b 1
rc /nologo /fo build\loader_resource.res src\loader_resource.rc
if errorlevel 1 exit /b 1

echo [2/6] Assembling version_proxy.asm...
ml64 /nologo /c /Fo build\version_proxy.obj src\version_proxy.asm
if errorlevel 1 exit /b 1

echo [3/6] Building lightweight ASI Loader: build\version.dll...
cl /nologo /O2 /DNDEBUG /MT /EHsc /std:c++17 /W3 /DUNICODE /D_UNICODE ^
    src\loader_main.cpp ^
    build\version_proxy.obj build\loader_resource.res ^
    /LD /Fe:build\version.dll /Fo:build\ ^
    /link /DEF:src\version.def
if errorlevel 1 exit /b 1

echo [4/6] Compiling MinHook C sources...
cl /nologo /c /O2 /DNDEBUG /MT /W3 /I third_party\minhook\include /I third_party\minhook\src ^
    third_party\minhook\src\buffer.c ^
    third_party\minhook\src\hook.c ^
    third_party\minhook\src\trampoline.c ^
    third_party\minhook\src\hde\hde64.c ^
    /Fo:build\
if errorlevel 1 exit /b 1

echo [5/6] Compiling Dear ImGui (Win32 + DX11 + DX12)...
cl /nologo /c /O2 /DNDEBUG /MT /EHsc /std:c++17 /W3 /DUNICODE /D_UNICODE ^
    /I third_party\imgui ^
    third_party\imgui\imgui.cpp ^
    third_party\imgui\imgui_draw.cpp ^
    third_party\imgui\imgui_tables.cpp ^
    third_party\imgui\imgui_widgets.cpp ^
    third_party\imgui\imgui_impl_win32.cpp ^
    third_party\imgui\imgui_impl_dx11.cpp ^
    third_party\imgui\imgui_impl_dx12.cpp ^
    /Fo:build\
if errorlevel 1 exit /b 1

echo [6/6] Building standalone plugin: build\yuai.asi...
cl /nologo /O2 /DNDEBUG /MT /EHsc /std:c++17 /W3 /DUNICODE /D_UNICODE /utf-8 ^
    /I third_party\minhook\include ^
    /I third_party\miniaudio ^
    /I third_party\imgui ^
    src\audio_player.cpp src\overlay_ui.cpp src\yuai_main.cpp ^
    build\buffer.obj build\hook.obj build\trampoline.obj build\hde64.obj ^
    build\imgui.obj build\imgui_draw.obj build\imgui_tables.obj build\imgui_widgets.obj ^
    build\imgui_impl_win32.obj build\imgui_impl_dx11.obj build\imgui_impl_dx12.obj ^
    build\bgm_resource.res ^
    /LD /Fe:build\yuai.asi /Fo:build\ ^
    /link ole32.lib user32.lib advapi32.lib gdi32.lib comdlg32.lib shlwapi.lib d3d11.lib d3d12.lib dxgi.lib mfplat.lib mfreadwrite.lib mfuuid.lib
if errorlevel 1 exit /b 1

echo === BUILD SUCCESS: build\version.dll + build\yuai.asi (v2.3.1) ===
endlocal
