cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(safenet_touch_test)

# sn_touch is the wearable's module; this bench app builds the same file.
set(WEARABLE_SRC ${CMAKE_CURRENT_SOURCE_DIR}/../wearable/src)
target_sources(app PRIVATE src/main.c ${WEARABLE_SRC}/sn_touch.c)
target_include_directories(app PRIVATE ${WEARABLE_SRC})
