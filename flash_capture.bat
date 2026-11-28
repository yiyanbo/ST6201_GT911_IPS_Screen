@echo off
REM ============================================
REM  flash + boot-log capture in ONE process
REM  烧录后 esptool 自动 hard-reset，本进程立刻
REM  打开串口抓 0 秒起的启动日志（不会错过开机）
REM  用法: flash_capture.bat            COM4, 抓 25s
REM        flash_capture.bat COM5 30    换口/换时长
REM ============================================
set IDF_PATH=E:/esp/v6.1/esp-idf
set IDF_TOOLS_PATH=E:/Espressif
set IDF_PYTHON_ENV_PATH=E:/Espressif/tools/python/v6.1/venv
set ESP_IDF_VERSION=6.1
set IDF_CCACHE_ENABLE=1
set PYTHONUTF8=1
set PATH=E:/Espressif/tools/ccache/4.12.1/ccache-4.12.1-windows-x86_64;E:/Espressif/tools/xtensa-esp-elf/esp-15.2.0_20251204/xtensa-esp-elf/bin;E:/Espressif/tools/cmake/4.0.3/bin;E:/Espressif/tools/ninja/1.12.1;E:/Espressif/tools/python/v6.1/venv/Scripts;%PATH%

set PY=E:/Espressif/tools/python/v6.1/venv/Scripts/python.exe
set PORT=COM4
if not "%~1"=="" set PORT=%~1
set CAPSEC=25
if not "%~2"=="" set CAPSEC=%~2

cd /d E:/ESP-IDF/workspace/ST6201_GT911_IPS_Screen

echo === build (incremental) ===
"%PY%" .workbuddy\idf_launcher.py build
if not "%ERRORLEVEL%"=="0" goto fail

echo === flash + capture (%PORT%, %CAPSEC%s) ===
"%PY%" .workbuddy\flash_and_capture.py %PORT% %CAPSEC% .workbuddy\flash_cap_last.txt
if not "%ERRORLEVEL%"=="0" goto fail

echo === DONE, log saved to .workbuddy\flash_cap_last.txt ===
pause
exit /b 0

:fail
echo === FAILED, see output above ===
pause
exit /b 1
