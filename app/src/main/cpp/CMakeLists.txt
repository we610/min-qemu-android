cmake_minimum_required(VERSION 3.22.1)
project("minqemu" C ASM)

set(SRC ${CMAKE_CURRENT_SOURCE_DIR})
enable_language(ASM)
set_property(SOURCE ${SRC}/guest.S PROPERTY LANGUAGE ASM)

add_library(minqemu SHARED
    ${SRC}/guest.S
    ${SRC}/mini_qemu_jni.c)

target_compile_options(minqemu PRIVATE -O2 -Wall -Wextra)
find_library(log-lib log)
target_link_libraries(minqemu ${log-lib})
