/* MuOS text desktop. The 80x25 grid is shared by VGA and the VBE console.
 * Compose in cells, then send only changes to the display. Keep all chrome
 * printable ASCII so the two font renderers show the same controls. */
#include "win7.h"
#include "vga.h"
#include "keyboard.h"
#include "pit.h"
#include "rtc.h"
#include "fb.h"
#include "net.h"
#include "usb.h"
#include "audio.h"
#include "ata.h"
#include "mm.h"
#include "proc.h"
#include "apic.h"
#include "fs.h"
#include "editor.h"
#include "mouse.h"
#include "string.h"
#include "logo.h"

enum {
    COMMANDS, SYSTEM, TASKS, HELP, ABOUT, CALC, FILES, DISPLAY,
    WIN_COUNT, NOTES = WIN_COUNT, EXIT_DESK, ACTION_COUNT
};

static const char* const labels[ACTION_COUNT] = {
    "Commands", "System", "Tasks", "Help", "About", "Calculator",
    "Files", "Display", "Notes", "Shell"
};
static const char* const keys[ACTION_COUNT] = {
    "F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8", "F9", "Esc"
};

enum { RAIL = 19, BOTTOM = VGA_HEIGHT - 1, FILE_ROWS = 11 };
typedef struct {
    int x, y, w, h, old_x, old_y, old_w, old_h;
    bool_t open, maximized, minimized;
} Window;

static Window wins[WIN_COUNT];
static int order[WIN_COUNT], active, selection, file_page;
static int drag, drag_x, drag_y, mx, my, left;
static bool_t menu, exiting, high_contrast, seconds = true;
static int calc_acc, calc_cur;
static char calc_op;
static bool_t calc_fresh;
static const char* calc_error;

static uint16_t frame[VGA_HEIGHT][VGA_WIDTH];
static rtc_datetime_t now;
static bool_t has_rtc;
static uint32_t uptime;

#define COLOR(f,b) vga_entry_color(VGA_##f, VGA_##b)
#define INK        COLOR(WHITE,BLACK)
#define BODY       (high_contrast ? INK : COLOR(LIGHT_GREY,BLACK))
#define ACCENT     (high_contrast ? COLOR(YELLOW,BLACK) : COLOR(LIGHT_CYAN,BLACK))
#define BAND       (high_contrast ? COLOR(BLACK,LIGHT_GREY) : COLOR(WHITE,BLUE))
#define SELECT     (high_contrast ? COLOR(YELLOW,BLACK) : COLOR(BLACK,CYAN))

static void fill(int x, int y, int n, uint8_t color, char ch) {
    if (y < 0 || y >= VGA_HEIGHT) return;
    for (int i = 0; i < n && x+i < VGA_WIDTH; ++i)
        if (x+i >= 0) frame[y][x+i] = vga_entry(ch, color);
}

static void text(int x, int y, int limit, const char* s, uint8_t color) {
    if (y < 0 || y >= VGA_HEIGHT || !s) return;
    for (int i = 0; i < limit && s[i] && x+i < VGA_WIDTH; ++i) {
        unsigned char c = s[i];
        if (x+i >= 0) frame[y][x+i] = vga_entry(c >= 32 && c <= 126 ? c : '?', color);
    }
}

static void pair(char* s, unsigned v) {
    s[0] = '0' + v / 10 % 10;
    s[1] = '0' + v % 10;
}

static void elapsed(char* s) {
    int p = u32_to_dec(s, uptime / 3600);
    s[p++] = ':';
    pair(s + p, uptime / 60 % 60);
    s[p+2] = ':';
    pair(s + p + 3, uptime % 60);
    s[p+5] = 0;
}

static void sample_clock(void) {
    has_rtc = rtc_read_datetime(&now);
    uptime = pit_get_ticks() / 100;
}

static void draw_clock(void) {
    char s[24] = "0000-00-00   00:00:00";
    if (has_rtc) {
        pair(s, now.year / 100);
        pair(s + 2, now.year);
        pair(s + 5, now.month);
        pair(s + 8, now.day);
        pair(s + 13, now.hour);
        pair(s + 16, now.minute);
        pair(s + 19, now.second);
        if (!seconds) s[18] = 0;
    } else {
        strcpy(s, "Uptime  ");
        elapsed(s + 8);
    }
    text(VGA_WIDTH - 2 - (int)strlen(s), 0, 23, s, BAND);
}

