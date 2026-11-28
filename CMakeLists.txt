cmake_minimum_required(VERSION 3.21)

project(Monoboard C ASM)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

# cppcheck/clang-tidy consume this; costs nothing.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Keep the source tree clean: an in-source build is what hid the
# relative-linker-script bug (it "worked" because build dir == source dir).
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_BINARY_DIR)
    message(FATAL_ERROR
            "In-source builds are disabled. Configure into build/<preset>, e.g.\n"
            "  cmake --preset mcu-debug\n"
            "Then remove the stale root artifacts: CMakeFiles/, CMakeCache.txt, Testing/")
endif()

# Platform is derived from HOW you configured (preset/toolchain),
# never from a variable someone can forget to set.
if(CMAKE_CROSSCOMPILING)
    set(PLATFORM_MCU ON)
else()
    set(PLATFORM_MCU OFF)
endif()

# Declared so it shows up in ccmake/cmake-gui instead of being a
# silently-off magic word.
option(SANITIZE "Build desktop/test targets with ASan+UBSan" OFF)
option(COVERAGE "Build desktop/test targets with gcov instrumentation (--coverage)" OFF)

# ============================================================================
# MCU / PATH CONFIGURATION
# ============================================================================
# All paths absolute. Relative paths are resolved against
# CMAKE_CURRENT_SOURCE_DIR by CMake but against the BUILD dir by the
# linker/compiler driver -- mixing the two is how -T${LINKER_SCRIPT} broke.

set(SRC_ROOT "${CMAKE_CURRENT_SOURCE_DIR}")
set(PROD     "${SRC_ROOT}/production")
set(VENDOR   "${PROD}/cubemx/vendor")

set(MCU_FAMILY  "STM32F4xx")
set(MCU_MODEL   "STM32F446xx")
set(HAL_DRIVER_PATH "${VENDOR}/Drivers/STM32F4xx_HAL_Driver")
set(CMSIS_PATH      "${VENDOR}/Drivers/CMSIS")
set(FREERTOS_PATH   "${SRC_ROOT}/lib/FreeRTOS/FreeRTOS-Kernel")
set(LINKER_SCRIPT   "${VENDOR}/STM32F446XX_FLASH.ld")
set(STARTUP_ASM     "${VENDOR}/startup_stm32f446xx.s")

# Submodules are the #1 source of confusing first-build failures.
if(NOT EXISTS "${FREERTOS_PATH}/tasks.c")
    message(FATAL_ERROR
            "FreeRTOS-Kernel not found at ${FREERTOS_PATH}. "
            "Run: git submodule update --init --recursive")
endif()

# ============================================================================
# WARNING PROFILES (interface libraries: composable, per-layer)
# ============================================================================

# Baseline: every first-party layer gets this. Vendor code does NOT.
add_library(warnings INTERFACE)
target_compile_options(warnings INTERFACE
        -Wall -Wextra -Werror
        -Wconversion -Wshadow -Wundef
        -Werror=format -Werror=incompatible-pointer-types
)
# NOTE: -Werror=undefined-behavior is not a GCC flag and was breaking
# the old file. Runtime UB checking is -fsanitize=undefined -- desktop
# builds get it below via SANITIZE.

# Application layer: strictest gate (safety logic).
add_library(warnings_strict INTERFACE)
target_compile_options(warnings_strict INTERFACE
        -Wpedantic -Wdouble-promotion -Wcast-align
)

