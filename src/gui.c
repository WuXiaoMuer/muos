/* gui.c - lightweight framebuffer desktop.
 *
 * This path is intentionally small, but it still presents a considered desktop
 * with consistent spacing, depth and restrained copy before handing off to the
 * full window manager.
 */
#include "gui.h"
#include "fb.h"
#include "mouse.h"
#include "keyboard.h"
#include "vga.h"
#include "string.h"

#define CUR_W 10
#define CUR_H 14

static uint16_t saved_text[VGA_WIDTH * VGA_HEIGHT];
static uint32_t cur_bg[CUR_W * CUR_H];
static int cur_x = -1, cur_y = -1;

/* Simple arrow cursor mask (1 = white pixel). */
static const char cursor_mask[CUR_H][CUR_W + 1] = {
    "1         ",
    "11        ",
    "111       ",
    "1111      ",
    "11111     ",
    "111111    ",
    "1111111   ",
    "11111111  ",
    "111111111 ",
    "1111111111",
    "1111111   ",
    "111111    ",
    "1111      ",
    "11        "
};

static uint32_t rgb(uint8_t r, uint8_t g, uint8_t b) {
    return ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
}

static void draw_desktop(uint32_t w, uint32_t h) {
    /* Deep blue gradient with a low-contrast horizon and a cool upper wash. */
    for (uint32_t y = 0; y < h; y += 3) {
        uint32_t t = y * 255 / (h ? h : 1);
        uint32_t c = rgb(15 + t / 8, 25 + t / 4, 62 + t / 2);
        fb_fill_rect(0, (int)y, (int)w, 3, c);
    }
    uint32_t horizon = h * 64 / 100;
    fb_fill_rect(0, (int)horizon, (int)w, 1, rgb(76, 106, 150));
    fb_fill_rect(0, (int)horizon + 1, (int)w, 1, rgb(25, 44, 74));
    fb_fill_rect(0, 24, (int)w, 1, rgb(78, 124, 184));
}

static void draw_window(int x, int y, int w, int h, const char* title,
                        uint32_t accent) {
    fb_fill_rect(x + 8, y + 8, w, h, rgb(8, 10, 18));          /* outer shadow */
    fb_fill_rect(x + 4, y + 4, w, h, rgb(14, 17, 28));         /* soft shadow */
    fb_fill_rect(x, y, w, h, rgb(225, 232, 242));              /* body */
    fb_fill_rect(x, y, w, 22, accent);                         /* title bar */
    fb_fill_rect(x, y, w, 1, rgb(165, 211, 250));              /* top edge */
    fb_fill_rect(x, y + 22, w, 1, rgb(186, 198, 214));         /* divider */
    fb_fill_rect(x, y + h - 1, w, 1, rgb(61, 78, 104));        /* bottom edge */
    fb_text(x + 10, y + 7, title, rgb(255, 255, 255), accent);
}

