/* shell.c - MuOS Shell v0.5 */
#include "shell.h"
#include "vga.h"
#include "keyboard.h"
#include "pit.h"
#include "mm.h"
#include "fs.h"
#include "editor.h"
#include "win7.h"
#include "gui.h"
#include "test.h"
#include "task.h"
#include "string.h"
#include "logo.h"
#include "io.h"
#include "serial.h"
#include "user.h"
#include "module.h"
#include "ata.h"
#include "part.h"
#include "fat.h"
#include "ext2.h"
#include "kheap.h"
#include "acpi.h"
#include "swap.h"
#include "wm.h"
#include "fb.h"
#include "audio.h"
#include "apic.h"
#include "usb.h"
#include "net.h"

/* ── Types ────────────────────────────── */
#define CMD_MAX   256
#define HIST_MAX  16
#define HIST_LEN  128
#define MAX_ARGS  16

/* ── Line Editor State ───────────────── */
static char cmd_buf[CMD_MAX];
static int  cmd_pos, cmd_len;
static char history[HIST_MAX][HIST_LEN];
static int  hist_count, hist_index;

/* ── String Helpers ──────────────────── */
/* strcmp/strcpy/strlen/u32_to_dec come from string.c */
static int streq(const char*a,const char*b){return strcmp(a,b)==0;}

/* ── Line Editor (forward-declared before tab) ── */
static void prompt(void){vga_setcolor(vga_entry_color(VGA_LIGHT_GREEN,VGA_BLACK));vga_print("muos> ");vga_setcolor(vga_entry_color(VGA_LIGHT_GREY,VGA_BLACK));}
static void redraw_line(void){
    uint16_t r=vga_get_cursor_row();vga_set_cursor(r,6);
    for(int i=0;i<cmd_len+1;i++)vga_putchar(' ');
    vga_set_cursor(r,6);
    for(int i=0;i<cmd_len;i++)vga_putchar(cmd_buf[i]);
    vga_set_cursor(r,6+cmd_pos);
}
static void isrt(char c){
    if(cmd_len>=CMD_MAX-1)return;
    for(int i=cmd_len;i>cmd_pos;i--)cmd_buf[i]=cmd_buf[i-1];
    cmd_buf[cmd_pos++]=c;cmd_len++;redraw_line();
}

/* ── Command table (help + tab completion) ── */
enum { G_SYS, G_FILE, G_PROC, G_DISK, G_GFX };

typedef struct {
    const char* name;
    const char* alias1;  /* "" when there is none */
    const char* alias2;
    const char* args;    /* "" when the command takes no arguments */
    const char* desc;
    uint8_t     group;
} cmd_doc_t;

static const cmd_doc_t cmd_docs[] = {
    /* system */
    {"help","","","[cmd]","list commands or details for one",G_SYS},
    {"version","","","","version and build date",G_SYS},
    {"clear","cls","","","clear the screen",G_SYS},
    {"echo","","","<text>","print the text",G_SYS},
    {"calc","","","<expr>","single-op calculator (N+M N-M N*M N/M)",G_SYS},
    {"logo","","","","print the boot logo",G_SYS},
    {"mem","","","","kernel heap / physical page usage",G_SYS},
    {"tasks","","","","list scheduler tasks",G_SYS},
    {"ps","","","","current task + task list",G_SYS},
    {"time","","","","uptime from the PIT",G_SYS},
    {"test","","","","run the kernel self-tests",G_SYS},
    {"reboot","","","","ACPI reboot",G_SYS},
    {"poweroff","","","","ACPI S5 power off",G_SYS},
    {"halt","","","","halt the CPU",G_SYS},
    {"crash","","","","deliberate page fault (panic demo)",G_SYS},
    /* files (MuFS) */
    {"ls","","","[path]","list MuFS files or /fat, /ext2",G_FILE},
    {"cat","","","<file>","print a file (MuFS, /fat or /ext2)",G_FILE},
    {"touch","","","<file>","create an empty file",G_FILE},
    {"write","","","<file> <text>","create or overwrite with text",G_FILE},
    {"edit","","","[file]","open the text editor",G_FILE},
    {"rm","","","<file>","delete a file",G_FILE},
    /* Ring3 / Linux ABI */
    {"run","hello","","[mode]","run the embedded ELF (modes below)",G_PROC},
    {"exec","","","<file> [arg]","run an ELF from the MuFS",G_PROC},
    {"mods","","","","list Multiboot -initrd modules",G_PROC},
    {"execmod","","","<n> [args]","run module n",G_PROC},
    /* disks */
    {"disk","","","","ATA info + MuFS state",G_DISK},
    {"part","","","","MBR/GPT partition table",G_DISK},
    {"fatls","","","[p]","list a FAT32 directory",G_DISK},
    {"fatcat","","","<file>","print a FAT32 file",G_DISK},
    {"fatwrite","","","<file> <text>","create/overwrite a FAT32 file",G_DISK},
    {"ext2ls","","","[p]","list ext2 root (read-only)",G_DISK},
    {"ext2cat","","","<file>","print an ext2 file",G_DISK},
    {"ext2write","","","<file> <text>","create/overwrite an ext2 file",G_DISK},
    {"swap","","","","page swap status (ATA disk tail)",G_DISK},
    {"sound","","","[off]","play the AC'97 440Hz test tone",G_DISK},
    {"cpus","","","","local APIC / I/O APIC and AP heartbeats",G_SYS},
    {"usb","","","","UHCI devices and HID report counter",G_SYS},
    {"swaptest","","","","evict and fault a page back in",G_DISK},
    {"swapstress","","","","evict/fault 600 pages (stress)",G_DISK},
    /* graphics */
    {"desktop","gui","","","open the system workspace",G_GFX},
    {"textdesk","","","","open the VGA desktop",G_GFX},
    {"pixel","","","","open the VBE system workspace",G_GFX},
    {NULL,NULL,NULL,NULL,NULL,0}
};

static const char* run_modes[] = {
    "fault","pie","dyn","tls","tcp","baccept","perm","sig","thread","blkpoll",
    "sched","p1","extra","poll","mmapfile","at","fork","pipefork","execbin",
    "pipe","net","ata","ataread","fsata","fsread","vfs","sse","epoll","evfd",
    "sigfd",NULL
};

