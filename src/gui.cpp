// Brain-screen GUI for GLaDOSv4. The robot logic lives in ocean/glados.oc;
// this file keeps the parts Ocean can't do on the V5: pros::screen drawing and
// touch input (touch_status returns a struct by value), the GUI task, and the
// atomics shared between the GUI task and the competition task.
#include "main.h"
#include "gui_bridge.h"
#include <array>
#include <atomic>
#include <cmath>

namespace {
enum class Team { Red, Blue };
std::atomic<Team> selectedTeam{Team::Red};

// Set once by glados_gui_start before the GUI task starts.
constexpr std::size_t kMotorCount = 8;
constexpr std::array<const char*, kMotorCount> kMotorLabels = {
    "FL", "FR", "BL", "BR", "ARM L", "ARM R", "INTAKE", "TOGGLER"
};
std::array<std::int8_t, kMotorCount> motorPorts{};

namespace ui {
constexpr std::uint32_t background = 0x000000, panel = 0x1D2939;
constexpr std::uint32_t white = 0xF4F7FB, muted = 0xA8B7CA, accent = 0x56D6C9;
struct Rect {
    int x, y, w, h;
    bool contains(int px, int py) const { return px >= x && px < x+w && py >= y && py < y+h; }
};
constexpr Rect teamButton{24, 90, 208, 96}, debugButton{248, 90, 208, 96};
constexpr Rect backButton{370, 12, 86, 36};
constexpr Rect motorCard(std::size_t index) {
    const int col = static_cast<int>(index / 4);
    const int row = static_cast<int>(index % 4);
    return {24 + col * 222, 56 + row * 46, 210, 38};
}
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
    label(108, 16, debug ? "/ DEBUG (deg)" : "/ CONTROL", muted);
    if (debug) {
        button(backButton, panel, held == 3);
        label(383, 22, "< Back", white, panel);
        for (std::size_t i = 0; i < kMotorCount; ++i) {
            const Rect card = motorCard(i);
            rounded(card, panel, 8);
            label(card.x + 12, card.y + 11, kMotorLabels[i], muted, panel);
        }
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
    for (std::size_t i = 0; i < kMotorCount; ++i) {
        const Rect card = motorCard(i);
        pros::screen::set_pen(panel);
        pros::screen::fill_rect(card.x + 96, card.y + 6, card.x + card.w - 10, card.y + card.h - 6);
        // Read through the C API: Ocean owns the motor configuration, and the
        // GUI task must not call into Ocean.
        const double value = pros::c::motor_get_position(motorPorts[i]);
        if (std::isfinite(value)) text(pros::E_TEXT_MEDIUM, card.x + 98, card.y + 11, white, panel, "%.1f", value);
        else text(pros::E_TEXT_MEDIUM, card.x + 98, card.y + 11, white, panel, "--");
    }
}
int hit(bool debug, int x, int y) {
    if (debug) return backButton.contains(x,y) ? 3 : 0;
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
            }
            held = 0;
            ui::draw(debug, held);
        }
        wasDown = down;
        if (debug && refresh++ % 5 == 0) ui::readings();
        pros::delay(20);
    }
}
} // namespace

extern "C" {
void glados_gui_start(std::int8_t front_left_port, std::int8_t front_right_port,
                      std::int8_t back_left_port, std::int8_t back_right_port,
                      std::int8_t arm_l_port, std::int8_t arm_r_port,
                      std::int8_t intake_port, std::int8_t toggler_port) {
    motorPorts = {
        front_left_port, front_right_port, back_left_port, back_right_port,
        arm_l_port, arm_r_port, intake_port, toggler_port
    };
    static pros::Task gui(screenTask, "Brain interface");
}
std::int32_t glados_selected_team(void) { return selectedTeam.load() == Team::Red ? 0 : 1; }
}
