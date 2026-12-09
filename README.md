# Corpus README
Corpus is the firmware written for the UMSAE Formula Electrics Vehicle Control Unit, it's main purpose is to take in
driver input, handle battery management system and motor controller communication, and monitor faults that happen within
the vehicle.

Corpus has a separation of application and baremetal code, this separation allows developers to more easily write tests
and simulations of state machines and protocols.

# Source Code
All source code for Corpus is stored using git. It is downloaded with the following command:
```
git clone git@github.com:UMSAE-Formula-Electric/Monoboard_Firmware.git
```
FreeRTOS and its related libraries are vendored directly into `lib/FreeRTOS/` (not a git submodule), so no extra
fetch step is needed — the clone above pulls everything required to build.

Work happens on branches named `<username>/<short-description>` (e.g. `mason/Initilize_Repo`), branched off `main`.
Code reviews are done using GitHub pull requests targeting `main`.

# Architecture
Corpus is organized into five layers (Vendor HAL, Drivers, Interfaces, Services, Application) plus a composition
root, with dependencies pointing downward and crossing layers only through the Interface Layer. See
[ARCHITECTURE.md](ARCHITECTURE.md) for the full breakdown.

# Repository Layout
```
production/
  app/         Composition roots (Highlevel code for data processing)
  drivers/     Concrete driver implementations (adc_stm32, can_stm32, ...)
  interfaces/  Header-only contracts and shared plain types
  services/    Tasks and domain modules (pedal, logging, NVM, CAN stack)
  src/         Entry points
  tests/       Unit tests
  proto/       Protocols
  cubemx/      Generated vendor HAL/CMSIS code
cmake/         Toolchain files
config/mcu/    MCU-specific configuration
lib/           Third-party libraries (FreeRTOS)
```

# Building
Builds are configured with CMake presets defined in `CMakePresets.json`:

- `mcu-debug` — STM32F446 debug build
- `mcu-release` — STM32F446 release build (LTO)
- `desktop` — host build for tests and simulation (host GCC, FreeRTOS POSIX port)

```
cmake --preset mcu-debug
cmake --build --preset mcu-debug
```

Swap `mcu-debug` for `mcu-release` or `desktop` as needed. In-source builds are disabled; always configure into
`build/<preset>`.

# Before you push
Run the `check` target. It's the only one you need:
```
cmake --build build/desktop --target check
```
In CLion, pick `check` from the configuration list; it works from any preset. It runs formatting, the desktop build,
unit tests, cppcheck on both the desktop and MCU builds, clang-tidy, `ioc-check`, both MCU builds and Doxygen. Every
check runs even if an earlier one fails, and a PASS/FAIL summary prints at the end. On a fresh clone, run
`cmake --preset desktop` first.

To run it automatically on every `git push`, turn on the hook once per clone:
```
git config core.hooksPath .githooks
```
A failing check blocks the push. It checks your working tree, including anything uncommitted. To skip it for one
push, use `git push --no-verify`.

# Testing
Desktop unit tests run through CTest:
```
cmake --preset desktop
cmake --build --preset desktop
ctest --preset desktop --output-on-failure
```

## Desktop simulation
The same build also produces `build/desktop/monoboard_sim`. It runs the firmware's task set on the FreeRTOS POSIX
port with the fake drivers, so you can debug it with gdb and ASan on your laptop:
```
./build/desktop/monoboard_sim                    # runs until Ctrl-C
./build/desktop/monoboard_sim --duration-ms 5000 # ends the scheduler after 5 s and exits
./build/desktop/monoboard_sim --healthrun-stress --duration-ms 2500 # checks CPU/deadline and queue reporting
```
CTest runs a short version as `desktop_sim_smoke`. Tasks run as host threads, so timing numbers from it mean nothing.
The `desktop_healthrun_stress` test adds a synthetic busy task and requires the retained report to show its CPU share
and deadline misses, plus both CAN TX queue capacities. It exercises report wiring, not MCU timing or actual stack
consumption; validate low-stack behavior on target hardware.

## Coverage
The `coverage` preset is the desktop build with gcov instrumentation (sanitizers off, separate
`build/coverage` directory so the normal test loop stays fast). Needs `gcovr` (`sudo apt install gcovr`).
One command builds, runs every test, and writes the report:
```
cmake --preset coverage && cmake --build --preset coverage
```
Open `build/coverage/coverage/index.html` for the per-line view (`cobertura.xml` and `summary.json` sit beside it).
The terminal table is per area (`production/app`, `proto`, `services`); the headline excludes the driver fakes,
and FreeRTOS (`lib/`), CubeMX/HAL (`production/cubemx/`), tests and the `*_stm32.c` drivers are never measured.
CI runs the same thing on every PR and puts the table, with the delta against the base branch, in the job summary.

