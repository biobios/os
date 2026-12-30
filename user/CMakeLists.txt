cmake_minimum_required(VERSION 3.20)
project(OZ_USER_SPACE LANGUAGES C CXX ASM)

# Freestanding environment settings
set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_compile_options(
    -Wall
    -Wextra
    $<$<BOOL:${OZ_WERROR}>:-Werror>
    -ffreestanding
    -fno-builtin
    -fno-stack-protector
    -nostdlib
    -mno-red-zone
    $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>
)

if(DEFINED ozlib_SOURCE_DIR)
    include_directories(${ozlib_SOURCE_DIR}/include)
endif()

# Layer 1: Minimal zero-dependency syscall ABI (CPtr + Call/Recv/Reply/ReplyRecv)
add_library(oz_sys STATIC
    lib/sys/src/ipc.cpp
)
target_include_directories(oz_sys PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/lib/sys/include
)

# Layer 2: Kernel protocol free functions (1:1 with common/include/oz ABI)
add_library(oz_kproto STATIC
    lib/kproto/src/kproto.cpp
)
target_include_directories(oz_kproto PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/lib/kproto/include
)
target_link_libraries(oz_kproto PUBLIC oz_sys)

# Layer 3: Process runtime core (RootCSpace, OwnedCPtr, SubCSpace, sync, cxx_rt, heap)
add_library(oz_rt STATIC
    lib/rt/src/root_cspace.cpp
    lib/rt/src/root_cspace_default_config.cpp
    lib/rt/src/sync.cpp
    lib/rt/src/cxx_rt.cpp
    lib/rt/src/malloc.cpp
)
target_include_directories(oz_rt PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/lib/rt/include
)
target_link_libraries(oz_rt PUBLIC oz_kproto)

# Legacy syscall & slot allocator compatibility library
add_library(oz_legacy_sys STATIC
    lib/legacy/syscall.cpp
    lib/legacy/sys_cap.cpp
    lib/legacy/sys_mem.cpp
    lib/legacy/sys_ipc.cpp
    lib/legacy/sys_sched.cpp
    lib/legacy/sys_device.cpp
    lib/cspace_allocator.cpp
)
target_include_directories(oz_legacy_sys PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/lib
)
target_link_libraries(oz_legacy_sys PUBLIC oz_rt)

# Legacy combined runtime/syscall compatibility library
add_library(oz_syscall STATIC
    lib/legacy/legacy_heap_backend.cpp
    lib/smp_worker.cpp
    lib/crt0.cpp
)
target_link_libraries(oz_syscall PUBLIC oz_rt oz_legacy_sys)

# Common font asset library
add_library(oz_font STATIC
    ${CMAKE_SOURCE_DIR}/common/src/Font.cpp
)

# Common user-space linker script and target helper
set(USER_COMMON_LD "${CMAKE_CURRENT_SOURCE_DIR}/common.ld")

function(oz_add_user_executable TARGET)
    cmake_parse_arguments(ARG "" "" "SOURCES;LIBS" ${ARGN})
    add_executable(${TARGET} ${ARG_SOURCES} "${USER_COMMON_LD}")
    target_link_libraries(${TARGET} PRIVATE "-Wl,--start-group" oz_syscall oz_legacy_sys oz_rt "-Wl,--end-group" ${ARG_LIBS})
    target_link_options(${TARGET} PRIVATE "-T${USER_COMMON_LD}" "-nostdlib" "-static")
endfunction()

# =============================================================================
# User-space Daemons and Commands
# =============================================================================

# init process
oz_add_user_executable(init SOURCES src/init/main.cpp)

# console process
oz_add_user_executable(console SOURCES src/console/main.cpp)

# vfs process
oz_add_user_executable(vfs
    SOURCES src/vfs/main.cpp src/vfs/VFS.cpp src/vfs/FAT32.cpp src/vfs/BufferCache.cpp
    LIBS ozstd
)

# ahci process
oz_add_user_executable(ahci
    SOURCES src/ahci/main.cpp src/ahci/AHCI.cpp
    LIBS ozstd
)

# xhci process (USB host controller + keyboard driver)
oz_add_user_executable(xhci
    SOURCES src/xhci/main.cpp src/xhci/xHCIDriver.cpp src/xhci/HIDKeyboard.cpp
)

# display process (Display server / GUI compositor)
oz_add_user_executable(display
    SOURCES src/display/main.cpp
    LIBS oz_font
)

# shell process (Interactive shell)
oz_add_user_executable(shell
    SOURCES src/shell/main.cpp
    LIBS oz_font
)

# manifest_test process (Local Namespace & Manifest Sandboxing)
oz_add_user_executable(manifest_test SOURCES src/manifest_test/main.cpp)

# cat process (Sandboxed CLI reader)
oz_add_user_executable(cat SOURCES src/cat/main.cpp)

# head process (Sandboxed CLI head)
oz_add_user_executable(head SOURCES src/head/main.cpp)

# memman process (Memory Manager)
oz_add_user_executable(memman SOURCES src/memman/main.cpp)

# drivman process (Device Manager)
oz_add_user_executable(drivman SOURCES src/drivman/main.cpp)

