/* MuOS desktop and framebuffer compositor. */
#include "wm.h"
#include "fb.h"
#include "mouse.h"
#include "keyboard.h"
#include "pit.h"
#include "vga.h"
#include "mm.h"
#include "rtc.h"
#include "net.h"
#include "usb.h"
#include "audio.h"
#include "ata.h"
#include "fs.h"
#include "apic.h"
#include "serial.h"
#include "string.h"
#include "logo.h"
#include "desktop_art.h"


enum { SYSTEM, DISPLAY, DEVICES, ABOUT, FILES, NOTES, ACTIVITY, SHELL };
enum { TOP = 34, DOCK = 70, BAR = 40, ROW = 39, NOTE_LIMIT = 4096 };
enum { BODY, TITLE, MONO, CLOCK };
static const char* const names[] = {
    "System", "Display", "Devices", "About", "Files", "Notes", "Activity", "Shell"
};
static const uint32_t accents[] = {
    0x72daca, 0x81baff, 0xccadff, 0x7de0f4, 0xf1c477, 0xffaa8d, 0x8bdfad, 0xcedaed
};
#define INK   0xeff6f9u
#define MUTE  0xaac1ceu
#define TEAL  0x72dacau
#define DARK  0x0a1925u
#define PANEL 0x122634u
#define EDGE  0x34505fu
#define SELECT 0x204454u
#define GOLD  0xffc483u

typedef struct {
    int x, y, w, h;
    bool_t visible, minimized;
} Window;
typedef struct {
    const uint16_t* offset;
    const uint8_t* pixels;
    int height;
} Font;

static const Font fonts[] = {
    {body_offsets, body_pixels, 18}, {title_offsets, title_pixels, 20},
    {mono_offsets, mono_pixels, 18}, {digits_offsets, digits_pixels, 48}
};
static Window wins[SHELL];
static int order[SHELL], sw, sh, mx, my, drag, dx, dy, dock_w;
static uint32_t* screen;
static uint32_t* wallpaper;
static int scene, brightness, large, twelve, hide_seconds;
static int selected, first_file, file_index;
static char note[NOTE_LIMIT+1];
static int pos, length, note_line;
static bool_t edited, locked, saving_failed, confirm;
static char timestr[20], datestr[36], clockface[6], suffix[8], elapsed[18];
static char events[9][64];
static int event_count;

static int clamp(int x, int low, int high) {
    return x < low ? low : x > high ? high : x;
}

static bool_t inside(int x, int y, int w, int h) {
    return mx >= x && mx < x+w && my >= y && my < y+h;
}

static uint32_t blend(uint32_t a, uint32_t b, unsigned t) {
    unsigned rb = (a & 0xff00ffu)*(16-t) + (b & 0xff00ffu)*t;
    unsigned g = (a & 0xff00u)*(16-t) + (b & 0xff00u)*t;
    return ((rb >> 4) & 0xff00ffu) | ((g >> 4) & 0xff00u);
}

static void rect(int x, int y, int w, int h, uint32_t color) {
    int x1 = clamp(x+w, 0, sw), y1 = clamp(y+h, 0, sh);
    x = clamp(x, 0, sw);
    for (int v = clamp(y, 0, sh); v < y1; ++v)
        for (int u = x; u < x1; ++u) screen[v*sw+u] = color;
}

static void shade(int x, int y, int w, int h, unsigned opacity) {
    int x1 = clamp(x+w, 0, sw), y1 = clamp(y+h, 0, sh);
    for (int v = clamp(y, 0, sh); v < y1; ++v)
        for (int u = clamp(x, 0, sw); u < x1; ++u)
            screen[v*sw+u] = blend(screen[v*sw+u], DARK, opacity);
}

/* Glyph data is column-major, two 4-bit coverage values per byte.
 * Passing a null destination measures exactly the same advances. */
static int write_text(uint32_t* dst, int x, int y, int maxw, const char* s,
                      int font, uint32_t fg) {
    const Font* f = &fonts[font];
    int start = x;
    for (; *s; ++s) {
        int i = (uint8_t)*s - (font == CLOCK ? '0' : ' ');
        if (i < 0 || i >= (font == CLOCK ? 11 : 95)) i = font == CLOCK ? 0 : '?'-' ';
        int advance = f->offset[i+1]-f->offset[i];
        if (x-start+advance > maxw) break;
        if (dst) {
            for (int u = 0; u < advance; ++u) {
                if (x+u < 0 || x+u >= sw) continue;
                int offset = (f->offset[i]+u)*f->height;
                for (int v = 0; v < f->height; ++v) {
                    if (y+v < 0 || y+v >= sh) continue;
                    int n = offset+v;
                    int t = (f->pixels[n/2] >> ((n&1)*4)) & 15;
                    uint32_t* pixel = dst+(y+v)*sw+x+u;
                    if (t) *pixel = t==15 ? fg : blend(*pixel, fg, t);
                }
            }
        }
        x += advance;
    }
    return x-start;
}

