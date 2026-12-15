# spire360's Xbox 360 build on the open xSDK (github.com/xenosworks/xsdk) and
# vulkan4xenon. tools/xsdk/build.sh writes the shaders and configures this
# with xsdk's toolchain file; see xsdk/README.md.
cmake_minimum_required(VERSION 3.22)
project(spire360 C CXX)

if(NOT XSDK)
    message(FATAL_ERROR "Configure with -DCMAKE_TOOLCHAIN_FILE=<xsdk>/cmake/xsdk.cmake")
endif()

set(VULKAN4XENON "" CACHE PATH "vulkan4xenon checkout, with build/libvulkan4xenon.a built")
set(SPIRE_SHADERS "" CACHE PATH "the shaders' folder: spire_shaders.c and vk_shader_table.h (build.sh)")
set(SPIRE_LOGIC_C "" CACHE PATH "the translated game logic (out/logic/c, tools/build_logic.py)")
set(SPIRE_GIT_COMMIT "" CACHE STRING "Source commit for the log's first line")
set(SPIRE_GIT_DATE "" CACHE STRING "Commit date")
set(SPIRE_TITLE_ID "0x53333630" CACHE STRING "The XEX's title ID ('S360')")

get_filename_component(ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)

# A title runs in 32-bit mode, where a record form sets CR0 from its result's
# low word: GCC's record forms of 64-bit values get a 64-bit compare after
# them (record_forms.py; a change to it needs a clean build).
set(CMAKE_C_COMPILER_LAUNCHER python3 "${CMAKE_CURRENT_LIST_DIR}/record_forms.py")
set(CMAKE_CXX_COMPILER_LAUNCHER python3 "${CMAKE_CURRENT_LIST_DIR}/record_forms.py")

# char is signed, as with the XDK; no strict aliasing, as with the XDK's
# compiler; no fused multiply-adds, which would change the logic's floats
# against the PC's (the seeded traces). No counted loops (mtctr/bdnz): GCC
# 15.3 guards some of them with a check that sets the count to 1 when it
# thinks the loop runs once, and gets that check wrong for some loops, which
# then run once whatever the count (found in Cuphead360's copy and compaction
# loops; the PC builds have no such instruction). This build had the guard
# in 86 functions, the engine's Vorbis decoder among them.
set(COMMON_FLAGS -O2 -g -fsigned-char -fno-strict-aliasing -ffp-contract=off -ffunction-sections -fdata-sections
    -fno-branch-count-reg)

# The translated logic and its runtime (w2c2's C, the wasm runtime on xsdk's
# POSIX calls), started by logic_glue.c.
file(GLOB LOGIC_SOURCES "${SPIRE_LOGIC_C}/*.c")
add_library(spire_logic STATIC ${LOGIC_SOURCES}
    "${ROOT}/runtime/src/srt_core.c" "${ROOT}/runtime/src/srt_wasi.c" "${ROOT}/runtime/src/srt_wasi_p2.c"
    "${ROOT}/runtime/src/srt_data.c" "${ROOT}/runtime/src/srt_plat_posix.c" "${ROOT}/xdk/spire360/logic_glue.c")
target_include_directories(spire_logic PRIVATE
    "${ROOT}/runtime/include" "${ROOT}/runtime/src" "${ROOT}/third_party/w2c2/w2c2" "${SPIRE_LOGIC_C}")
target_compile_definitions(spire_logic PRIVATE W2C2_HOST_MEMORY)
# No unwind tables for the C: nothing unwinds through it (the runtime leaves
# the guest with longjmp, and the engine has no exceptions to catch), and they
# were 8.7 MB of the image the console keeps in memory.
target_compile_options(spire_logic PRIVATE ${COMMON_FLAGS} -std=gnu99 -w -fno-asynchronous-unwind-tables -fno-unwind-tables)
# The logic's functions that rarely run (the C stage's split: logic/hot_functions.txt names those that ran
# often when sampled over runs, scenarios and every card, relic, event and encounter; the rest are in
# <file>_cold.c) compiled for size: the console keeps all code resident.
file(GLOB LOGIC_COLD "${SPIRE_LOGIC_C}/*_cold.c")
set(SPIRE_COLD_OPTIONS "-Os" CACHE STRING "the rarely-run logic files' options")
if(LOGIC_COLD)
    set_source_files_properties(${LOGIC_COLD} PROPERTIES COMPILE_OPTIONS "${SPIRE_COLD_OPTIONS}")
