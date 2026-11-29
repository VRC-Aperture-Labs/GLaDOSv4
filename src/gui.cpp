// Brain-screen GUI for GLaDOSv4. The robot logic lives in ocean/glados.oc;
// this file keeps the parts Ocean can't do on the V5: pros::screen drawing and
// touch input (touch_status returns a struct by value), the GUI task, and the
// atomics shared between the GUI task and the competition task.
#include "main.h"
#include "gui_bridge.h"
#include <atomic>
#include <cmath>

namespace {
enum class Team { Red, Blue };
std::atomic<Team> selectedTeam{Team::Red};

// Reset requests are handled by the competition task (in Ocean), never
// concurrently with its joint commands.
std::atomic<bool> resetRequested{false};
std::atomic<int> resetResult{0}; // 0 = idle, 1 = success, -1 = device error

// Set once by glados_gui_start before the GUI task starts.
std::int8_t armPort = 0, wristPort = 0;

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
        // Read through the C API: Ocean owns the motor configuration, and the
        // GUI task must not call into Ocean.
        const double value = pros::c::motor_get_position(i == 0 ? armPort : wristPort);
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
} // namespace

extern "C" {
void glados_gui_start(std::int8_t arm_port, std::int8_t wrist_port) {
    armPort = arm_port;
    wristPort = wrist_port;
    static pros::Task gui(screenTask, "Brain interface");
}
std::int32_t glados_selected_team(void) { return selectedTeam.load() == Team::Red ? 0 : 1; }
bool glados_take_reset_request(void) { return resetRequested.exchange(false); }
void glados_set_reset_result(std::int32_t result) { resetResult.store(result); }
}
