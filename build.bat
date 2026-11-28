@echo off
REM ============================================
REM  ST6201_GT911_IPS_Screen build script
REM  usage:
REM    build.bat          build only
REM    build.bat flash    build then flash to COM4
REM    build.bat flash COM5  other port
REM ============================================
set IDF_PATH=E:/esp/v6.1/esp-idf
set IDF_TOOLS_PATH=E:/Espressif
set IDF_PYTHON_ENV_PATH=E:/Espressif/tools/python/v6.1/venv
set ESP_IDF_VERSION=6.1
set IDF_CCACHE_ENABLE=1
set PYTHONUTF8=1
set PATH=E:/Espressif/tools/ccache/4.12.1/ccache-4.12.1-windows-x86_64;E:/Espressif/tools/xtensa-esp-elf/esp-15.2.0_20251204/xtensa-esp-elf/bin;E:/Espressif/tools/cmake/4.0.3/bin;E:/Espressif/tools/ninja/1.12.1;E:/Espressif/tools/python/v6.1/venv/Scripts;%PATH%

set PY=E:/Espressif/tools/python/v6.1/venv/Scripts/python.exe
set LAUNCHER=.workbuddy\idf_launcher.py
set PORT=COM4
if not "%~2"=="" set PORT=%~2

cd /d E:/ESP-IDF/workspace/ST6201_GT911_IPS_Screen

echo === [1/2] configure ===
"%PY%" %LAUNCHER% reconfigure
if not "%ERRORLEVEL%"=="0" goto fail

echo === [2/2] build ===
"%PY%" %LAUNCHER% build
if not "%ERRORLEVEL%"=="0" goto fail

echo === BUILD SUCCESS ===
dir build\*.bin

if /i "%~1"=="flash" (
    echo === flashing to %PORT% ===
    "%PY%" %LAUNCHER% -p %PORT% flash
    if not "%ERRORLEVEL%"=="0" goto fail
    echo === FLASH DONE ===
)

pause
exit /b 0

:fail
echo === FAILED, see output above ===
pause
exit /b 1
