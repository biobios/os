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

# Minimal protocol-agnostic IPC helpers (depends strictly on oz_sys + oz_rt)
add_library(oz_ipc INTERFACE)
target_include_directories(oz_ipc INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/lib/ipc/include
)
target_link_libraries(oz_ipc INTERFACE oz_sys oz_rt)

# Startup environments (Layer 3b)
add_library(oz_boot_env STATIC
    lib/boot_env/src/boot_env.cpp
    lib/boot_env/src/heap.cpp
    lib/boot_env/src/crt0.cpp
)
target_include_directories(oz_boot_env PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/lib/boot_env/include
)
target_link_libraries(oz_boot_env PUBLIC oz_rt)

add_library(oz_proc_env_headers INTERFACE)
target_include_directories(oz_proc_env_headers INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/lib/proc_env/include
)
target_link_libraries(oz_proc_env_headers INTERFACE oz_rt)

add_library(oz_proc_env STATIC
    lib/proc_env/src/proc_env.cpp
    lib/proc_env/src/heap.cpp
    lib/proc_env/src/crt0.cpp
)
target_link_libraries(oz_proc_env PUBLIC oz_proc_env_headers oz_rt)

# Loader library (TAR / ELF / Manifest v2 / process spawning)
add_library(oz_loader STATIC
    lib/loader/src/loader.cpp
)
target_include_directories(oz_loader PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/lib/loader/include
)
target_link_libraries(oz_loader PUBLIC oz_proc_env_headers oz_rt)

# Legacy syscall & slot allocator compatibility library
add_library(oz_legacy_sys STATIC
    lib/legacy/syscall.cpp
    lib/legacy/sys_cap.cpp
    lib/legacy/sys_mem.cpp
    lib/legacy/sys_ipc.cpp
    lib/legacy/sys_sched.cpp
    lib/legacy/sys_device.cpp
    lib/cspace_allocator.cpp
    lib/smp_worker.cpp
)
target_include_directories(oz_legacy_sys PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/lib
)
target_link_libraries(oz_legacy_sys PUBLIC oz_rt)

# Legacy header-only loader isolated from common lib/
add_library(oz_legacy_loader INTERFACE)
target_include_directories(oz_legacy_loader INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/lib/legacy_loader/include
)
target_link_libraries(oz_legacy_loader INTERFACE oz_legacy_sys)

# Legacy header-only IPC & ring buffer helpers isolated from common lib/
add_library(oz_legacy_ipc INTERFACE)
target_include_directories(oz_legacy_ipc INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/lib/legacy_ipc/include
)
target_link_libraries(oz_legacy_ipc INTERFACE oz_legacy_sys)

# Legacy combined runtime/syscall compatibility library
add_library(oz_syscall STATIC
    lib/legacy/legacy_heap_backend.cpp
    lib/crt0.cpp
)
target_link_libraries(oz_syscall PUBLIC oz_rt oz_legacy_sys)

# Common font asset library
add_library(oz_font STATIC
    ${CMAKE_SOURCE_DIR}/common/src/Font.cpp
)

# Common user-space linker script and target helpers
set(USER_COMMON_LD "${CMAKE_CURRENT_SOURCE_DIR}/common.ld")

function(oz_add_boot_executable TARGET)
    cmake_parse_arguments(ARG "" "" "SOURCES;LIBS" ${ARGN})
    add_executable(${TARGET} ${ARG_SOURCES} "${USER_COMMON_LD}")
    target_link_libraries(${TARGET} PRIVATE "-Wl,--start-group" oz_boot_env oz_rt ${ARG_LIBS} "-Wl,--end-group")
    target_link_options(${TARGET} PRIVATE "-T${USER_COMMON_LD}" "-nostdlib" "-static")
endfunction()

function(oz_add_proc_executable TARGET)
    cmake_parse_arguments(ARG "" "" "SOURCES;LIBS" ${ARGN})
    add_executable(${TARGET} ${ARG_SOURCES} "${USER_COMMON_LD}")
    target_link_libraries(${TARGET} PRIVATE "-Wl,--start-group" oz_proc_env oz_rt "-Wl,--end-group" ${ARG_LIBS})
    target_link_options(${TARGET} PRIVATE "-T${USER_COMMON_LD}" "-nostdlib" "-static")
endfunction()

function(oz_add_user_executable TARGET)
    cmake_parse_arguments(ARG "" "" "SOURCES;LIBS" ${ARGN})
    add_executable(${TARGET} ${ARG_SOURCES} "${USER_COMMON_LD}")
    target_link_libraries(${TARGET} PRIVATE "-Wl,--start-group" oz_syscall oz_legacy_sys oz_rt "-Wl,--end-group" ${ARG_LIBS})
    target_link_options(${TARGET} PRIVATE "-T${USER_COMMON_LD}" "-nostdlib" "-static")