# Sanitizers as a target, not add_compile_options().
# Directory-scoped flags also instrumented the POSIX FreeRTOS port, whose
# signal-based scheduler trips ASan's interceptors and produces reports
# that have nothing to do with your code. Linked PUBLIC below, so the
# -fsanitize link flags still propagate up to the test executables.
add_library(sanitizers INTERFACE)
if(NOT PLATFORM_MCU AND SANITIZE)
    target_compile_options(sanitizers INTERFACE
            -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(sanitizers INTERFACE
            -fsanitize=address,undefined)
endif()

# gcov instrumentation, same shape as `sanitizers`. Every first-party desktop
# target already links `sanitizers` PUBLIC, so riding on it instruments all of
# them (and any target added later) while FreeRTOS -- which links neither --
# stays uninstrumented. -O0 keeps line/branch counts mapped to the source.
# See the `coverage` target below and the `coverage` preset.
add_library(coverage_flags INTERFACE)
if(NOT PLATFORM_MCU AND COVERAGE)
    target_compile_options(coverage_flags INTERFACE --coverage -O0)
    target_link_options(coverage_flags INTERFACE --coverage)
endif()
target_link_libraries(sanitizers INTERFACE coverage_flags)

# ============================================================================
# FREERTOS KERNEL (port selected by platform; config in its own dir)
# ============================================================================

if(PLATFORM_MCU)
    set(FREERTOS_PORT_SRC ${FREERTOS_PATH}/portable/GCC/ARM_CM4F/port.c)
    set(FREERTOS_PORT_INC ${FREERTOS_PATH}/portable/GCC/ARM_CM4F)
    set(FREERTOS_CONFIG_DIR ${SRC_ROOT}/config/mcu)
else()
    set(FREERTOS_PORT_SRC
            ${FREERTOS_PATH}/portable/ThirdParty/GCC/Posix/port.c
            ${FREERTOS_PATH}/portable/ThirdParty/GCC/Posix/utils/wait_for_event.c)
    set(FREERTOS_PORT_INC ${FREERTOS_PATH}/portable/ThirdParty/GCC/Posix)
    set(FREERTOS_CONFIG_DIR ${SRC_ROOT}/config/desktop)
endif()

add_library(freertos_kernel STATIC
        ${FREERTOS_PATH}/event_groups.c
        ${FREERTOS_PATH}/list.c
        ${FREERTOS_PATH}/queue.c
        ${FREERTOS_PATH}/stream_buffer.c
        ${FREERTOS_PATH}/tasks.c
        ${FREERTOS_PATH}/timers.c
        ${FREERTOS_PORT_SRC}
        # NO heap_*.c: ARCHITECTURE.md mandates static allocation only.
        # configSUPPORT_STATIC_ALLOCATION=1, configSUPPORT_DYNAMIC_ALLOCATION=0
        # in FreeRTOSConfig.h -- then a stray xQueueCreate() is a LINK ERROR,
        # i.e. the build enforces the rule. Re-add heap_4.c only if a vendor
        # middleware truly requires it.
)
target_include_directories(freertos_kernel PUBLIC
        ${FREERTOS_PATH}/include
        ${FREERTOS_PORT_INC}
        ${FREERTOS_CONFIG_DIR}      # ONLY FreeRTOSConfig.h lives here --
)                               # never expose the whole src tree.
if(NOT PLATFORM_MCU)
    find_package(Threads REQUIRED)
    target_link_libraries(freertos_kernel PUBLIC Threads::Threads)
    # The POSIX port uses robust mutexes / CLOCK_REALTIME, which the
    # project-wide -std=c99 hides. Vendor code, so extensions here are fine.
    target_compile_definitions(freertos_kernel PRIVATE _GNU_SOURCE)
endif()

# ============================================================================
# VENDOR: STM32 HAL (MCU builds only; no first-party warning profile)
# ============================================================================

if(PLATFORM_MCU)
    add_library(stm32_hal STATIC
            ${HAL_DRIVER_PATH}/Src/stm32f4xx_hal.c
            ${HAL_DRIVER_PATH}/Src/stm32f4xx_hal_gpio.c
            ${HAL_DRIVER_PATH}/Src/stm32f4xx_hal_iwdg.c
            ${HAL_DRIVER_PATH}/Src/stm32f4xx_hal_uart.c
            ${HAL_DRIVER_PATH}/Src/stm32f4xx_hal_can.c
            ${HAL_DRIVER_PATH}/Src/stm32f4xx_hal_dma.c
            ${HAL_DRIVER_PATH}/Src/stm32f4xx_hal_tim.c
            ${HAL_DRIVER_PATH}/Src/stm32f4xx_hal_tim_ex.c
            ${HAL_DRIVER_PATH}/Src/stm32f4xx_hal_rcc.c
            ${HAL_DRIVER_PATH}/Src/stm32f4xx_hal_cortex.c
            ${VENDOR}/Core/Src/main.c
            ${VENDOR}/Core/Src/system_stm32f4xx.c
            ${VENDOR}/Core/Src/stm32f4xx_hal_timebase_tim.c  # HAL tick on TIM6
    )
    target_include_directories(stm32_hal PUBLIC
            ${HAL_DRIVER_PATH}/Inc
            ${CMSIS_PATH}/Device/ST/${MCU_FAMILY}/Include
            ${CMSIS_PATH}/Include
            ${VENDOR}/Core/Inc                       # stm32f4xx_hal_conf.h
    )
    target_compile_definitions(stm32_hal PUBLIC ${MCU_MODEL} USE_HAL_DRIVER)
endif()

# ============================================================================
# LAYERS -- the dependency table from ARCHITECTURE.md, executable form.
# A layer can only #include what it links. Wrong include = compile error.
# ============================================================================

# -- Interfaces: headers only; the one thing everyone may see. ---------------
add_library(interfaces INTERFACE
        production/interfaces/if_status.h
        production/interfaces/time_if.h
        production/interfaces/timing_if.h
        production/interfaces/adc_if.h
        production/interfaces/build_info_types.h
        production/interfaces/can_if.h
        production/interfaces/fatal_if.h
        production/interfaces/gpio_if.h
        production/interfaces/pwm_if.h
        production/interfaces/uart_if.h
        production/interfaces/wdg_if.h)
target_include_directories(interfaces INTERFACE ${PROD}/interfaces)

# -- Protocol modules: pure codecs. Interfaces only; no RTOS. ----------------
add_library(proto STATIC
        #proto/<filename>.c
        ${PROD}/proto/stub.c
        ${PROD}/proto/can_heartbeat.c
)
target_include_directories(proto PUBLIC ${PROD}/proto)
target_link_libraries(proto
        PUBLIC  interfaces sanitizers
        PRIVATE warnings)

# -- Application: pure logic. Interfaces only; strictest warnings. -----------
add_library(app STATIC
        #app/<filename>.c
        ${PROD}/app/stub.c
)
target_include_directories(app PUBLIC ${PROD}/app)
target_link_libraries(app
        PUBLIC  interfaces sanitizers
        PRIVATE warnings warnings_strict)

# -- Services: RTOS + interfaces + proto; CALLS app. NO drivers, NO HAL. -----
add_library(services STATIC
        #services/<filename>.c
        ${PROD}/services/stub.c
        ${PROD}/services/boot_service.c
        ${PROD}/services/service_stubs.c
        ${PROD}/services/cli_core.c
        ${PROD}/services/cli_commands.c
        ${PROD}/services/cli_service.c
        ${PROD}/services/can_router_service.c
        # Output-forcing CLI commands exist in Debug builds only (issue #51).
        $<IF:$<CONFIG:Debug>,${PROD}/services/cli_commands_debug.c,${PROD}/services/cli_commands_debug_none.c>
)
target_include_directories(services PUBLIC ${PROD}/services)
target_link_libraries(services
        PUBLIC  interfaces freertos_kernel sanitizers
        PRIVATE proto app warnings)
# If someone adds `#include "can_stm32.h"` to a service: not on the
# include path -> compile error. That IS the architecture review.

# -- Build info (issue #49): git/toolchain identity embedded in every image. --
#    cmake/build_info.cmake writes build_info.h into the build tree -- once now
#    (so cppcheck/clang-tidy can run without a build) and again on EVERY build,
#    write-if-different, so only fw_info.c recompiles and only on a real change.
#    OBJECT library: nothing references the record at link time, and an
#    archive member nobody references is never pulled into the .elf.
find_package(Git QUIET)
set(BUILD_INFO_HEADER ${CMAKE_BINARY_DIR}/generated/build_info.h)
set(BUILD_INFO_ARGS
        -DBI_SOURCE_DIR=${SRC_ROOT}
        -DBI_OUTPUT=${BUILD_INFO_HEADER}
        -DBI_BUILD_TYPE=${CMAKE_BUILD_TYPE}
        "-DBI_TOOLCHAIN=${CMAKE_C_COMPILER_ID} ${CMAKE_C_COMPILER_VERSION}"
        -DBI_GIT=${GIT_EXECUTABLE}
        -P ${SRC_ROOT}/cmake/build_info.cmake)
execute_process(COMMAND ${CMAKE_COMMAND} ${BUILD_INFO_ARGS})
add_custom_target(build_info_gen
        COMMAND ${CMAKE_COMMAND} ${BUILD_INFO_ARGS}
        BYPRODUCTS ${BUILD_INFO_HEADER}
        VERBATIM)
add_library(fw_info OBJECT ${PROD}/services/fw_info.c)
add_dependencies(fw_info build_info_gen)
target_include_directories(fw_info
        PUBLIC  ${PROD}/services
        PRIVATE ${CMAKE_BINARY_DIR}/generated)
target_link_libraries(fw_info
        PUBLIC  interfaces sanitizers
        PRIVATE warnings)
# -- RTOS hooks (services layer, own target): configASSERT target, stack
#    overflow / malloc-failed / idle hooks, idle+timer task memory. The kernel
#    calls these by name, so freertos_kernel links them back (CMake repeats the
#    static-library cycle on the link line): anything that links the kernel
#    gets its hooks, and a missing hook can never be a late link error.
add_library(rtos_hooks STATIC ${PROD}/services/rtos_hooks.c)
target_include_directories(rtos_hooks PUBLIC ${PROD}/services)
target_link_libraries(rtos_hooks
        PUBLIC  interfaces freertos_kernel sanitizers
        PRIVATE warnings)
target_link_libraries(freertos_kernel INTERFACE rtos_hooks)

# -- Run-time stats time base + per-task CPU report. Same cycle as rtos_hooks:
#    FreeRTOSConfig.h makes tasks.c call runtime_stats_counter() on every
#    context switch, so the kernel links it back. dwt_cycles() comes from
#    time_stm32.c / time_desktop.c, supplied by the executable's driver set.
add_library(runtime_stats STATIC ${PROD}/services/runtime_stats.c)
target_include_directories(runtime_stats PUBLIC ${PROD}/services)
target_link_libraries(runtime_stats
        PUBLIC  interfaces freertos_kernel sanitizers
        PRIVATE warnings)
target_link_libraries(freertos_kernel INTERFACE runtime_stats)

# -- Drivers: fake sibling BUILDS everywhere (so it can't rot), but only
#    LINKS into desktop/test binaries. can_fake.c and can_stm32.c define
#    the same interface symbols by design; linking both into one image is
#    a duplicate-symbol error at best, and silent "whichever the linker
#    saw first" at worst -- i.e. shipping the fake CAN driver to a board.
add_library(drivers_fake STATIC
        ${PROD}/drivers/adc_fake.c
        ${PROD}/drivers/can_fake.c
        ${PROD}/drivers/crash_record.c        # pure; shared with drivers_stm32
        ${PROD}/drivers/fatal_fake.c
        ${PROD}/drivers/gpio_fake.c
        ${PROD}/drivers/pwm_fake.c
        ${PROD}/drivers/usart_fake.c
        ${PROD}/drivers/wdg_fake.c
)
target_include_directories(drivers_fake PUBLIC ${PROD}/drivers)
target_link_libraries(drivers_fake
        PUBLIC  interfaces sanitizers
        PRIVATE warnings)
if(NOT PLATFORM_MCU)
    target_sources(drivers_fake PRIVATE ${PROD}/drivers/time_desktop.c)
    target_compile_definitions(drivers_fake PRIVATE _POSIX_C_SOURCE=200809L)
endif()

# -- Drivers: real. The ONLY first-party target that can see the HAL, --------
#    and the HAL is PRIVATE: its headers stop here, leaking to no one.
if(PLATFORM_MCU)
    add_library(drivers_stm32 STATIC
            ${PROD}/drivers/adc_stm32.c
            ${PROD}/drivers/board_stm32.c
            ${PROD}/drivers/can_stm32.c
            ${PROD}/drivers/crash_record.c    # pure; also in drivers_fake for tests
            ${PROD}/drivers/fault_stm32.c
            ${PROD}/drivers/fatal_stm32.c
            ${PROD}/drivers/gpio_stm32.c
            ${PROD}/drivers/pwm_stm32.c
            ${PROD}/drivers/time_stm32.c
            ${PROD}/drivers/usart_stm32.c
            ${PROD}/drivers/wdg_stm32.c
    )
    target_include_directories(drivers_stm32 PUBLIC ${PROD}/drivers)
    target_link_libraries(drivers_stm32
            PUBLIC  interfaces
            PRIVATE stm32_hal freertos_kernel warnings)
    # freertos PRIVATE: FromISR handoff only, per ARCHITECTURE.md.
    # IWDG debug-freeze policy, chosen explicitly per build (issue #18):
    # frozen under a halted debugger in Debug, running in every other config.
    target_compile_definitions(drivers_stm32 PRIVATE
            WDG_STM32_FREEZE_ON_DEBUG_HALT=$<IF:$<CONFIG:Debug>,1,0>)
endif()

# ============================================================================
# EXECUTABLES (composition roots -- the only targets that see everything)
# ============================================================================

if(PLATFORM_MCU)
    # CMakeFindBinUtils populates CMAKE_OBJCOPY/STRIP/NM/OBJDUMP/READELF --
    # but NOT CMAKE_SIZE. Unset, the POST_BUILD line silently ran nothing,
    # so you got no flash/RAM figure and no error either.
    if(NOT CMAKE_SIZE)
        find_program(CMAKE_SIZE
                NAMES ${CMAKE_C_COMPILER_TARGET}-size arm-none-eabi-size size
                DOC "binutils size")
    endif()
    if(NOT CMAKE_SIZE)
        message(WARNING "size(1) not found -- skipping post-build size report")
    endif()

    add_executable(${PROJECT_NAME}.elf
            ${PROD}/src/main_stm32.c
            ${PROD}/src/rtos_system.c
            ${STARTUP_ASM}              # was missing: no startup = no boot
    )
    target_link_libraries(${PROJECT_NAME}.elf PRIVATE
            services proto app fw_info
            drivers_stm32               # drivers_fake deliberately NOT here
            freertos_kernel stm32_hal
            warnings
            m c)
    # CAN router heartbeat on the sensor bus (rtos_system.c), Debug only:
    # release images never put a bench-test frame on the car's bus.
    target_compile_definitions(${PROJECT_NAME}.elf PRIVATE
            MONOBOARD_BUS_HEARTBEAT=$<IF:$<CONFIG:Debug>,1,0>)
    target_link_options(${PROJECT_NAME}.elf PRIVATE
            -T${LINKER_SCRIPT}          # absolute: the linker resolves relative
            # paths against the BUILD dir, so this
            # only ever worked in-source
            -Wl,-Map=${CMAKE_CURRENT_BINARY_DIR}/${PROJECT_NAME}.map
            -Wl,--gc-sections
            -Wl,--print-memory-usage)
    # Editing the .ld should force a relink. Without this it doesn't.
    set_target_properties(${PROJECT_NAME}.elf PROPERTIES
            LINK_DEPENDS ${LINKER_SCRIPT})

    add_custom_command(TARGET ${PROJECT_NAME}.elf POST_BUILD
            COMMAND ${CMAKE_OBJCOPY} -Oihex   $<TARGET_FILE:${PROJECT_NAME}.elf>
            ${CMAKE_CURRENT_BINARY_DIR}/${PROJECT_NAME}.hex
            COMMAND ${CMAKE_OBJCOPY} -Obinary $<TARGET_FILE:${PROJECT_NAME}.elf>
            ${CMAKE_CURRENT_BINARY_DIR}/${PROJECT_NAME}.bin
            COMMENT "Generating ${PROJECT_NAME}.hex / .bin")

    if(CMAKE_SIZE)
        add_custom_command(TARGET ${PROJECT_NAME}.elf POST_BUILD
                COMMAND ${CMAKE_SIZE} $<TARGET_FILE:${PROJECT_NAME}.elf>)
    endif()
else()
    # Desktop: same layer targets, fake drivers, POSIX FreeRTOS.
    # Building this AT ALL proves no STM32 header leaked upward --
    # the desktop build is itself a layering check.
    enable_testing()
    add_subdirectory(production/tests)   # was `tests` -- no such dir at root

    # Desktop simulation (#52): the full task set on the POSIX port, every
    # service wired to its *_fake driver. Runnable by hand
    # (`build/desktop/monoboard_sim`, runs until killed) and as a bounded
    # CTest smoke case that must start the scheduler and exit cleanly.
    add_executable(monoboard_sim
            ${PROD}/src/main_desktop.c
            ${PROD}/src/rtos_system.c)
    target_link_libraries(monoboard_sim PRIVATE
            services proto app fw_info
            runtime_stats
            drivers_fake                # drivers_stm32 deliberately NOT here
            freertos_kernel
            warnings)
    target_compile_definitions(monoboard_sim PRIVATE
            MONOBOARD_BUS_HEARTBEAT=$<IF:$<CONFIG:Debug>,1,0>)
    add_test(NAME desktop_sim_smoke
            COMMAND monoboard_sim --duration-ms 500)
    set_tests_properties(desktop_sim_smoke PROPERTIES
            TIMEOUT 30
            PASS_REGULAR_EXPRESSION "SIM_RESULT status=pass")
endif()

# ============================================================================
# STATIC ANALYSIS & FORMATTING (globs resolved by CMake, not the shell)
# ============================================================================

file(GLOB_RECURSE FIRST_PARTY_SOURCES CONFIGURE_DEPENDS
        ${PROD}/interfaces/*.h
        ${PROD}/proto/*.[ch]
        ${PROD}/app/*.[ch]
        ${PROD}/services/*.[ch]
        ${PROD}/drivers/*.[ch]
        ${PROD}/tests/*.[ch]
        ${PROD}/tests/suites/*.[ch]
        ${PROD}/src/main_stm32.c
        ${PROD}/src/main_desktop.c
        ${PROD}/src/rtos_system.[ch]
)
# The rest of production/src/ is CubeMX-generated: excluded on purpose, it
# will never pass BARR-C formatting. Move any hand-written code out of there.

# cppcheck over compile_commands.json, but scoped to first-party TUs:
#   --file-filter *production*  keeps our code, drops FreeRTOS-Kernel;
#   --suppress *cubemx*         drops the HAL/CMSIS sources (which live under
#                               production/cubemx and are pulled in on MCU cfgs);
#   -D__GNUC__=13               lets the CMSIS compiler-detection headers parse;
#   unusedFunction suppressed   -- these are library-style modules whose callers
#                                  are other link units (tests, the .elf).
# Run it from the desktop build (cleanest coverage); the *_stm32.c drivers are
# additionally gated by -Wall -Wextra -Werror in the MCU build.
add_custom_target(cppcheck
        COMMAND cppcheck
        --project=${CMAKE_BINARY_DIR}/compile_commands.json
        --enable=all --inline-suppr --check-level=normal
        --file-filter=*production*
        --suppress=missingIncludeSystem
        --suppress=unusedFunction
        --suppress=checkersReport
        --suppress=normalCheckLevelMaxBranches
        --suppress=unmatchedSuppression
        --suppress=*:*cubemx*
        -D__GNUC__=13
        --error-exitcode=1
        COMMENT "cppcheck (first-party TUs via compile_commands.json)")

# clang-tidy over the first-party translation units (Clang Static Analyzer +
# the bugprone / cert families). .clang-tidy holds the check list and turns any
# finding into a failure; production/tests/.clang-tidy relaxes concurrency-*
# there. Each listed .c is a real TU in this build's compile_commands.json.
#
# Host configs only: the memory-mapped register access in the *_stm32.c drivers
# trips performance-no-int-to-ptr / clang-analyzer fixed-address checks on every
# HAL macro -- noise, not bugs. Those drivers are gated by
# -Wall -Wextra -Werror -Wconversion in the MCU build instead.
if(NOT PLATFORM_MCU)
    set(TIDY_SOURCES ${FIRST_PARTY_SOURCES})
    list(FILTER TIDY_SOURCES INCLUDE REGEX "\\.c$")
    list(FILTER TIDY_SOURCES EXCLUDE REGEX "_stm32\\.c$")  # MCU-only, not built here
    find_program(CLANG_TIDY NAMES clang-tidy clang-tidy-19 clang-tidy-18)
    if(CLANG_TIDY)
        add_custom_target(tidy
                COMMAND ${CLANG_TIDY} --quiet -p ${CMAKE_BINARY_DIR} ${TIDY_SOURCES}
                WORKING_DIRECTORY ${SRC_ROOT}
                COMMENT "clang-tidy (first-party translation units)")
    else()
        message(STATUS "clang-tidy not found -- 'tidy' target unavailable")
    endif()
endif()

# Coverage report (desktop COVERAGE=ON builds only): zero the counters, run the
# whole CTest suite, then gcovr over first-party code. The filter is the whole
# measurement scope -- lib/ (FreeRTOS), production/cubemx/ (HAL/CMSIS/CubeMX),
# production/tests/ and the MCU-only *_stm32.c drivers are never in it.
# Outputs land in <build>/coverage/: index.html (browsable), cobertura.xml (CI
# tooling), summary.json (per-file totals). tools/coverage_summary.py rolls
# those up per area; the driver fakes are reported but kept out of the
# headline number (they are test doubles, not shipped code).
if(NOT PLATFORM_MCU AND COVERAGE)
    find_program(GCOVR gcovr)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(GCOVR AND Python3_Interpreter_FOUND)
        set(COVERAGE_DIR ${CMAKE_BINARY_DIR}/coverage)
        add_custom_target(coverage
                COMMAND find ${CMAKE_BINARY_DIR} -name *.gcda -delete
                COMMAND ${CMAKE_CTEST_COMMAND} --test-dir ${CMAKE_BINARY_DIR} --output-on-failure
                COMMAND ${CMAKE_COMMAND} -E make_directory ${COVERAGE_DIR}
                COMMAND ${GCOVR}
                --root ${SRC_ROOT}
                --object-directory ${CMAKE_BINARY_DIR}
                --filter "${PROD}/(app|proto|services|drivers)/"
                --exclude ".*_stm32\\.c$"
                --exclude-unreachable-branches
                --html-details ${COVERAGE_DIR}/index.html
                --cobertura ${COVERAGE_DIR}/cobertura.xml
                --json-summary-pretty --json-summary ${COVERAGE_DIR}/summary.json
                --txt-summary
                COMMAND ${Python3_EXECUTABLE} ${SRC_ROOT}/tools/coverage_summary.py
                ${COVERAGE_DIR}/summary.json
                WORKING_DIRECTORY ${SRC_ROOT}
                COMMENT "Coverage report -> ${COVERAGE_DIR}/index.html"
                VERBATIM)
        add_dependencies(coverage unit_test monoboard_sim)
    else()
        message(STATUS "gcovr or Python3 not found -- 'coverage' target unavailable")
    endif()
endif()

add_custom_target(format-check
        COMMAND clang-format --dry-run -Werror ${FIRST_PARTY_SOURCES}
        COMMENT "Checking BARR-C formatting")

add_custom_target(format-fix
        COMMAND clang-format -i ${FIRST_PARTY_SOURCES}
        COMMENT "Applying BARR-C formatting")

add_custom_target(docs
        COMMAND doxygen Doxyfile
        WORKING_DIRECTORY ${SRC_ROOT}
        COMMENT "Generating Doxygen documentation")

# Guards the STM32CubeMX .ioc (and its generated main.h) against drift from the
# STM32 pin layer -- gpio_if.h's GpioPin catalogue, gpio_stm32.c's pin_map[],
# first-party GpioConfig call sites, and can_stm32.c's CAN pads. This is the
# STM32 driver's check (it validates *_stm32.c, which only build for MCU), so
# it is only offered for MCU configs; a non-STM32 driver would bring its own.
# Standalone like the analysis targets above -- run it in CI.
if(PLATFORM_MCU)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_custom_target(ioc-check
                COMMAND ${Python3_EXECUTABLE} ${SRC_ROOT}/tools/ioc_check.py --root ${SRC_ROOT}
                WORKING_DIRECTORY ${SRC_ROOT}
                COMMENT "Checking CubeMX .ioc vs. the STM32 pin layer")
    else()
        message(STATUS "Python3 not found -- 'ioc-check' target unavailable")
    endif()
endif()

# The one target to run before pushing: everything CI gates a merge on, across
# every build tree, whichever preset this is. See tools/check.py.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_custom_target(check
            COMMAND ${Python3_EXECUTABLE} ${SRC_ROOT}/tools/check.py --cmake ${CMAKE_COMMAND}
            WORKING_DIRECTORY ${SRC_ROOT}
            COMMENT "Running all pre-push checks"
            USES_TERMINAL
            VERBATIM)
else()
    message(STATUS "Python3 not found -- 'check' target unavailable")
endif()
