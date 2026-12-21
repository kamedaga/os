cmake_minimum_required(VERSION 3.20)
set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
project(pacha_native C)

foreach(lib pacha ipc capsule)
  add_subdirectory(../lib${lib} ${lib})
endforeach()
