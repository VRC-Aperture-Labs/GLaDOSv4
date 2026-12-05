// C++ fallback for ocean/main.oc and ocean/auton.oc.
#include "main.h"
#include "gui_bridge.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace {
constexpr std::int8_t frontLeftPort = 3;
constexpr std::int8_t frontRightPort = -13;
constexpr std::int8_t middleLeftPort = 2;
constexpr std::int8_t middleRightPort = -12;
constexpr std::int8_t backLeftPort = 1;
constexpr std::int8_t backRightPort = -11;
constexpr std::int8_t intakePort = 5;
constexpr std::int8_t armLeftPort = 14;
constexpr std::int8_t armRightPort = 4;
constexpr std::int8_t togglerPort = -15;

struct DrivePair {
    pros::Motor left;
    pros::Motor right;
};

const DrivePair drivetrain[] = {
    {{frontLeftPort}, {frontRightPort}},
    {{middleLeftPort}, {middleRightPort}},
    {{backLeftPort}, {backRightPort}},
};
const pros::Motor intake{intakePort};
const pros::Motor armLeft{armLeftPort};
const pros::Motor armRight{armRightPort};
const pros::Motor toggler{togglerPort};
pros::Controller controller{pros::E_CONTROLLER_MASTER};

enum class IntakeDirection { Stopped, In, Out };
IntakeDirection intakeDirection = IntakeDirection::Stopped;
constexpr double intakeSpeed = 100.0;
constexpr double armVelocity = 100.0;
constexpr double driveMultiplier = 1.0;

std::int32_t percentToRpm(const pros::Motor& motor, double percent) {
    double maxRpm;
    switch (motor.get_gearing()) {
        case pros::MotorGears::red: maxRpm = 100.0; break;
        case pros::MotorGears::green: maxRpm = 200.0; break;
        case pros::MotorGears::blue: maxRpm = 600.0; break;
        default: return 0;
    }
    return std::lround(std::clamp(percent, -100.0, 100.0) * maxRpm / 100.0);
}

void velocity(const pros::Motor& motor, double percent) {
    motor.move_velocity(percentToRpm(motor, percent));
}

void stopDrive() {
    for (const auto& pair : drivetrain) {
        pair.left.brake();
        pair.right.brake();
    }
}

void stopAll() {
    stopDrive();
    armLeft.brake();
    armRight.brake();
    intake.brake();
    toggler.brake();
    intakeDirection = IntakeDirection::Stopped;
}

void drive(double forward, double turn, double multiplier) {
    const double left = (forward + turn) * multiplier;
    const double right = (forward - turn) * multiplier;
    for (const auto& pair : drivetrain) {
        velocity(pair.left, left);
        velocity(pair.right, right);
    }
}

double curve(pros::controller_analog_e_t axis) {
    const auto position = controller.get_analog(axis);
    if (position == PROS_ERR) {
        return 0.0;
    }
    const double percent = position * 100.0 / 127.0;
    if (std::abs(percent) < 2.5) {
        return 0.0;
    }
    return std::copysign(std::pow(10.0, std::abs(percent) / 50.0), percent);
}

bool tapped(pros::controller_digital_e_t button) {
    return controller.get_digital_new_press(button) == 1;
}

void intakeOff() {
    intakeDirection = IntakeDirection::Stopped;
    velocity(intake, 0.0);
}

void controlIntake(IntakeDirection requested) {
    if (intakeDirection == requested) {
        intakeOff();
        return;
    }
    intakeDirection = requested;
    velocity(intake, requested == IntakeDirection::In ? intakeSpeed : -intakeSpeed);
}

void controlArm() {
    const bool up = controller.get_digital(pros::E_CONTROLLER_DIGITAL_R1) == 1;
    const bool down = controller.get_digital(pros::E_CONTROLLER_DIGITAL_R2) == 1;
    if (up == down) {
        armLeft.brake();
        armRight.brake();
        return;
    }
    const double speed = up ? armVelocity : -armVelocity;
    velocity(armLeft, speed);
    velocity(armRight, speed);
}