static int starts_with(const char* s,const char* pre){
    while(*pre){ if(*s!=*pre)return 0; s++; pre++; }
    return 1;
}

static void tab(void){
    if(!cmd_pos)return;
    int ws=0;
    for(int i=cmd_pos-1;i>=0;i--){if(cmd_buf[i]==' '){ws=i+1;break;}}
    int wl=cmd_pos-ws; if(!wl)return;
    const char* w=cmd_buf+ws;

    /* Second word after `run`/`hello`: complete the test modes. */
    int first_run = (ws==4 && strncmp(cmd_buf,"run",3)==0) ||
                    (ws==6 && strncmp(cmd_buf,"hello",5)==0);
    if(first_run){
        int c=0; const char* mt=NULL;
        for(int i=0;run_modes[i];i++)
            if(starts_with(run_modes[i],w)){c++;mt=run_modes[i];}
        if(c==1&&mt){
            cmd_len=ws;cmd_pos=ws;
            for(const char*p=mt;*p;p++)isrt(*p);
            isrt(' ');
        }
        return;
    }

    int m=0; const char* mt=NULL;
    for(int i=0;cmd_docs[i].name;i++){
        const cmd_doc_t* d=&cmd_docs[i];
        if(starts_with(d->name,w)){m++;mt=d->name;}
        if(d->alias1[0]&&starts_with(d->alias1,w)){m++;mt=d->alias1;}
        if(d->alias2[0]&&starts_with(d->alias2,w)){m++;mt=d->alias2;}
    }
    if(m==1&&mt){
        cmd_len=ws;cmd_pos=ws;
        for(const char*p=mt;*p;p++)isrt(*p);
        isrt(' ');
    }
}
static void bksp(void){
    if(!cmd_pos)return;
    for(int i=cmd_pos-1;i<cmd_len-1;i++)cmd_buf[i]=cmd_buf[i+1];
    cmd_pos--;cmd_len--;redraw_line();
}
static void h_add(const char*l){
    if(!*l)return;
    if(hist_count>0&&streq(history[hist_count-1],l))return;
    if(hist_count<HIST_MAX)strcpy(history[hist_count++],l);
    else{for(int i=0;i<HIST_MAX-1;i++)strcpy(history[i],history[i+1]);strcpy(history[HIST_MAX-1],l);}
}
static void h_recall(int d){
    if(!hist_count)return;
    int i=hist_index+d;
    if(i<0)i=0;
    if(i>=hist_count)i=hist_count;
    hist_index=i;
    if(i<hist_count){strcpy(cmd_buf,history[i]);cmd_len=(int)strlen(cmd_buf);cmd_pos=cmd_len;redraw_line();}
}
static void readline(void){
    cmd_len=0;cmd_pos=0;cmd_buf[0]=0;hist_index=hist_count;prompt();
    for(;;){char c=keyboard_getchar();switch((unsigned char)c){
    case'\n':case'\r':cmd_buf[cmd_len]=0;vga_putchar('\n');return;
    case'\b':bksp();break;
    case'\t':tab();break;
    case KEY_LEFT:if(cmd_pos){cmd_pos--;vga_move_cursor_left();}break;
    case KEY_RIGHT:if(cmd_pos<cmd_len){cmd_pos++;vga_move_cursor_right();}break;
    case KEY_HOME:cmd_pos=0;vga_set_cursor(vga_get_cursor_row(),6);break;
    case KEY_END: cmd_pos=cmd_len;vga_set_cursor(vga_get_cursor_row(),6+cmd_len);break;
    case KEY_DELETE:{if(cmd_pos<cmd_len){for(int i=cmd_pos;i<cmd_len-1;i++)cmd_buf[i]=cmd_buf[i+1];cmd_len--;redraw_line();}}break;
    case KEY_UP:h_recall(-1);break;
    case KEY_DOWN:h_recall(1);break;
    default:if(c>=' '&&c<127)isrt(c);break;
    }}
}
/* Split the command line into argv, honouring single/double quotes.
 * Quotes are removed; spaces inside quotes are preserved. */
static int tokenize(char*b,char**a,int max_args){
    int n=0; char*p=b;
    while(*p){
        while(*p==' ')p++;
        if(!*p)break;
        if(n>=max_args-1)break;
        char*out=p; a[n++]=out; char quote=0;
        while(*p){
            if(quote){
                if(*p==quote){quote=0;p++;continue;}
                *out++=*p++;
            } else if(*p=='"'||*p=='\''){
                quote=*p++;
            } else if(*p==' '){
                break;
            } else {
                *out++=*p++;
            }
        }
        if(*p==' ')p++;
        *out='\0';
    }
    a[n]=NULL; return n;
}

