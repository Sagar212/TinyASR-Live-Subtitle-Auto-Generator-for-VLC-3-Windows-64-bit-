cmake_minimum_required(VERSION 3.16)
project(vlc_tinyasr_plugin C)

set(CMAKE_C_STANDARD 11)

# Point VLC_SDK_DIR to the extracted VLC 3.0.x SDK (include/vlc/plugins & lib/)
set(VLC_SDK_DIR "" CACHE PATH "Path to VLC 3.0.x SDK root")

if(NOT VLC_SDK_DIR)
    message(FATAL_ERROR "Set -DVLC_SDK_DIR=<path-to-vlc-3.0-sdk> to build libtinyasr_plugin.dll")
endif()

add_library(tinyasr_plugin SHARED tinyasr_filter.c)

target_include_directories(tinyasr_plugin PRIVATE
    "${VLC_SDK_DIR}/include"
    "${VLC_SDK_DIR}/include/vlc/plugins"
)

target_compile_definitions(tinyasr_plugin PRIVATE
    MODULE_STRING="tinyasr"
    __PLUGIN__
    HAVE_CONFIG_H=0
)

target_link_libraries(tinyasr_plugin PRIVATE
    "${VLC_SDK_DIR}/lib/libvlccore.lib"
    ws2_32
)

set_target_properties(tinyasr_plugin PROPERTIES
    PREFIX "lib"
    OUTPUT_NAME "tinyasr_plugin"
)
