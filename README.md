# GLaDOSv4

GLaDOS robot code, written in PROS 4.2.2. Open this directory
(the one containing `project.pros`) and build with `pros make`
or `make` using a complete PROS ARM C++ toolchain plus Ocean and Clang (see
"Toolchain and validation"), then upload through PROS.

## Code layout

The robot logic is written in [Ocean](https://ocean-lang.dev) using the
[ocean-v5](https://github.com/junglehornet/ocean-v5) PROS bindings. The brain-screen GUI stays in C++.

| File | Language | Contents |
| --- | --- | --- |
| `ocean/glados.oc` | Ocean | Motors, drive, controls, pickup state machine, wrist leveling, autonomous, and the PROS entry points (`initialize`, `autonomous`, `opcontrol`, ...) |
| `ocean/ocean.mod` | — | Ocean module; requires `https://github.com/junglehornet/ocean-v5` |
| `src/gui.cpp` | C++ | `pros::screen` GUI, its PROS task, and the atomics it shares with the robot logic |
| `include/gui_bridge.h` | C | The four functions Ocean calls to talk to the GUI |

These parts stay in C++:

- **The GUI.** `pros::screen::touch_status()` returns a struct by value, which
  Ocean `extern` calls can't receive.
- **The GUI task.** The Ocean runtime may only run in one PROS task (the
  competition task), so the GUI task never calls into Ocean.
- **The shared atomics** (selected team, reset request and result). Ocean on the V5
  can't use `sync`. The C++ side owns them, and Ocean reads and writes them through
  `glados_selected_team`, `glados_take_reset_request` and
  `glados_set_reset_result`. Ocean starts the GUI with
  `glados_gui_start(armPort, wristPort)`, so the motor ports are defined in one
  place. The GUI's debug page reads those two motors through the PROS C API.
- **The C++ translation** A translation of the Ocean code to C++ is kept in src/main.cpp.d

## Brain screen and autonomous

The home screen has a team button and a **Debug** button. The team starts
**Red**. Each tap alternates **Blue** / **Red**
and updates the atomic `selectedTeam` value in `src/gui.cpp`. Holding the
button does not repeat. The selector remains available in every competition
mode. The team is sampled at autonomous start; changes during a run apply to
the next run. Restarting the program resets the selection to Red.

**Debug** opens motor encoder readings in degrees, with a **Back** button.

## Toolchain and validation

Building needs everything PROS needs, plus:

- `ocean` (v0.3.0 or newer) and Clang with the ARM backend.
- [`ocean-v5`](../ocean-v5) at `../ocean-v5` (override with `OCEAN_V5=...`).
- The Ocean compiler checkout at `../ocean`, for the runtime source
  `compiler/runtime/core.c` (override with `OCEAN_RUNTIME=...`).

The `Makefile` adds three Ocean steps before the normal PROS link. See the
"Ocean" sections in it and the [ocean-v5 README](../ocean-v5/README.md#using-it-in-a-pros-project)
for why it works this way:

1. `ocean build --emit-llvm` (for wasm32) → `bin/ocean.ll`
2. `clang` → `bin/ocean.o`, using the CPU, FPU, float ABI and Thumb flags from `MFLAGS`
3. `arm-none-eabi-gcc` → `bin/ocean_runtime.o`

Check the Ocean code on any computer with `ocean check ocean`.

Toolchain used: Arch's `arm-none-eabi-gcc` 16.2.0, binutils 2.47 and
`arm-none-eabi-newlib` (`sudo pacman -S arm-none-eabi-gcc arm-none-eabi-newlib`).
Without newlib, the C headers (`stdint.h`, ...) are missing.

Validated so far:

- `ocean check ocean` passes. `make` builds and links `bin/monolith.bin`. The one
  link warning (executable stack) comes from PROS's bundled `libc.a`.
- **Simulator** ([vex-v5-qemu](https://github.com/vexide/vex-v5-qemu), cloned at
  `../vex-v5-qemu`):
  - PROS 4.2.2 boots, the Ocean `initialize` runs, and the C++ GUI draws its
    "Choose your team" screen.
  - Under GDB:
    - `initialize` configures all eight motors with the right signed ports and
      cartridges: arm red, others green.
    - It starts the GUI with ports `-12`/`11`.
    - `opcontrol` loops every ~12 ms.
    - With left stick Y = 127 and right stick X = -127 injected, the drive
      commands front-left / front-right / back-left / back-right = 0 / 100 / 0 /
      100 RPM, matching the original C++ formulas.

To run it in the simulator, first clone [vexide/vex-v5-qemu](https://github.com/vexide/vex-v5-qemu) into a sibling directory then run:

```sh
cd ../vex-v5-qemu
cargo xtask run --release --pros=monolith --program ../gladosv4
```

Add `--gdb` to start paused with a GDB server on port 1234. Then:

```sh
gdb -ex 'file bin/monolith.elf' -ex 'target remote :1234'
```
