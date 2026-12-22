# GLaDOSv4

GLaDOS robot code, written in PROS 4.2.2. Open this directory
(the one containing `project.pros`) and build with `pros make`
or `make` using a complete PROS ARM C++ toolchain plus Ocean and Clang (see
"Toolchain and validation"), then upload through PROS.

## Code layout

The robot logic and brain-screen GUI are written in [Ocean](https://ocean-lang.dev) using the
[ocean-v5](https://github.com/junglehornet/ocean-v5) PROS bindings.

| File | Language | Contents |
| --- | --- | --- |
| `ocean/main.oc` | Ocean | Motors, drive, controls, and the PROS entry points (`initialize`, `autonomous`, `opcontrol`, ...) |
| `ocean/auton.oc` | Ocean | Autonomous routine |
| `ocean/gui.oc` | Ocean | `pros.Screen` brain-screen GUI (team selector and motor debug page), stepped cooperatively from the competition task |
| `ocean/ocean.mod` | — | Ocean module; requires `github.com/junglehornet/ocean-v5` |

A legacy C++ translation of the robot logic is kept in `src/main.cpp.d`.

## Brain screen and autonomous

The home screen has a team button and a **Debug** button. The team starts
**Red**. Each tap alternates **Blue** / **Red**
and updates `selectedTeam` in `ocean/gui.oc`. Holding the
button does not repeat. The selector remains available in every competition
mode. The team is sampled at autonomous start; changes during a run apply to
the next run. Restarting the program resets the selection to Red.

**Debug** opens motor encoder readings in degrees, with a **Back** button.

## Toolchain and validation

Building needs everything PROS needs, plus:

- `ocean` (v0.9.3 or newer) and Clang with the ARM backend.
- [`ocean-v5`](../ocean-v5) at `../ocean-v5` or in the Ocean module cache (override with `OCEAN_V5=...`).
- The vendored Ocean runtime source `ocean/runtime/core.c` matching the installed compiler (override with `OCEAN_RUNTIME=...`).

The `Makefile` adds four Ocean steps before the normal PROS link. See the
"Ocean" sections in it and the [ocean-v5 README](../ocean-v5/README.md#using-it-in-a-pros-project)
for why it works this way:

1. `ocean build --emit-llvm` (for wasm32) → `bin/ocean.ll`
2. `clang` → `bin/ocean.o`, using the CPU, FPU, float ABI and Thumb flags from `MFLAGS`
3. `arm-none-eabi-gcc` → `bin/ocean_shims.o` (ARM C shims from `ocean-v5/pros/shims.c`)
4. `arm-none-eabi-gcc` → `bin/ocean_runtime.o`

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