static int width(const char* s, int font) {
    return write_text(NULL, 0, 0, 2048, s, font, 0);
}

static void text(int x, int y, const char* s, int font, uint32_t c) {
    write_text(screen, x, y, sw-x, s, font, c);
}

static void right(int x, int y, const char* s, int font, uint32_t c) {
    text(x-width(s, font), y, s, font, c);
}

static void pair(char* at, unsigned n) {
    at[0] = '0'+n/10%10;
    at[1] = '0'+n%10;
}

static void sample_time(void) {
    static const char* const months[] = {"January","February","March","April","May","June",
        "July","August","September","October","November","December"};
    static const char* const days[] = {"Thursday","Friday","Saturday","Sunday","Monday","Tuesday","Wednesday"};
    uint32_t t = pit_get_ticks()/100;
    int p = u32_to_dec(elapsed, t/3600);
    elapsed[p++] = ':';
    pair(elapsed+p, t/60%60);
    elapsed[p+2] = ':';
    pair(elapsed+p+3, t%60);
    elapsed[p+5] = 0;
    rtc_datetime_t dt;
    if (!rtc_read_datetime(&dt) && !rtc_read_datetime(&dt)) {
        strcpy(timestr, "Up ");
        strcpy(timestr+3, elapsed);
        strcpy(datestr, "System uptime");
        strcpy(clockface, "00:00");
        pair(clockface, t/3600);
        pair(clockface+3, t/60%60);
        suffix[0] = 0;
        return;
    }
    int h = dt.hour;
    if (twelve) { h %= 12; if (!h) h=12; }
    strcpy(clockface, "00:00");
    pair(clockface, h);
    pair(clockface+3, dt.minute);
    strcpy(timestr, clockface);
    p = 5;
    if (!hide_seconds) {
        timestr[p++] = ':';
        pair(timestr+p, dt.second);
        p += 2;
    }
    strcpy(suffix, twelve ? (dt.hour >= 12 ? " PM" : " AM") : "");
    strcpy(timestr+p, suffix);
    strcpy(datestr, days[(rtc_datetime_to_epoch(&dt)/86400)%7]);
    strcpy(datestr+strlen(datestr), ", ");
    strcpy(datestr+strlen(datestr), months[dt.month-1]);
    p = strlen(datestr);
    datestr[p++] = ' ';
    p += u32_to_dec(datestr+p, dt.day);
    strcpy(datestr+p, ", ");
    u32_to_dec(datestr+p+2, dt.year);
}

static void record(const char* action, const char* target) {
    if (event_count == 9) {
        memmove(events, events+1, 8*sizeof(events[0]));
        --event_count;
    }
    char* s = events[event_count++];
    strcpy(s, elapsed);
    strcpy(s+strlen(s), "    ");
    strcpy(s+strlen(s), action);
    strncpy(s+strlen(s), target, 63-strlen(s));
    s[63] = 0;
}

/* Decode only on entry or wallpaper changes. Avoid a full image in BSS. */
static void make_background(void) {
    uint32_t line[400];
    unsigned run = 0, count = 0, index = 0;
    int src_y = -1;
    for (int y = 0; y < sh; ++y) {
        if (y*300/sh != src_y) {
            ++src_y;
            for (int i = 0; i < 400; ++i) {
                if (!count) {
                    count = lake_runs[run++];
                    index = lake_runs[run++];
                }
                --count;
                uint32_t c = lake_colors[index];
                if (scene == 1) c = blend(c, 0x051b43, 9);
                if (scene == 2) c = 0x143348;
                line[i] = c;
            }
        }
        for (int x = 0; x < sw; ++x) wallpaper[y*sw+x] = line[x*400/sw];
    }
}

/* Each row of a 12 by 12 symbol fits in one word. */
static const uint16_t icons[][12] = {
    {0,0x7fe,0x402,0x4f2,0x402,0x4f2,0x402,0x7fe,0x402,0x4c2,0x7fe,0},
    {0,0xfff,0x801,0x801,0x801,0x801,0x801,0xfff,0x060,0x060,0x3fc,0},
    {0x294,0x294,0x7fe,0x402,0xddb,0x5da,0x5da,0xddb,0x402,0x7fe,0x294,0x294},
    {0x0f0,0x30c,0x462,0x861,0x801,0x8e1,0x861,0x861,0x8f1,0x402,0x30c,0x0f0},
    {0,0x780,0x840,0x83f,0x801,0xfff,0xfff,0xfff,0xfff,0x7fe,0,0},
    {0,0x7f8,0x40c,0x406,0x402,0x5f2,0x402,0x5f2,0x402,0x5c2,0x402,0x7fe},
    {0,0,0x040,0x040,0x0a0,0x0a4,0xf14,0x01b,0x010,0,0,0},
    {0,0xfff,0x801,0xa01,0x901,0x881,0x901,0xa79,0x801,0x801,0xfff,0}
};

