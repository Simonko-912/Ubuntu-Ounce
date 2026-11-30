/* SPDX-License-Identifier: MIT
 *
 * The console's screen terminal: the localterm hooks (hooks.h). VT 1
 * itself is localterm.c (both platforms); the screen and the controller are
 * display_nx.c's. The console's main loop calls localterm_frame once a
 * frame; klog's screen copy (kplat_nx.c) is localterm_log.
 */
#include <switch.h>

#include "kernel.h"
#include "hooks.h"
#include "localterm.h"

void display_nx_frame(PadState *pad);   /* display_nx.c */

void localterm_boot(void)
{
    lterm_attach();
    lterm_log("The controller: Y types (the keyboard), A Enter, B Backspace, X Tab, - Esc, the D-pad arrows,");
    lterm_log("  L / R Ctrl / Alt for the next key, the left stick scrolls back, tap the screen to type,");
    lterm_log("  + the menu (quit and save there). A USB keyboard and mouse work too; HOME pauses everything.");
}

void localterm_frame(void *pad) { display_nx_frame(pad); }

void localterm_output(const char *buf, size_t len) { lterm_output(buf, len); }

/* klog's lines on the screen (kplat_nx.c), in VT 1's log color. */
void localterm_log(const char *line) { lterm_log(line); }
