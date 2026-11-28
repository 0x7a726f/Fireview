@echo off
setlocal
set "APP_DIR=%~dp0"
set "VENV_PY=%APP_DIR%..\.venv\Scripts\python.exe"
set "LOCAL_VENV_PY=%APP_DIR%.venv\Scripts\python.exe"

if exist "%LOCAL_VENV_PY%" (
    set "PY_EXE=%LOCAL_VENV_PY%"
) else if exist "%VENV_PY%" (
    set "PY_EXE=%VENV_PY%"
) else (
    set "PY_EXE=python"
)

echo Launching ATLAS ITkPixV2 Masterboard using: %PY_EXE%
"%PY_EXE%" "%APP_DIR%app.py" %*
if errorlevel 1 (
    echo.
    echo [ERROR] ITK App exited with error code %errorlevel%.
    pause
)
endlocal