static int rail_row(int i) { return 3 + i * 2; }

static void desktop(void) {
    for (int y = 0; y < VGA_HEIGHT; ++y) {
        fill(0, y, VGA_WIDTH, BODY, ' ');
        fill(0, y, RAIL, BAND, ' ');
    }
    fill(0, 0, VGA_WIDTH, BAND, ' ');
    text(2, 0, RAIL - 2, "MuOS " MUOS_VERSION, BAND);
    text(RAIL + 3, 0, 32, "Text desktop", BAND);
    draw_clock();

    text(2, 1, 16, menu ? "Choose  /  Enter" : "Shortcuts", BAND);
    for (int i = 0; i < ACTION_COUNT; ++i) {
        int y = rail_row(i);
        bool_t on = i == (menu ? selection : active);
        uint8_t c = on ? SELECT : BAND;
        if (menu && on) c = high_contrast ? COLOR(WHITE,BLUE) : COLOR(BLACK,LIGHT_GREY);
        fill(0, y, RAIL, c, ' ');
        text(2, y, 3, keys[i], c);
        text(6, y, 11, labels[i], c);
        if (on) text(17, y, 1, ">", c);
        else if (i < WIN_COUNT && (wins[i].open || wins[i].minimized))
            text(17, y, 1, wins[i].minimized ? "_" : "+", c);
    }

    fill(0, BOTTOM, VGA_WIDTH, BAND, ' ');
    fill(0, BOTTOM, RAIL, SELECT, ' ');
    text(2, BOTTOM, 16, menu ? "Space  Cancel" : "Space  Menu", SELECT);
    const char* hint = "Tab  Switch    W  Hide    S  Restore    Del  Close";
    if (menu) hint = "Up / Down  Select     Enter  Open     Esc  Cancel";
    else if (active < 0) hint = "F2  System     F8  Display & drivers     Esc  Shell";
    else if (active == DISPLAY) hint = "C  Contrast     T  Seconds     Tab  Switch     Esc  Shell";
    else if (active == FILES) hint = "PgUp / PgDn  Browse     F9  Notes     Esc  Shell";
    text(RAIL + 3, BOTTOM, VGA_WIDTH - RAIL - 4, hint, BAND);

    if (active < 0) {
        for (int j = 0; j < LOGO_ROWS; ++j)
            text(34, 8+j, 32, muos_logo[j], ACCENT);
        text(33, 15, 40, "Select a shortcut to open a window.", BODY);
    }
}

static void row(Window* w, int y, const char* label, const char* value) {
    text(w->x+3, w->y+y, 15, label, BODY);
    text(w->x+19, w->y+y, w->w-21, value, INK);
}

static void number(Window* w, int y, const char* label, uint32_t v, const char* unit) {
    char b[24];
    strcpy(b + u32_to_dec(b, v), unit);
    row(w, y, label, b);
}

static void mode(Window* w, int y) {
    if (!fb_active()) {
        row(w, y, "Display", "VGA text  80 x 25");
        return;
    }
    char b[48] = "VBE  ";
    int p = 5;
    p += u32_to_dec(b+p, fb_width());
    b[p++] = 'x';
    p += u32_to_dec(b+p, fb_height());
    b[p++] = ' ';
    b[p++] = ' ';
    p += u32_to_dec(b+p, fb_bpp());
    strcpy(b+p, " bpp");
    row(w, y, "Display", b);
}

