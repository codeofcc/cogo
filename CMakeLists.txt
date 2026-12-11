# =============================================================================
# cogo — C11 coroutine library
#
# Public surface: include/cogo/*.h and include/cogo_all.h. Nothing else.
#
# Why this file exists: the repo historically shipped no build system, so
# every consumer hand-rolled a target and could accidentally put src/ (the
# internal headers internal.h/os.h) on its own include path. This target
# makes that impossible:
#   - src/ is a PRIVATE include path: only cogo's own TUs see it while cogo
#     compiles. Internal headers are unreachable for #include from outside
#     and are never installed.
#   - Non-Windows builds compile with -fvisibility=hidden, so only symbols
#     marked COGO_EXPORT (config.h) are exported; every internal symbol
#     (cogo_os_*, scheduler/mux internals) drops out of the dynamic symbol
#     table in shared builds.
#   - Static linking cannot hide defined symbols (POSIX linkers resolve any
#     defined name); for static consumers the protection is the header rule
#     above — internal headers are not on the consumer include path, so
#     calls into internals do not compile.
#
# scripts/build.sh remains the canonical multi-platform gate (arm64 cross,
# Windows via zig cc, Android NDK, vendored-asm check). This file covers
# the native path for FetchContent/add_subdirectory consumers.
# =============================================================================
cmake_minimum_required(VERSION 3.16)
project(cogo C ASM)

set(COGO_CORE
    src/cogo/context.c
    src/cogo/scheduler.c
    src/cogo/sync.c
    src/cogo/chan.c
    src/cogo/spsc.c
    src/cogo/timer.c)

string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _cogo_arch)

if(WIN32)
    # Windows: IOCP netio backend + PE/COFF context pairs. Static only for
    # now: COGO_EXPORT has no __declspec(dllexport) mapping yet.
    if(_cogo_arch MATCHES "amd64|x86_64")
        set(_cogo_asm
            src/cogo/asm/make_x86_64_ms_pe_clang_gas.S
            src/cogo/asm/jump_x86_64_ms_pe_clang_gas.S)
    elseif(_cogo_arch MATCHES "arm64|aarch64")
        set(_cogo_asm
            src/cogo/asm/make_arm64_aapcs_pe_armclang.S
            src/cogo/asm/jump_arm64_aapcs_pe_armclang.S)
    else()
        message(FATAL_ERROR
            "cogo: no Windows PE context pair for '${CMAKE_SYSTEM_PROCESSOR}'")
    endif()
    add_library(cogo STATIC ${COGO_CORE} src/cogo/netio_win.c ${_cogo_asm})
    target_link_libraries(cogo PUBLIC winmm ws2_32)
elseif(APPLE)
    if(_cogo_arch MATCHES "arm64|aarch64")
        set(_cogo_asm
            src/cogo/asm/make_arm64_aapcs_macho_gas.S
            src/cogo/asm/jump_arm64_aapcs_macho_gas.S)
    elseif(_cogo_arch MATCHES "x86_64|amd64")
        set(_cogo_asm
            src/cogo/asm/make_x86_64_sysv_macho_gas.S
            src/cogo/asm/jump_x86_64_sysv_macho_gas.S)
    else()
        message(FATAL_ERROR
            "cogo: no Mach-O context pair for '${CMAKE_SYSTEM_PROCESSOR}'")
    endif()
    add_library(cogo ${COGO_CORE} src/cogo/netio.c ${_cogo_asm})
else() # ELF: Linux / BSD / Android
    if(_cogo_arch MATCHES "x86_64|amd64")
        set(_cogo_asm
            src/cogo/asm/make_x86_64_sysv_elf_gas.S
            src/cogo/asm/jump_x86_64_sysv_elf_gas.S)
    elseif(_cogo_arch MATCHES "arm64|aarch64")
        set(_cogo_asm
            src/cogo/asm/make_arm64_aapcs_elf_gas.S
            src/cogo/asm/jump_arm64_aapcs_elf_gas.S)
    elseif(_cogo_arch MATCHES "i386|i686")
        set(_cogo_asm
            src/cogo/asm/make_i386_sysv_elf_gas.S
            src/cogo/asm/jump_i386_sysv_elf_gas.S)
    elseif(_cogo_arch MATCHES "riscv64")
        set(_cogo_asm
            src/cogo/asm/make_riscv64_sysv_elf_gas.S
            src/cogo/asm/jump_riscv64_sysv_elf_gas.S)
    elseif(_cogo_arch MATCHES "loongarch64")
        set(_cogo_asm
            src/cogo/asm/make_loongarch64_sysv_elf_gas.S
            src/cogo/asm/jump_loongarch64_sysv_elf_gas.S)
    elseif(_cogo_arch MATCHES "ppc64")
        set(_cogo_asm
            src/cogo/asm/make_ppc64_sysv_elf_gas.S
            src/cogo/asm/jump_ppc64_sysv_elf_gas.S)
    elseif(_cogo_arch MATCHES "ppc")
        set(_cogo_asm
            src/cogo/asm/make_ppc32_sysv_elf_gas.S
            src/cogo/asm/jump_ppc32_sysv_elf_gas.S)
    else()
        message(FATAL_ERROR
            "cogo: no ELF context pair for '${CMAKE_SYSTEM_PROCESSOR}'; "
            "use scripts/build.sh targets or extend CMakeLists.txt")
    endif()
    add_library(cogo ${COGO_CORE} src/cogo/netio.c ${_cogo_asm})
endif()

# ---- include contract: public = include/ only ------------------------------
target_include_directories(cogo
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/cogo)

# ---- export surface ---------------------------------------------------------
if(NOT WIN32)
    # Only COGO_EXPORT (visibility("default"), config.h) survives into the
    # dynamic symbol table; cogo_os_* and all scheduler/sync internals do not.
    target_compile_options(cogo PRIVATE -fvisibility=hidden)
endif()

find_package(Threads REQUIRED)
target_link_libraries(cogo PUBLIC Threads::Threads)
if(NOT WIN32)
    target_link_libraries(cogo PRIVATE ${CMAKE_DL_LIBS})
endif()

set_target_properties(cogo PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED YES
    C_EXTENSIONS OFF
    POSITION_INDEPENDENT_CODE ON)

# ---- install: public headers only, never src/ -------------------------------
include(GNUInstallDirs)
install(TARGETS cogo
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

# ---- tests -------------------------------------------------------------------
# Black-box smokes linked against the cogo target. smoke_sync/smoke_timer are
# white-box (they include src/cogo/internal.h|os.h) and get the private path
# explicitly. The fuller unit/TSan/trace gates stay in scripts/test_unit.sh.
option(COGO_BUILD_TESTS "Build cogo smoke tests (ctest)" OFF)
if(COGO_BUILD_TESTS)
    enable_testing()
    foreach(t smoke_context smoke_sched smoke_chan smoke_spsc
              smoke_sync smoke_timer smoke_netio)
        add_executable(${t} tests/${t}.c)
        target_link_libraries(${t} PRIVATE cogo)
        if(t STREQUAL "smoke_sync" OR t STREQUAL "smoke_timer"
           OR t STREQUAL "smoke_context" OR t STREQUAL "smoke_sched")
            # white-box tests: include internal headers by design
            target_include_directories(${t} PRIVATE
                ${CMAKE_CURRENT_SOURCE_DIR}/src
                ${CMAKE_CURRENT_SOURCE_DIR}/src/cogo)
        endif()
        add_test(NAME ${t} COMMAND ${t})
    endforeach()
endif()
