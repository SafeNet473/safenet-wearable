cmake_minimum_required(VERSION 3.20.0)

# Fall algorithm: Richard's Nordic_Algo repo as the fall_algo/ submodule, used
# as-is except: its main.c is replaced by src/fall_task.c, and the barometer
# is left out (barometer.c -> src/barometer_off.c, IMU-only fall_imu.overlay).
set(FALL_ALGO ${CMAKE_CURRENT_SOURCE_DIR}/../fall_algo)
list(APPEND EXTRA_DTC_OVERLAY_FILE ${CMAKE_CURRENT_SOURCE_DIR}/fall_imu.overlay)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(safenet_wearable)

file(GLOB fall_sources ${FALL_ALGO}/src/*.c)
list(FILTER fall_sources EXCLUDE REGEX "/(main|barometer)\\.c$")
# Required by the algorithm (see its CMakeLists.txt).
set_source_files_properties(${fall_sources} PROPERTIES COMPILE_OPTIONS "-fno-fast-math;-ffp-contract=off")

target_sources(app PRIVATE src/main.c src/fall_task.c src/event_log.c src/barometer_off.c ${fall_sources})
# safenet_proto.h lives at the repo root.
target_include_directories(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/.. ${FALL_ALGO}/src)