static void system_view(Window* w) {
    int x = w->x+3, y = w->y, width = w->w-6;
    uint32_t pages = mm_get_total_pages(), used = mm_get_used_pages();
    char b[32];
    row(w, 2, "System", "MuOS " MUOS_VERSION "  /  i386");
    number(w, 3, "CPUs online", smp_cpus(), "");
    elapsed(b);
    row(w, 4, "Uptime", b);
    number(w, 5, "Processes", proc_count(), "");
    text(x, y+7, width, "Physical memory", ACCENT);
    int n = u32_to_dec(b, used / 256);
    strcpy(b+n, " / ");
    n += 3;
    n += u32_to_dec(b+n, pages / 256);
    strcpy(b+n, " MiB used");
    text(x+16, y+7, width-16, b, INK);
    int cols = pages ? (int)(used * (uint32_t)width / pages) : 0;
    if (used && !cols) cols = 1;
    fill(x, y+8, width, COLOR(BLACK,LIGHT_GREY), ' ');
    fill(x, y+8, cols, SELECT, '=');
    mode(w, 10);
    row(w, 11, "Network", net_present() ? net_driver_name() : "No active adapter");
    row(w, 12, "Files", fs_persist_active() ? "MuFS on disk" : "In memory");
    row(w, 13, "Clock", has_rtc ? "Hardware RTC" : "RTC unavailable");
    text(x, y+15, width, "F8  Display options and device status", ACCENT);
    text(x, y+16, width, "F4  Keyboard and mouse controls", BODY);
}

static void display_view(Window* w) {
    char b[24];
    mode(w, 2);
    row(w, 3, "Video mode", "Set at boot");
    row(w, 4, "C  Contrast", high_contrast ? "High" : "Standard");
    row(w, 5, "T  Seconds", seconds ? "On" : "Off");
    text(w->x+3, w->y+7, 30, "Device status", ACCENT);
    row(w, 8, "PS/2 keyboard", keyboard_seen() ? "Input received" : "No input yet");
    row(w, 9, "PS/2 mouse", mouse_present() ? "Acknowledged" : "No response");
    row(w, 10, "USB UHCI", !usb_present() ? "Unavailable" :
        usb_devices() ? usb_vendor() : "No devices enumerated");
    row(w, 11, "Network", net_present() ? net_driver_name() : "Unavailable");
    if (net_present()) {
        uint32_t ip = net_get_ip();
        int p = 0;
        for (int i = 0; i < 4; ++i) {
            if (i) b[p++] = '.';
            p += u32_to_dec(b+p, (ip >> (8*i)) & 255);
        }
        row(w, 12, "IPv4", b);
    } else row(w, 12, "IPv4", "-");
    row(w, 13, "AC'97 audio", !audio_present() ? "Unavailable" :
        audio_is_playing() ? "Tone playing" : "Ready");
    row(w, 14, "Primary IDE", ata_present() ? ata_model() : "No disk detected");
    text(w->x+3, w->y+16, w->w-6, "Text preferences reset on reboot.", BODY);
}

static void file_view(Window* w) {
    int n = fs_count();
    int pages = n ? (n + FILE_ROWS - 1) / FILE_ROWS : 1;
    if (file_page >= pages) file_page = pages-1;
    if (file_page < 0) file_page = 0;
    int x = w->x+3, y = w->y;
    text(x, y+2, 35, fs_persist_active() ? "MuFS" : "In-memory files", ACCENT);
    text(x+40, y+2, 10, "Bytes", ACCENT);
    if (!n) text(x, y+4, 46, "No files yet. F9 opens notes.txt.", BODY);
    for (int j = 0; j < FILE_ROWS; ++j) {
        int i = file_page * FILE_ROWS + j;
        if (i >= n) break;
        char b[12];
        u32_to_dec(b, fs_size(i));
        text(x, y+4+j, 38, fs_name(i), INK);
        text(x+40, y+4+j, 10, b, BODY);
    }
    char b[24];
    int p = u32_to_dec(b, file_page+1);
    strcpy(b+p, " / ");
    u32_to_dec(b+p+3, pages);
    row(w, 16, "PgUp / PgDn", b);
}

static int integer(char* out, int value) {
    int n = 0;
    if (value < 0) out[n++] = '-';
    return n + u32_to_dec(out+n, value < 0 ? 0u-(uint32_t)value : (uint32_t)value);
}