endif()

file(GLOB ENGINE_SOURCES "${ROOT}/engine/*/*.cpp")
list(FILTER ENGINE_SOURCES EXCLUDE REGEX "/(d3d9_renderer|sw_renderer)\\.cpp$")
add_executable(spire360 ${ENGINE_SOURCES} "${ROOT}/xsdk/main.cpp" "${ROOT}/xsdk/big_alloc.c" "${SPIRE_SHADERS}/spire_shaders.c")
target_include_directories(spire360 PRIVATE "${ROOT}/runtime/include" "${SPIRE_SHADERS}")
target_include_directories(spire360 SYSTEM PRIVATE
    "${VULKAN4XENON}/include" "${VULKAN4XENON}/third_party/vulkan-headers/include")
target_compile_definitions(spire360 PRIVATE SPIRE_WITH_SRT)
target_compile_options(spire360 PRIVATE ${COMMON_FLAGS})
set_source_files_properties(${ENGINE_SOURCES} "${ROOT}/xsdk/main.cpp" PROPERTIES COMPILE_OPTIONS
    "-std=gnu++98;-Wall;-Wextra;-Wno-unused-parameter;-Wno-missing-field-initializers")
set_source_files_properties("${SPIRE_SHADERS}/spire_shaders.c" PROPERTIES COMPILE_OPTIONS "-std=gnu99;-w")
set_source_files_properties("${ROOT}/xsdk/big_alloc.c" PROPERTIES COMPILE_OPTIONS "-std=gnu99;-Wall;-Wextra")
if(SPIRE_GIT_COMMIT)
    target_compile_definitions(spire360 PRIVATE SPIRE_GIT_COMMIT="${SPIRE_GIT_COMMIT}" SPIRE_GIT_DATE="${SPIRE_GIT_DATE}")
endif()
# A release build (tools/xsdk/build.sh with SPIRE_RELEASE=1): the testing
# traces off unless spire360.ini turns them on, no testing cheats
option(SPIRE_RELEASE "A release build: diagnostics off by default, no testing cheats" OFF)
if(SPIRE_RELEASE)
    # main.cpp alone reads it: the engine's files need not compile again
    set_property(SOURCE "${ROOT}/xsdk/main.cpp" APPEND PROPERTY COMPILE_DEFINITIONS SPIRE_RELEASE=1)
endif()

