# Inject OS kernel cross-compilation flags to all subdirectories including ozlib
add_compile_options(
    --target=x86_64-unknown-none-elf
    -mcmodel=kernel
    -ffreestanding
    -mno-red-zone
    -mno-sse
    -mno-sse2
    -mno-mmx
)

include(FetchContent)
FetchContent_Declare(
    ozlib
    GIT_REPOSITORY https://github.com/biobios/ozlib.git
    GIT_TAG        main
)
FetchContent_MakeAvailable(ozlib)

set(LOCK_GRAPH_DSL "${CMAKE_CURRENT_SOURCE_DIR}/src/utils/lock_graph.dsl")
set(LOCK_GRAPH_SCRIPT "${CMAKE_SOURCE_DIR}/tools/check_lock_graph.py")
set(LOCK_GRAPH_GEN_HDR "${CMAKE_CURRENT_BINARY_DIR}/generated/utils/LockGraphGenerated.hpp")

add_custom_command(
    OUTPUT "${LOCK_GRAPH_GEN_HDR}"
    COMMAND ${Python3_EXECUTABLE} "${LOCK_GRAPH_SCRIPT}" "${LOCK_GRAPH_DSL}" --emit-header "${LOCK_GRAPH_GEN_HDR}"
    DEPENDS "${LOCK_GRAPH_DSL}" "${LOCK_GRAPH_SCRIPT}"
    COMMENT "Verifying lock_graph.dsl and generating LockGraphGenerated.hpp"
    VERBATIM
)

file(GLOB_RECURSE KERNEL_SOURCES CONFIGURE_DEPENDS
    "src/*.cpp"
    "src/*.hpp"
    "src/*.h"
    "src/*.S"
)

add_executable(kernel
    ${KERNEL_SOURCES}
    ${LOCK_GRAPH_GEN_HDR}
    ${CMAKE_SOURCE_DIR}/common/src/Font.cpp
)

set_target_properties(kernel PROPERTIES
    OUTPUT_NAME "kernel"
    SUFFIX ".bin"
)

target_include_directories(kernel PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_BINARY_DIR}/generated
)

target_compile_options(kernel PRIVATE
    -O2
    -Wall
    -Wextra
    -Wthread-safety
    $<$<BOOL:${OZ_WERROR}>:-Werror>
    -g
    -fno-exceptions
    -fno-rtti
    -fno-use-cxa-atexit
)

target_compile_definitions(kernel PRIVATE
    $<$<OR:$<CONFIG:Debug>,$<CONFIG:>>:OZ_DEBUG>
    $<$<AND:$<BOOL:${OZ_LOCKDEP}>,$<OR:$<CONFIG:Debug>,$<CONFIG:>>>:OZ_LOCKDEP>
)

target_link_libraries(kernel PRIVATE
    ozstd
    commonstd
)

target_link_options(kernel PRIVATE
    --target=x86_64-unknown-none-elf
    -static
    -nostdlib
    -fuse-ld=lld
    -Wl,-z,norelro
    -Wl,-T,${CMAKE_CURRENT_SOURCE_DIR}/linker.ld
    -Wl,-no-pie
)