static void content(int i) {
    Window* w = &wins[i];
    int x = w->x+3, y = w->y;
    switch (i) {
    case SYSTEM: system_view(w); break;
    case DISPLAY: display_view(w); break;
    case FILES: file_view(w); break;
    case COMMANDS:
        text(x, y+2, 50, "Press Esc to run commands in the shell.", ACCENT);
        row(w, 4, "help", "List commands");
        row(w, 5, "mem", "View physical memory");
        row(w, 6, "time", "Check uptime");
        row(w, 7, "usb", "Inspect the UHCI controller");
        row(w, 9, "ls", "List files");
        row(w, 10, "cat <file>", "Read a file");
        row(w, 11, "edit <file>", "Open a text file");
        row(w, 13, "desktop", "Open the desktop");
        row(w, 14, "pixel", "Open the VBE desktop");
        break;
    case TASKS:
        text(x, y+2, 10, "PID", ACCENT);
        text(x+12, y+2, 25, "Process", ACCENT);
        text(x+39, y+2, 10, "State", ACCENT);
        for (int j = 0; j < PROC_MAX && j+4 < w->h; ++j) {
            proc_t* p = proc_get_index(j);
            if (!p) break;
            char b[12];
            u32_to_dec(b, p->pid);
            text(x, y+4+j, 10, b, BODY);
            text(x+12, y+4+j, 25, p->name, INK);
            text(x+39, y+4+j, 10, p->state == PROC_RUNNING ? "Running" :
                p->state == PROC_READY ? "Ready" : p->state == PROC_BLOCKED ?
                "Blocked" : p->state == PROC_ZOMBIE ? "Zombie" : "Free", BODY);
        }
        break;
    case HELP:
        row(w, 2, "F1 to F9", "Open a shortcut");
        row(w, 3, "Space", "Select with arrows and Enter");
        row(w, 4, "Tab", "Switch open windows");
        row(w, 5, "Arrows", "Move the focused window");
        row(w, 6, "Mouse", "Drag a title bar to move");
        row(w, 8, "W / S", "Minimize / restore");
        row(w, 9, "M", "Maximize or restore size");
        row(w, 10, "Del", "Close window");
        row(w, 11, "Esc", "Dismiss menu or exit desktop");
        row(w, 13, "F8 then C", "Toggle high contrast");
        row(w, 14, "F8 then T", "Toggle clock seconds");
        row(w, 15, "F9", "Edit notes.txt, Ctrl+S saves");
        break;
    case ABOUT:
        for (int j = 0; j < LOGO_ROWS; ++j)
            text(x+9, y+3+j, 32, muos_logo[j], ACCENT);
        row(w, 10, "Release", "MuOS " MUOS_VERSION);
        row(w, 11, "Architecture", "x86 32-bit");
        row(w, 12, "Built", __DATE__);
        row(w, 13, "License", "GNU GPL v3");
        break;
    case CALC: {
        char b[32];
        int p = 0;
        if (calc_op) {
            p = integer(b, calc_acc);
            b[p++] = ' '; b[p++] = calc_op; b[p++] = ' ';
        }
        integer(b+p, calc_cur);
        text(x, y+3, 32, "Integer calculator", ACCENT);
        fill(x, y+5, w->w-6, BAND, ' ');
        text(x+2, y+5, w->w-10, calc_error ? calc_error : b, BAND);
        row(w, 8, "0 to 9", "Enter a number");
        row(w, 9, "+ - * /", "Choose an operation");
        row(w, 10, "= or Enter", "Calculate");
        row(w, 11, "C", "Clear");
        break;
    }
    }
}

static void redraw(void) {
    desktop();
    for (int z = 0; z < WIN_COUNT; ++z) {
        int i = order[z];
        Window* w = &wins[i];
        if (!w->open) continue;
        int x = w->x, y = w->y;
        uint8_t c = i == active ? SELECT : COLOR(BLACK,LIGHT_GREY);
        fill(x, y, w->w, c, ' ');
        text(x+2, y, w->w-14, i == DISPLAY ? "Display and drivers" :
            i == SYSTEM ? "System overview" : labels[i], c);
        text(x+w->w-10, y, 9, w->maximized ? "[_][=][x]" : "[_][+][x]", c);
        for (int j = 1; j < w->h; ++j) {
            fill(x, y+j, w->w, BODY, ' ');
            fill(x, y+j, 1, c, ' ');
            fill(x+w->w-1, y+j, 1, c, ' ');
        }
        fill(x, y+w->h, w->w, c, ' ');
        content(i);
    }

    if (mouse_present() && mx >= 0 && mx < VGA_WIDTH && my >= 0 && my < VGA_HEIGHT)
        frame[my][mx] ^= 0x7700;
    for (int y = 0; y < VGA_HEIGHT; ++y)
        for (int x = 0; x < VGA_WIDTH; ++x)
            if (vga_get_cell(y,x) != frame[y][x]) vga_put_cell(y,x,frame[y][x]);
}

