cmake_minimum_required(VERSION 3.20.0)

# Fall algorithm: Richard's Nordic_Algo repo as the fall_algo/ submodule, used
# as-is except: its main.c is replaced by ../src/fall_task.c, its barometer.c
# by ../src/sn_baro.c (same barometer.h hooks, used by the fall check), and its
# imu_fifo.c by ../src/imu_fifo.c (adds the INT1 FIFO-threshold interrupt).
# The modules in ../src are shared with the wearable app (../app).
set(FALL_ALGO ${CMAKE_CURRENT_SOURCE_DIR}/../fall_algo)
list(APPEND EXTRA_DTC_OVERLAY_FILE ${CMAKE_CURRENT_SOURCE_DIR}/../fall_sensors.overlay)
# st,lps33 binding.
list(APPEND DTS_ROOT ${FALL_ALGO})

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(safenet_wearable)

file(GLOB fall_sources ${FALL_ALGO}/src/*.c)
list(FILTER fall_sources EXCLUDE REGEX "/(main|barometer|imu_fifo)\\.c$")
# Required by the algorithm (see its CMakeLists.txt).
set_source_files_properties(${fall_sources} PROPERTIES COMPILE_OPTIONS "-fno-fast-math;-ffp-contract=off")

set(W ${CMAKE_CURRENT_SOURCE_DIR}/../src)
target_sources(app PRIVATE src/main.c ${W}/sn_touch.c ${W}/fall_task.c ${W}/event_log.c ${W}/sn_baro.c
                   ${W}/imu_fifo.c ${W}/sample_clock_test.c ${fall_sources})
# safenet_proto.h: common/ (safenet-common).
target_include_directories(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../common ${W} ${FALL_ALGO}/src)

if(CONFIG_SN_PERF_METRICS)
  target_sources(app PRIVATE ${W}/profile_metrics.c)
endif()
