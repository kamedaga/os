cmake_minimum_required(VERSION 3.20)
project(filed NONE)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../..")

# packと同じビルダーに集約し、root内と単体で異なるABIをリンクしない。
add_custom_target(filed ALL
    COMMAND "${Python3_EXECUTABLE}" -B userland/storage_boot/build_storage.py
            --filed "${CMAKE_CURRENT_BINARY_DIR}/filed.elf"
    BYPRODUCTS "${CMAKE_CURRENT_BINARY_DIR}/filed.elf"
    WORKING_DIRECTORY "${REPO_ROOT}" VERBATIM)

# 単体ビルドにもストレージ用サンドボックスを添える。
set(SANDBOX "${CMAKE_CURRENT_BINARY_DIR}/sandbox.elf")
add_custom_command(OUTPUT "${SANDBOX}"
    DEPFILE "${SANDBOX}.d"
    COMMAND bash userland/kobox2_adapter/build-sandbox.sh "${SANDBOX}" --storage
    DEPENDS "${REPO_ROOT}/userland/kobox2_adapter/build-sandbox.sh"
    WORKING_DIRECTORY "${REPO_ROOT}" VERBATIM)
add_custom_target(filed_sandbox ALL DEPENDS "${SANDBOX}")
add_dependencies(filed filed_sandbox)
