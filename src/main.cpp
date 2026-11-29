#include "main.h"
#include <algorithm>
#include <atomic>
#include <cmath>

namespace {
enum class Team { Red, Blue };
std::atomic<Team> selectedTeam{Team::Red};

// Signed ports preserve the VEX project's reversals. Arm: red; all others: green.
pros::Motor frontLeft(2, pros::MotorGears::green, pros::MotorUnits::degrees);
pros::Motor frontRight(-3, pros::MotorGears::green, pros::MotorUnits::degrees);
pros::Motor backLeft(1, pros::MotorGears::green, pros::MotorUnits::degrees);
pros::Motor backRight(-4, pros::MotorGears::green, pros::MotorUnits::degrees);
pros::Motor intake(10, pros::MotorGears::green, pros::MotorUnits::degrees);
pros::Motor arm(-12, pros::MotorGears::red, pros::MotorUnits::degrees);
pros::Motor wrist(11, pros::MotorGears::green, pros::MotorUnits::degrees);
pros::Motor auxiliary(-5, pros::MotorGears::green, pros::MotorUnits::degrees);
pros::adi::DigitalOut claw('H', false);
pros::Controller controller(pros::E_CONTROLLER_MASTER);

constexpr double armRatio = 84.0 / 36.0;
constexpr double wristRatio = 60.0 / 12.0;
bool intakeEnabled = false, intakeReversed = false;
bool clawClosed = false, wristLeveling = false;
double driveMultiplier = 0.25;

// Both velocity and position commands take RPM. Scale by the configured cartridge.
std::int32_t percentToRpm(const pros::Motor& motor, double percent) {
    double maxRpm;
    switch (motor.get_gearing()) {
        case pros::MotorGears::red: maxRpm = 100.0; break;
        case pros::MotorGears::green: maxRpm = 200.0; break;
        case pros::MotorGears::blue: maxRpm = 600.0; break;
        default: return 0; // Do not command motion if gearing cannot be read.
    }
    return std::lround(std::clamp(percent, -100.0, 100.0) * maxRpm / 100.0);
}
void velocity(const pros::Motor& motor, double percent) {
    motor.move_velocity(percentToRpm(motor, percent));
}
void stopDrive() {
    frontLeft.brake(); frontRight.brake(); backLeft.brake(); backRight.brake();
}
void stopAll() {
    stopDrive(); arm.brake(); wrist.brake(); intake.brake(); auxiliary.brake();
}
void drive(double forward, double strafe, double turn, double multiplier) {
    velocity(frontLeft, (forward + strafe + turn) * multiplier);
    velocity(frontRight, (forward - strafe - turn) * multiplier);
    velocity(backLeft, (forward - strafe + turn) * multiplier);
    velocity(backRight, (forward + strafe - turn) * multiplier);
}
double curve(pros::controller_analog_e_t axis) {
    const double x = controller.get_analog(axis) * 100.0 / 127.0;
    return std::abs(x) < 2.5 ? 0.0 : std::copysign(std::pow(10.0, std::abs(x) / 50.0), x);
}
bool pressed(pros::controller_digital_e_t button) { return controller.get_digital(button); }
bool tapped(pros::controller_digital_e_t button) { return controller.get_digital_new_press(button); }
void setClaw(bool closed) { clawClosed = closed; claw.set_value(closed); }
bool manualJointInput() {
    return pressed(pros::E_CONTROLLER_DIGITAL_L1) || pressed(pros::E_CONTROLLER_DIGITAL_L2)
        || pressed(pros::E_CONTROLLER_DIGITAL_UP) || pressed(pros::E_CONTROLLER_DIGITAL_DOWN);
}
bool atTarget(const pros::Motor& motor, double target) {
    const double position = motor.get_position();
    return std::isfinite(position) && std::abs(position - target) < 2.0;
}

// Pickup runs as a state machine so driving and cancellation remain responsive.
struct PickupStep { double armTarget, wristTarget; int pauseMs; int clawState; };
constexpr PickupStep pickupSteps[] = {
    {0, 12, 125, 1}, // First step holds the arm at its current position.
    {-300, 12, 0, -1},
    {-200, 12, 0, 0},
    {-200, -275, 125, -1},
    {-200, -275, 125, 1},
    {-200, 56.8, 125, -1},
    {54.4, 56.8, 0, -1}
};
int pickupStep = -1;
std::uint32_t pickupStarted = 0, pickupSettled = 0;
bool pickupAtTarget = false;
double pickupArmTarget = 0;
void finishPickup() {
    arm.brake(); wrist.brake(); pickupStep = -1;
}
void beginPickupStep(int index) {
    pickupStep = index;
    const auto& step = pickupSteps[index];
    pickupArmTarget = index == 0 ? arm.get_position() : step.armTarget;
    if (step.clawState >= 0) setClaw(step.clawState != 0);
    arm.move_absolute(pickupArmTarget, percentToRpm(arm, 35));
    wrist.move_absolute(step.wristTarget, percentToRpm(wrist, 35));
    pickupStarted = pros::millis();
    pickupAtTarget = false;
}
void updatePickup() {
    if (pickupStep < 0) return;
    const auto now = pros::millis();
    if (manualJointInput() || now - pickupStarted >= 5000) { finishPickup(); return; }
    const auto& step = pickupSteps[pickupStep];
    if (!atTarget(arm, pickupArmTarget) || !atTarget(wrist, step.wristTarget)) {
        pickupAtTarget = false;
        return;
    }
    if (!pickupAtTarget) { pickupSettled = now; pickupAtTarget = true; }
    if (now - pickupSettled < static_cast<std::uint32_t>(step.pauseMs)) return;
    if (pickupStep == 6) finishPickup();
    else beginPickupStep(pickupStep + 1);
}
void updateJoints() {
    if (pickupStep >= 0) return;
    const int armDirection = int(pressed(pros::E_CONTROLLER_DIGITAL_L1)) - int(pressed(pros::E_CONTROLLER_DIGITAL_L2));
    if (armDirection) velocity(arm, armDirection * 20.0); else arm.brake();
    const bool up = pressed(pros::E_CONTROLLER_DIGITAL_UP), down = pressed(pros::E_CONTROLLER_DIGITAL_DOWN);
    if (up || down) wristLeveling = false;
    if (wristLeveling) {
        const double error = -arm.get_position() / armRatio * wristRatio - wrist.get_position();
        if (!std::isfinite(error) || std::abs(error) < 0.5) wrist.brake();
        else velocity(wrist, std::clamp(error, -35.0, 35.0));
    } else if (up != down) velocity(wrist, up ? 25.0 : -25.0);
    else wrist.brake();
}

// Reset requests are handled by the competition task, never concurrently with
// its joint commands. Cancel pickup/leveling before changing their reference.
std::atomic<bool> resetRequested{false};
std::atomic<int> resetResult{0}; // 0 = idle, 1 = success, -1 = device error
void servicePositionReset() {
    if (!resetRequested.exchange(false)) return;
    finishPickup();
    wristLeveling = false;
    const auto armResult = arm.tare_position();
    const auto wristResult = wrist.tare_position();
    arm.brake(); wrist.brake();
    resetResult.store(armResult == 1 && wristResult == 1 ? 1 : -1);
}

namespace ui {
constexpr std::uint32_t background = 0x000000, panel = 0x1D2939;
constexpr std::uint32_t white = 0xF4F7FB, muted = 0xA8B7CA, accent = 0x56D6C9;
struct Rect {
    int x, y, w, h;
    bool contains(int px, int py) const { return px >= x && px < x+w && py >= y && py < y+h; }
};
constexpr Rect teamButton{24, 90, 208, 96}, debugButton{248, 90, 208, 96};
constexpr Rect backButton{370, 12, 86, 36}, resetButton{24, 166, 432, 44};
void rounded(Rect r, std::uint32_t color, int radius = 10) {
    pros::screen::set_pen(color);
    pros::screen::fill_rect(r.x+radius, r.y, r.x+r.w-radius-1, r.y+r.h-1);
    pros::screen::fill_rect(r.x, r.y+radius, r.x+r.w-1, r.y+r.h-radius-1);
    for (int x : {r.x+radius, r.x+r.w-radius-1})
        for (int y : {r.y+radius, r.y+r.h-radius-1}) pros::screen::fill_circle(x, y, radius);
}
template <typename... Args>
void text(pros::text_format_e_t size, int x, int y, std::uint32_t color,
          std::uint32_t surface, const char* format, Args... args) {
    // PROS uses the eraser color as the opaque background behind each glyph.
    pros::screen::set_eraser(surface);
    pros::screen::set_pen(color);
    pros::screen::print(size, x, y, format, args...);
}
void label(int x, int y, const char* value, std::uint32_t color = white,
           std::uint32_t surface = background) {
    text(pros::E_TEXT_MEDIUM, x, y, color, surface, "%s", value);
}
void button(Rect r, std::uint32_t color, bool pressed) {
    rounded({r.x, r.y+3, r.w, r.h}, 0x080D15);
    rounded(r, pressed ? panel : color);
}
void draw(bool debug, int held) {
    pros::screen::set_eraser(background);
    pros::screen::erase();
    label(24, 16, "GLaDOS", accent);
    label(108, 16, debug ? "/ DEBUG" : "/ CONTROL", muted);
    if (debug) {
        button(backButton, panel, held == 3);
        label(383, 22, "< Back", white, panel);
        rounded({24, 62, 208, 90}, panel);
        rounded({248, 62, 208, 90}, panel);
        label(40, 74, "ARM / deg", muted, panel);
        label(264, 74, "WRIST / deg", muted, panel);
        button(resetButton, 0x236F76, held == 4);
        label(160, 180, "Reset Positions", white, held == 4 ? panel : 0x236F76);
    } else {
        label(24, 56, "Choose your team", muted);
        const bool red = selectedTeam.load() == Team::Red;
        button(teamButton, red ? 0xC9364F : 0x2767D8, held == 1);
        button(debugButton, panel, held == 2);
        const auto teamSurface = held == 1 ? panel : red ? 0xC9364Fu : 0x2767D8u;
        label(42, 104, "TEAM", white, teamSurface);
        text(pros::E_TEXT_LARGE, 42, 132, white, teamSurface, "%s", red ? "Red" : "Blue");
        label(266, 104, "TOOLS", muted, panel);
        text(pros::E_TEXT_LARGE, 266, 132, white, panel, "Debug");
        label(24, 212, "Tap team to switch. Ready for the field.", muted);
    }
}
void readings() {
    pros::screen::set_pen(panel);
    pros::screen::fill_rect(36, 100, 220, 140);
    pros::screen::fill_rect(260, 100, 444, 140);
    for (int i = 0; i < 2; ++i) {
        const double value = i == 0 ? arm.get_position() : wrist.get_position();
        if (std::isfinite(value)) text(pros::E_TEXT_LARGE, 40 + i*224, 108, white, panel, "%.1f", value);
        else text(pros::E_TEXT_LARGE, 40 + i*224, 108, white, panel, "--");
    }
    pros::screen::set_pen(background);
    pros::screen::fill_rect(24, 215, 479, 238);
    const int result = resetResult.load();
    label(24, 218, resetRequested.load() ? "Resetting..." : result == 1 ? "Positions reset to zero." :
          result == -1 ? "Reset failed: check motor connections." : "Reset uses the current pose as zero.",
          result == -1 ? 0xFF8C99 : muted);
}
int hit(bool debug, int x, int y) {
    if (debug) return backButton.contains(x,y) ? 3 : resetButton.contains(x,y) ? 4 : 0;
    return teamButton.contains(x,y) ? 1 : debugButton.contains(x,y) ? 2 : 0;
}
} // namespace ui

void screenTask() {
    bool debug = false, wasDown = false;
    int held = 0;
    unsigned refresh = 0;
    ui::draw(debug, held);
    while (true) {
        const auto touch = pros::screen::touch_status();
        const bool down = touch.touch_status == pros::E_TOUCH_PRESSED || touch.touch_status == pros::E_TOUCH_HELD;
        if (down && !wasDown) {
            held = ui::hit(debug, touch.x, touch.y);
            ui::draw(debug, held);
        } else if (!down && wasDown) {
            if (held != 0 && touch.touch_status != pros::E_TOUCH_ERROR && held == ui::hit(debug, touch.x, touch.y)) {
                if (held == 1) selectedTeam.store(selectedTeam.load() == Team::Red ? Team::Blue : Team::Red);
                if (held == 2) debug = true;
                if (held == 3) debug = false;
                if (held == 4) { resetResult.store(0); resetRequested.store(true); }
            }
            held = 0;
            ui::draw(debug, held);
        }
        wasDown = down;
        if (debug && refresh++ % 5 == 0) ui::readings();
        pros::delay(20);
    }
}
bool autonomousActive() { return !pros::competition::is_disabled() && pros::competition::is_autonomous(); }
bool runToggleAutonomous() {
    if (!autonomousActive()) return false;
    const double target = auxiliary.get_position() + 120.0;
    auxiliary.move_absolute(target, percentToRpm(auxiliary, 100));
    const auto start = pros::millis();
    while (!atTarget(auxiliary, target)) {
        servicePositionReset();
        if (!autonomousActive() || pros::millis() - start >= 3000) { auxiliary.brake(); return false; }
        pros::delay(10);
    }
    auxiliary.brake();
    return true;
}
} // namespace

