# GLaDOSv4 — PROS + Ocean

Port of GLaDOSv3 for the existing PROS 4.2.2 project. Open this directory
(the one containing `project.pros`) in VS Code / PROS. Build with `pros make`
or `make` using a complete PROS ARM C++ toolchain plus Ocean and Clang (see
"Toolchain and validation"), then upload through PROS.

## Code layout

The robot logic is written in [Ocean](https://ocean-lang.dev) using the
[ocean-v5](../ocean-v5) PROS bindings. The brain-screen GUI stays in C++.

| File | Language | Contents |
| --- | --- | --- |
| `ocean/glados.oc` | Ocean | Motors, drive, controls, pickup state machine, wrist leveling, autonomous, and the PROS entry points (`initialize`, `autonomous`, `opcontrol`, ...) |
| `ocean/ocean.mod` | — | Ocean module; points `ocean-v5` at `../../ocean-v5` |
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

## Brain screen and autonomous

The home screen has a team button and a **Debug** button. The team starts
**Red**. Each tap alternates **Blue** / **Red**
and updates the atomic `selectedTeam` value in `src/gui.cpp`. Holding the
button does not repeat. The selector remains available in every competition
mode. The team is sampled at autonomous start; changes during a run apply to
the next run. Restarting the program resets the selection to Red.

**Debug** opens live arm/wrist encoder readings in degrees, with **Back** and
**Reset Positions** buttons. Reset cancels pickup and wrist leveling, stops the
joints, and sets both encoder positions to zero at the current physical pose.
It does not move the joints to the startup pose. Set the arm straight down and
the claw horizontal before resetting if you want to preserve the original
pickup and leveling calibration. Held controller input can resume joint motion.
The page reports reset success or a motor connection error.

Autonomous advances the auxiliary motor 120 degrees once for Blue, twice for
Red, then drives forward at 25% for 1.5 seconds, as in v3.

## Hardware and controls

The arm uses a red 36:1 (100 RPM) cartridge. All other motors use green
18:1 (200 RPM) cartridges. All encoders use degrees. Velocity percentages
are scaled by each motor's configured cartridge for both velocity and position
commands: manual arm control is +/-20 RPM (20%), and arm pickup is 35 RPM
(35%). Wrist pickup remains 70 RPM (35%).
Negative ports mean reversed motors.

| Device | Port |
| --- | --- |
| Front left / right drive | 2 / -3 |
| Back left / right drive | 1 / -4 |
| Intake | 10 |
| Arm | -12 |
| Wrist | 11 |
| Auxiliary | -5 |
| Claw solenoid | Brain ADI H |

| Control | Action |
| --- | --- |
| Left stick Y / X | Forward / strafe |
| Right stick X | Rotate |
| Y | Drive multiplier 25% / 75% |
| A | Intake on / off |
| B | Reverse enabled intake |
| L1 / L2 | Arm up / down at 20% |
| Up / Down | Wrist at +/-25%; cancels leveling |
| R1 | Toggle claw |
| R2 | Advance auxiliary 120 degrees |
| Right | Toggle wrist leveling |
| Left | Pickup from intake |

Start with the **arm straight down and claw horizontal**: startup zeroes both
encoders. Joint ratios, pickup targets, and leveling gain/speed match v3.

Pickup runs without blocking driver control. Manual arm/wrist input cancels
pickup; any pickup step exceeding five seconds also cancels and holds the
joints. Autonomous auxiliary movement has a three-second timeout. Disabling
stops motors and clears transient pickup/intake/leveling state. PROS competition
callbacks replace VEX event callbacks. Joystick values are converted from
PROS's +/-127 range before applying the original exponential drive curve, and
motor velocity percentages are converted to RPM.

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

To run it in the simulator:

```sh
cd ../vex-v5-qemu
cargo xtask run --release --pros=monolith --program ../gladosv4
```

Add `--gdb` to start paused with a GDB server on port 1234. Then:

```sh
gdb -ex 'file bin/monolith.elf' -ex 'target remote :1234'
```

Not yet validated: running on the robot. The simulator stubs all devices: motors
read as unplugged, the controller is idle, and the competition state is always
driver control. So physical motor direction, joint calibration, touchscreen
response and competition operation still need checking on the robot. The bundled
PROS headers emit LLEMU deprecation warnings; this project's GUI uses
`pros::screen` and doesn't need LLEMU or LVGL.

## Upload file-error workaround

`USE_PACKAGE:=0` selects a single program binary. This bypasses the cached
PROS library lookup that returned `0xD3` for the reported `0x19` metadata query.
A clean build and link of `bin/monolith.bin` passed; upload to the brain still
needs verification. Use the usual PROS Upload command from this project.
Uploads transfer the complete program rather than an incremental hot package.
To restore hot/cold packaging later, set `USE_PACKAGE:=1` and clean/rebuild.
