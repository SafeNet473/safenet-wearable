# Mic test for the SafeNet wearable PCB: streams the microphone as raw 16 kHz
# 16-bit mono PCM over SEGGER RTT (SWD), no USB needed. See tools/mic_rtt.sh.
cmake_minimum_required(VERSION 3.20.0)
list(APPEND BOARD_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(safenet_mic_test)
set(W ${CMAKE_CURRENT_SOURCE_DIR}/../../src)
target_sources(app PRIVATE src/main.c ${W}/audio/audio.c)
target_include_directories(app PRIVATE ${W}/audio)