static void icon(int app, int x, int y) {
    for (int j = 0; j < 12; ++j)
        for (int i = 0; i < 12; ++i)
            if (icons[app][j] & (0x800 >> i)) rect(x+i*2,y+j*2,2,2,accents[app]);
}

static int active(void) {
    for (int i = SHELL-1; i >= 0; --i)
        if (wins[order[i]].visible) return order[i];
    return -1;
}

static int dock_x(int app) { return (sw-8*dock_w)/2+app*dock_w; }

static void desktop(void) {
    memcpy(screen, wallpaper, sw*sh*4);
    shade(0, 0, sw, TOP, 13);
    for (int i = 0; i < 16; ++i) {
        rect(16+i/3,21-i,4,2,TEAL);
        rect(35-i/3,21-i,4,2,TEAL);
        if (i <= 10) {
            rect(21+i/2,6+i,3,2,TEAL);
            rect(30-i/2,6+i,3,2,TEAL);
        }
    }
    text(46, 7, "MuOS", TITLE, INK);
    text(108, 8, MUOS_VERSION, BODY, MUTE);
    const char* network = net_present() ? net_driver_name() : "Offline";
    rect(sw-263, 14, 6, 6, net_present() ? TEAL : MUTE);
    text(sw-249, 8, network, BODY, MUTE);
    right(sw-129, 8, fs_persist_active() ? "MuFS" : "RAM", BODY, MUTE);
    rect(sw-116, 9, 1, 16, EDGE);
    right(sw-16, 8, timestr, MONO, INK);

    if (active() < 0) {
        int x = sw/20, y = TOP+sh/22;
        text(x+1, y+2, clockface, CLOCK, 0x1b4056);
        text(x, y, clockface, CLOCK, INK);
        text(x+width(clockface,CLOCK)+3, y+27, suffix, TITLE, INK);
        text(x+4, y+54, datestr, TITLE, INK);
    } else {
        if (width(datestr,BODY) <= sw-440) text(155,8,datestr,BODY,MUTE);
        else text(155,8,names[active()],BODY,INK);
    }

    int top = sh-DOCK;
    shade(0, top, sw, DOCK, 14);
    rect(0,top,sw,1,EDGE);
    for (int i = 0; i <= SHELL; ++i) {
        int left = dock_x(i), center = left+dock_w/2;
        bool_t hover = inside(left,top,dock_w,DOCK);
        if (hover || i == active()) rect(left+2,top+3,dock_w-4,DOCK-6,SELECT);
        if (i < SHELL && (wins[i].visible || wins[i].minimized))
            rect(center-13, top, 26, 3, wins[i].visible ? accents[i] : EDGE);
        icon(i, center-12, top+10);
        right(left+dock_w-4, top+4, i==SHELL ? "Esc" :
              (const char*[]){"F1","F2","F3","F4","F5","F6","F7"}[i], BODY, MUTE);
        text(center-width(names[i],BODY)/2, top+41, names[i], BODY, hover ? TEAL : INK);
    }
}

static void number(char* dst, unsigned n, const char* unit) {
    strcpy(dst+u32_to_dec(dst,n),unit);
}

static void mode_text(char* dst) {
    number(dst, fb_width(), " x ");
    number(dst+strlen(dst), fb_height(), "   /   ");
    number(dst+strlen(dst), fb_bpp(), " bit");
}

static void ip_text(char* dst) {
    uint32_t ip = net_get_ip();
    for (int i = 0; i < 4; i++) {
        dst += u32_to_dec(dst, ip&255);
        if (i != 3) *dst++ = '.';
        ip >>= 8;
    }
}

static int row_y(Window* w, int i) { return w->y+BAR+9+ROW*i; }

static void row(Window* w, int i, const char* name, const char* data, uint32_t c) {
    int y = row_y(w,i);
    text(w->x+22,y+10,name,BODY,MUTE);
    int limit = w->w-190;
    int x = w->x+w->w-22-clamp(width(data,BODY),0,limit);
    write_text(screen, x, y+10, limit, data, BODY, c);
    rect(w->x+20,y+ROW-1,w->w-40,1,EDGE);
}

static void footer(Window* w, const char* hint) {
    write_text(screen,w->x+20,w->y+w->h-30,w->w-40,hint,BODY,MUTE);
}

