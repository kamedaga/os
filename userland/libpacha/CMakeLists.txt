cmake_minimum_required(VERSION 3.20)

set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)

project(pacha C)

include(../native/library.cmake)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(abi ${CMAKE_CURRENT_SOURCE_DIR}/../../abi/include)
set(generator ${CMAKE_CURRENT_SOURCE_DIR}/native/generate.py)
set(gen ${CMAKE_CURRENT_BINARY_DIR}/generated)
add_custom_command(OUTPUT ${gen}/native.c ${gen}/pacha/native.h
  COMMAND ${Python3_EXECUTABLE} ${generator} ${abi}/pacha/calls.def ${gen}
  DEPENDS ${generator} ${abi}/pacha/calls.def VERBATIM)

native_library(pacha ${gen}/native.c)
target_include_directories(pacha PUBLIC ${gen} ${abi})
install(DIRECTORY ${gen}/pacha ${abi}/pacha DESTINATION include)
