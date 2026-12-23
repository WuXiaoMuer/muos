/* Shared entry point for the desktop and the graphical shell aliases. */
#include "gui.h"
#include "fb.h"
#include "wm.h"
#include "win7.h"

void gui_run(void) {
    if (fb_active()) wm_run();
    else win7_run();
}