static void system_info(Window* w) {
    char value[64];
    mode_text(value);
    row(w,0,"Screen",value,INK);
    number(value, smp_cpus(), " online");
    row(w,1,"Processors",value,INK);
    number(value, mm_get_free_pages()/256, " of ");
    number(value+strlen(value), mm_get_total_pages()/256, " MiB free");
    row(w,2,"Physical memory",value,TEAL);
    int n = w->w-40, x = w->x+20, y = row_y(w,3)-2;
    rect(x,y,n,3,EDGE);
    uint32_t total = mm_get_total_pages();
    if (total) rect(x,y,mm_get_used_pages()*(unsigned)n/total,3,TEAL);
    number(value, fs_count(), fs_persist_active() ? " files on MuFS" : " files in RAM");
    row(w,3,"Storage",value,INK);
    row(w,4,"Uptime",elapsed,INK);
    footer(w,"F2  Display settings      F3  Device details      F5  Files");
}

static void display_settings(Window* w) {
    static const char* const scenes[] = {"Alpine lake","Blue hour","Solid blue"};
    static const char* const levels[] = {"100%","85%","70%","55%"};
    static const char* const labels[] = {"Wallpaper","Desktop brightness","Pointer size","Clock format","Show seconds"};
    const char* values[] = {scenes[scene], levels[brightness], large ? "Large" : "Regular",
                            twelve ? "12 hour" : "24 hour", hide_seconds ? "Off" : "On"};
    char mode[42];
    mode_text(mode);
    row(w,0,"Current display",mode,TEAL);
    for (int i = 0; i < 5; ++i) {
        int y = row_y(w,i+1);
        if (i == selected) rect(w->x+9,y,w->w-18,ROW-1,SELECT);
        text(w->x+22,y+10,labels[i],BODY,INK);
        right(w->x+w->w-52,y+10,values[i],BODY,TEAL);
        right(w->x+w->w-24,y+9,">",TITLE,MUTE);
    }
    footer(w,"Click or use arrows to adjust. Choose a resolution at startup.");
}

/* The version prefix keeps an unrelated file with the same name intact. */
static bool_t preferences(bool_t save) {
    if (!fs_persist_active()) return true;
    int fd = fs_open("desktop.cfg");
    char data[] = "MuOS1 00000";
    if (fd >= 0) {
        const char* src = fs_fd_data(fd);
        if (!src || fs_fd_size(fd) != sizeof(data)-1 || memcmp(src,data,6)) return false;
        for (int i=0; i<5; ++i)
            if (src[6+i]<'0' || src[6+i]>"23111"[i]) return false;
        if (!save) {
            scene=src[6]-'0';
            brightness=src[7]-'0';
            large=src[8]-'0';
            twelve=src[9]-'0';
            hide_seconds=src[10]-'0';
            return true;
        }
    }
    if (!save) return true;
    if (fd < 0) fd=fs_create("desktop.cfg");
    data[6]+=scene;
    data[7]+=brightness;
    data[8]+=large;
    data[9]+=twelve;
    data[10]+=hide_seconds;
    return fd>=0 && fs_write(fd,data,sizeof(data)-1)==(int)sizeof(data)-1;
}

static void change(int which, int dir) {
    selected = which;
    if (which == 0) { scene = (scene+3+dir)%3; make_background(); }
    if (which == 1) brightness = (brightness+4+dir)%4;
    if (which == 2) large = !large;
    if (which == 3) twelve = !twelve;
    if (which == 4) hide_seconds = !hide_seconds;
    sample_time();
    if (!preferences(true)) record("Could not save ","desktop.cfg");
    record("Changed ", (const char*[]){"wallpaper","brightness","pointer","clock format","clock seconds"}[which]);
}

static void devices(Window* w) {
    char value[64];
    if (net_present()) {
        strcpy(value,net_driver_name());
        strcpy(value+strlen(value),"    ");
        ip_text(value+strlen(value));
    } else strcpy(value,"No supported adapter");
    row(w,0,"Network",value,net_present()?TEAL:MUTE);
    row(w,1,"IDE primary",ata_present()?ata_model():"No disk attached",ata_present()?TEAL:MUTE);
    row(w,2,"PS/2 keyboard",keyboard_seen()?"Input received":"Waiting for input",keyboard_seen()?TEAL:MUTE);
    row(w,3,"PS/2 pointer",mouse_present()?"Acknowledged":"No response",mouse_present()?TEAL:MUTE);
    if (usb_present() && !usb_devices()) strcpy(value,"UHCI ready    /    No devices");
    else if (usb_present()) {
        number(value,usb_devices()," connected    /    ");
        strcpy(value+strlen(value),usb_vendor());
    } else strcpy(value,"No UHCI controller");
    row(w,4,"USB 1.1",value,usb_present()?TEAL:MUTE);
    row(w,5,"AC'97 audio",audio_present()?(audio_is_playing()?"Playing":"Ready"):"No codec",
        audio_present()?TEAL:MUTE);
    number(value,fb_pitch()," bytes per scanline");
    footer(w,value);
}

