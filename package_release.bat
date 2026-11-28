@echo off
setlocal enabledelayedexpansion

set "VERSION=v1.0.0"
if not "%~1"=="" set "VERSION=%~1"

set "APP_DIR=%~dp0"
if "%APP_DIR:~-1%"=="\" set "APP_DIR=%APP_DIR:~0,-1%"
pushd "%APP_DIR%"

echo ============================================================================
echo  ATLAS ITkPixV2 Native C++17 Release Packager (%VERSION% - Win64 Static CRT)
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
        "C:\Program Files\Microsoft Visual Studio\2022\BuildTools"
        "C:\Program Files\Microsoft Visual Studio\2022\Community"
        "C:\Program Files (x86)\Microsoft Visual Studio\2019\BuildTools"
        "C:\Program Files (x86)\Microsoft Visual Studio\2019\Community"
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
    echo [ERROR] Failed to initialize MSVC x64 environment.
    popd
    exit /b 1
)

set "PKG_NAME=ITK_Masterboard_%VERSION%_win64"
set "STAGE_DIR=dist\%PKG_NAME%"
set "OBJ_DIR=build\obj_release"

if exist "%STAGE_DIR%" rmdir /s /q "%STAGE_DIR%"
if exist "%OBJ_DIR%" rmdir /s /q "%OBJ_DIR%"
mkdir "%STAGE_DIR%"
mkdir "%STAGE_DIR%\engine"
mkdir "%STAGE_DIR%\licenses"
mkdir "%OBJ_DIR%\gui"
mkdir "%OBJ_DIR%\cli"
mkdir "%OBJ_DIR%\test"

echo.
echo [1/4] Compiling statically-linked release ITK_Masterboard.exe (/MT /O2 /GL /LTCG) ...
cl.exe /nologo /std:c++17 /O2 /GL /MT /EHsc /W3 /MP /DNDEBUG /D_CRT_SECURE_NO_WARNINGS ^
    /Isrc /Iengine /Ithird_party\miniz /Ithird_party\imgui /Ithird_party\imgui\backends /Ithird_party\implot ^
    /Fo:%OBJ_DIR%\gui\ ^
    /Fe:%STAGE_DIR%\ITK_Masterboard.exe ^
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
    /link /LTCG /OPT:REF /OPT:ICF /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup ^
    d3d11.lib dxgi.lib d3dcompiler.lib user32.lib gdi32.lib gdiplus.lib ole32.lib comdlg32.lib shell32.lib
if errorlevel 1 (
    echo [ERROR] Failed to compile ITK_Masterboard.exe
    popd
    exit /b 1
)

echo.
echo [2/4] Compiling statically-linked release ITK_VerifyCLI.exe and ITK_TestCore.exe ...
cl.exe /nologo /std:c++17 /O2 /GL /MT /EHsc /W3 /DNDEBUG /D_CRT_SECURE_NO_WARNINGS ^
    /Isrc /Iengine /Ithird_party\miniz ^
    /Fo:%OBJ_DIR%\cli\ ^
    /Fe:%STAGE_DIR%\ITK_VerifyCLI.exe ^
    src\itk_core.cpp src\itk_native_root.cpp src\itk_cli_verify.cpp third_party\miniz\miniz.c ^
    /link /LTCG /OPT:REF /OPT:ICF
if errorlevel 1 (
    echo [ERROR] Failed to compile ITK_VerifyCLI.exe
    popd
    exit /b 1
)

cl.exe /nologo /std:c++17 /O2 /GL /MT /EHsc /W3 /DNDEBUG /D_CRT_SECURE_NO_WARNINGS ^
    /Isrc /Iengine /Ithird_party\miniz ^
    /Fo:%OBJ_DIR%\test\ ^
    /Fe:%STAGE_DIR%\ITK_TestCore.exe ^
    src\itk_core.cpp src\itk_native_root.cpp src\itk_pub_export.cpp tests\verify_core.cpp third_party\miniz\miniz.c ^
    /link /LTCG /OPT:REF /OPT:ICF gdiplus.lib ole32.lib
if errorlevel 1 (
    echo [ERROR] Failed to compile ITK_TestCore.exe
    popd
    exit /b 1
)

echo.
echo [3/4] Copying CERN ROOT extractor macros, docs, and licenses ...
copy /y "engine\extract_root_to_cache.C" "%STAGE_DIR%\engine\" >nul
copy /y "engine\itk_root_extractor.cpp"  "%STAGE_DIR%\engine\" >nul
copy /y "engine\itk_bin_format.h"        "%STAGE_DIR%\engine\" >nul
copy /y "README.md"                      "%STAGE_DIR%\" >nul
copy /y "third_party\imgui\LICENSE.txt"  "%STAGE_DIR%\licenses\IMGUI_LICENSE.txt" >nul
copy /y "third_party\implot\LICENSE"     "%STAGE_DIR%\licenses\IMPLOT_LICENSE.txt" >nul
copy /y "third_party\miniz\LICENSE"      "%STAGE_DIR%\licenses\MINIZ_LICENSE.txt" >nul

echo.
echo [4/4] Verifying DLL dependencies (expect strictly Windows system DLLs) ...
dumpbin /nologo /dependents "%STAGE_DIR%\ITK_Masterboard.exe"

echo.
echo Running packaged ITK_TestCore.exe ...
"%STAGE_DIR%\ITK_TestCore.exe"
if errorlevel 1 (
    echo [ERROR] ITK_TestCore.exe failed!
    popd
    exit /b 1
)
if exist "%STAGE_DIR%\.itk_cache" rmdir /s /q "%STAGE_DIR%\.itk_cache"

echo.
echo Creating release archive dist\%PKG_NAME%.zip ...
powershell -NoProfile -Command "if (Test-Path 'dist\%PKG_NAME%.zip') { Remove-Item 'dist\%PKG_NAME%.zip' -Force }; Compress-Archive -Path '%STAGE_DIR%' -DestinationPath 'dist\%PKG_NAME%.zip' -CompressionLevel Optimal"
if errorlevel 1 (
    echo [ERROR] Failed to create zip archive.
    popd
    exit /b 1
)

echo Generating SHA256SUMS.txt ...
powershell -NoProfile -Command "$files = @('dist\%PKG_NAME%.zip', '%STAGE_DIR%\ITK_Masterboard.exe', '%STAGE_DIR%\ITK_VerifyCLI.exe', '%STAGE_DIR%\ITK_TestCore.exe'); $lines = foreach ($f in $files) { $h = (Get-FileHash -Algorithm SHA256 $f).Hash.ToLower(); \"$h  $(Split-Path $f -Leaf)\" }; $lines | Set-Content -Encoding ASCII 'dist\SHA256SUMS.txt'; Get-Content 'dist\SHA256SUMS.txt'"

echo.
echo [SUCCESS] Release package created: dist\%PKG_NAME%.zip
popd
exit /b 0
