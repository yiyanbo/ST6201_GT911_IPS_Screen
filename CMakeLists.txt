# The following lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.5)

# P4-A：OTA 版本比较依据。单一真源 = 仓库根 version.txt
# 固件版本号（esp_app_get_description）、manifest 版本号、CI tag 全部读它
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/version.txt" PROJECT_VER)
string(STRIP "${PROJECT_VER}" PROJECT_VER)

# 真源变更自动触发重新配置（否则 file(READ) 只在配置期读一次，
# 改 version.txt 不重链，固件里永远是旧版本号——1.0.17 首烧实测踩坑）
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
             "${CMAKE_CURRENT_SOURCE_DIR}/version.txt")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(app-template)