static void about(Window* w) {
    row(w,0,"Release","MuOS " MUOS_VERSION,TEAL);
    row(w,1,"Kernel","32-bit x86  /  i386",INK);
    row(w,2,"Video output",fb_mode() ? "BIOS  /  VBE" : "EFI  /  GOP",INK);
    row(w,3,"License","GNU GPL v3",INK);
    row(w,4,"Source","github.com/WuXiaoMuer/muos",INK);
    footer(w,"F1-F7  Open apps      Tab  Switch windows      Esc  Close");
}

static int file_rows(Window* w) { return (w->h-BAR-46)/ROW; }
static void files_page(Window* w) {
    int n = fs_count(), rows = file_rows(w);
    file_index = clamp(file_index,0,n ? n-1 : 0);
    first_file = clamp(first_file,file_index-rows+1,file_index);
    if (first_file < 0) first_file = 0;
    for (int i = 0; i < rows && first_file+i < n; ++i) {
        int k = first_file+i, y = row_y(w,i);
        if (file_index == k) rect(w->x+9,y,w->w-18,ROW-1,SELECT);
        write_text(screen,w->x+22,y+10,w->w-170,fs_name(k),BODY,INK);
        char bytes[24];
        number(bytes,fs_size(k)," bytes");
        right(w->x+w->w-22,y+10,bytes,MONO,MUTE);
    }
    if (!n) row(w,0,"Storage","Empty",MUTE);
    footer(w, fs_persist_active() ? "MuFS    /    Up or Down to browse, Enter to preview" :
          "RAM only    /    Up or Down to browse, Enter to preview");
}

static int preview_fd = -1, preview_start, preview_end;
static int page_history[32], page_count;
static void preview(Window* w) {
    uint32_t bytes = fs_fd_size(preview_fd);
    const char* data = fs_fd_data(preview_fd);
    int cols = (w->w-44)/8, rows = (w->h-BAR-48)/18;
    char line[82];
    int offset = preview_start;
    for (int i = 0; i < rows && (unsigned)offset < bytes && data; ++i) {
        int n = 0;
        while ((unsigned)offset < bytes && n < cols) {
            char c = data[offset++];
            if (c == '\n') break;
            line[n++] = (c >= 32 && c < 127) ? c : '.';
        }
        line[n] = 0;
        text(w->x+22,w->y+BAR+10+i*18,line,MONO,INK);
    }
    preview_end=offset;
    footer(w,"PgUp / PgDn  Browse bytes      Backspace  File list");
}

static void load_note(void) {
    int fd = fs_open("notes.txt");
    uint32_t bytes = fs_fd_size(fd);
    locked = bytes > NOTE_LIMIT || (bytes && !fs_fd_data(fd));
    pos = length = note_line = edited = saving_failed = 0;
    if (locked) return;
    if (bytes) memcpy(note,fs_fd_data(fd),bytes);
    for (unsigned i = 0; i < bytes; ++i)
        if ((note[i] < ' ' || note[i] > '~') && note[i] != '\n') locked = true;
    note[bytes] = 0;
    pos = length = bytes;
}

static void save_note(void) {
    if (locked || !edited) return;
    int fd = fs_open("notes.txt");
    if (fd < 0) fd = fs_create("notes.txt");
    saving_failed = fd < 0 || fs_write(fd,note,length) != length;
    if (!saving_failed) {
        edited = false;
        record("Saved ","notes.txt");
    }
}

static void edit_note(int key) {
    if (locked) return;
    if (key == 19) { save_note(); return; }
    if (key == KEY_UP || key == KEY_DOWN) {
        int cols = (wins[NOTES].w-44)/8;
        int start=0, previous=0;
        for (int i=0; i<pos; ++i) {
            if (note[i]=='\n' || i-start+1==cols) { previous=start; start=i+1; }
        }
        int col=pos-start;
        if (key==KEY_UP && start) pos=clamp(previous+col,previous,start-1);
        if (key==KEY_DOWN) {
            int end=start;
            while (end<length && note[end]!='\n' && end-start<cols) ++end;
            if (end<length) {
                int next=end+(end-start<cols);
                pos=next;
                while (pos<length && note[pos]!='\n' && pos-next<col) ++pos;
            }
        }
    }
    else if (key == KEY_LEFT && pos) --pos;
    else if (key == KEY_RIGHT && pos < length) ++pos;
    else if (key == KEY_HOME) pos = 0;
    else if (key == KEY_END) pos = length;
    else if ((key == KEY_BACKSPACE && pos) || (key == KEY_DELETE && pos < length)) {
        if (key == KEY_BACKSPACE) --pos;
        memmove(note+pos,note+pos+1,length-pos);
        --length;
        edited = true;
    } else if (length < NOTE_LIMIT && (key == '\n' || (key >= 32 && key < 127))) {
        memmove(note+pos+1,note+pos,length-pos+1);
        note[pos++] = key;
        ++length;
        edited = true;
    }
}

