@echo off
setlocal enabledelayedexpansion

set "APP_DIR=%~dp0"
if "%APP_DIR:~-1%"=="\" set "APP_DIR=%APP_DIR:~0,-1%"
pushd "%APP_DIR%"

echo ============================================================================
echo  Fireview - ATLAS ITkPixV2 Masterboard Native C++17 Build (MSVC x64)
echo ============================================================================

set "VCVARS="
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" (
    for /f "usebackq tokens=*" %%I in (`"%VSWHERE%" -all -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
        if not defined VCVARS (
            if exist "%%I\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%%I\VC\Auxiliary\Build\vcvars64.bat"
        )
    )
)
if not defined VCVARS (
    for %%P in (
        "C:\Program Files\Microsoft Visual Studio\2022\Enterprise"
        "C:\Program Files\Microsoft Visual Studio\2022\Professional"
        "C:\Program Files\Microsoft Visual Studio\2022\Community"
        "C:\Program Files\Microsoft Visual Studio\2022\BuildTools"
        "C:\Program Files (x86)\Microsoft Visual Studio\2019\Enterprise"
        "C:\Program Files (x86)\Microsoft Visual Studio\2019\Professional"
        "C:\Program Files (x86)\Microsoft Visual Studio\2019\Community"
        "C:\Program Files (x86)\Microsoft Visual Studio\2019\BuildTools"
    ) do (
        if not defined VCVARS (
            if exist "%%~P\VC\Auxiliary\Build\vcvars64.bat" set "VCVARS=%%~P\VC\Auxiliary\Build\vcvars64.bat"
        )
    )
)
if not defined VCVARS (
    echo [ERROR] Could not locate MSVC x64 vcvars64.bat!
    popd
    exit /b 1
)

call "%VCVARS%" >nul
if errorlevel 1 (
    echo [ERROR] vcvars64.bat failed.
    popd
    exit /b 1
)

if not exist "build" mkdir "build"
if not exist "build\obj" mkdir "build\obj"

echo [1/2] Compiling Windows icon and version resource (resources\fireview.rc) ...
rc.exe /nologo /fo build\obj\fireview.res resources\fireview.rc
if errorlevel 1 (
    echo [ERROR] rc.exe failed.
    popd
    exit /b 1
)

echo [2/2] Compiling build\Fireview.exe ...
cl.exe /nologo /std:c++17 /O2 /EHsc /W3 /MD /MP /D_CRT_SECURE_NO_WARNINGS /DMINIZ_NO_ARCHIVE_APIS /DMINIZ_NO_STDIO ^
    /Isrc /Ithird_party\miniz /Ithird_party\imgui /Ithird_party\imgui\backends /Ithird_party\implot ^
    /Fo:build\obj\ ^
    /Fe:build\Fireview.exe ^
    src\main.cpp src\itk_ui.cpp src\itk_core.cpp src\itk_json_loader.cpp src\itk_native_root.cpp src\itk_pub_export.cpp src\itk_gpu_dx11.cpp ^
    third_party\miniz\miniz.c ^
    third_party\imgui\imgui.cpp ^
    third_party\imgui\imgui_draw.cpp ^
    third_party\imgui\imgui_tables.cpp ^
    third_party\imgui\imgui_widgets.cpp ^
    third_party\imgui\backends\imgui_impl_win32.cpp ^
    third_party\imgui\backends\imgui_impl_dx11.cpp ^
    third_party\implot\implot.cpp ^
    third_party\implot\implot_items.cpp ^
    build\obj\fireview.res ^
    /link /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup ^
    d3d11.lib dxgi.lib d3dcompiler.lib user32.lib gdi32.lib gdiplus.lib ole32.lib comdlg32.lib shell32.lib
if errorlevel 1 (
    echo [ERROR] Failed to compile build\Fireview.exe
    popd
    exit /b 1
)

echo [SUCCESS] Built build\Fireview.exe
popd
exit /b 0