/* ═══════════════════ Commands ═══════════════════ */
static void help_run_modes(void){
    vga_print("  no mode    basic Ring3 demo (also `run <arg>` passed to hello)\n");
    vga_print("  fault      Ring3 page-fault isolation\n");
    vga_print("  pie        ET_DYN/PIE relocations\n");
    vga_print("  dyn        PT_INTERP + shared libraries\n");
    vga_print("  tls        static TLS (initial-exec + global-dynamic)\n");
    vga_print("  net        RTL8139/E1000 ICMP/UDP\n");
    vga_print("  tcp        TCP echo + accept + socket names\n");
    vga_print("  perm       uid/gid inheritance + file permissions\n");
    vga_print("  fork       fork + waitpid over COW pages\n");
    vga_print("  pipefork   pipe + fork\n");
    vga_print("  execbin    fork + execve hello.elf\n");
    vga_print("  sched      preemptive scheduling\n");
    vga_print("  thread     clone(CLONE_VM) threads\n");
    vga_print("  blkpoll    blocking poll\n");
    vga_print("  sig        signal delivery\n");
    vga_print("  poll       poll readiness\n");
    vga_print("  p1 / extra extra POSIX surface\n");
    vga_print("  mmapfile   file-backed mmap\n");
    vga_print("  at         *at family\n");
    vga_print("  pipe       pipe/pipe2\n");
    vga_print("  ata / ataread     ATA write / next-boot read\n");
    vga_print("  fsata / fsread    MuFS write / next-boot read\n");
    vga_print("  vfs        open/read/write/stat/getdents on /fat or /ext2\n");
}
static void help_detail(const char* q){
    if(streq(q,"run")||streq(q,"hello")){
        vga_print("usage: run [mode]\n");
        vga_print("  Run the embedded Ring3 ELF (Linux i386 ABI).\n");
        help_run_modes();
        return;
    }
    for(int i=0;cmd_docs[i].name;i++){
        const cmd_doc_t* d=&cmd_docs[i];
        if(!streq(q,d->name)&&!streq(q,d->alias1)&&!streq(q,d->alias2))continue;
        vga_setcolor(vga_entry_color(VGA_LIGHT_CYAN,VGA_BLACK));
        vga_print(d->name);
        if(d->args[0]){vga_putchar(' ');vga_print(d->args);}
        vga_putchar('\n');
        vga_setcolor(vga_entry_color(VGA_LIGHT_GREY,VGA_BLACK));
        vga_print("  ");vga_print(d->desc);vga_putchar('\n');
        return;
    }
    vga_print("No help for '");vga_print(q);vga_print("'. Try 'help'.\n");
}
static void cmd_help(char**a,int n){
    if(n>1){help_detail(a[1]);return;}
    vga_setcolor(vga_entry_color(VGA_LIGHT_CYAN,VGA_BLACK));
    vga_print("MuOS " MUOS_VERSION " commands   (Tab completes, help <cmd> for details)\n");
    vga_setcolor(vga_entry_color(VGA_LIGHT_GREY,VGA_BLACK));
    static const char* titles[5]={"System","Files (MuFS)","Ring3 / Linux ABI","Disks (/dev/hda)","Graphics"};
    for(int g=0;g<5;g++){
        vga_setcolor(vga_entry_color(VGA_YELLOW,VGA_BLACK));
        vga_print("\n");vga_print(titles[g]);vga_print(":\n");
        vga_setcolor(vga_entry_color(VGA_LIGHT_GREY,VGA_BLACK));
        for(int i=0;cmd_docs[i].name;i++){
            const cmd_doc_t* d=&cmd_docs[i];
            if(d->group!=g)continue;
            uint16_t col=2;
            vga_print("  ");vga_print(d->name);col+=strlen(d->name);
            if(d->alias1[0]){vga_print(" | ");vga_print(d->alias1);col+=3+strlen(d->alias1);}
            if(d->alias2[0]){vga_print(" | ");vga_print(d->alias2);col+=3+strlen(d->alias2);}
            if(d->args[0]){vga_putchar(' ');vga_print(d->args);col+=1+strlen(d->args);}
            for(;col<30;col++)vga_putchar(' ');
            vga_print(d->desc);vga_putchar('\n');
        }
    }
    vga_print("\nMounted volumes: /fat and /ext2 (read/write, 64KB per write)\n");
    vga_print("  ls /fat    ls /ext2    cat /fat/<file>    cat /ext2/<file>\n");
    vga_print("\nRun modes (run <mode>):\n");
    for(int i=0;run_modes[i];i++){
        if(i%9==0)vga_print("  ");
        vga_print(run_modes[i]);
        if(run_modes[i+1])vga_putchar((i%9==8)?'\n':' ');
    }
    vga_print("\n  e.g. run tls   run perm   run tcp   run fork\n");
}
static void cmd_test(void){ net_selftest(); if(tests_run()) vga_print("SELF-TEST FAILED\n"); }
static void slog_u32(uint32_t v);
static void cmd_disk(void){
    if(!ata_present()){ vga_print("No ATA disk on the primary bus\n"); return; }
    vga_print(" /dev/hda: ");
    vga_print(ata_model());
    vga_print("\n  sectors="); vga_print_dec(ata_sector_count());
    vga_print(" ("); vga_print_dec(ata_sector_count()/2); vga_print(" KB)\n");
    if(fs_persist_active()){
        vga_print("  MuFS mounted, generation=");
        vga_print_dec(fs_persist_generation()); vga_putchar('\n');
        serial_write("[disk] MuFS gen=");
        slog_u32(fs_persist_generation());
        serial_write("\n");
    }
    serial_write("[disk] "); serial_write(ata_model()); serial_write("\n");
}

/* ---- partition table / FAT32 / ext2 (read-only) ---- */
static char  fs_out[2048];
static uint8_t fs_file[1024];

static void cmd_part(void){
    if(!ata_present()){ vga_print("No ATA disk\n"); return; }
    if(!part_is_partitioned()){
        vga_print("No partition table (whole-disk volume)\n");
        serial_write("[part] none\n");
        return;
    }
    vga_print(" partitions="); vga_print_dec(part_count()); vga_putchar('\n');
    for(int i=0;i<part_count();i++){
        part_t p;
        if(!part_get(i,&p)) continue;
        vga_print("  ["); vga_print_dec(i); vga_print("] start=");
        vga_print_dec((uint32_t)p.start_lba);
        vga_print(" sectors="); vga_print_dec((uint32_t)p.sectors);
        vga_print(p.gpt?" GPT":" MBR");
        vga_print(" type=0x"); vga_print_hex(p.type);
        if(p.name[0]){ vga_print(" name="); vga_print(p.name); }
        vga_putchar('\n');
    }
    serial_write("[part] table ok\n");
}

static void cmd_fatls(char**a,int n){
    if(!fat_present()){ vga_print("No FAT32 volume\n"); serial_write("[fat] absent\n"); return; }
    const char* p = (n>1)?a[1]:"/";
    int r = fat_list(p, fs_out, sizeof(fs_out));
    if(r < 0){ vga_print("FAT: cannot list path\n"); serial_write("[fat] ls fail\n"); return; }
    vga_print(fs_out);
    serial_write(fs_out);
    serial_write("[fat] ls ok\n");
}

