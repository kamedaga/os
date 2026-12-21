cmake_minimum_required(VERSION 3.16)

set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)

project(lpr_supervisor C ASM)

set(REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../..")
set(LPR_SUPERVISOR_ELF "${CMAKE_BINARY_DIR}/lpr_supervisor.elf")
# 旧LPRの資格情報試験用ビルドと、Jobを受け取る起動経路を分ける。
option(LPRS_LEGACY_RUNTIME "Build the previous LPR runtime for compatibility tests" OFF)
if(NOT LPRS_LEGACY_RUNTIME AND NOT LPRS_TEST_CREDENTIALS)
  add_custom_target(lpr_supervisor ALL
    COMMAND python3 -B "${CMAKE_CURRENT_SOURCE_DIR}/build.py" "${LPR_SUPERVISOR_ELF}"
    BYPRODUCTS "${LPR_SUPERVISOR_ELF}"
    WORKING_DIRECTORY "${REPO_ROOT}"
    VERBATIM)
  return()
endif()

include("${REPO_ROOT}/userland/cmake/pachaos_native_dependencies.cmake")
option(LPRS_TEST_CREDENTIALS "Seed distinct IDs for QEMU credential regression only" OFF)
set(LPRS_TEST_CFLAGS "-D__pachaos__")
if(LPRS_TEST_CREDENTIALS)
  string(APPEND LPRS_TEST_CFLAGS " -DLPRS_TEST_CREDENTIALS=1")
endif()

add_custom_command(
  OUTPUT "${LPR_SUPERVISOR_ELF}"
  COMMAND
    ${CMAKE_COMMAND} -E env
      "PACHAOS_MUSL_APP_SOURCE=${CMAKE_CURRENT_SOURCE_DIR}/src/main.c"
      "PACHAOS_MUSL_EXTRA_SOURCES=${CMAKE_CURRENT_SOURCE_DIR}/src/accounts.c ${CMAKE_CURRENT_SOURCE_DIR}/src/sysv_shm.c ${REPO_ROOT}/userland/libaccount/src/account.c ${REPO_ROOT}/userland/unixd/src/client.c ${REPO_ROOT}/userland/unixd/src/client_wire.c ${REPO_ROOT}/userland/libipc/src/ipc.c ${REPO_ROOT}/userland/libipc/src/status.c ${REPO_ROOT}/userland/libpacha/src/syscall.c ${REPO_ROOT}/userland/libpacha/src/trace.c ${REPO_ROOT}/userland/libfiled_client/src/client.c ${REPO_ROOT}/kobox2/protocol/src/filesystem.c"
      "PACHAOS_MUSL_EXTRA_INCLUDE_DIRS=${CMAKE_CURRENT_SOURCE_DIR}/include ${REPO_ROOT}/userland/libaccount/include ${REPO_ROOT}/userland/unixd/include ${REPO_ROOT}/userland/filed/include ${REPO_ROOT}/userland/libipc/include ${REPO_ROOT}/userland/libpacha/include ${REPO_ROOT}/userland/libfiled_client/include ${REPO_ROOT}/kobox2/protocol/include ${REPO_ROOT}/kobox2/protocol/generated/include"
      "PACHAOS_MUSL_EXTRA_CFLAGS=${LPRS_TEST_CFLAGS}"
      bash "${REPO_ROOT}/musl/pachaos/build/build-app-dynamic.sh" "${LPR_SUPERVISOR_ELF}"
  DEPENDS ${PACHAOS_NATIVE_DEPENDENCIES}
    "${REPO_ROOT}/userland/libfiled_client/src/client.c"
    "${REPO_ROOT}/userland/libfiled_client/include/filed_client/client.h"
    "${REPO_ROOT}/userland/filed/include/filed/client_rights.h"
    "${REPO_ROOT}/kobox2/protocol/src/filesystem.c"
    "${REPO_ROOT}/kobox2/protocol/include/kobox2/filesystem.h"
    "${REPO_ROOT}/kobox2/protocol/generated/include/kobox2/filesystem_layout.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/main.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/accounts.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/accounts.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/sysv_shm.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/sysv_shm.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/credentials.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/cgroup.h"
    "${REPO_ROOT}/userland/libaccount/src/account.c"
    "${REPO_ROOT}/userland/libaccount/include/pacha/account.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/include/lpr_supervisor/boot_config.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/include/lpr_supervisor/ipc_protocol.h"
    "${REPO_ROOT}/userland/unixd/src/client.c"
    "${REPO_ROOT}/userland/unixd/src/client_wire.c"
    "${REPO_ROOT}/userland/unixd/include/unixd/client.h"
    "${REPO_ROOT}/userland/unixd/include/unixd/ipc_protocol.h"
    "${REPO_ROOT}/userland/unixd/include/unixd/poll.h"
    "${REPO_ROOT}/userland/unixd/include/unixd/transport.h"
    "${REPO_ROOT}/userland/unixd/include/unixd/transfer.h"
    "${REPO_ROOT}/userland/libipc/src/ipc.c"
    "${REPO_ROOT}/userland/libipc/src/status.c"
    "${REPO_ROOT}/userland/libipc/include/pacha/status.h"
    "${REPO_ROOT}/userland/libipc/include/pacha/service_abi.h"
    "${REPO_ROOT}/userland/libpacha/include/pacha/abi.h"
    "${REPO_ROOT}/userland/libpacha/src/syscall.c"
    "${REPO_ROOT}/userland/libpacha/src/trace.c"
    "${REPO_ROOT}/musl/pachaos/build/build-app-dynamic.sh"
    "${REPO_ROOT}/musl/pachaos/build/build-runtime.sh"
    "${REPO_ROOT}/musl/pachaos/include/pachaos/abi.h"
  WORKING_DIRECTORY "${REPO_ROOT}"
  VERBATIM
)

add_custom_target(lpr_supervisor ALL DEPENDS "${LPR_SUPERVISOR_ELF}")