# Hardware
Currently this project is targeted to build for the stm32f446VET microcontroller. Making use of the chips CAN,USART,DMA
IWDG, and HAL drivers.

## Peripheral Configuration
Clock tree, pin mux, and DMA channel assignments are maintained in CubeMX and live at
`production/cubemx/vendor/vendor.ioc`. Open it in STM32CubeMX to inspect or regenerate the vendor HAL init code —
regenerated output should only ever land under `production/cubemx/vendor/`, never in the Driver/Interface/Service
layers above it.

## Flashing & Debugging
`mcu-debug` and `mcu-release` builds produce `Monoboard.elf`, `.hex`, and `.bin` in the preset's build directory
(e.g. `build/mcu-debug/`). STM32CubeCLT bundles STM32CubeProgrammer, which can flash over SWD via an ST-Link:
```
STM32_Programmer_CLI -c port=SWD -w build/mcu-debug/Monoboard.elf -v -rst
```

## Debug CLI
The firmware has a text command line on USART2 (PA2 TX, PA3 RX) for bench work: reading the build identity, the boot
report and health counters without a debugger. On a Nucleo board USART2 is the ST-Link virtual COM port, so the same
USB cable that flashes the board carries it. Open the port at 115200 baud, 8 data bits, no parity, 1 stop bit:
```
picocom -b 115200 /dev/ttyACM0
```
Reset the board to see the boot report followed by the `mb> ` prompt. Every reply ends with `OK` or `ERR <reason>`.

| Command | Reply |
|---|---|
| `help` | list of commands |
| `version` | firmware version, git SHA, branch, build type |
| `uptime` | milliseconds since boot |
| `log` | last 16 command lines with time and verdict |
| `boot` | reset cause and last crash record |
| `health` | CLI and RTOS counters (dropped bytes, worst handler time, stack headroom) |
| `set <pin> <0\|1>` | drive a dash LED (`rtd_led`, `lc_led`, `tc_led`); Debug builds only |
| `state`, `faults`, `faults clear`, `cal`, `cal set`, `selftest` | `ERR unavailable: needs #NN` until the owning service exists |

Commands that change something on the vehicle (`set`, `faults clear`, `cal set`) are refused unless the vehicle is in a
safe state. Nothing reports the vehicle state yet (issue #25), so today every write command answers
`ERR refused: vehicle not in safe state`. `set` is not compiled into release builds at all.

To add a command, add one row to the table in `production/services/cli_commands.c`. After changing the CLI or the
UART driver, run the board test against a flashed board (needs `pip install pyserial`):
```
python3 tools/cli_board_test.py
```

# Releases
Releases are done such that after a successful integration tests a binary of both the debug and release versions will be
posted onto the GitHub's release section. Releases will be named Corpus-[version]-yy-mm-dd.elf

**Not yet automated** — there's no CI workflow in this repo yet (no `.github/workflows`), and the integration test
suite this process depends on isn't written (`production/tests` is still stubbed). Until both exist, this describes
the intended pipeline rather than something that happens automatically on push/tag.

Note: build output is currently `Monoboard.elf` (this repo will be renamed to Corpus once it's ready, at which point
the artifact name will line up).

# Dependencies
Currently, this Project makes use of the following technologies:
- CMake
- arm-none-eabi-gcc
- ninja
- HAL
- Clang-Tidy
- Clang-Format
- cppcheck
- Doxygen
- Ceedling
- Unity
- CMock

Unity and CMock are pulled in by Ceedling; there's no separate install step for them.

## Windows
Install **[STM32CubeCLT](https://www.st.com/en/development-tools/stm32cubeclt.html)** for CMake, arm-none-eabi-gcc,
and Ninja in one bundle.

The remaining tools can be installed with `winget`:
```
winget install Kitware.CMake
winget install LLVM.LLVM
winget install Cppcheck.Cppcheck
winget install DimitriVanHeesch.Doxygen
winget install RubyInstallerTeam.RubyWithDevKit
gem install ceedling
```

## Debian / Ubuntu
```
sudo apt update
sudo apt install cmake ninja-build gcc-arm-none-eabi clang-tidy clang-format cppcheck doxygen ruby-full build-essential
gem install ceedling
```