static void cmd_fatcat(char**a,int n){
    if(!fat_present()){ vga_print("No FAT32 volume\n"); serial_write("[fat] absent\n"); return; }
    if(n<2){ vga_print("usage: fatcat <file>\n"); return; }
    int r = fat_read_file(a[1], fs_file, sizeof(fs_file)-1);
    if(r < 0){ vga_print("FAT: cannot read file\n"); serial_write("[fat] cat fail\n"); return; }
    fs_file[r] = 0;
    vga_print("[fat] "); vga_print(a[1]); vga_print(": ");
    vga_print_dec((uint32_t)r); vga_print(" bytes\n");
    vga_print((const char*)fs_file);
    serial_write((const char*)fs_file);
    serial_write("[fat] cat ok\n");
}

static void cmd_fatwrite(char**a,int n){
    if(!fat_present()){ vga_print("No FAT32 volume\n"); serial_write("[fat] absent\n"); return; }
    if(n<3){ vga_print("usage: fatwrite <file> <text>\n"); return; }
    char buf[128];
    int len = 0;
    for(const char* p=a[2]; *p && len<126; p++) buf[len++]=*p;
    buf[len++]='\n';
    int r = fat_write_file(a[1], buf, (uint32_t)len);
    if(r < 0){ vga_print("FAT: write failed\n"); serial_write("[fat] write fail\n"); return; }
    vga_print("[fat] wrote "); vga_print_dec((uint32_t)r);
    vga_print(" bytes to "); vga_print(a[1]); vga_putchar('\n');
    serial_write("[fat] write ok\n");
}

static void cmd_ext2ls(char**a,int n){
    if(!ext2_present()){ vga_print("No ext2 volume\n"); serial_write("[ext2] absent\n"); return; }
    const char* p = (n>1)?a[1]:"/";
    int r = ext2_list(p, fs_out, sizeof(fs_out));
    if(r < 0){ vga_print("ext2: cannot list path\n"); serial_write("[ext2] ls fail\n"); return; }
    vga_print(fs_out);
    serial_write(fs_out);
    serial_write("[ext2] ls ok\n");
}

static void cmd_ext2cat(char**a,int n){
    if(!ext2_present()){ vga_print("No ext2 volume\n"); serial_write("[ext2] absent\n"); return; }
    if(n<2){ vga_print("usage: ext2cat <file>\n"); return; }
    int r = ext2_read_file(a[1], fs_file, sizeof(fs_file)-1);
    if(r < 0){ vga_print("ext2: cannot read file\n"); serial_write("[ext2] cat fail\n"); return; }
    fs_file[r] = 0;
    vga_print("[ext2] "); vga_print(a[1]); vga_print(": ");
    vga_print_dec((uint32_t)r); vga_print(" bytes\n");
    vga_print((const char*)fs_file);
    serial_write((const char*)fs_file);
    serial_write("[ext2] cat ok\n");
}

static void cmd_ext2write(char**a,int n){
    if(!ext2_present()){ vga_print("No ext2 volume\n"); serial_write("[ext2] absent\n"); return; }
    if(n<3){ vga_print("usage: ext2write <file> <text>\n"); return; }
    char buf[128];
    int len = 0;
    for(const char* p=a[2]; *p && len<126; p++) buf[len++]=*p;
    buf[len++]='\n';
    int r = ext2_write_file(a[1], buf, (uint32_t)len);
    if(r < 0){ vga_print("ext2: write failed\n"); serial_write("[ext2] write fail\n"); return; }
    vga_print("[ext2] wrote "); vga_print_dec((uint32_t)r);
    vga_print(" bytes to "); vga_print(a[1]); vga_putchar('\n');
    serial_write("[ext2] write ok\n");
}

static void cmd_usb(void){
    if(!usb_present()){
        vga_print("usb: no UHCI controller\n");
        serial_write("[usb] none\n");
        return;
    }
    vga_print("usb: "); vga_print_dec((uint32_t)usb_devices());
    vga_print(" device(s), "); vga_print(usb_vendor());
    vga_print(", reports "); vga_print_dec(usb_reports());
    vga_print(", port "); vga_print_hex(usb_port_status()); vga_putchar('\n');
    serial_write("[usb] devices="); { char b[12];
        u32_to_dec(b,(uint32_t)usb_devices()); serial_write(b); }
    serial_write(" reports="); { char b[12];
        u32_to_dec(b,usb_reports()); serial_write(b); }
    serial_write(" vendor="); serial_write(usb_vendor());
    serial_write("\n");
}

static void cmd_cpus(void){
    if(!smp_present()){
        vga_print("cpus: no APIC/SMP (single CPU)\n");
        serial_write("[smp] single\n");
        return;
    }
    vga_print("cpus: "); vga_print_dec((uint32_t)smp_cpus()); vga_print(" online, BSP id ");
    vga_print_dec(smp_bsp_id()); vga_print(", LAPIC ");
    vga_print_hex(smp_lapic_base()); vga_print(", IOAPIC ");
    if(smp_ioapic_base()) vga_print_hex(smp_ioapic_base()); else vga_print("none");
    vga_putchar('\n');
    serial_write("[cpus] "); { char b[12];
        u32_to_dec(b,(uint32_t)smp_cpus()); serial_write(b); }
    serial_write(" online\n");
    uint8_t ids[8]; int n = smp_ap_ids(ids, 8);
    for(int i=0;i<n;i++){
        vga_print("  AP"); vga_print_dec((uint32_t)i); vga_print(": apic id ");
        vga_print_dec(ids[i]); vga_print(" spin ");
        vga_print_dec(smp_ap_spin(i)); vga_print(" tick ");
        vga_print_dec(smp_ap_ticks(i)); vga_putchar('\n');
        serial_write("[smp] ap"); { char b[12];
            u32_to_dec(b,(uint32_t)i); serial_write(b); }
        serial_write(" id="); { char b[12];
            u32_to_dec(b,ids[i]); serial_write(b); }
        serial_write(" spin="); { char b[12];
            u32_to_dec(b,smp_ap_spin(i)); serial_write(b); }
        serial_write(" tick="); { char b[12];
            u32_to_dec(b,smp_ap_ticks(i)); serial_write(b); }
        serial_write("\n");
    }
}