endfunction()

# =============================================================================
# User-space Daemons and Commands
# =============================================================================

# Tier-1 init bootstrap protocol (header-only, depends strictly on oz_ipc)
add_library(oz_init_protocol INTERFACE)
target_include_directories(oz_init_protocol INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/init/include
)
target_link_libraries(oz_init_protocol INTERFACE oz_ipc)

# init process (Tier-1 two-phase single-binary genesis & boot.cfg cold boot)
oz_add_boot_executable(init
    SOURCES
        src/init/main.cpp
        src/init/boot_cfg.cpp
        src/init/phase1.cpp
        src/init/phase2.cpp
    LIBS
        oz_loader
        oz_ipc
        oz_init_protocol
        oz_sched_protocol
        oz_memman_protocol
        oz_hwman_protocol
        oz_vmm_protocol
)

# console process
oz_add_user_executable(console SOURCES src/console/main.cpp)

# vfs process
oz_add_user_executable(vfs
    SOURCES src/vfs/main.cpp src/vfs/VFS.cpp src/vfs/FAT32.cpp src/vfs/BufferCache.cpp
    LIBS ozstd oz_legacy_ipc
)

# ahci process
oz_add_user_executable(ahci
    SOURCES src/ahci/main.cpp src/ahci/AHCI.cpp
    LIBS ozstd oz_legacy_ipc
)

