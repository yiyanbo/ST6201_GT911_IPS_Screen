@echo off
REM ============================================
REM  ST6201_GT911_IPS_Screen INCREMENTAL build
REM  跳过 reconfigure，直接 ninja 增量编译（秒级起步）
REM  前提：build 目录已由 build.bat 配置过一次
REM  改了 sdkconfig / CMakeLists / 新增源文件时请用 build.bat
REM ============================================
set IDF_PATH=E:/esp/v6.1/esp-idf
set IDF_TOOLS_PATH=E:/Espressif
set IDF_PYTHON_ENV_PATH=E:/Espressif/tools/python/v6.1/venv
set ESP_IDF_VERSION=6.1
set IDF_CCACHE_ENABLE=1
set PYTHONUTF8=1
set PATH=E:/Espressif/tools/ccache/4.12.1/ccache-4.12.1-windows-x86_64;E:/Espressif/tools/xtensa-esp-elf/esp-15.2.0_20251204/xtensa-esp-elf/bin;E:/Espressif/tools/cmake/4.0.3/bin;E:/Espressif/tools/ninja/1.12.1;E:/Espressif/tools/python/v6.1/venv/Scripts;%PATH%

if not exist "E:/ESP-IDF/workspace/ST6201_GT911_IPS_Screen/build/build.ninja" (
    echo [build_fast] build 目录不存在，请先运行 build.bat 完成一次完整配置
    pause
    exit /b 1
)

cd /d E:/ESP-IDF/workspace/ST6201_GT911_IPS_Screen/build
echo === incremental ninja start ===
ninja.exe
if not "%ERRORLEVEL%"=="0" goto fail

echo === BUILD SUCCESS ===
dir /b *.bin
pause
exit /b 0

:fail
echo === FAILED, see output above ===
pause
exit /b 1
