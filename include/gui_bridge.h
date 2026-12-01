/**
 * C bridge between the Ocean robot logic (ocean/glados.oc) and the C++
 * brain-screen GUI (src/gui.cpp).
 *
 * The GUI runs in its own PROS task and must never call into Ocean: the Ocean
 * runtime keeps per-thread state in plain globals on the V5, so Ocean code may
 * only run in one task at a time (the competition task). Communication is
 * therefore one-way: Ocean calls these functions, and the GUI reads motors
 * directly through the PROS C API.
 */
#ifndef GLADOS_GUI_BRIDGE_H_
#define GLADOS_GUI_BRIDGE_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Start the GUI task once. Ports are signed smart ports for the debug page. */
void glados_gui_start(int8_t front_left_port, int8_t front_right_port,
                      int8_t back_left_port, int8_t back_right_port,
                      int8_t arm_l_port, int8_t arm_r_port,
                      int8_t intake_port, int8_t toggler_port);

/** The team chosen on the screen: 0 = Red, 1 = Blue. */
int32_t glados_selected_team(void);

#ifdef __cplusplus
}
#endif

#endif  // GLADOS_GUI_BRIDGE_H_