static void draw_scene(uint32_t w, uint32_t h) {
    draw_desktop(w, h);

    /* Top status strip. */
    fb_fill_rect(0, 0, (int)w, 24, rgb(16, 23, 38));
    fb_text(12, 8, "MuOS", rgb(243, 248, 255), rgb(16, 23, 38));
    fb_text(60, 8, "Workspace", rgb(161, 188, 218), rgb(16, 23, 38));
    fb_text((int)w - 144, 8, "ESC  Return", rgb(141, 168, 198), rgb(16, 23, 38));

    draw_window(48, 60, 430, 250, "Workspace", rgb(30, 90, 170));
    fb_text(60, 96, "MuOS desktop session", rgb(36, 52, 72), rgb(225, 232, 242));
    fb_text(60, 120, "Display: VBE framebuffer", rgb(36, 52, 72), rgb(225, 232, 242));
    fb_text(60, 144, "Pointer: PS/2 mouse", rgb(36, 52, 72), rgb(225, 232, 242));
    fb_text(60, 176, "ESC returns to the shell.", rgb(60, 60, 60),
            rgb(225, 232, 242));

    draw_window(520, 96, 240, 180, "System", rgb(150, 70, 30));
    fb_text(534, 128, "Display mode", rgb(60, 60, 60), rgb(225, 232, 242));
    fb_text(534, 144, "VBE framebuffer", rgb(20, 70, 20), rgb(225, 232, 242));
    fb_text(534, 168, "Pointer", rgb(60, 60, 60), rgb(225, 232, 242));
    fb_text(534, 184, "PS/2 mouse", rgb(60, 60, 60), rgb(225, 232, 242));
    fb_text(534, 208, "Session active", rgb(36, 104, 75), rgb(225, 232, 242));

    /* Taskbar. */
    fb_fill_rect(0, (int)h - 34, (int)w, 34, rgb(14, 19, 28));
    fb_fill_rect(0, (int)h - 34, (int)w, 1, rgb(91, 137, 190));
    fb_fill_rect(10, (int)h - 28, 68, 22, rgb(36, 86, 156));
    fb_fill_rect(10, (int)h - 28, 68, 1, rgb(105, 171, 237));
    fb_text(22, (int)h - 21, "MuOS", rgb(255, 255, 255), rgb(36, 86, 156));
    fb_text(94, (int)h - 21, "Workspace", rgb(160, 185, 215),
            rgb(14, 19, 28));
}

static void cursor_restore(void) {
    if (cur_x < 0) return;
    for (int j = 0; j < CUR_H; j++)
        for (int i = 0; i < CUR_W; i++)
            fb_pixel(cur_x + i, cur_y + j, cur_bg[j * CUR_W + i]);
}

static void cursor_draw(int x, int y) {
    cur_x = x;
    cur_y = y;
    for (int j = 0; j < CUR_H; j++) {
        for (int i = 0; i < CUR_W; i++) {
            cur_bg[j * CUR_W + i] = fb_get_pixel(x + i, y + j);
            if (cursor_mask[j][i] == '1')
                fb_pixel(x + i, y + j, rgb(255, 255, 255));
        }
    }
    /* Outline the arrow in dark grey for contrast. */
    for (int j = 0; j < CUR_H; j++)
        for (int i = 0; i < CUR_W; i++)
            if (cursor_mask[j][i] == '1' &&
                (i == 0 || i == CUR_W - 1 ||
                 (i + 1 < CUR_W && cursor_mask[j][i + 1] == ' ')))
                fb_pixel(x + i, y + j, rgb(20, 20, 20));
}

void gui_run(void) {
    if (!fb_active()) {
        vga_print("pixel UI needs VBE: run run_iso.bat or .\\run.ps1 (ISO boot)\n");
        return;
    }
    for (uint16_t r = 0; r < VGA_HEIGHT; r++)
        for (uint16_t c = 0; c < VGA_WIDTH; c++)
            saved_text[r * VGA_WIDTH + c] = vga_get_cell(r, c);

    uint32_t w = fb_width(), h = fb_height();
    draw_scene(w, h);
    cur_x = -1;
    cur_y = -1;

    for (;;) {
        int mx = 0, my = 0;
        mouse_get_pixels(&mx, &my);
        int sx = mx * (int)w / 640;
        int sy = my * (int)h / 400;
        if (sx > (int)w - CUR_W) sx = (int)w - CUR_W;
        if (sy > (int)h - CUR_H) sy = (int)h - CUR_H;
        if (sx != cur_x || sy != cur_y) {
            cursor_restore();
            cursor_draw(sx, sy);
        }
        if (keyboard_haschar()) {
            char k = keyboard_getchar();
            if (k == 27 || k == 'q' || k == 'Q') break;
        }
        __asm__ volatile ("sti; hlt; cli");
    }

    cursor_restore();
    for (uint16_t r = 0; r < VGA_HEIGHT; r++)
        for (uint16_t c = 0; c < VGA_WIDTH; c++)
            vga_put_cell(r, c, saved_text[r * VGA_WIDTH + c]);
    vga_repaint();
}
