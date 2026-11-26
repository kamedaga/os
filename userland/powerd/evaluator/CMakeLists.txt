# Build the read-only namespace interpreter from the same unmodified ACPICA
# sources as the driver runtime. Select only the unconditional core objects.
set(linux "${CMAKE_CURRENT_LIST_DIR}/../../../kobox2/linux-sandbox")
set(core "${linux}/drivers/acpi/acpica")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${core}/Makefile")
file(READ "${core}/Makefile" kbuild)
string(REPLACE "\\\n" " " kbuild "${kbuild}")
string(REGEX MATCHALL "acpi-y[ \t]*[:+]=[^\n]*" groups "${kbuild}")
set(sources "${core}/utcache.c" "${core}/hwpci.c")
foreach(group IN LISTS groups)
  string(REGEX MATCHALL "[a-z0-9]+\\.o" objects "${group}")
  foreach(object IN LISTS objects)
    string(REPLACE ".o" ".c" source "${object}")
    list(APPEND sources "${core}/${source}")
  endforeach()
endforeach()
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/include")
file(CREATE_LINK "${linux}/include/acpi" "${CMAKE_CURRENT_BINARY_DIR}/include/acpi" SYMBOLIC)
add_library(power_namespace OBJECT ${sources} osl.c discovery.c trace.c "${linux}/kobox/boot/power_tables.c")
target_include_directories(power_namespace PRIVATE include "${CMAKE_CURRENT_BINARY_DIR}/include" "${core}" "${linux}/kobox/boot")
target_compile_definitions(power_namespace PRIVATE _LINUX ACPI_USE_LOCAL_CACHE ACPI_REDUCED_HARDWARE ACPI_PCI_CONFIGURED)
target_compile_options(power_namespace PRIVATE
    "--sysroot=${PACHAOS_MUSL_LIBC_ROOT}/default/sysroot" -std=gnu11 -D_XOPEN_SOURCE=700
    -Oz -fPIE -mno-red-zone -fno-stack-protector -fno-plt -ffunction-sections -fdata-sections)
target_sources(${PROJECT_NAME} PRIVATE $<TARGET_OBJECTS:power_namespace>)

target_link_options(${PROJECT_NAME} PRIVATE -Wl,--wrap=acpi_ex_write_data_to_field,--wrap=acpi_ev_queue_notify_request)