# xhci process (USB host controller + keyboard driver)
oz_add_user_executable(xhci
    SOURCES src/xhci/main.cpp src/xhci/xHCIDriver.cpp src/xhci/HIDKeyboard.cpp
    LIBS oz_legacy_ipc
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

# memman_legacy process (Test-only legacy Memory Manager for ptest)
oz_add_user_executable(memman_legacy SOURCES src/memman_legacy/main.cpp)

# Tier-1 memman control protocol (header-only, depends strictly on oz_ipc)
add_library(oz_memman_protocol INTERFACE)
target_include_directories(oz_memman_protocol INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/memman/include
)
target_link_libraries(oz_memman_protocol INTERFACE oz_ipc)

# memman process (Tier-1 RamObject chunk pool & domain quota manager)
oz_add_proc_executable(memman
    SOURCES
        src/memman/main.cpp
        src/memman/pool.cpp
        src/memman/domains.cpp
    LIBS oz_memman_protocol
)

# drivman process (Device Manager)
oz_add_user_executable(drivman SOURCES src/drivman/main.cpp)

# Tier-1 hwman control protocol (header-only, depends strictly on oz_ipc)
add_library(oz_hwman_protocol INTERFACE)
target_include_directories(oz_hwman_protocol INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/hwman/include
)
target_link_libraries(oz_hwman_protocol INTERFACE oz_ipc)

# hwman process (Tier-1 physical hardware arbitration, per-CPU IRQ, 2-stage FLR)
oz_add_proc_executable(hwman
    SOURCES
        src/hwman/main.cpp
        src/hwman/registry.cpp
    LIBS oz_hwman_protocol
)

# procman process (Process Manager)
oz_add_user_executable(procman SOURCES src/procman/main.cpp LIBS oz_legacy_loader)

# wm process (Tiling Window Manager)
oz_add_user_executable(wm
    SOURCES src/wm/main.cpp
    LIBS oz_font oz_legacy_ipc
)

# Tier-1 sched control protocol (header-only, depends strictly on oz_ipc)
add_library(oz_sched_protocol INTERFACE)
target_include_directories(oz_sched_protocol INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/sched/include
)
target_link_libraries(oz_sched_protocol INTERFACE oz_ipc)

# sched process (Tier-1 Role-Group Per-CPU SMP Scheduler)
oz_add_proc_executable(sched
    SOURCES
        src/sched/main.cpp
        src/sched/dispatcher.cpp
        src/sched/control.cpp
    LIBS oz_sched_protocol
)

# Tier-2 vmm control protocol (header-only, depends strictly on oz_ipc)
add_library(oz_vmm_protocol INTERFACE)
target_include_directories(oz_vmm_protocol INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/vmm/include
)
target_link_libraries(oz_vmm_protocol INTERFACE oz_ipc)

# vmm process (Tier-2 4KB frame pool, single-owner VMO, VSpace/BIND_VSPACE, InitRd VMO)
oz_add_proc_executable(vmm
    SOURCES
        src/vmm/main.cpp
        src/vmm/chunk_pool.cpp
        src/vmm/vspace.cpp
        src/vmm/vmm.cpp
    LIBS oz_vmm_protocol oz_memman_protocol
)

# =============================================================================
# Standalone Subsystem Test Runners
# =============================================================================

function(oz_add_test_initrd NAME)
    cmake_parse_arguments(ARG "BOOT_ENV" "" "SOURCES;EXTRA_BINS;LIBS" ${ARGN})
    if(ARG_BOOT_ENV)
        oz_add_boot_executable(${NAME} SOURCES ${ARG_SOURCES} LIBS ${ARG_LIBS})
    else()
        oz_add_user_executable(${NAME} SOURCES ${ARG_SOURCES} LIBS ${ARG_LIBS})
    endif()
    set(PACK_DIR "${CMAKE_CURRENT_BINARY_DIR}/pack_${NAME}")
    set(COPY_CMDS COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${NAME}> ${PACK_DIR}/init)
    set(TAR_FILES init)
    set(DEPS ${NAME})
    foreach(BIN ${ARG_EXTRA_BINS})
        string(FIND "${BIN}" ":" _colon_idx)
        if(_colon_idx GREATER_EQUAL 0)
            string(SUBSTRING "${BIN}" 0 ${_colon_idx} BIN_TARGET)
            math(EXPR _name_start "${_colon_idx} + 1")
            string(SUBSTRING "${BIN}" ${_name_start} -1 BIN_TAR_NAME)
        else()
            set(BIN_TARGET "${BIN}")
            set(BIN_TAR_NAME "${BIN}")
        endif()
        list(APPEND COPY_CMDS COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${BIN_TARGET}> ${PACK_DIR}/${BIN_TAR_NAME})
        list(APPEND TAR_FILES ${BIN_TAR_NAME})
        list(APPEND DEPS ${BIN_TARGET})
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

# 1. ktest (Kernel Core Tests — runs on oz_boot_env)
oz_add_test_initrd(ktest
    BOOT_ENV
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
        tests/ktest/ktest_oz_boot_env.cpp
        tests/ktest/ktest_oz_ipc.cpp
    LIBS oz_legacy_sys oz_legacy_ipc oz_ipc
)
if(NOT "${KTEST_FILTER}" STREQUAL "")
    set_source_files_properties(tests/ktest/main.cpp PROPERTIES
        COMPILE_DEFINITIONS "KTEST_FILTER=\"${KTEST_FILTER}\""
    )
endif()

# 2. stest (Scheduler & Radix-128 Notification Tests — pure Tier-0 oz_boot_env)
oz_add_test_initrd(stest
    BOOT_ENV
    SOURCES tests/stest/main.cpp
    EXTRA_BINS sched
    LIBS oz_loader oz_ipc oz_sched_protocol
)

# 3. vtest (VFS & Storage Tests)
oz_add_test_initrd(vtest
    SOURCES tests/vtest/main.cpp
    EXTRA_BINS ahci vfs
    LIBS oz_legacy_loader
)

# 4. guitest (Display & WM GUI Tests)
oz_add_test_initrd(guitest
    SOURCES tests/guitest/main.cpp
    EXTRA_BINS display wm
    LIBS oz_legacy_loader
)

# 5. xhcitest (xHCI Driver & Keyboard Tests)
oz_add_test_initrd(xhcitest
    SOURCES tests/xhcitest/main.cpp
    EXTRA_BINS xhci
    LIBS oz_legacy_loader
)

# 6. sandboxtest (Manifest & Sandboxing Tests)
oz_add_test_initrd(sandboxtest
    SOURCES tests/sandboxtest/main.cpp
    EXTRA_BINS manifest_test cat
    LIBS oz_legacy_loader
)

# 7. ptest (Process & Memory Manager Tests)
oz_add_test_initrd(ptest
    SOURCES tests/ptest/main.cpp
    EXTRA_BINS memman_legacy:memman procman
    LIBS oz_legacy_loader
)

# 8. envtest (Pure Tier-0 oz_boot_env + oz_loader + oz_proc_env verification)
oz_add_proc_executable(proc_env_tiny_test SOURCES tests/envtest/proc_env_tiny_test.cpp)
oz_add_proc_executable(proc_env_ram_test SOURCES tests/envtest/proc_env_ram_test.cpp)
oz_add_test_initrd(envtest
    BOOT_ENV
    SOURCES tests/envtest/main.cpp
    EXTRA_BINS proc_env_tiny_test proc_env_ram_test
    LIBS oz_loader oz_ipc
)

# 9. mtest (Tier-1 MemMan Tests — pure Tier-0 oz_boot_env)
oz_add_test_initrd(mtest
    BOOT_ENV
    SOURCES tests/mtest/main.cpp
    EXTRA_BINS memman
    LIBS oz_loader oz_ipc oz_memman_protocol
)

# 10. htest (Tier-1 HwMan Tests — pure Tier-0 oz_boot_env)
oz_add_test_initrd(htest
    BOOT_ENV
    SOURCES tests/htest/main.cpp
    EXTRA_BINS hwman
    LIBS oz_loader oz_ipc oz_hwman_protocol
)

# 11. vmmtest (Tier-2 VMM Core Tests — pure Tier-0 oz_boot_env)
oz_add_test_initrd(vmmtest
    BOOT_ENV
    SOURCES tests/vmmtest/main.cpp
    EXTRA_BINS memman vmm
    LIBS oz_loader oz_ipc oz_memman_protocol oz_vmm_protocol
)

# 12. inittest (Tier-1 init two-phase cold-boot & boot.cfg profile tests)
oz_add_proc_executable(init_test_svc
    SOURCES tests/inittest/mock_svc.cpp
    LIBS oz_loader oz_ipc oz_init_protocol oz_sched_protocol oz_memman_protocol oz_hwman_protocol oz_vmm_protocol
)
oz_add_proc_executable(init_test_verifier
    SOURCES tests/inittest/verifier.cpp src/init/boot_cfg.cpp
    LIBS oz_loader oz_ipc oz_init_protocol oz_sched_protocol oz_memman_protocol oz_hwman_protocol oz_vmm_protocol
)

function(oz_add_inittest_initrd TARGET CFG_FILE)
    set(PACK_DIR "${CMAKE_CURRENT_BINARY_DIR}/pack_${TARGET}")
    add_custom_target(${TARGET}
        COMMAND ${CMAKE_COMMAND} -E rm -rf ${PACK_DIR}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${PACK_DIR}
        COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:init> ${PACK_DIR}/init
        COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:sched> ${PACK_DIR}/sched
        COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:memman> ${PACK_DIR}/memman
        COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:hwman> ${PACK_DIR}/hwman
        COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:vmm> ${PACK_DIR}/vmm
        COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:init_test_svc> ${PACK_DIR}/init_test_svc
        COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:init_test_verifier> ${PACK_DIR}/init_test_verifier
        COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_CURRENT_SOURCE_DIR}/tests/inittest/${CFG_FILE}" ${PACK_DIR}/boot.cfg
        COMMAND tar -cvf ${CMAKE_BINARY_DIR}/${TARGET}.tar -C ${PACK_DIR} init boot.cfg sched memman hwman vmm init_test_svc init_test_verifier
        DEPENDS init sched memman hwman vmm init_test_svc init_test_verifier "${CMAKE_CURRENT_SOURCE_DIR}/tests/inittest/${CFG_FILE}"
        COMMENT "Building init integration test initrd (${TARGET})"
        VERBATIM
    )
