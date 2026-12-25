cmake_minimum_required(VERSION 3.14.0)
project(emu68-nvme-driver VERSION 1.11)

string(TIMESTAMP CURRENT_DATE "(%d.%m.%Y)")
if(EMU68_BUILD_STAMP)   # local-build marker from the stack's build.sh; empty in releases
    string(APPEND CURRENT_DATE " ${EMU68_BUILD_STAMP}")
endif()
set(VERSTRING "$VER: ${PROJECT_NAME} ${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR} ${CURRENT_DATE}")

find_package(Emu68Common 3.0 REQUIRED) # 3.0: the major version; 2.10: drv_timer_arm_us(); 2.7: bitops.h; 2.6: reset_guard_set_defer(), reset_guard_done()
find_package(Emu68PCIe 3.0 REQUIRED) # 3.0: pcie.library (bcmpcie.library before), proto/pcie.h

if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
    set(CMAKE_INSTALL_PREFIX "${CMAKE_SOURCE_DIR}/install" CACHE PATH "Install path" FORCE)
endif()

add_subdirectory(tools)
add_subdirectory(nvme.device)
add_subdirectory(tests)
