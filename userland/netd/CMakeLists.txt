cmake_minimum_required(VERSION 3.20)
project(netd NONE)
find_package(Python3 REQUIRED COMPONENTS Interpreter)

# コンソール起動と単独ビルドで、同じ native libc と新 ABI のソースを使う。
set(image "${CMAKE_CURRENT_BINARY_DIR}/netd.elf")
add_custom_command(
  OUTPUT "${image}"
  COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/build_netd.py" "${image}"
  DEPENDS build_netd.py ../kobox2_owner/build_driver.py ../root/build.py
  DEPFILE "${image}.d"
  VERBATIM
)
add_custom_target(netd ALL DEPENDS "${image}")