endfunction()

oz_add_inittest_initrd(initrd_inittest_headless boot_headless.cfg)
oz_add_inittest_initrd(initrd_inittest_desktop  boot_desktop.cfg)

# =============================================================================
# Full Distribution InitRD Image
# =============================================================================
set(BUILD_ASSETS_DIR "${CMAKE_BINARY_DIR}/assets")
add_custom_target(initrd ALL
    COMMAND ${CMAKE_COMMAND} -E rm -rf "${BUILD_ASSETS_DIR}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${BUILD_ASSETS_DIR}"
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_SOURCE_DIR}/assets" "${BUILD_ASSETS_DIR}"
    COMMAND ${CMAKE_COMMAND} -E copy "${CMAKE_CURRENT_SOURCE_DIR}/src/init/boot.cfg" "${CMAKE_CURRENT_BINARY_DIR}/boot.cfg"
    COMMAND tar -cvf "${BUILD_ASSETS_DIR}/initrd.tar" -C "${CMAKE_CURRENT_BINARY_DIR}" init boot.cfg console vfs ahci xhci display shell manifest_test cat head memman drivman hwman procman wm sched vmm
    COMMAND ${CMAKE_COMMAND} -E copy
        $<TARGET_FILE:shell>
        $<TARGET_FILE:manifest_test>
        $<TARGET_FILE:cat>
        $<TARGET_FILE:head>
        "${BUILD_ASSETS_DIR}/"
    DEPENDS init "${CMAKE_CURRENT_SOURCE_DIR}/src/init/boot.cfg" console vfs ahci xhci display shell manifest_test cat head memman drivman hwman procman wm sched vmm
    COMMENT "Staging distribution assets and initrd.tar in ${BUILD_ASSETS_DIR}"
    VERBATIM
)