static void calc_reset(void) {
    calc_acc = calc_cur = 0;
    calc_fresh = true;
    calc_error = NULL;
    calc_op = 0;
}

static bool_t calc_key(int c) {
    if (c == 'c' || c == 'C') { calc_reset(); return true; }
    if (c >= '0' && c <= '9') {
        if (calc_error) calc_reset();
        if (calc_fresh) calc_cur = 0;
        calc_fresh = false;
        int digit = c-'0';
        if (calc_cur > (2147483647-digit)/10) calc_error = "Integer overflow";
        else calc_cur = calc_cur*10 + digit;
        return true;
    }
    bool_t equal = c == '=' || c == KEY_ENTER || c == '\r';
    if (!equal && c != '+' && c != '-' && c != '*' && c != '/') return false;
    if (calc_error) return true;
    if (calc_op && calc_fresh && !equal) { calc_op = c; return true; }
    int64_t result = calc_cur;
    switch (calc_op) {
    case '+': result = (int64_t)calc_acc + calc_cur; break;
    case '-': result = (int64_t)calc_acc - calc_cur; break;
    case '*': result = (int64_t)calc_acc * calc_cur; break;
    case '/':
        if (!calc_cur) { calc_error = "Cannot divide by zero"; return true; }
        /* The right-hand side is always entered as an unsigned magnitude. */
        result = calc_acc / calc_cur;
        break;
    }
    if (result > 2147483647 || result < -2147483647-1) {
        calc_error = "Integer overflow";
        return true;
    }
    calc_acc = (int)result;
    calc_cur = equal ? calc_acc : 0;
    calc_op = equal ? 0 : c;
    calc_fresh = true;
    return true;
}

static void open_action(int i) {
    menu = false;
    drag = -1;
    if (i == EXIT_DESK) { exiting = true; return; }
    if (i == NOTES) {
        editor_run("notes.txt");
        vga_hide_cursor();
        sample_clock();
        return;
    }
    active = i;
    wins[i].open = true;
    wins[i].minimized = false;
    for (int j = 0; j < WIN_COUNT; ++j) {
        if (order[j] != i) continue;
        for (; j+1 < WIN_COUNT; ++j) order[j] = order[j+1];
        order[j] = i;
        break;
    }
}

static void hide(bool_t minimize) {
    if (active < 0) return;
    drag = -1;
    wins[active].open = false;
    wins[active].minimized = minimize;
    active = -1;
    for (int i = WIN_COUNT-1; i >= 0; --i)
        if (wins[order[i]].open) { active = order[i]; break; }
}

static void move(Window* w, int x, int y) {
    if (w->maximized) return;
    if (x < RAIL) x = RAIL;
    if (y < 1) y = 1;
    if (x+w->w > VGA_WIDTH) x = VGA_WIDTH-w->w;
    if (y+w->h >= BOTTOM) y = BOTTOM-1-w->h;
    w->x = x;
    w->y = y;
}

static void maximize(Window* w) {
    if (w->maximized) {
        w->x = w->old_x; w->y = w->old_y;
        w->w = w->old_w; w->h = w->old_h;
    } else {
        w->old_x = w->x; w->old_y = w->y;
        w->old_w = w->w; w->old_h = w->h;
        w->x = RAIL; w->y = 1;
        w->w = VGA_WIDTH-RAIL; w->h = BOTTOM-2;
    }
    w->maximized = !w->maximized;
}

static void toggle_menu(void) {
    selection = active >= 0 ? active : SYSTEM;
    menu = !menu;
    drag = -1;
}