static void cmd_sound(char**a,int n){
    if(!audio_present()){
        vga_print("sound: no AC'97 codec\n");
        serial_write("[audio] unavailable\n");
        return;
    }
    if(n>1 && streq(a[1],"off")){ audio_stop(); vga_print("sound: off\n"); return; }
    if(n>1 && streq(a[1],"info")){ audio_status(); vga_print("sound: info dumped to serial\n"); return; }
    audio_play_tone();
    vga_print(audio_is_playing() ? "sound: 440Hz tone playing (sound off to stop)\n"
                                 : "sound: failed\n");
}

static void cmd_swap(void){
    if(!swap_enabled()){
        vga_print("swap: disabled (no ATA disk or filesystem occupies it)\n");
        serial_write("[swap] disabled\n");
        return;
    }
    vga_print("swap: "); vga_print_dec(swap_slot_count());
    vga_print(" slots, "); vga_print_dec(swap_used_slots()); vga_print(" used\n");
    serial_write("[swap] status\n");
}

static void cmd_swaptest(void){
    bool_t ok = swap_selftest();
    vga_print(ok ? "SWAP-OK\n" : "SWAP-SKIP\n");
    serial_write(ok ? "[swap] SWAP-OK\n" : "[swap] SWAP-SKIP\n");
}

static void cmd_swapstress(void){
    bool_t ok = swap_stress_test();
    vga_print(ok ? "SWAP-STRESS-OK\n" : "SWAP-STRESS-SKIP\n");
    serial_write(ok ? "[swap] SWAP-STRESS-OK\n" : "[swap] SWAP-STRESS-SKIP\n");
}

static void cmd_run(char**a,int n){
    /* Runs the embedded ELF at Ring3; returns when the process exits or
     * faults. `run fault` asks hello.c to touch an unmapped address, which
     * demonstrates that a Ring3 fault kills only the process. `run pie`
     * uses the ET_DYN (PIE) build so the loader applies relocations.
     * `run dyn` installs /lib/ld-mu.so + /lib/libmu.so and runs the
     * dynamically linked program (PT_INTERP + DT_NEEDED). */
    if(n>1 && streq(a[1],"pie"))
        user_run_pie_embedded("hello-pie", "pie");
    else if(n>1 && streq(a[1],"dyn"))
        user_run_dyn_embedded();
    else if(n>1 && streq(a[1],"tls"))
        user_run_tls_embedded();
    else
        user_run_embedded("hello", n>1?a[1]:NULL);
    vga_setcolor(vga_entry_color(VGA_LIGHT_GREY, VGA_BLACK));
}
static void slog_u32(uint32_t v){ char b[12]; u32_to_dec(b,v); serial_write(b); }
static void cmd_mods(void){
    uint32_t n=modules_count();
    vga_print_dec(n); vga_print(" module(s)\n");
    serial_write("[mods] count="); slog_u32(n); serial_write("\n");
    for(uint32_t i=0;i<n;i++){
        uint32_t s=0,e=0;
        modules_get(i,&s,&e);
        serial_write("[mods] "); slog_u32(i);
        serial_write(" start="); slog_u32(s);
        serial_write(" end="); slog_u32(e);
        serial_write(" size="); slog_u32(e-s); serial_write("\n");
        vga_print("  ["); vga_print_dec(i); vga_print("] ");
        vga_print_hex(s); vga_print("-"); vga_print_hex(e);
        vga_print("  "); vga_print_dec(e-s); vga_print("B  ");
        const char* nm=modules_name(i);
        vga_print(nm&&nm[0]?nm:"(unnamed)");
        vga_putchar('\n');
    }
}
static void cmd_execmod(char**a,int n){
    uint32_t idx=0;
    if(n>1){ for(const char* p=a[1]; *p>='0'&&*p<='9'; p++) idx=idx*10+(uint32_t)(*p-'0'); }
    uint32_t s=0,e=0;
    if(!modules_get(idx,&s,&e)){ vga_print("No such module\n"); return; }
    uint32_t size=e-s;
    if(size==0){ vga_print("Empty module\n"); return; }

    /* The ELF may live inside the user sandbox address range; user_run_image
     * clears the sandbox, so copy it to kernel pages first. */
    uint32_t pages=(size+PAGE_SIZE-1)/PAGE_SIZE;
    void* copy=mm_alloc_pages(pages);
    if(!copy){ vga_print("Not enough contiguous memory for module copy\n"); return; }
    uint32_t cs=(uint32_t)copy, ce=cs+size;
    if(cs < USER_END && ce > USER_BASE){
        mm_free_pages(copy,pages);
        vga_print("Module copy landed inside the user sandbox; retry\n");
        return;
    }
    memcpy(copy,(const void*)s,size);

    serial_write("[execmod] start="); slog_u32(s);
    serial_write(" size="); slog_u32(size);
    serial_write(" magic=");
    if(memcmp(copy,"\x7f""ELF",4)==0) serial_write("ELF\n"); else serial_write("BAD\n");

    const char* nm=modules_name(idx);
    const char* base=nm&&nm[0]?nm:"module";
    for(const char* p=base; *p; p++){
        if(*p=='/'||*p=='\\') base=p+1;   /* argv[0] must be a bare name */
    }

    const char* argv[16];
    int argc=1;
    argv[0]=base[0]?base:"module";
    for(int i=2;i<n && argc<16;i++) argv[argc++]=a[i];
    user_run_image_argv(copy,size,argc,argv);
    mm_free_pages(copy,pages);
    vga_setcolor(vga_entry_color(VGA_LIGHT_GREY,VGA_BLACK));
}
/* Resolve a bare command name: MuFS /bin, then /opt/<pkg>/bin. */
static int has_slash_name(const char* s){
    for(; *s; s++) if(*s=='/') return 1;
    return 0;
}
static void append_name(char* d,const char* s,int max){
    int n=0;
    while(d[n]) n++;
    for(int i=0; s[i] && n+1<max; i++) d[n++]=s[i];
    d[n]='\0';
}
static int find_command(const char* name, char* out, int outsz){
    char tmp[256];
    if(strlen(name)+5 < (uint32_t)sizeof(tmp)){
        strcpy(tmp,"bin/"); append_name(tmp,name,sizeof(tmp));
        if(fs_is_file(tmp)){ strncpy(out,tmp,outsz-1); out[outsz-1]='\0'; return 0; }
    }
    int nd=fs_dir_count("opt");
    for(int i=0;i<nd;i++){
        fs_dirent_t d;
        if(!fs_dir_get("opt",i,&d)||!d.is_dir) continue;
        if(strlen(d.name)+strlen(name)+10 >= (uint32_t)sizeof(tmp)) continue;
        strcpy(tmp,"opt/"); append_name(tmp,d.name,sizeof(tmp));
        append_name(tmp,"/bin/",sizeof(tmp)); append_name(tmp,name,sizeof(tmp));
        if(fs_is_file(tmp)){ strncpy(out,tmp,outsz-1); out[outsz-1]='\0'; return 0; }
    }
    return -1;
}