# procman process (Process Manager)
oz_add_user_executable(procman SOURCES src/procman/main.cpp)

# wm process (Tiling Window Manager)
oz_add_user_executable(wm
    SOURCES src/wm/main.cpp
    LIBS oz_font
)

# sched process (User-space Scheduler Daemon)
oz_add_user_executable(sched SOURCES src/sched/main.cpp)

# =============================================================================
# Standalone Subsystem Test Runners
# =============================================================================

function(oz_add_test_initrd NAME)
    cmake_parse_arguments(ARG "" "" "SOURCES;EXTRA_BINS" ${ARGN})
    oz_add_user_executable(${NAME} SOURCES ${ARG_SOURCES})
    set(PACK_DIR "${CMAKE_CURRENT_BINARY_DIR}/pack_${NAME}")
    set(COPY_CMDS COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${NAME}> ${PACK_DIR}/init)
    set(TAR_FILES init)
    set(DEPS ${NAME})
    foreach(BIN ${ARG_EXTRA_BINS})
        list(APPEND COPY_CMDS COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${BIN}> ${PACK_DIR}/${BIN})
        list(APPEND TAR_FILES ${BIN})
        list(APPEND DEPS ${BIN})
    endforeach()
    add_custom_target(initrd_${NAME}
        COMMAND ${CMAKE_COMMAND} -E rm -rf ${PACK_DIR}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${PACK_DIR}
        ${COPY_CMDS}
        COMMAND tar -cvf ${CMAKE_BINARY_DIR}/initrd_${NAME}.tar -C ${PACK_DIR} ${TAR_FILES}
        DEPENDS ${DEPS}
        COMMENT "Building test initrd for ${NAME}"
        VERBATIM
    )
endfunction()

# 1. ktest (Kernel Core Tests)
oz_add_test_initrd(ktest
    SOURCES
        tests/ktest/main.cpp
        tests/ktest/ktest_cap.cpp
        tests/ktest/ktest_cnode_cptr.cpp
        tests/ktest/ktest_ipc.cpp
        tests/ktest/ktest_sched.cpp
        tests/ktest/ktest_vm_pt.cpp
        tests/ktest/ktest_fault_irq.cpp
        tests/ktest/ktest_iommu_device.cpp
        tests/ktest/ktest_notif.cpp
        tests/ktest/ktest_regressions.cpp
        tests/ktest/ktest_smp.cpp
        tests/ktest/ktest_oz_sys_kproto.cpp
        tests/ktest/ktest_oz_rt_cspace.cpp
        tests/ktest/ktest_oz_rt_core.cpp
)
if(NOT "${KTEST_FILTER}" STREQUAL "")
    set_source_files_properties(tests/ktest/main.cpp PROPERTIES
        COMPILE_DEFINITIONS "KTEST_FILTER=\"${KTEST_FILTER}\""
    )
endif()

# 2. stest (Scheduler & Radix-64 Notification Tests)
oz_add_test_initrd(stest
    SOURCES tests/stest/main.cpp
    EXTRA_BINS sched
)

# 3. vtest (VFS & Storage Tests)
oz_add_test_initrd(vtest
    SOURCES tests/vtest/main.cpp
    EXTRA_BINS ahci vfs
)

# 4. guitest (Display & WM GUI Tests)
oz_add_test_initrd(guitest
    SOURCES tests/guitest/main.cpp
    EXTRA_BINS display wm
)

# 5. xhcitest (xHCI Driver & Keyboard Tests)
oz_add_test_initrd(xhcitest
    SOURCES tests/xhcitest/main.cpp
    EXTRA_BINS xhci
)

# 6. sandboxtest (Manifest & Sandboxing Tests)
oz_add_test_initrd(sandboxtest
    SOURCES tests/sandboxtest/main.cpp
    EXTRA_BINS manifest_test cat
)

# 7. ptest (Process & Memory Manager Tests)
oz_add_test_initrd(ptest
    SOURCES tests/ptest/main.cpp
    EXTRA_BINS memman procman
)

# =============================================================================
# Full Distribution InitRD Image
# =============================================================================
set(BUILD_ASSETS_DIR "${CMAKE_BINARY_DIR}/assets")
add_custom_target(initrd ALL
    COMMAND ${CMAKE_COMMAND} -E rm -rf "${BUILD_ASSETS_DIR}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${BUILD_ASSETS_DIR}"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_SOURCE_DIR}/assets" "${BUILD_ASSETS_DIR}"
    COMMAND tar -cvf "${BUILD_ASSETS_DIR}/initrd.tar" -C "${CMAKE_CURRENT_BINARY_DIR}" init console vfs ahci xhci display shell manifest_test cat head memman drivman procman wm sched
    COMMAND ${CMAKE_COMMAND} -E copy
        $<TARGET_FILE:shell>
        $<TARGET_FILE:manifest_test>
        $<TARGET_FILE:cat>
        $<TARGET_FILE:head>
        "${BUILD_ASSETS_DIR}/"
    DEPENDS init console vfs ahci xhci display shell manifest_test cat head memman drivman procman wm sched
    COMMENT "Staging distribution assets and initrd.tar in ${BUILD_ASSETS_DIR}"
    VERBATIM
)
