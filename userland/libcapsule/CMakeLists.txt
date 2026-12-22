cmake_minimum_required(VERSION 3.20)

set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)

project(pacha_capsule C)

include(../native/library.cmake)
native_library(capsule native/capsule.c native/environment.c native/service.c native/ready.c ../bootstrap/elf.c)
target_include_directories(capsule PRIVATE ../bootstrap ../../musl/pachaos/include)