static void cmd_exec(char**a,int n){
    if(n<2){vga_print("exec <file>\n");return;}
    const char* path=a[1];
    while(*path=='/')path++;          /* MuFS names have no leading slash */
    char resolved[256];
    int slot=fs_open(path);
    if(slot<0 && !has_slash_name(path)){
        if(find_command(path,resolved,sizeof(resolved))==0){
            path=resolved;
            slot=fs_open(path);
        }
    }
    if(slot<0 && (strncmp(path,"fat/",4)==0 || strncmp(path,"ext2/",5)==0)){
        int is_fat = path[0]=='f';
        const char* sub = is_fat ? path+4 : path+5;
        const uint32_t cap = 4u*1024u*1024u;
        void* buf = kmalloc(cap);
        if(!buf){vga_print("No memory\n");return;}
        int fsz = is_fat ? fat_read_file(sub,buf,cap)
                         : ext2_read_file(sub,buf,cap);
        if(fsz<=0){kfree(buf);vga_print("Not found\n");return;}
        const char* av[16];
        int ac=n-1;                       /* n is the token count from argv */
        if(ac>16) ac=16;
        for(int i=0;i<ac;i++) av[i]=a[i+1];
        user_run_image_argv((const uint8_t*)buf,(uint32_t)fsz,ac,av);
        kfree(buf);
        vga_setcolor(vga_entry_color(VGA_LIGHT_GREY, VGA_BLACK));
        return;
    }
    if(slot<0){vga_print("Not found\n");return;}
    uint32_t sz=fs_fd_size(slot);
    if(!sz){vga_print("Empty file\n");return;}
    /* Pass every token as argv; glibc tools need `-n 1 file` style args. */
    const char* av[16];
    int ac=n-1;
    if(ac>16) ac=16;
    for(int i=0;i<ac;i++) av[i]=a[i+1];
    user_run_image_argv(fs_fd_data(slot), sz, ac, av);
    vga_setcolor(vga_entry_color(VGA_LIGHT_GREY, VGA_BLACK));
}
static void cmd_clear(void){vga_clear();}
static void cmd_echo(char**a,int n){for(int i=1;i<n;i++){vga_print(a[i]);if(i<n-1)vga_putchar(' ');}vga_putchar('\n');}
static void cmd_mem(void){vga_print("Mem: ");vga_print_dec(mm_get_total_pages()*4);vga_print("KB tot ");vga_print_dec(mm_get_free_pages()*4);vga_print("KB free\n");}
static void cmd_tasks(void){vga_print("Tasks: ");vga_print_dec(task_get_count());vga_putchar('\n');task_list();}
static void cmd_time(void){uint32_t s=pit_get_ticks()/100;
    vga_print("Up ");vga_print_dec(s/3600);vga_putchar('h');
    vga_print_dec((s/60)%60);vga_putchar('m');vga_print_dec(s%60);vga_putchar('s');
    vga_print(" (");vga_print_dec(pit_get_ticks());vga_print("t)\n");
}
static void cmd_ps(void){task_t*t=task_get_current();if(t){vga_print(t->name);vga_print(" pid=");vga_print_dec(t->pid);vga_putchar('\n');}task_list();}
static void cmd_logo(void){ logo_show(); }
static void cmd_version(void){vga_setcolor(vga_entry_color(VGA_LIGHT_CYAN,VGA_BLACK));vga_print("MuOS " MUOS_VERSION " (Ring3 + Linux ABI)\n"__DATE__" "__TIME__"\n");vga_setcolor(vga_entry_color(VGA_LIGHT_GREY,VGA_BLACK));}
static void cmd_reboot(void){
    vga_print("Reboot...\n");
    serial_write("[shell] reboot requested (8042 reset line)\n");
    for(volatile int i=0;i<1000000;i++)__asm__ volatile("nop");
    __asm__ volatile("cli");
    /* Pulse the 8042 CPU-reset line (A20 gate port, 0xFE = pulse reset).
     * Reliable on QEMU/real hardware; the old lidt+int$0 triple-fault
     * trick did not even reliably reset. */
    outb(0x64, 0xFE);
    for(volatile int i=0;i<2000000;i++)__asm__ volatile("nop");
    /* Fallback if the controller is unresponsive: zeroed IDT -> triple fault */
    serial_write("[shell] 8042 reset failed, forcing triple fault\n");
    uint8_t z[6]={0};
    __asm__ volatile("lidt %0"::"m"(z));
    __asm__ volatile("int $0");
}
static void cmd_halt(void){vga_print("Halted.\n");serial_write("[shell] halt\n");__asm__ volatile("cli;hlt");}
static void cmd_poweroff(void){
    vga_print("Power off (ACPI S5)...\n");
    serial_write("[shell] poweroff via ACPI\n");
    for(volatile int i=0;i<100000;i++)__asm__ volatile("nop");
    acpi_poweroff();
}
static void cmd_crash(void){
    /* The identity map covers all RAM, so a null write no longer faults.
     * 0xE0000000 lies above ram_top with no page table -> guaranteed
     * Page Fault (CR2 = 0xE0000000) for the panic-path demo. */
    vga_setcolor(vga_entry_color(VGA_LIGHT_RED,VGA_BLACK));
    vga_print("\nPANIC!\n\n");
    vga_setcolor(vga_entry_color(VGA_LIGHT_GREY,VGA_BLACK));
    serial_write("[shell] crash: writing to unmapped 0xE0000000\n");
    *(volatile uint32_t*)0xE0000000 = 0xDEADBEEF;
}