void waitWhileDisabled() {
    while (pros::competition::is_disabled()) {
        pros::delay(10);
    }
}

void configure(const pros::Motor& motor, pros::MotorGears gear, pros::MotorBrake brake) {
    motor.set_gearing(gear);
    motor.set_encoder_units(pros::MotorUnits::degrees);
    motor.set_brake_mode(brake);
}

void autonomousRoutine() {
    constexpr double baseSpeed = 0.5;

    stopAll();

    // Drive toward the wall to pick up the cup and pin.
    controlIntake(IntakeDirection::In);
    drive(100, 0, baseSpeed);
    pros::delay(500);
    stopDrive();
    pros::delay(250);
    intakeOff();

    // Back away from the wall and raise the arm.
    drive(-100, 0, baseSpeed);
    pros::delay(250);
    stopDrive();
    velocity(armLeft, armVelocity);
    velocity(armRight, armVelocity);
    pros::delay(250);
    velocity(armLeft, 0);
    velocity(armRight, 0);

    // Turn around and pause.
    drive(0, 100, baseSpeed);
    pros::delay(750);
    stopDrive();
    pros::delay(5000);

    // Raise the arm, drive forward, and deposit the pin.
    velocity(armLeft, armVelocity);
    velocity(armRight, armVelocity);
    pros::delay(250);
    velocity(armLeft, 0);
    velocity(armRight, 0);
    drive(100, 0, baseSpeed);
    pros::delay(250);
    velocity(armLeft, -armVelocity);
    velocity(armRight, -armVelocity);
    pros::delay(500);
    velocity(armLeft, 0);
    velocity(armRight, 0);

    stopAll();
}
} // namespace

void initialize() {
    const auto& [frontDrive, middleDrive, backDrive] = drivetrain;
    configure(frontDrive.left, pros::MotorGears::green, pros::MotorBrake::brake);
    configure(frontDrive.right, pros::MotorGears::green, pros::MotorBrake::brake);
    configure(backDrive.left, pros::MotorGears::green, pros::MotorBrake::brake);
    configure(backDrive.right, pros::MotorGears::green, pros::MotorBrake::brake);
    configure(armLeft, pros::MotorGears::red, pros::MotorBrake::hold);
    configure(armRight, pros::MotorGears::red, pros::MotorBrake::hold);
    configure(intake, pros::MotorGears::green, pros::MotorBrake::coast);
    configure(toggler, pros::MotorGears::green, pros::MotorBrake::coast);
    stopAll();
    glados_gui_start(frontLeftPort, frontRightPort, backLeftPort, backRightPort,
                     armLeftPort, armRightPort, intakePort, togglerPort);
}

void disabled() {
    stopAll();
    waitWhileDisabled();
}

void competition_initialize() {
    waitWhileDisabled();
}

void autonomous() {
    autonomousRoutine();
    while (!pros::competition::is_disabled() && pros::competition::is_autonomous()) {
        pros::delay(10);
    }
}

void opcontrol() {
    stopAll();
    while (!pros::competition::is_disabled() && !pros::competition::is_autonomous()) {
        if (tapped(pros::E_CONTROLLER_DIGITAL_R1)) {
            controlIntake(IntakeDirection::In);
        }
        if (tapped(pros::E_CONTROLLER_DIGITAL_R2)) {
            controlIntake(IntakeDirection::Out);
        }
        controlArm();
        if (tapped(pros::E_CONTROLLER_DIGITAL_A)) {
            toggler.move_relative(180, 200);
        }
        const double forward = curve(pros::E_CONTROLLER_ANALOG_LEFT_Y);
        const double turn = curve(pros::E_CONTROLLER_ANALOG_RIGHT_X);
        drive(forward, turn, driveMultiplier);
        pros::delay(10);
    }
    stopAll();
}