static void click(void) {
    if (mx < RAIL) {
        if (my == BOTTOM) { toggle_menu(); return; }
        for (int i = 0; i < ACTION_COUNT; ++i)
            if (my == rail_row(i)) { open_action(i); return; }
    }
    if (menu) { menu = false; return; }
    for (int j = WIN_COUNT-1; j >= 0; --j) {
        int i = order[j];
        Window* w = &wins[i];
        int x = mx-w->x, y = my-w->y;
        if (!w->open || x < 0 || x >= w->w || y < 0 || y > w->h) continue;
        open_action(i);
        if (!y) {
            int k = x-(w->w-10);
            if (k >= 0 && k < 9) {
                if (k < 3) hide(true);
                else if (k < 6) maximize(w);
                else hide(false);
            } else if (!w->maximized) {
                drag = i; drag_x = x; drag_y = y;
            }
        } else if (i == DISPLAY && x >= 3 && x < w->w-2) {
            if (y == 4) high_contrast = !high_contrast;
            if (y == 5) seconds = !seconds;
        }
        return;
    }
}

static void key(int c) {
    if (c >= KEY_F1 && c <= KEY_F9) { open_action(c-KEY_F1); return; }
    if (c == ' ') { toggle_menu(); return; }
    if (menu) {
        if (c == KEY_ESC) menu = false;
        if (c == KEY_UP) selection = (selection+ACTION_COUNT-1)%ACTION_COUNT;
        if (c == KEY_DOWN || c == KEY_TAB) selection = (selection+1)%ACTION_COUNT;
        if (c == KEY_ENTER || c == '\r') open_action(selection);
        return;
    }
    if (active == CALC && calc_key(c)) return;
    if (c == KEY_ESC) { exiting = true; return; }
    if (c == KEY_TAB) {
        for (int j = 1; j <= WIN_COUNT; ++j) {
            int i = (active+j)%WIN_COUNT;
            if (wins[i].open) { open_action(i); break; }
        }
        return;
    }
    if (c == 's' || c == 'S') {
        for (int j = WIN_COUNT-1; j >= 0; --j)
            if (wins[order[j]].minimized) { open_action(order[j]); break; }
        return;
    }
    if (active < 0) return;
    Window* w = &wins[active];
    switch (c) {
    case 'w': case 'W': hide(true); break;
    case 'm': case 'M': maximize(w); break;
    case KEY_DELETE: hide(false); break;
    case KEY_LEFT: move(w,w->x-1,w->y); break;
    case KEY_RIGHT: move(w,w->x+1,w->y); break;
    case KEY_UP: move(w,w->x,w->y-1); break;
    case KEY_DOWN: move(w,w->x,w->y+1); break;
    case KEY_PAGEUP: if (active == FILES) --file_page; break;
    case KEY_PAGEDOWN: if (active == FILES) ++file_page; break;
    case 'c': case 'C': if (active == DISPLAY) high_contrast = !high_contrast; break;
    case 't': case 'T': if (active == DISPLAY) seconds = !seconds; break;
    }
}

void win7_run(void) {
    keyboard_flush();
    vga_clear();
    vga_hide_cursor();
    memset(wins, 0, sizeof(wins));
    for (int i = 0; i < WIN_COUNT; ++i) {
        order[i] = i;
        wins[i].x = RAIL+2;
        wins[i].y = 2;
        wins[i].w = VGA_WIDTH-RAIL-4;
        wins[i].h = 20;
    }
    active = drag = -1;
    menu = false;
    exiting = false;
    file_page = 0;
    calc_reset();
    open_action(SYSTEM);
    mouse_state_t m = mouse_get_state();
    mx = m.x; my = m.y; left = m.btn_left;
    uint32_t last = pit_get_ticks();
    sample_clock();
    redraw();

    while (!exiting) {
        bool_t changed = false;
        m = mouse_get_state();
        if (m.x != mx || m.y != my || m.btn_left != left) {
            mx = m.x; my = m.y;
            if (m.btn_left && !left) click();
            else if (!m.btn_left) drag = -1;
            else if (drag >= 0) move(&wins[drag], mx-drag_x, my-drag_y);
            left = m.btn_left;
            changed = true;
        }
        uint32_t ticks = pit_get_ticks();
        if (ticks-last >= 100) {
            last = ticks;
            sample_clock();
            changed = true;
        }
        if (!exiting && keyboard_haschar()) {
            key((unsigned char)keyboard_getchar());
            changed = true;
        }
        if (exiting) break;
        if (changed) redraw();
        if (!keyboard_haschar()) __asm__ volatile ("sti; hlt" ::: "memory");
    }
    vga_show_cursor();
    vga_clear();
}