/* ── FS Commands ──────────────────────── */
static void cmd_touch(char**a,int n){if(n<2){vga_print("touch <name>\n");return;}int f=fs_create(a[1]);if(f>=0){vga_print("OK: ");vga_print(a[1]);vga_putchar('\n');}else{vga_setcolor(vga_entry_color(VGA_LIGHT_RED,VGA_BLACK));vga_print("Fail\n");vga_setcolor(vga_entry_color(VGA_LIGHT_GREY,VGA_BLACK));}}
/* Mounted ATA volumes: "/fat" and "/ext2" (read-only). Returns 1/2 for the
 * volume and points *sub at the path below the mount, or 0. */
static int mount_volume(const char* path,const char** sub){
    while(*path=='/')path++;
    if(strncmp(path,"fat",3)==0&&(path[3]=='/'||path[3]=='\0')){
        *sub=path[3]=='/'?path+4:path+3;return 1;
    }
    if(strncmp(path,"ext2",4)==0&&(path[4]=='/'||path[4]=='\0')){
        *sub=path[4]=='/'?path+5:path+4;return 2;
    }
    return 0;
}

static void cmd_ls(char**a,int n){
    if(n>1){
        const char* sub=NULL;
        int vol=mount_volume(a[1],&sub);
        if(!vol){
            /* MuFS subtree: list files whose path is under the argument. */
            const char* p=a[1];
            while(*p=='/')p++;
            uint32_t plen=(uint32_t)strlen(p);
            int nf=fs_count(), cnt=0;
            for(int i=0;i<nf;i++){
                const char* nm=fs_name(i);
                if(!nm) continue;
                if(*p){
                    if(strncmp(nm,p,plen)!=0) continue;
                    if(nm[plen]!='/' && nm[plen]!='\0') continue;
                }
                vga_print("  "); vga_print(nm); vga_print("  ");
                vga_print_dec(fs_size(i)); vga_print("B\n");
                serial_write("  "); serial_write(nm); serial_write(" ");
                slog_u32(fs_size(i)); serial_write("B\n");
                cnt++;
            }
            vga_print_dec(cnt); vga_print(" file(s)\n");
            serial_write("[mufs] ls "); slog_u32((uint32_t)cnt);
            serial_write(" file(s)\n");
            return;
        }
        if((vol==1&&!fat_present())||(vol==2&&!ext2_present())){
            vga_print("Volume not present\n");return;
        }
        int r=vol==1?fat_list(sub,fs_out,sizeof(fs_out))
                    :ext2_list(sub,fs_out,sizeof(fs_out));
        if(r<0){vga_print("cannot list path\n");return;}
        vga_print(fs_out);
        serial_write(fs_out);
        serial_write(vol==1?"[fat] ls ok\n":"[ext2] ls ok\n");
        return;
    }
    int nf=fs_count();vga_print_dec(nf);vga_print(" file(s)\n");
    for(int i=0;i<nf;i++){vga_print("  ");vga_print(fs_name(i));vga_print("  ");vga_print_dec(fs_size(i));vga_print("B\n");}
    if(fat_present())vga_print("  /fat  (FAT32 mount)\n");
    if(ext2_present())vga_print("  /ext2 (ext2 mount)\n");
}
static void cmd_cat(char**a,int n){
    if(n<2){vga_print("cat <file>\n");return;}
    const char* sub=NULL;
    int vol=mount_volume(a[1],&sub);
    if(vol){
        if((vol==1&&!fat_present())||(vol==2&&!ext2_present())){
            vga_print("Volume not present\n");return;
        }
        int r=vol==1?fat_read_file(sub,fs_file,sizeof(fs_file)-1)
                    :ext2_read_file(sub,fs_file,sizeof(fs_file)-1);
        if(r<0){vga_print("Not found\n");return;}
        fs_file[r]=0;
        for(int i=0;i<r;i++)vga_putchar((char)fs_file[i]);
        if(r==0||fs_file[r-1]!='\n')vga_putchar('\n');
        serial_write((const char*)fs_file);
        serial_write(vol==1?"[fat] cat ok\n":"[ext2] cat ok\n");
        return;
    }
    int f=fs_open(a[1]);if(f<0){vga_print("Not found\n");return;}
    const char* d=fs_fd_data(f);
    uint32_t sz=fs_fd_size(f);
    for(uint32_t i=0;i<sz;i++) vga_putchar(d[i]);
    if(sz==0||d[sz-1]!='\n') vga_putchar('\n');
}

/* ── Calculator ──────────────────────── */
static void cmd_calc(char**a,int n){
    if(n<2){vga_print("calc <expr>\n  e.g. calc 2+3  calc 10*5  calc 100/4\n");return;}
    /* Simple single-op calculator: num op num */
    /* Parse argv[1] as "N+M" "N-M" "N*M" "N/M" */
    const char*e=a[1];
    uint32_t num1=0,num2=0;char op=0;int i=0;
    while(e[i]>='0'&&e[i]<='9'){num1=num1*10+(e[i]-'0');i++;}
    if(e[i]=='+'||e[i]=='-'||e[i]=='*'||e[i]=='/'){op=e[i];i++;}
    while(e[i]>='0'&&e[i]<='9'){num2=num2*10+(e[i]-'0');i++;}
    uint32_t result=0;
    switch(op){
    case'+':result=num1+num2;break;
    case'-':result=num1-num2;break;
    case'*':result=num1*num2;break;
    case'/':result=num2?num1/num2:0;break;
    default:vga_print("Bad expr. Use: N+M N-M N*M N/M\n");return;
    }
    vga_print_dec(num1);vga_putchar(op);vga_print_dec(num2);vga_print(" = ");vga_print_dec(result);vga_putchar('\n');
}
static void cmd_rm(char**a,int n){if(n<2){vga_print("rm <file>\n");return;}if(!fs_delete(a[1])){vga_print("Deleted: ");vga_print(a[1]);vga_putchar('\n');}else vga_print("Not found\n");}
static void cmd_write(char**a,int n){if(n<3){vga_print("write <file> <text>\n");return;}int f=fs_open(a[1]);if(f<0)f=fs_create(a[1]);if(f<0){vga_print("Fail\n");return;}char b[1024];int p=0;for(int i=2;i<n&&p<1023;i++){for(const char*s=a[i];*s&&p<1023;s++)b[p++]=*s;if(i<n-1&&p<1023)b[p++]=' ';}b[p]=0;fs_write(f,b,p);vga_print("Wrote ");vga_print_dec(p);vga_print("B to ");vga_print(a[1]);vga_putchar('\n');}

