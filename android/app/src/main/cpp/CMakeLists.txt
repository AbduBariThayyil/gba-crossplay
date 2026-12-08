cmake_minimum_required(VERSION 3.22.1)
project(linkboy C)

set(CORE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../core)
set(MGBA_DIR ${CMAKE_CURRENT_SOURCE_DIR}/vendor/mgba)

add_library(linkboy SHARED
    jni_bridge.c
    ${CORE_DIR}/link_protocol.c
    ${CORE_DIR}/turbo_sync.c
)

target_include_directories(linkboy PRIVATE
    ${CORE_DIR}
    ${MGBA_DIR}/include
)

find_library(log-lib log)
find_library(z-lib z)
find_library(gles-lib GLESv3)

target_link_libraries(linkboy
    ${MGBA_DIR}/lib/libmgba.a
    ${z-lib}
    ${gles-lib}
    ${log-lib}
)