void initialize() {
    for (auto motor : {&frontLeft, &frontRight, &backLeft, &backRight}) motor->set_brake_mode(pros::MotorBrake::brake);
    arm.set_brake_mode(pros::MotorBrake::hold);
    wrist.set_brake_mode(pros::MotorBrake::hold);
    intake.set_brake_mode(pros::MotorBrake::coast);
    auxiliary.set_brake_mode(pros::MotorBrake::coast);
    arm.set_current_limit(2500); wrist.set_current_limit(2500);
    // Start with the arm straight down and the claw horizontal.
    arm.tare_position(); wrist.tare_position();
    stopAll();
    static pros::Task gui(screenTask, "Brain interface");
}
void disabled() {
    stopAll();
    pickupStep = -1;
    intakeEnabled = false;
    wristLeveling = false;
    while (pros::competition::is_disabled()) { servicePositionReset(); pros::delay(10); }
}
void competition_initialize() {
    while (pros::competition::is_disabled()) { servicePositionReset(); pros::delay(10); }
}

// automomnus (this is correct spelling do not change)
void autonomous() {
    servicePositionReset();
    auto routine = [] {
        stopAll();
        pickupStep = -1;
        // Snapshot the selection so a screen tap cannot change a running routine.
        const Team team = selectedTeam.load();
        if (!runToggleAutonomous()) return;
        if (team == Team::Red && !runToggleAutonomous()) return;
        if (!autonomousActive()) return;
        drive(25, 0, 0, 1.0);
        for (int elapsed = 0; elapsed < 1500 && autonomousActive(); elapsed += 10) {
            servicePositionReset();
            pros::delay(10);
        }
        stopDrive();
    };
    routine();
    while (autonomousActive()) { servicePositionReset(); pros::delay(10); }
}
void opcontrol() {
    stopAll();
    pickupStep = -1;
    intakeEnabled = false;
    intakeReversed = false;
    wristLeveling = false;
    while (!pros::competition::is_disabled() && !pros::competition::is_autonomous()) {
        servicePositionReset();
        if (tapped(pros::E_CONTROLLER_DIGITAL_A)) { intakeEnabled = !intakeEnabled; intakeReversed = false; }
        if (tapped(pros::E_CONTROLLER_DIGITAL_B) && intakeEnabled) intakeReversed = !intakeReversed;
        if (intakeEnabled) velocity(intake, intakeReversed ? -100 : 100); else intake.brake();
        if (tapped(pros::E_CONTROLLER_DIGITAL_Y)) driveMultiplier = driveMultiplier == 0.25 ? 0.75 : 0.25;
        if (tapped(pros::E_CONTROLLER_DIGITAL_R2)) auxiliary.move_relative(120, percentToRpm(auxiliary, 100));
        if (tapped(pros::E_CONTROLLER_DIGITAL_R1) && pickupStep < 0) setClaw(!clawClosed);
        if (tapped(pros::E_CONTROLLER_DIGITAL_RIGHT) && pickupStep < 0) wristLeveling = !wristLeveling;
        if (tapped(pros::E_CONTROLLER_DIGITAL_LEFT) && pickupStep < 0 && !manualJointInput()) {
            wristLeveling = false;
            beginPickupStep(0);
        }
        updatePickup();
        updateJoints();
        drive(curve(pros::E_CONTROLLER_ANALOG_LEFT_Y), curve(pros::E_CONTROLLER_ANALOG_LEFT_X),
              curve(pros::E_CONTROLLER_ANALOG_RIGHT_X), driveMultiplier);
        pros::delay(10);
    }
    stopAll();
}
