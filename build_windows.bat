@echo off
setlocal enabledelayedexpansion

set "APP_DIR=%~dp0"
if "%APP_DIR:~-1%"=="\" set "APP_DIR=%APP_DIR:~0,-1%"
pushd "%APP_DIR%"

echo ============================================================================
echo  ATLAS ITkPixV2 (RD53C) Pure Native C++17 Masterboard Build (MSVC x64)
echo ============================================================================

set "VCVARS="
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"

if exist "%VSWHERE%" (
    for /f "usebackq tokens=*" %%I in (`"%VSWHERE%" -all -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do (
        if not defined VCVARS (
            if exist "%%I\VC\Auxiliary\Build\vcvars64.bat" (
                set "VCVARS=%%I\VC\Auxiliary\Build\vcvars64.bat"
            )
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
            if exist "%%~P\VC\Auxiliary\Build\vcvars64.bat" (
                set "VCVARS=%%~P\VC\Auxiliary\Build\vcvars64.bat"
            )
        )
    )
)

if not defined VCVARS (
    echo [ERROR] Could not locate MSVC x64 vcvars64.bat!
    popd
    exit /b 1
)

echo [INFO] Initializing MSVC x64 environment: "%VCVARS%"
call "%VCVARS%" >nul
if errorlevel 1 (
    echo [ERROR] vcvars64.bat failed.
    popd
    exit /b 1
)

if not exist "build" mkdir "build"
if not exist "build\obj_cli" mkdir "build\obj_cli"
if not exist "build\obj_test" mkdir "build\obj_test"
if not exist "build\obj_gui" mkdir "build\obj_gui"

echo.
echo [1/3] Compiling build\ITK_VerifyCLI.exe ...
cl.exe /nologo /std:c++17 /O2 /EHsc /W3 /MD /D_CRT_SECURE_NO_WARNINGS ^
    /Isrc /Iengine /Ithird_party\miniz ^
    /Fo:build\obj_cli\ ^
    /Fe:build\ITK_VerifyCLI.exe ^
    src\itk_core.cpp src\itk_native_root.cpp src\itk_cli_verify.cpp third_party\miniz\miniz.c
if errorlevel 1 (
    echo [ERROR] Failed to compile build\ITK_VerifyCLI.exe
    popd
    exit /b 1
)
echo [OK] Built build\ITK_VerifyCLI.exe

echo.
echo [2/3] Compiling build\ITK_TestCore.exe ...
cl.exe /nologo /std:c++17 /O2 /EHsc /W3 /MD /D_CRT_SECURE_NO_WARNINGS ^
    /Isrc /Iengine /Ithird_party\miniz ^
    /Fo:build\obj_test\ ^
    /Fe:build\ITK_TestCore.exe ^
    src\itk_core.cpp src\itk_native_root.cpp src\itk_pub_export.cpp tests\verify_core.cpp third_party\miniz\miniz.c ^
    /link gdiplus.lib ole32.lib
if errorlevel 1 (
    echo [ERROR] Failed to compile build\ITK_TestCore.exe
    popd
    exit /b 1
)
echo [OK] Built build\ITK_TestCore.exe

echo.
echo [3/3] Compiling build\ITK_Masterboard.exe ...
cl.exe /nologo /std:c++17 /O2 /EHsc /W3 /MD /MP /D_CRT_SECURE_NO_WARNINGS ^
    /Isrc /Iengine /Ithird_party\miniz /Ithird_party\imgui /Ithird_party\imgui\backends /Ithird_party\implot ^
    /Fo:build\obj_gui\ ^
    /Fe:build\ITK_Masterboard.exe ^
    src\main.cpp src\itk_ui.cpp src\itk_core.cpp src\itk_native_root.cpp src\itk_pub_export.cpp ^
    third_party\miniz\miniz.c ^
    third_party\imgui\imgui.cpp ^
    third_party\imgui\imgui_draw.cpp ^
    third_party\imgui\imgui_tables.cpp ^
    third_party\imgui\imgui_widgets.cpp ^
    third_party\imgui\backends\imgui_impl_win32.cpp ^
    third_party\imgui\backends\imgui_impl_dx11.cpp ^
    third_party\implot\implot.cpp ^
    third_party\implot\implot_items.cpp ^
    /link /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup ^
    d3d11.lib dxgi.lib d3dcompiler.lib user32.lib gdi32.lib gdiplus.lib ole32.lib comdlg32.lib shell32.lib
if errorlevel 1 (
    echo [ERROR] Failed to compile build\ITK_Masterboard.exe
    popd
    exit /b 1
)
echo [OK] Built build\ITK_Masterboard.exe

echo.
echo [SUCCESS] All native C++17 targets built cleanly.
popd
exit /b 0