static void notes_page(Window* w) {
    if (locked) {
        row(w,0,"Read only","Use Files to preview this document.",GOLD);
        footer(w,"Notes accepts up to 4096 bytes of printable ASCII and newlines.");
        return;
    }
    int cols = (w->w-44)/8, rows = (w->h-BAR-60)/18;
    int line = 0, col = 0;
    for (int i = 0; i <= length; ++i) {
        if (i == pos) { note_line = clamp(note_line,line-rows+1,line); break; }
        if (note[i]=='\n' || ++col == cols) { ++line; col=0; }
    }
    if (note_line < 0) note_line = 0;
    line = col = 0;
    for (int i = 0; i <= length && line < note_line+rows; ++i) {
        if (line >= note_line) {
            int x = w->x+22+col*8, y = w->y+BAR+14+(line-note_line)*18;
            if (note[i] && note[i]!='\n') text(x,y,(char[]){note[i],0},MONO,INK);
            if (i == pos && active() == NOTES) rect(x,y,2,17,TEAL);
        }
        if (note[i]=='\n' || ++col == cols) { ++line; col=0; }
    }
    rect(w->x+20,w->y+w->h-42,w->w-40,1,EDGE);
    footer(w, saving_failed ? "Save failed. Keep this window open and try again." :
        length == NOTE_LIMIT ? "Limit reached    /    4096 bytes" :
        edited ? "Unsaved changes    /    Ctrl+S  Save" :
        fs_persist_active() ? "notes.txt    /    MuFS    /    Ctrl+S  Save" :
                              "notes.txt    /    RAM only    /    Ctrl+S  Save");
}

static void activity(Window* w) {
    int limit = (w->h-BAR-52)/25;
    for (int i = 0; i < event_count && i < limit; ++i)
        write_text(screen,w->x+20,w->y+BAR+14+i*25,w->w-40,events[event_count-1-i],MONO,i ? MUTE : TEAL);
    footer(w,"Recent desktop actions    /    Time since boot");
}

static void window(int app) {
    Window* w = wins+app;
    int x = w->x, y = w->y, r = x+w->w;
    bool_t focus = active()==app;
    for (int i = 6; i > 0; --i)
        shade(x-i,y+5-i,w->w+2*i,w->h+2*i,2);
    rect(x,y,w->w,w->h,focus ? 0x537380 : EDGE);
    rect(x+1,y+1,w->w-2,w->h-2,PANEL);
    rect(x+1,y+1,w->w-2,BAR-1,focus ? SELECT : DARK);
    icon(app,x+14,y+8);
    const char* label = app == FILES && preview_fd >= 0 ? fs_name(file_index) :
                        app == NOTES && edited ? "Notes   *" : names[app];
    write_text(screen,x+50,y+10,w->w-150,label,TITLE,INK);
    if (inside(r-80,y,40,BAR) && focus) rect(r-80,y+1,40,BAR-1,EDGE);
    if (inside(r-40,y,40,BAR) && focus) rect(r-40,y+1,39,BAR-1,0x993c48);
    rect(r-66,y+20,12,2,INK);
    for (int i=0; i<11; ++i) {
        rect(r-26+i,y+14+i,2,2,INK);
        rect(r-16-i,y+14+i,2,2,INK);
    }
    switch (app) {
    case SYSTEM: system_info(w); break;
    case DISPLAY: display_settings(w); break;
    case DEVICES: devices(w); break;
    case ABOUT: about(w); break;
    case FILES: if (preview_fd >= 0) preview(w); else files_page(w); break;
    case NOTES: notes_page(w); break;
    case ACTIVITY: activity(w); break;
    }
}

static void pointer(void) {
    static const char* const shape[] = {
        "#", "##", "#.#", "#..#", "#...#", "#....#", "#.....#", "#......#",
        "#.......#", "#........#", "#.....#####", "#..#..#", "#.# #..#",
        "##  #..#", "#    #..#", "     #..#", "      ##"
    };
    int step = large+1;
    if (!mouse_present()) return;
    for (int j=0; j<17; ++j) {
        for (int i=0; shape[j][i]; ++i)
            if (shape[j][i]!=' ') rect(mx+i*step,my+j*step,step,step,shape[j][i]=='#'?DARK:INK);
    }
}

static int dialog_x(void) { return (sw-380)/2; }
static int dialog_y(void) { return (sh-128)/2; }

