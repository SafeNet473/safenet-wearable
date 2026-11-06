# SafeNet wearable, button-only voice build: no fall sensors, red and green
# from the USB console. The modules live in ../wearable/src, shared with the
# full wearable once falls come back.
cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(safenet_wearable_voice)

set(W ${CMAKE_CURRENT_SOURCE_DIR}/../wearable/src)
target_sources(app PRIVATE
  src/main.c
  ${W}/sn_alarm.c
  ${W}/sn_beacon.c
  ${W}/sn_call.c
  ${W}/audio/audio.c
  ${W}/audio/voice_crypto.c
  ${CMAKE_CURRENT_SOURCE_DIR}/../nrf_common/sn_txpower.c
)
# safenet_proto.h lives at the repo root.
target_include_directories(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/.. ${W} ${W}/audio
  ${CMAKE_CURRENT_SOURCE_DIR}/../nrf_common)
