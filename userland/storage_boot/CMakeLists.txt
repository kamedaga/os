cmake_minimum_required(VERSION 3.16)
project(storage_boot NONE)
find_package(Python3 REQUIRED COMPONENTS Interpreter)

# packと単独ビルドで同じnative libc・ABI生成経路を使う。
add_custom_target(storage_boot ALL
  COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/build_storage.py"
          "${CMAKE_CURRENT_BINARY_DIR}/storage_boot.elf"
  BYPRODUCTS "${CMAKE_CURRENT_BINARY_DIR}/storage_boot.elf"
  VERBATIM)