static void compose(void) {
    desktop();
    for (int i=0; i<SHELL; ++i)
        if (wins[order[i]].visible) window(order[i]);
    if (confirm) {
        int x=dialog_x(), y=dialog_y();
        shade(0,0,sw,sh,9);
        rect(x,y,380,128,EDGE);
        rect(x+1,y+1,378,126,PANEL);
        text(x+18,y+14,"Save changes to notes.txt?",TITLE,INK);
        text(x+18,y+43,saving_failed ? "Save failed." : "Discarding will remove unsaved edits.",BODY,GOLD);
        for (int i=0; i<3; ++i) {
            rect(x+16+i*116,y+79,110,33,SELECT);
            text(x+30+i*116,y+86,(const char*[]){"S   Save","D   Discard","Esc   Cancel"}[i],BODY,INK);
        }
    }
    pointer();
    if (brightness)
        for (int i=0; i<sw*sh; ++i) {
            uint32_t c=screen[i], t=100-15*brightness;
            screen[i]=((((c>>16)*t)/100)<<16) | ((((c>>8&255)*t)/100)<<8) | ((c&255)*t)/100;
        }
    fb_blit32(screen,sw,sh);
}

static void raise_window(int app) {
    int i=0;
    while (i<SHELL && order[i]!=app) ++i;
    for (; i<SHELL-1; ++i) order[i]=order[i+1];
    order[SHELL-1]=app;
    wins[app].visible=true;
    wins[app].minimized=false;
}

static void launch(int app) {
    if (!wins[app].visible) record("Opened ",names[app]);
    raise_window(app);
}

static void hide_window(int app, bool_t minimize) {
    if (!minimize && app==NOTES && edited) { confirm=true; return; }
    wins[app].minimized=minimize;
    wins[app].visible=false;
    if (!minimize && app==FILES) preview_fd=-1;
    record(minimize?"Minimized ":"Closed ",names[app]);
}

static bool_t leaving;
static void request_exit(void) {
    if (edited) {
        launch(NOTES);
        confirm=true;
        leaving=true;
    } else leaving=true;
}

static void answer(int key) {
    if (key=='s' || key=='S') {
        save_note();
        if (edited) return;
    } else if (key=='d' || key=='D') load_note();
    else if (key==KEY_ESC) { confirm=leaving=false; return; }
    else return;
    confirm=false;
    hide_window(NOTES,false);
}

static void open_file(void) {
    const char* name=fs_name(file_index);
    if (!name) return;
    if (!strcmp(name,"notes.txt") && !locked) { launch(NOTES); return; }
    preview_fd=fs_open(name);
    preview_start=preview_end=page_count=0;
}

static void click(void) {
    drag=-1;
    if (confirm) {
        for (int i=0; i<3; ++i)
            if (inside(dialog_x()+16+i*116,dialog_y()+79,110,33)) answer("sd\x1b"[i]);
        return;
    }
    if (my>=sh-DOCK) {
        for (int i=0; i<=SHELL; ++i) {
            if (!inside(dock_x(i),sh-DOCK,dock_w,DOCK)) continue;
            if (i==SHELL) request_exit();
            else if (i==active()) hide_window(i,true);
            else launch(i);
            return;
        }
        return;
    }
    if (my<TOP) {
        if (mx<145) launch(SYSTEM);
        else if (mx>=sw-118) { launch(DISPLAY); selected=3; }
        else if (mx>=sw-275) launch(DEVICES);
        return;
    }
    for (int i=SHELL-1; i>=0; --i) {
        int app=order[i];
        Window* w=wins+app;
        if (!w->visible || !inside(w->x,w->y,w->w,w->h)) continue;
        raise_window(app);
        if (my < w->y+BAR) {
            if (mx>=w->x+w->w-40) hide_window(app,false);
            else if (mx>=w->x+w->w-80) hide_window(app,true);
            else { drag=app; dx=mx-w->x; dy=my-w->y; }
        } else if (app==DISPLAY) {
            for (int k=0; k<5; ++k)
                if (inside(w->x+9,row_y(w,k+1),w->w-18,ROW)) change(k,1);
        } else if (app==FILES) {
            if (preview_fd>=0) { preview_fd=-1; return; }
            for (int k=0; k<file_rows(w); ++k)
                if (inside(w->x+9,row_y(w,k),w->w-18,ROW) && first_file+k<fs_count()) {
                    file_index=first_file+k;
                    open_file();
                    break;
                }
        } else if (app==NOTES && my>=w->y+w->h-42) save_note();
        return;
    }
    if (active()<0 && inside(sw/20,TOP+sh/22,255,80)) { launch(DISPLAY); selected=3; }
}