# The hot code in the middle of .text (spire360.ld: xsdk's script with rules ahead of its `*(.text .text.*)`): the
# first half of the logic's rarely-run files (by their C's size), then the code that runs often (the logic's -O2
# files, its runtime, the engine, main.cpp and the libraries), then the rest. A relative branch reaches 32 MB and .text
# is ~48 MB: in xsdk's order the engine sat first and the C libraries last (every engine call to operator new and
# delete, std::string, memcpy and memcmp went through a stub of ld's: lis, addi, mtctr, bctr), and the logic's hot
# files lay between their -Os twins across the image (976952e: 77,433 stubbed calls, 23,045 from the engine, 4,452
# from the hot logic). From the middle every caller is within reach of it (Cuphead360's rule, 635c772).
# SPIRE_LAYOUT=OFF: xsdk's own order.
option(SPIRE_LAYOUT "the hot code in the middle of .text" ON)
if(SPIRE_LAYOUT)
    string(REGEX MATCH "-T [^ ]*xsdk\\.ld" LD_FLAG "${CMAKE_EXE_LINKER_FLAGS}")
    if(NOT LD_FLAG)
        message(FATAL_ERROR "the link flags name no -T <xsdk.ld> to replace: ${CMAKE_EXE_LINKER_FLAGS}")
    endif()
    string(SUBSTRING "${LD_FLAG}" 3 -1 XSDK_LD)
    set(TEXT_RULE "*(.text .text.*)")
    file(READ "${XSDK_LD}" LD_TEXT)
    string(FIND "${LD_TEXT}" "${TEXT_RULE}" TEXT_AT)
    string(FIND "${LD_TEXT}" "${TEXT_RULE}" TEXT_LAST REVERSE)
    if(TEXT_AT EQUAL -1 OR NOT TEXT_AT EQUAL TEXT_LAST)
        message(FATAL_ERROR "${XSDK_LD}: not one ${TEXT_RULE} for the layout's rules to go before")
    endif()
    set(COLD_C ${LOGIC_COLD})
    list(SORT COLD_C)
    set(COLD_TOTAL 0)
    foreach(F ${COLD_C})
        file(SIZE "${F}" S)
        math(EXPR COLD_TOTAL "${COLD_TOTAL} + ${S}")
    endforeach()
    math(EXPR COLD_HALF "${COLD_TOTAL} / 2")
    set(LAYOUT_RULES "\t\t/* the first half of the logic's rarely-run files */\n")
    set(COLD_SUM 0)
    set(COLD_FIRST 0)
    foreach(F ${COLD_C})
        file(SIZE "${F}" S)
        math(EXPR COLD_NEXT "${COLD_SUM} + ${S}")
        if(COLD_NEXT GREATER COLD_HALF)
            break()
        endif()
        set(COLD_SUM ${COLD_NEXT})
        get_filename_component(N "${F}" NAME)
        string(APPEND LAYOUT_RULES "\t\t*libspire_logic.a:${N}.obj(.text .text.*)\n")
        math(EXPR COLD_FIRST "${COLD_FIRST} + 1")
    endforeach()
    string(APPEND LAYOUT_RULES "\t\t/* the code that runs often: the logic's, its runtime, the engine, the libraries */\n"
        "\t\t*libspire_logic.a:m5_logic.s??????????.c.obj(.text .text.*)\n"
        "\t\t*libspire_logic.a:logic.c.obj(.text .text.*)\n"
        "\t\t*libspire_logic.a:srt_*.c.obj(.text .text.*)\n"
        "\t\t*libspire_logic.a:logic_glue.c.obj(.text .text.*)\n"
        "\t\t*/engine/*.cpp.obj(.text .text.*)\n"
        "\t\t*main.cpp.obj(.text .text.*)\n"
        "\t\t*big_alloc.c.obj(.text .text.*)\n"
        "\t\t*libstdc++.a:*(.text .text.*)\n\t\t*libsupc++.a:*(.text .text.*)\n"
        "\t\t*libm.a:*(.text .text.*)\n\t\t*libc.a:*(.text .text.*)\n\t\t*libgcc.a:*(.text .text.*)\n"
        "\t\t*libxsdk.a:*(.text .text.*)\n\t\t*libvulkan4xenon.a:*(.text .text.*)\n"
        "\t\t/* the rest: the other rarely-run files */\n")
    string(REPLACE "${TEXT_RULE}" "${LAYOUT_RULES}\t\t${TEXT_RULE}" LD_TEXT "${LD_TEXT}")
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/spire360.ld" "${LD_TEXT}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${XSDK_LD}")
    string(REPLACE "${LD_FLAG}" "-T ${CMAKE_CURRENT_BINARY_DIR}/spire360.ld" CMAKE_EXE_LINKER_FLAGS
        "${CMAKE_EXE_LINKER_FLAGS}")
    list(LENGTH COLD_C COLD_COUNT)
    message(STATUS "spire360: the hot code after ${COLD_FIRST} of ${COLD_COUNT} rarely-run files "
        "(${CMAKE_CURRENT_BINARY_DIR}/spire360.ld)")
    set_property(TARGET spire360 APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/spire360.ld")
endif()

target_link_libraries(spire360 PRIVATE spire_logic "${VULKAN4XENON}/build/libvulkan4xenon.a")
set_property(TARGET spire360 APPEND PROPERTY LINK_DEPENDS "${VULKAN4XENON}/build/libvulkan4xenon.a")
# xSDK's import stubs have no .note.GNU-stack; the console has no such thing.
target_link_options(spire360 PRIVATE "-Wl,--gc-sections,--no-warn-execstack,-Map,${CMAKE_CURRENT_BINARY_DIR}/spire360.map")
# Big blocks from the kernel's pages, given back whole (big_alloc.c).
target_link_options(spire360 PRIVATE "-Wl,--wrap=malloc,--wrap=free,--wrap=realloc,--wrap=calloc")
xsdk_add_xex(spire360 TITLE_ID ${SPIRE_TITLE_ID} NAME "Spire360")