/* ── Execute ─────────────────────────── */
static void execute(void){
    if(!cmd_len)return;
    h_add(cmd_buf);
    serial_write("[cmd] "); serial_write(cmd_buf); serial_write("\n");
    char*av[MAX_ARGS]; int ac=tokenize(cmd_buf,av,MAX_ARGS); if(!ac)return;
    char*cmd=av[0];
    if(streq(cmd,"help"))cmd_help(av,ac);
    else if(streq(cmd,"clear")||streq(cmd,"cls"))cmd_clear();
    else if(streq(cmd,"echo"))cmd_echo(av,ac);
    else if(streq(cmd,"mem"))cmd_mem();
    else if(streq(cmd,"tasks"))cmd_tasks();
    else if(streq(cmd,"time"))cmd_time();
    else if(streq(cmd,"ps"))cmd_ps();
    else if(streq(cmd,"logo"))cmd_logo();
    else if(streq(cmd,"version"))cmd_version();
    else if(streq(cmd,"desktop")||streq(cmd,"gui"))gui_run();
    else if(streq(cmd,"textdesk"))win7_run();
    else if(streq(cmd,"pixel"))wm_run();
    else if(streq(cmd,"reboot")){ vga_print("Reboot (ACPI)...\n"); serial_write("[shell] acpi reboot\n"); acpi_reboot(); }
    else if(streq(cmd,"poweroff"))cmd_poweroff();
    else if(streq(cmd,"halt"))cmd_halt();
    else if(streq(cmd,"crash"))cmd_crash();
    else if(streq(cmd,"touch"))cmd_touch(av,ac);
    else if(streq(cmd,"ls"))cmd_ls(av,ac);
    else if(streq(cmd,"cat"))cmd_cat(av,ac);
    else if(streq(cmd,"rm"))cmd_rm(av,ac);
    else if(streq(cmd,"write"))cmd_write(av,ac);
    else if(streq(cmd,"edit")){editor_run(ac>1?av[1]:NULL);vga_clear();}
    else if(streq(cmd,"calc"))cmd_calc(av,ac);
    else if(streq(cmd,"test"))cmd_test();
    else if(streq(cmd,"run")||streq(cmd,"hello"))cmd_run(av,ac);
    else if(streq(cmd,"exec"))cmd_exec(av,ac);
    else if(streq(cmd,"mods"))cmd_mods();
    else if(streq(cmd,"disk"))cmd_disk();
    else if(streq(cmd,"part"))cmd_part();
    else if(streq(cmd,"fatls"))cmd_fatls(av,ac);
    else if(streq(cmd,"fatcat"))cmd_fatcat(av,ac);
    else if(streq(cmd,"fatwrite"))cmd_fatwrite(av,ac);
    else if(streq(cmd,"ext2ls"))cmd_ext2ls(av,ac);
    else if(streq(cmd,"ext2cat"))cmd_ext2cat(av,ac);
    else if(streq(cmd,"ext2write"))cmd_ext2write(av,ac);
    else if(streq(cmd,"cpus"))cmd_cpus();
    else if(streq(cmd,"usb"))cmd_usb();
    else if(streq(cmd,"sound"))cmd_sound(av,ac);
    else if(streq(cmd,"swap"))cmd_swap();
    else if(streq(cmd,"swaptest"))cmd_swaptest();
    else if(streq(cmd,"swapstress"))cmd_swapstress();
    else if(streq(cmd,"execmod"))cmd_execmod(av,ac);
    else {
        vga_setcolor(vga_entry_color(VGA_LIGHT_RED,VGA_BLACK));
        vga_print("Unknown command: ");vga_print(cmd);vga_putchar('\n');
        vga_setcolor(vga_entry_color(VGA_LIGHT_GREY,VGA_BLACK));
        vga_print("Type 'help' for the command list, or 'help <cmd>' for details.\n");
    }
}

void shell_run(void){
    fs_init();
    if (!fat_present() && !ext2_present()) fs_persist_mount();
    if (fs_persist_active()) swap_init();

    /* Seed the demo files only on a fresh namespace so that edits made on
     * a persistent MuFS survive the next boot. */
    if (fs_count() == 0) {
        const char* readme =
            "Welcome to MuOS " MUOS_VERSION "!\n"
            "Type 'help' for commands.\n"
            "Type 'desktop' for the GUI.\n";
        const char* notes =
            "MuOS notes\n"
            "Press Ctrl+S to save your notes.\n";
        fs_create("readme.txt");
        fs_write(fs_open("readme.txt"), readme, (uint32_t)strlen(readme));
        fs_create("notes.txt");
        fs_write(fs_open("notes.txt"), notes, (uint32_t)strlen(notes));
    }

    /* Preserve an existing file on a MuFS disk. The run command always
     * uses this kernel's embedded program. */
    uint32_t elf_size = 0;
    const void* elf = user_get_image(&elf_size);
    if (elf_size && fs_open("hello.elf") < 0) {
        int slot = fs_create("hello.elf");
        if (slot >= 0) fs_write(slot, (const char*)elf, elf_size);
    }

    logo_show();
    if (fb_active() && fb_mode()) wm_run();
    serial_write("[shell] ready\n");
    for(;;){readline();execute();}
}