static void keypress(int key) {
    drag=-1;
    int app=active();
    if (confirm) { answer(key); return; }
    if (key>=KEY_F1 && key<=KEY_F7) { launch(key-KEY_F1); return; }
    if (key==KEY_ESC) {
        if (app==FILES && preview_fd>=0) preview_fd=-1;
        else if (app>=0) hide_window(app,false);
        else request_exit();
    } else if (key==KEY_TAB) {
        for (int i=0; i<SHELL; ++i)
            if (wins[order[i]].visible || wins[order[i]].minimized) {
                raise_window(order[i]);
                break;
            }
    } else if (app==NOTES) edit_note(key);
    else if (app==DISPLAY) {
        if (key==KEY_UP) selected=(selected+4)%5;
        if (key==KEY_DOWN) selected=(selected+1)%5;
        if (key==KEY_LEFT) change(selected,-1);
        if (key==KEY_RIGHT || key==KEY_ENTER || key==' ') change(selected,1);
    } else if (app==FILES) {
        int rows=file_rows(wins+FILES);
        if (preview_fd>=0) {
            if (key==KEY_BACKSPACE) preview_fd=-1;
            if (key==KEY_PAGEDOWN && preview_end<(int)fs_fd_size(preview_fd)) {
                if (page_count==32) {
                    memmove(page_history,page_history+1,31*sizeof(int));
                    --page_count;
                }
                page_history[page_count++]=preview_start;
                preview_start=preview_end;
            }
            if (key==KEY_PAGEUP) preview_start=page_count ? page_history[--page_count] : 0;
        } else {
            if (key==KEY_UP) --file_index;
            if (key==KEY_DOWN) ++file_index;
            if (key==KEY_PAGEDOWN) file_index+=rows;
            if (key==KEY_PAGEUP) file_index-=rows;
            file_index=clamp(file_index,0,fs_count()?fs_count()-1:0);
            if (key==KEY_ENTER) open_file();
        }
    } else if (key>='1' && key<='7') launch(key-'1');
}

void wm_run(void) {
    if (!fb_active()) { vga_print("Boot the ISO in graphics mode for the desktop.\n"); return; }
    sw=fb_width(); sh=fb_height();
    if (sw<640 || sh<480 || sw>1024 || sh>768) {
        vga_print("Unsupported screen size. Use textdesk.\n");
        return;
    }
    uint32_t pages=(sw*sh*4u+PAGE_SIZE-1)/PAGE_SIZE;
    screen=mm_alloc_pages(pages);
    wallpaper=mm_alloc_pages(pages);
    if (!screen || !wallpaper) {
        if (screen) mm_free_pages(screen,pages);
        if (wallpaper) mm_free_pages(wallpaper,pages);
        vga_print("Not enough memory for desktop. Use textdesk.\n");
        return;
    }
    vga_hide_cursor();
    keyboard_flush();
    dock_w=clamp(sw/8,80,105);
    for (int i=0; i<SHELL; ++i) {
        order[i]=i;
        int w=clamp(sw*2/3,476,564);
        int h=(i==DISPLAY || i==DEVICES || i==FILES || i==NOTES) ? 326 : 288;
        wins[i]=(Window){(sw-w)/2+(i%3-1)*22,(sh-DOCK+TOP-h)/2+(i%3-1)*12,w,h,false,false};
    }
    drag=preview_fd=-1;
    confirm=leaving=false;
    event_count=first_file=file_index=selected=0;
    preferences(false);
    sample_time();
    record("Started ","desktop");
    load_note();
    make_background();
    int prev=mouse_get_state().btn_left;
    uint32_t last=pit_get_ticks();
    bool_t first=true;
    while (!leaving || confirm) {
        int x,y;
        mouse_get_pixels(&x,&y);
        x=x*sw/640; y=y*sh/400;
        bool_t dirty=first || x!=mx || y!=my;
        mx=x; my=y;
        int left=mouse_get_state().btn_left;
        if (left && !prev) { click(); dirty=true; }
        if (!left) drag=-1;
        if (left && drag>=0) {
            Window* w=wins+drag;
            w->x=clamp(mx-dx,0,sw-w->w);
            w->y=clamp(my-dy,TOP,sh-DOCK-w->h);
        }
        prev=left;
        while (keyboard_haschar() && (!leaving || confirm)) {
            keypress((uint8_t)keyboard_getchar());
            dirty=true;
        }
        if (leaving && !confirm) break;
        uint32_t now=pit_get_ticks();
        if (now/100!=last/100) { sample_time(); dirty=true; }
        if (dirty) compose();
        if (first) { serial_write("[desktop] ready\n"); first=false; }
        last=now;
        __asm__ volatile ("sti; hlt" ::: "memory");
    }
    mm_free_pages(wallpaper,pages);
    mm_free_pages(screen,pages);
    wallpaper=screen=NULL;
    fb_clear(fb_palette(0));
    vga_show_cursor();
    vga_repaint();
}
