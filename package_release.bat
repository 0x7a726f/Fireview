@echo off
setlocal enabledelayedexpansion

set "VERSION=v1.6.1"
if not "%~1"=="" set "VERSION=%~1"

set "APP_DIR=%~dp0"
if "%APP_DIR:~-1%"=="\" set "APP_DIR=%APP_DIR:~0,-1%"
pushd "%APP_DIR%"

echo ============================================================================
echo  Fireview Native C++17 Release Packager (%VERSION% - Win64 Static CRT)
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

set "PKG_NAME=Fireview_%VERSION%_win64"
set "STAGE_DIR=dist\%PKG_NAME%"
set "OBJ_DIR=build\obj_release"

if exist "%STAGE_DIR%" rmdir /s /q "%STAGE_DIR%"
if exist "%OBJ_DIR%" rmdir /s /q "%OBJ_DIR%"
mkdir "%STAGE_DIR%"
mkdir "%STAGE_DIR%\licenses"
mkdir "%OBJ_DIR%"

echo.
echo [1/3] Compiling embedded icon and version resource (resources\fireview.rc) ...
rc.exe /nologo /fo %OBJ_DIR%\fireview.res resources\fireview.rc
if errorlevel 1 (
    echo [ERROR] rc.exe failed.
    popd
    exit /b 1
)

echo.
echo [2/3] Compiling standalone Fireview.exe (/MT /O2 /GL /LTCG) ...
cl.exe /nologo /std:c++17 /O2 /GL /MT /EHsc /W3 /MP /DNDEBUG /D_CRT_SECURE_NO_WARNINGS /DMINIZ_NO_ARCHIVE_APIS /DMINIZ_NO_STDIO ^
    /Isrc /Ithird_party\miniz /Ithird_party\imgui /Ithird_party\imgui\backends /Ithird_party\implot ^
    /Fo:%OBJ_DIR%\ ^
    /Fe:%STAGE_DIR%\Fireview.exe ^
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
    %OBJ_DIR%\fireview.res ^
    /link /LTCG /OPT:REF /OPT:ICF /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup ^
    d3d11.lib dxgi.lib d3dcompiler.lib user32.lib gdi32.lib gdiplus.lib ole32.lib comdlg32.lib shell32.lib
if errorlevel 1 (
    echo [ERROR] Failed to compile Fireview.exe
    popd
    exit /b 1
)

echo.
echo [3/3] Staging docs, licenses, and verifying Windows-system-only DLLs ...
copy /y "README.md"                      "%STAGE_DIR%\" >nul
copy /y "third_party\imgui\LICENSE.txt"  "%STAGE_DIR%\licenses\IMGUI_LICENSE.txt" >nul
copy /y "third_party\implot\LICENSE"     "%STAGE_DIR%\licenses\IMPLOT_LICENSE.txt" >nul
copy /y "third_party\miniz\LICENSE"      "%STAGE_DIR%\licenses\MINIZ_LICENSE.txt" >nul

dumpbin /nologo /dependents "%STAGE_DIR%\Fireview.exe"

echo.
echo Creating release archive dist\%PKG_NAME%.zip ...
powershell -NoProfile -Command "if (Test-Path 'dist\%PKG_NAME%.zip') { Remove-Item 'dist\%PKG_NAME%.zip' -Force }; Compress-Archive -Path '%STAGE_DIR%' -DestinationPath 'dist\%PKG_NAME%.zip' -CompressionLevel Optimal"
if errorlevel 1 (
    echo [ERROR] Failed to create zip archive.
    popd
    exit /b 1
)

echo Generating SHA256SUMS.txt ...
powershell -NoProfile -Command "$files = @('dist\%PKG_NAME%.zip', '%STAGE_DIR%\Fireview.exe'); $lines = foreach ($f in $files) { $h = (Get-FileHash -Algorithm SHA256 $f).Hash.ToLower(); \"$h  $(Split-Path $f -Leaf)\" }; $lines | Set-Content -Encoding ASCII 'dist\SHA256SUMS.txt'; Get-Content 'dist\SHA256SUMS.txt'"

echo.
echo [SUCCESS] Release package created: dist\%PKG_NAME%.zip
popd
exit /b 0
