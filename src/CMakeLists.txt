# PS5 OLED Protector. Builds inside an OnionHEN source tree as source/standby (add_subdirectory(standby)), using
# OnionHEN's injector, process and detour libraries (same layout as LiveShell). GPL-3.0.
#   standby_shellui.elf - runs inside SceShellUI (embedded in ps5-oled-protector.elf)
#   ps5-oled-protector.elf     - the payload you load
cmake_minimum_required (VERSION 3.20)
project(standby C CXX ASM)

onion_module_prologue(C_STANDARD 11 CXX_STANDARD 20)
set(D_CWD "${CMAKE_CURRENT_SOURCE_DIR}")
onion_output_dirs()

set(CMAKE_C_FLAGS "${ONION_PS5_TARGET_FLAGS} -fPIC -fPIE -march=znver2 -Wall -fstack-protector-all -ffunction-sections -fdata-sections")
set(CMAKE_CXX_FLAGS "${CMAKE_C_FLAGS}")
set(CMAKE_C_FLAGS_RELEASE "-Os -DNDEBUG")
set(CMAKE_CXX_FLAGS_RELEASE "-Os -DNDEBUG")

add_executable(standby_shellui ${D_CWD}/standby_shellui.cpp)
set_target_properties(standby_shellui PROPERTIES OUTPUT_NAME "standby_shellui.elf")
target_link_options(standby_shellui PRIVATE "-Wl,--gc-sections")
add_dependencies(standby_shellui onion_proc onion_platform onion_detour)
target_include_directories(standby_shellui PRIVATE
	"${PROJECT_ROOT}/libonion_proc/include"
	"${PROJECT_ROOT}/libonion_platform/include"
	"${PROJECT_ROOT}/libonion_detour/include"
	"${PROJECT_ROOT}/include")
target_link_directories(standby_shellui PUBLIC "${ONIONHEN_PS5_STUB_DIR}")
target_link_libraries(standby_shellui PUBLIC onion_payload onion_proc onion_platform onion_detour ScePad SceUserService kernel_sys)
onion_strip_debug(standby_shellui)

add_executable(standby ${D_CWD}/standby_daemon.cpp)
set_target_properties(standby PROPERTIES OUTPUT_NAME "ps5-oled-protector.elf")
target_link_options(standby PRIVATE "-Wl,--gc-sections")
add_dependencies(standby standby_shellui NineS onion_proc onion_platform onion_elfldr)
set_source_files_properties(${D_CWD}/standby_daemon.cpp PROPERTIES OBJECT_DEPENDS "${ONIONHEN_OUT_BIN}/standby_shellui.elf")
target_compile_definitions(standby PRIVATE STANDBY_SHELLUI_ELF="${ONIONHEN_OUT_BIN}/standby_shellui.elf")
target_include_directories(standby PRIVATE
	"${PROJECT_ROOT}/libonion_proc/include"
	"${PROJECT_ROOT}/libonion_platform/include"
	"${PROJECT_ROOT}/include")
target_link_directories(standby PUBLIC "${ONIONHEN_PS5_STUB_DIR}")
target_link_libraries(standby PUBLIC NineS onion_proc onion_platform onion_elfldr SceSystemService SceUserService kernel_sys)
onion_strip_debug(standby)
