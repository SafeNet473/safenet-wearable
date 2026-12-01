# SafeNet wearable with voice: fall detection (LSM6DSO + LPS33), the AT42QT1010
# touch sensor, and red/green from the USB console until buttons are wired.
# The modules live in ../wearable/src, shared with the older wearable app.
cmake_minimum_required(VERSION 3.20.0)

# Fall algorithm: the fall_algo/ submodule, used as-is except its main.c
# (replaced by fall_task.c) and barometer.c (replaced by sn_baro.c).
set(FALL_ALGO ${CMAKE_CURRENT_SOURCE_DIR}/../fall_algo)
list(APPEND EXTRA_DTC_OVERLAY_FILE ${CMAKE_CURRENT_SOURCE_DIR}/../wearable/fall_sensors.overlay)
list(APPEND DTS_ROOT ${FALL_ALGO}) # st,lps33 binding

# The SafeNet wearable PCB's board definition (boards/safenet/safenet_wearable).
list(APPEND BOARD_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/..)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(safenet_wearable_voice)

file(GLOB fall_sources ${FALL_ALGO}/src/*.c)
# wearable/src/imu_fifo.c (INT1-driven FIFO, high_sleep) replaces fall_algo's.
list(FILTER fall_sources EXCLUDE REGEX "/(main|barometer|imu_fifo)\\.c$")
set_source_files_properties(${fall_sources} PROPERTIES COMPILE_OPTIONS "-fno-fast-math;-ffp-contract=off")

set(W ${CMAKE_CURRENT_SOURCE_DIR}/../wearable/src)
target_sources(app PRIVATE
  ${fall_sources}
  ${W}/fall_task.c
  ${W}/imu_fifo.c
  ${W}/sample_clock_test.c
  ${W}/event_log.c
  ${W}/sn_baro.c
  ${W}/sn_touch.c
  src/main.c
  ${W}/sn_alarm.c
  ${W}/sn_beacon.c
  ${W}/sn_battery.c
  ${W}/sn_batt_led.c
  ${W}/sn_call.c
  ${W}/sn_clips.c
  ${W}/sn_clips_data.c
  ${W}/audio/audio.c
  ${W}/audio/voice_crypto.c
  ${CMAKE_CURRENT_SOURCE_DIR}/../nrf_common/sn_txpower.c
  # Provisioning: company ID, wearable ID and voice key set by the totem (sn_prov/).
  ${CMAKE_CURRENT_SOURCE_DIR}/../nrf_common/sn_prov.c
  ${CMAKE_CURRENT_SOURCE_DIR}/../sn_prov/sn_prov_parse.c
)
# safenet_proto.h lives at the repo root.
target_include_directories(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/.. ${W} ${W}/audio ${FALL_ALGO}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/../nrf_common)
if(CONFIG_SN_PERF_METRICS)
  target_sources(app PRIVATE ${W}/profile_metrics.c)
endif()

# Bench power test hook (sensor settings over SWD), never in a release build.
if(CONFIG_SN_POWERTEST)
  target_sources(app PRIVATE ${W}/sn_powertest.c)
endif()

# Experimental single-precision fall detector (bench): every file that includes
# the detector headers must agree on FallReal, so it is app-wide.
if(CONFIG_SN_FALL_FLOAT)
  target_compile_definitions(app PRIVATE FALL_USE_FLOAT)
endif()

