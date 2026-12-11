# MuOS — 从零编写的 x86 32 位内核(Windows 本地开发)

在 Windows 上原生开发(不依赖 WSL / Linux)的教学型操作系统内核。当前版本包含:

- **完整启动链**:Multiboot1(QEMU `-kernel`)+ 自研 El Torito 光盘引导
- **硬件抽象**:GDT / IDT(256 项全覆盖)/ PIC / PIT / PS/2 键盘 + PS/2 鼠标 / 串口 / VGA 文本模式
- **内存管理**:multiboot mmap(E820)解析、物理页位图分配器、**higher-half 内核**(链接 0xC0100000 / 物理 0x100000,引导期自举页表,全 RAM 恒等映射 + 0xC0000000 别名)、**可增长内核堆**(kmalloc/kfree/kcalloc,1MB 起步、按需映射新页到 16MB)、**用户页按需分页 + 页级 COW**,以及 **ATA 磁盘尾部交换区**(MuFS 盘启用,低内存时换出未共享用户页,`swaptest` 单页自检 + `swapstress` 600 页换出/读回压力测试)
- **Ring3 用户态**:TSS + `int 0x80` 系统调用(Linux i386 编号)+ ELF32 加载器,在 0x08048000 起的用户窗口内运行 C 程序(默认 8MB,`build.ps1 -SandboxMB` 可改为 8/12/16/32MB 等 4MB 倍数);每个进程有独立页目录(CR3 切换),**fork 为写时复制**(共享页只读,首次写才复制一页),100Hz 抢占轮转;ELF 可来自内核内嵌(`run`)、RAM FS(`exec hello.elf`)或 Multiboot 模块;支持 ET_EXEC 与 ET_DYN(PIE,`run pie`);用户态故障只杀进程,不 panic 内核
- **进程与信号**:`fork/execve/wait4/waitid`、`clone` 线程(`CLONE_VM/FILES/THREAD/SETTLS`,共享地址空间)、**每进程 FPU/SIMD 状态**(`fxsave/fxrstor` 512B,SSE 进程/线程互不污染)、信号 pending/blocked 掩码与 `signal/sigaction/rt_sigaction/sigprocmask`、handler + sigreturn trampoline、默认终止动作、`alarm`;阻塞 `wait4/waitid/poll/read` 在管道/键盘/定时器事件上唤醒
- **Linux ABI**:退出/stdio、文件 fd、`brk`/匿名 `mmap`、`uname`、i386 TLS;多级 RAM FS(`mkdir/rmdir`、子目录路径解析)与普通文件:`open/read/write/lseek/close`、`getdents(64)`、`stat/lstat/fstat(64)`/`statx`、`access`、`getcwd`、`writev/readv`、`unlink/rename`、`utimes` 族;虚拟 `/dev/null|zero|console`、`/proc/{meminfo,uptime,version,cpuinfo,mounts,loadavg,stat,maps}`、`/proc/<pid>/{stat,status,comm,cmdline,maps}` 与 `/etc/mtab`,并由 `statfs/sysinfo` 支撑 `df/free`;`pipe/pipe2` 支撑真实 shell 管道,`epoll_create1/ctl/wait`(level-triggered,含超时/EPOLLHUP)支撑事件循环,`eventfd/eventfd2` 与 `timerfd_create/settime/gettime`(64 位计数/信号量、一次性与周期定时)、`signalfd/signalfd4`(阻塞信号以 128 字节 siginfo 经 fd 读取,阻塞读由信号投递直接唤醒)同样接入 poll/epoll 就绪,`/bin/<applet>` 映射到 BusyBox 模块;`/dev/hda` 提供 ATA PIO 块设备(跨启动持久化)
- **ATA 磁盘 + MuFS**:primary master PIO / 28-bit LBA,`/dev/hda` 字节级读写(部分扇区读改写);**MuFS v3** 4KB 块分配 + 块位图 + inode(8 直接块 + 单间接块)+ 元数据日志,4MB 区域可放 64 个文件(单文件最大 3MB)和 32 个目录;所有文件变更写穿、`fsync/sync` 全量刷新、开机自动挂载(无盘时退回纯 RAM FS);`tools/test_ata.py` 两次启动验证小文件、**1MB 文件 + 40 个小文件**与裸扇区数据都保留
- **分区与真实文件系统**:`part.c` 解析 MBR 与 GPT(保护性 MBR → GPT 表项,过滤 Basic Data GUID),`fat.c` 读取 FAT32(8.3 + VFAT 长名、簇链、子目录)并可创建/覆盖文件(8.3 或自动生成 `NAME~1` 别名 + LFN 项;分配/释放簇链、双 FAT 写穿),`ext2.c` 读取 ext2(超级块/组描述符/12 直接块 + 单/双/三级间接)并可创建/覆盖文件(块与 inode 位图分配、目录项插入/分裂、更新空闲计数);两个卷以 `/fat`、`/ext2` 挂载进 VFS,用户程序可直接 `open/read/write/stat/getdents/unlink/rename/mkdir/rmdir`(支持文件与目录改名,open 支持 `O_CREAT/O_TRUNC`;写路径每次把整文件回写到卷,暂存缓冲按需从内核堆分配、8MB 上限,ext2 写支持直接 + 单/双级间接,超出返回 EFBIG);检测到分区表时 MuFS 不再格式化该盘;MuFS 元数据提交带写前日志(扇区 9–15,挂载时重放未完成提交)。`tools/test_fs_read.py` 用生成的 MBR/GPT FAT32 与 ext2 镜像验证 `part/fatls/fatcat/fatwrite/ext2ls/ext2cat/ext2write`、`run vfs` 挂载读取/写入/删除/重命名/建目录/删目录与二次启动持久化
- **外部 ELF / Multiboot modules**:`qemu -kernel ... -initrd program` 直接加载任意静态 ELF,Shell `mods` / `execmod <n> [args...]`;已验证 **Alpine 静态 i386 BusyBox 1.36.1** 可运行 `echo`、`ls /`、`cat /notes.txt`、`pwd`、`id`、`uname -a`、`wc`、`grep`、`head/tail`、`sort`、`sed`、`cut`、`od`、`md5sum`、`stat`、`du`、`date`、`cp/rm/mv/touch`、`free`、`df`、`dd`、`uptime`、`ps`,以及 **BusyBox shell 执行外部 applet 与管道**:`sh -c 'echo hi | cat'`、`sh -c 'ls | wc -l'`
- **RAM 文件系统**:64 文件槽 + 32 目录槽(多级路径),文件数据按页动态分配、单文件上限 3MB,足以存放静态 i386 ELF 与中等规模资源;另有全屏文本编辑器
- **MuOS v1.3 桌面(`desktop`/`gui`)**:文本模式 Win7 风格 GUI(任务栏、开始菜单、窗口 z-order、Calculator),启动 logo 为立体 ASCII 字标
- **像素窗口管理器(`pixel`,ISO/VBE)**:每个窗口独立 32-bit 后备缓冲 + 合成器 + 全屏双缓冲(`fb_blit32`),鼠标拖动标题栏/点击关闭/聚焦置顶、键盘输入到焦点窗口;文本窗口带可拖动滚动条,`Widgets` 窗口提供按钮(Say Hello/Clear Log)、单行输入框(回车发送到 Terminal)、可选择/滚动的列表控件与 **Menu 下拉菜单**;绘制走 8 级裁剪栈(控件视口与任务栏文本均受限);文字用 8×8 字模纵向 2 倍渲染成 8×16,菜单标题使用 2 倍字号(16×16);ESC 返回文本 shell
- **安全与电源**:SMEP(CPUID 可用时置 CR4 bit20)、弱 ASLR(栈顶 0..7 页随机 + `AT_RANDOM` 驱动库加载基址随机)、**uid/gid 凭据与文件权限**(MuFS 元数据保存 owner/mode,open/access 按 rwx 位检查、root 绕过读写)、ACPI FADT 定位与 S5 关机(`poweroff`) / 8042 复位(`reboot`);`run perm` 实测非 root 子进程读 0600 被拒、读 0644 成功
- **90 项内核自检**(启动时自动运行,或 Shell 中输入 `test`)

演进目标见 **[ROADMAP.md](ROADMAP.md)**:以 Linux ABI 兼容(int 0x80 + ELF32,运行静态 i386 Linux 二进制)为主线;NT/Win32 兼容为长期远景。

## 项目结构

```
muos/
├── src/             内核源码(29 个 .c + 3 个 .s)
│   ├── boot.s       Multiboot1 入口(入口=镜像首字节,jmp 跨过内联 multiboot 头)
│   ├── boot_cd.s    El Torito 光盘引导(实模式→VBE 线性帧缓冲→保护模式→搬运内核→跳转)
│   ├── isr_stubs.s  中断/异常/系统调用汇编桩 + Ring3 进入/返回
│   ├── kernel.c     内核主入口,初始化序列
│   ├── fb.c         VBE 线性帧缓冲文本控制台(8×8 字模、居中 80×25 网格)
│   ├── gui.c        像素桌面原型(渐变背景/窗口/任务栏/鼠标箭头,`pixel` 命令)
│   ├── mm.c         mmap 解析 / 位图分配器 / 分页 / 用户沙箱映射
│   ├── kheap.c      内核堆(按需增长的 first-fit)
│   ├── mouse.c      PS/2 鼠标(8042 aux、IRQ12 共享路由、文本光标)
│   ├── rtc.c        CMOS 实时时钟(任务栏 HH:MM:SS)
│   ├── tss.c        TSS(esp0 = Ring3 进入 Ring0 的 8KB 栈)
│   ├── module.c     Multiboot -initrd 模块表/范围(外部 ELF 来源)
│   ├── elf.c        ELF32 加载器(ET_EXEC/ET_DYN、bias、动态重定位、PT_INTERP 解析)
│   ├── syscall.c    int 0x80 分发(stdio + 文件 fd + uname + mmap)
│   ├── user.c       用户地址空间、初始栈/auxv、进入/退出、故障收尸
│   ├── proc.c       进程表、页目录切换、抢占调度、信号、阻塞等待
│   ├── ata.c        ATA PIO 块设备(identify/read/write,28-bit LBA)
│   ├── part.c       MBR/GPT 分区表解析(保护性 MBR → GPT 表项)
│   ├── fat.c        FAT32 读写(8.3 + VFAT 长名、簇链、子目录)
│   ├── ext2.c       ext2 读写(超级块/组描述符/直接块 + 单/双级间接/位图分配)
│   ├── pci.c        PCI 配置空间访问(0xCF8/0xCFC)+ 设备查找
│   ├── net.c        RTL8139/E1000/virtio-net 驱动 + ARP/IPv4/ICMP/UDP/TCP + DHCP + socket 表
│   ├── audio.c      AC'97(82801AA)总线主控 PCM:48kHz 立体声、描述符环、440Hz 测试音
│   ├── apic.c       LAPIC + ACPI MADT + INIT-SIPI-SIPI 启动 AP(ap_boot.s 跳板)
│   ├── usb.c        UHCI 主机控制器 + 控制传输 + HID boot 键盘
│   ├── string.c     freestanding 字符串/内存函数(标准名)
│   ├── fs.c editor.c win7.c shell.c task.c test.c ...(fs:64 文件/3MB,4KB 块)
│   │   editor: 128×79、10KB 存盘缓冲、PgUp/PgDn;win7: z-order/鼠标/RTC
├── user/            Ring3 C 程序(start.s / runtime.c / hello.c / syscall6.s)
│                    linker.ld(ET_EXEC)与 linker_pie.ld(ET_DYN/PIE);
│                    ldmu.c(ld-mu.so 动态链接器)、libmu.c(共享库 libmu.so)、
│                    dyn.c(PT_INTERP + DT_NEEDED 的测试程序)、
│                    tlslib.c(带 TLS 的共享库 libtls.so)、tls.c(TLS 测试)、linker_so/ld 脚本;
│                    hello 演示文件 syscall、uname、mmap、brk、信号、线程、阻塞 poll、PIE、ATA
├── include/         头文件(与 src 配对,muos_ 前缀 include guard)
├── build.ps1        一键构建 / 运行 / ISO / 清理(含用户程序构建与 ELF 嵌入)
├── tools/           构建/测试工具(make_iso.py、qmp_shell.py、test_busybox.py、
│                    test_ata.py、verify_release.py、screendump.py、
│                    make_fs_images.py、test_fs_read.py、test_realso.py、
│                    test_glibc.py、test_wm.py、test_sdk.py、test_mpkg.py、
│                    test_apps.py、test_wasm.py、test_tcc.py、test_tcc_ext.py、
│                    test_repo.py、mkrepo.py、repo_sign.py、repo_demo_key.json、
│                    test_sse.py、test_epoll.py、test_evfd.py、test_sigfd.py、
│                    test_e1000.py、test_virtio.py、test_audio.py、test_smp.py、
│                    test_ioapic.py、
│                    test_uefi.py、test_usb.py)
├── make_iso.py      Python + pycdlib 自制可启动 ISO(位于 tools\make_iso.py)
├── efi/             UEFI(IA32)加载器源码(main.c/efi.h,mingw-w64 编成 BOOTIA32.EFI)
├── setup-tools.ps1  自动下载 NASM / QEMU 到 tools\
├── linker.ld        链接脚本(内核加载到 1MB)
├── run.ps1          构建并启动 QEMU(默认 ISO/VBE,支持 -Kernel/-Disk/-NoBuild)
├── run.bat          双击:构建 + QEMU 快速启动(文本模式)
├── run_iso.bat      双击:构建 + ISO 启动(VBE)
├── clean.bat        清理构建产物
└── CODE_LOGIC.md    代码逻辑详解(启动/中断/内存/用户态/Shell)
```

`tools\` 下的构建/测试脚本随仓库入库;`toolchain\` 与下载的 NASM/QEMU 二进制不入库。

## 快速开始

```powershell
# 环境初始化(自动下载 NASM + QEMU 到 tools\)
.\setup-tools.ps1

# 构建 build\kernel.elf(增量 + 并行,默认按 CPU 核数编译)
.\build.ps1

# 限制并行编译进程数
.\build.ps1 -Jobs 4

# 构建 + QEMU 运行(最快路径,VGA 文本模式);进入 Shell 后输入 run 运行内嵌 Ring3 C 程序
.\build.ps1 -Run

# 构建 + 生成 muos.iso + 光盘启动(VBE 帧缓冲 + 网卡,pixel 桌面需要这条路径)
.\build.ps1 -Iso -Run

# 日常启动脚本(默认 ISO:VBE + RTL8139,pixel 可用;会先做增量构建)
.\run.ps1
.\run.ps1 -Kernel        # 等价于 build.ps1 -Run(无 VBE)
.\build.ps1 -SandboxMB 256 # 用户沙箱改为 256MB(默认 64,>=8 且为 4 的倍数)
.\run.ps1 -Disk          # 额外挂一个 build\ata_disk.img(ATA/MuFS 测试)
.\run.ps1 -NoBuild       # 不构建,直接启动已有产物

# 清理(只删构建产物,工具脚本在 tools\ 下不受影响)
.\build.ps1 -Clean
```

工具查找顺序:PATH → 仓库内 `toolchain\` / `tools\` → 常见安装位置(含 `X:\qemu`)。

双击 / cmd 用的批处理入口(参数直接透传给 `run.ps1`,额外 QEMU 参数放在 `--` 之后):

```bat
run.bat              :: ISO 启动:VBE + RTL8139(`pixel` 可用,默认)
run.bat iso          :: 同上
run.bat kernel       :: QEMU -kernel 快路径(VGA 文本模式)
run.bat disk         :: ISO + build\ata_disk.img(ATA/MuFS 测试)
run.bat nobuild      :: 不重新构建,直接启动
run.bat help         :: 打印机模式列表
run.bat iso -- -monitor stdio   :: 追加 QEMU 参数
run_iso.bat          :: 等价于 run.bat iso
clean.bat            :: 删除 build\ 与 muos.iso(不动工具链)
```

打包发布(版本号取自 `src\shell.c` 的 `MUOS_VERSION`):

```bat
release.bat              :: 构建 ISO → verify_release.py → release\muos-v1.3\ + zip
release.bat nobuild      :: 用现有产物打包
release.bat noverify     :: 跳过 QEMU 冒烟测试
```

输出 `release\muos-v1.3-win32-x86.zip`(含 `muos.iso`、源码、脚本与测试工具)与同名解包目录。

### 自动测试

```powershell
# 通过 QMP 驱动内核 Shell(支持 run/exec 命令,自动等待 exit/fault 标记)
python tools\test_busybox.py "run net" "run tcp" "run dyn" "run tls"
# 以 Intel E1000 网卡启动,验证 DHCP/ICMP/UDP 与 TCP/阻塞 accept
python tools\test_e1000.py
# 以 virtio-net(现代 virtio 1.0 PCI)启动,验证同一套协议栈
python tools\test_virtio.py
# AC'97 音频:播放 440Hz 测试音并校验总线主控 DMA 在推进
python tools\test_audio.py
# -smp 2:ACPI MADT + INIT-SIPI-SIPI 启动 AP,校验 2 CPU 与心跳
python tools\test_smp.py
# -smp 2:外设中断经 I/O APIC(定时器 GSI2、键盘、网卡、ATA)
python tools\test_ioapic.py
# UEFI(OVMF/edk2)启动:BOOTIA32.EFI → GOP/RSDP/内存图 → 内核
python tools\test_uefi.py
# USB:UHCI + HID boot 键盘,校验枚举与按键报告计数
python tools\test_usb.py
# 两次启动验证 ATA 与 MuFS 持久化
python tools\test_ata.py
# MBR/GPT + FAT32(含长名/子目录)与 ext2 读写挂载
python tools\test_fs_read.py
# 真实 musl 动态链接(需 build\alpine\files 下的三个文件,见下文)
python tools\test_realso.py
# 真实 glibc 动态链接(Debian 12 i386 libc6 + coreutils,见下文)
python tools\test_glibc.py
# SDK:用独立目录 + 同一交叉工具链编译并运行一个 MuOS 程序
python tools\test_sdk.py
# 包管理器:mkmpk 打包 → mpkg 安装到 /opt → 重启后运行/列出/卸载
python tools\test_mpkg.py
# 仓库索引:依赖解析 + 整包校验 + 篡改包拒绝
python tools\test_repo.py
# 应用集:把真实 glibc coreutils 作为包安装,重启后无模块直接运行
python tools\test_apps.py
# WASM MVP:手写 hello.wasm 经内置解释器执行(WASI fd_write)
python tools\test_wasm.py
# P5 设备内 tcc:在 MuOS 里编译并运行 C 程序,重启后复现
python tools\test_tcc.py
# 工具链装在 ext2 卷:从 /ext2 运行 tcc,产物也在 ext2 上执行
python tools\test_tcc_ext.py
# 每进程 FPU/SIMD 上下文:两个进程的 SSE 循环被抢占交错后结果仍精确
python tools\test_sse.py
# epoll 子集:create1/ctl(DEL/ADD)/wait 超时、data 标记、EPOLLHUP、fd 复用
python tools\test_epoll.py
# eventfd/timerfd:计数/信号量语义、poll/epoll 就绪、周期定时器
python tools\test_evfd.py
# signalfd:阻塞信号经 fd 读取,poll/epoll 就绪,子进程 kill 唤醒阻塞读
python tools\test_sigfd.py
# kernel + ISO 两条路径的发布冒烟
python tools\verify_release.py
# 启动 ISO、打开 pixel 桌面并抓屏(输出 build\pixel.ppm)
python tools\screendump.py
# 打开 pixel、点击 Widgets 列表/菜单并校验像素(需要 muos.iso)
python tools\test_wm.py
```

`test_busybox.py` 若发现 `build\busybox`(静态 i386 BusyBox ELF)会把它作为 `-initrd` 加载,否则只跑内核 Shell 中的内嵌测试程序。

### 交叉编译器

Windows 的 MinGW gcc 面向 PE 格式,不能编译裸机内核,需要 `i686-elf-gcc`:

1. 从 https://github.com/lordmilko/i686-elf-tools/releases 下载 `i686-elf-tools-windows.zip`
2. 解压到仓库根目录的 `toolchain\`(build.ps1 会自动找到),或解压到任意目录后加入 PATH

### 手动构建(等价命令)

```powershell
nasm -f elf32 src\boot.s -o build\boot.o
nasm -f elf32 src\isr_stubs.s -o build\isr_stubs.o
i686-elf-gcc -m32 -ffreestanding -O2 -g -Wall -Wextra -fno-exceptions -fno-stack-protector -nostdinc -Iinclude -fno-tree-loop-distribute-patterns -c src\kernel.c -o build\kernel.o
i686-elf-gcc -nostdlib -T linker.ld -Wl,--no-warn-rwx-segments build\boot.o build\isr_stubs.o build\*.o -o build\kernel.elf
qemu-system-i386 -kernel build\kernel.elf -m 256M
```

## 编写 MuOS 程序(SDK)

`sdk\` 是不依赖内核源码树的最小开发包:同一套 `i686-elf-gcc` 交叉工具链、`int 0x80` 封装头、链接脚本与示例。

```powershell
# 编译 sdk\examples\hello.c -> build\sdk\hello.elf
.\sdk\build.ps1 -Example hello
python tools\test_sdk.py     # 作为 -initrd 模块启动并校验输出/argv/退出码
```

SDK 产物是经典 i386 Linux ET_EXEC(0x08048000),因此也能直接被 `execmod`、`/fat` 或 MuFS 中的 `exec` 运行。当前 SDK 只含最小 syscall 封装;后续的 ports 与 WASI 运行时都会构建在它之上。

## 包管理(mpkg)

`sdk/examples/mpkg.c` 是运行在 MuOS 上的包管理器,配套 `tools/mkmpk.py` 在宿主侧打包:

```powershell
python tools\mkmpk.py build\pkgroot build\pkg\hello-1.0.mpk hello-1.0
python tools\test_mpkg.py     # 安装 → 运行 → 重启 → 列出/查看/卸载
```

- 包格式 **MPK1 v2**:56 字节包头(magic/版本/条目数/**包名**/**安装前缀**)+ 每项 64 字节(48 字节相对路径、大小、权限、FNV-1a 校验)+ 文件数据。
- 安装布局:`<root><prefix>/<path>`;默认前缀 `/opt/<name>`,`mkmpk.py ... name /` 可装系统包(如 glibc 运行时到 `/lib`),`/opt/<name>` 避开只读虚拟 `/usr/bin`;清单写到 `/pkg/<name>.list`。
- `mpkg install/list/info/remove [root]` 的 `root` 可指向 `/ext2` 等挂载点。
- 测试覆盖:安装 4 项、从 `/opt/hello-1.0/bin/hello` 运行、重启后仍可运行、`list/info/remove` 生效、清单删除后 `info` 返回未安装。

### 仓库索引、依赖与校验

`tools/mkrepo.py` 扫描目录里的 `.mpk` 生成文本索引 `MREPO2`(包名/版本/大小/整包 FNV-1a/前缀/依赖/文件名),版本取自文件名(`dep-1.2.mpk` → 1.2);`tools/repo_sign.py` 再用 **RSA-2048 + SHA-256(PKCS#1 v1.5)** 签名,输出 `MREPO3`:

```powershell
python tools\mkrepo.py build\repo\pkg build\repo\pkg\repo.idx app=dep>=1.0
python tools\repo_sign.py build\repo\pkg\repo.idx build\repo\pkg\repo.idx
python tools\test_repo.py    # 验签 → 搜索 → 依赖选最高版本 → 拒绝篡改
```

```text
execmod 0 repo /lib/repo.idx   → MPKG-REPO-OK 5   (RSA 验签通过)
execmod 0 search               → dep 1.0 / dep 1.1 / app 1.0 ...
execmod 0 install app          → MPKG-OK dep(1.1)→ MPKG-OK app → MPKG-INSTALLED app
execmod 0 install needs-new    → MPKG-BAD: unsatisfied dep>=9.0
execmod 0 install bad          → MPKG-CHECKSUM bad          (归档被改)
execmod 0 repo /lib/repo-bad.idx → MPKG-BAD: repo format/signature (索引被改)
```

- **签名锚点**:公钥模数 `RSA_PUB_N_HEX` 编译进 `mpkg`,索引只携带签名,因此篡改者无法用自造密钥重新签名。`mpkg` 内置 SHA-256 与 Montgomery 乘法的 2048 位模幂(`e=65537`,16 次平方 + 1 次乘)完成验签。
- **演示密钥**:`tools/repo_demo_key.json` 是随仓库提交的**测试专用**私钥(便于复现测试,绝不可用于真实环境);部署时用 `repo_sign.py <in> <out> <your-key.json>` 签名并把新模数写进 `RSA_PUB_N_HEX` 后重编 `mpkg`。
- 依赖语法:`name`、`name>=1.0`、`name>1.0`、`name<=1.0`、`name<1.0`、`name=1.0`;解析时在同名条目里选满足约束的**最高版本**。
- `install <name>` 与 `.mpk` 文件名区分:带 `.mpk` 走直接安装,否则走索引解析 + 递归依赖(深度上限 8)。
- 安装前校验整包大小与 FNV-1a;索引与归档都在索引所在目录下解析,`-initrd` 的 `/lib/repo.idx` + `/lib/*.mpk` 即可组成一个仓库,启动时自动尝试加载 `/lib/repo.idx`。`MREPO2`(HMAC-SHA256)仍兼容。
- 尚未实现:复杂版本区间求解(交集/冲突回溯)、多仓库合并/优先级、密钥轮换与吊销、对每个 `.mpk` 单独签名(当前签名覆盖索引条目,归档仍由索引里的 FNV 校验)。

## 应用集(真实 glibc coreutils 作为包)

`tools/test_apps.py` 把 Debian 12 i386 的 **glibc 运行时**(`ld-linux.so.2` + `libc.so.6`,前缀 `/`)和 **coreutils 子集**(`echo cat pwd uname head wc true false`,前缀 `/opt/coreutils`)打成两个 `.mpk`,安装进 MuFS 后直接运行:

```text
execmod 0 install /lib/glibc-runtime.mpk
execmod 0 install /lib/coreutils.mpk
exec echo APPS-OK        → APPS-OK
exec cat /notes.txt      → MuOS v1.3 - x86 Microkernel ...
exec head -n 1 /notes.txt
exec uname -a
```

- 重启后**不再需要任何 `-initrd` 模块**:内核从 MuFS 的 `/lib/ld-linux.so.2` 解析 `PT_INTERP`,glibc 再从 `/lib/libc.so.6` 链接。
- `exec` 现在支持多个参数(`head -n 1 file`)并对裸命令名做 PATH 查找:先 `bin/<name>`,再遍历 `/opt/<pkg>/bin/<name>`。
- `test_apps.py` 校验两个包安装、`echo/cat/head/wc/uname` 输出、第二次启动无模块仍可运行。

## WASM MVP

`sdk/examples/wasm.c` 是用户态 WebAssembly 解释器,`tools/mkwasm.py` 生成一个 427 字节的测试模块:

```powershell
python tools\test_wasm.py     # HELLO-WASM / LOOP-OK / FLOAT-OK / INDIRECT-OK / I64-OK / ALL-OK
```

- 段:type/import/function/**table**/memory/export/**elem**/code/data。
- 指令:i32/i64 算术/比较/移位/取余(含 64 位除法与取余的手写实现,避免 `-nostdlib` 下的 libgcc 辅助函数),`local.get/set/tee`,load/store(含 i64/f32/f64),`call`、**`call_indirect`**(经 MVP 函数表)、`select`、`drop`。
- 控制流:**block/loop/if/else/br/br_if/br_table/return**;分支把值栈回退到帧入口高度(不跟踪块结果类型)。
- 浮点:f32/f64 的 const/load/store、比较、abs/neg/ceil/floor/trunc/nearest/**sqrt**(牛顿迭代,不依赖 libm)、四则、min/max/copysign,以及 `i32.trunc_f*`、`i64.trunc_f*`、`f*.convert_i32/i64`、`i32.wrap_i64`、`i64.extend_i32`、promote/demote、reinterpret。
- 唯一导入 `wasi_snapshot_preview1.fd_write`,直接映射到 MuOS 的 `write`;单页 64KB 线性内存。
- 尚未支持:SIMD、bulk memory、多页内存增长、WASI 文件预打开、JIT。

## P5:设备内 tcc(在 MuOS 上编译 C)

`tools/test_tcc.py` 把 Debian i386 的 **tcc 0.9.27**(二进制 + `libtcc1.a` + 自带头文件)与 glibc 运行时打成包,装进 MuFS,然后在 MuOS 里编译并运行程序:

```text
exec /opt/tcc/bin/tcc -B/opt/tcc/lib/tcc -nostdlib -o /tcc-hello /opt/tcc/share/hello.c
exec /tcc-hello          → TCC-ON-DEVICE-OK
```

- `-B` 指向包内库目录(含 `libtcc1.a` 与 `include/`),`-nostdlib` 编译无 libc 的 freestanding 程序。
- 示例源码用内联 `int $0x80` 直接 `write`/`exit`,入口 `_start`。
- **SDK 头文件与多文件编译**:包内附带 `sdk/include/muos.h`(`-B` 目录下的 `include/`),两份源码 `m1.c`(包含 `muos.h`、调用 `helper()`)/`m2.c`(实现 `helper()`)由一次 `tcc -o /tcc-multi m1.c m2.c` 编译并链接,运行输出 `TCC-MULTI-OK`。
- 第二次启动无任何 `-initrd` 模块:既运行上次编出的 `/tcc-hello`,也重新编译 `/tcc2` 并运行。
- 物料获取(需联网):`tcc_0.9.27+git20200814.62c30a4a-1_i386.deb`(deb.debian.org `pool/main/t/tcc/`),解出 `usr/bin/tcc`、`usr/lib/i386-linux-gnu/tcc/{libtcc1.a,include/*}` 到 `build/tcc/root`;`tools/test_tcc.py` 会自动组包。
- 选包注意:Debian 13 的 tcc 依赖 `GLIBC_2.38`,必须用 bookworm 版本(`0.9.27+git20200814...-1`),运行时还需 `/lib` 下 `libm.so.6`、`libpthread.so.0`、`libdl.so.2`。

**工具链放到 ext2**:`tools/test_tcc_ext.py` 用 `mpkg install ... /ext2` 把同一个 tcc 包(前缀 `/t`)装到挂载的 ext2 卷,再直接从外部卷执行:

```text
exec /ext2/t/bin/tcc -B/ext2/t/lib/tcc -nostdlib -o /ext2/h /ext2/t/h.c
exec /ext2/h             → TCC-ON-DEVICE-OK
```

内核 `exec` 遇到 `fat/...`、`ext2/...` 时用 4MB 内核暂存区读入整文件后按同一 ELF 装载路径运行(`kfree` 归还),因此 MuFS 只保留 glibc 运行时,编译器和头文件都可以放在大容量的外部卷上。`tools/qmp_shell.py` 的 `run_checked` 会回读 Shell 的 `[cmd]` 串口回显,校验整行键入手无误(丢失按键时用退格清行重打),这是长命令能在 QEMU 里稳定测试的前提。

## 两条启动路径

| 路径 | 入口 | 说明 |
|------|------|------|
| QEMU `-kernel` | Multiboot1 头 | QEMU 直接加载 ELF,boot.s 传 magic/mb_info 给 kernel_main |
| 光盘 `-cdrom` | El Torito → boot_cd.s | 自研引导扇区:实模式 → A20 → **VBE 800x600x32 线性帧缓冲** → 平坦 GDT → 保护模式 → 拷贝 flat kernel 到 0x100000 → 跳转 |
| UEFI(OVMF/edk2 IA32) | `BOOTIA32.EFI` → efi/main.c | GOP 帧缓冲 + EFI 内存图 + RSDP → 退出 boot services → 转成 Multiboot info → 拷内核到 0x100000 → 按 Multiboot 约定跳转 |

**布局约束**:内核入口 `start` 必须位于镜像第一个字节(boot.s 用 `jmp real_start` 跨过内联的 multiboot 头)。ISO 路径把 flat binary 拷到 0x100000 后直接跳过去,若 multiboot 头排在最前就会把魔数当指令执行。Multiboot1 规范只要求头在镜像前 8KB 内,`jmp` 跨头方案同时满足两条路径。

### UEFI 启动

`build.ps1` 用 mingw-w64(PE 目标)把 [efi/main.c](file:///e:/github/muos/efi/main.c) 编成 `build\esp\EFI\BOOT\BOOTIA32.EFI`,内核 flat image 以二进制块嵌入其中。加载器:

- 通过 `LocateProtocol(EFI_GRAPHICS_OUTPUT_PROTOCOL)` 取当前模式,把帧缓冲基址/分辨率/pitch 写进 `0x6F00` 的 `VBE1` 描述符(与 boot_cd.s 同一布局),内核因此照常启用像素帧缓冲
- 从 ConfigurationTable 取 ACPI RSDP,写到 `0x6F20`(`acpi.c` 会先验证签名再使用,BIOS 路径的垃圾值不会误判)
- `GetMemoryMap` → `ExitBootServices` → 把 EFI 描述符转换成 Multiboot mmap(写 `0x72000`,info 在 `0x70000`),再把内核拷到 `0x100000`,EAX=0x2BADB002、EBX=mb_info,并按 Multiboot 约定跳转
- 日志直接写 COM1;QEMU 用 `edk2-i386-code.fd` + 可写 vars 盘,ESP 用 `-drive file=fat:rw:build/esp` 合成,`build\esp\startup.nsh` 自动启动 loader

```powershell
python tools\test_uefi.py    # edk2 IA32 + BOOTIA32.EFI:GOP/RSDP/内存图 → 内核 90 项自检 + 网络
```

UEFI 构建需要 `x86_64-w64-mingw32-gcc/gcc-objcopy`(w64devkit 即可,`-m32` 输出 i386 PE);缺失时 build.ps1 只跳过 EFI 加载器。

**Higher-half**:内核链接在 0xC0100000、物理装载在 0x100000(`AT(ADDR - 0xC0000000)`),ELF 入口 `entry_phys = 0x100000`。`boot.s` 在关分页的物理地址上先建自举页目录(identity 0..8MB + `PDE[768]` 映射物理 0..4MB),打开分页后用绝对地址跳到高半区;`mm_init` 再把**物理 RAM 全量 identity 映射**,并只把前 16MB 别名到 `0xC0000000`(内核镜像/BSS 足够,高窗口其余部分留给内核堆)。物理内存上限 **3GB**(identity 与 higher-half 空间的分界),QEMU `-m 2G`/`-m 3G` 实测启动与 90 项自检通过。

ISO 路径的引导器自建一个最小 Multiboot info(位于 `0x5600`):先用 BIOS `INT 15h/AX=E820` 收集物理内存图(最多 24 项,按 Multiboot entry 格式写到 `0x5800`),再填 `flags=MEM|MMAP`、`mem_lower/mem_upper`、`mmap_length/mmap_addr`,最后把 EBX 指向该结构。因此 ISO 路径与 `-kernel` 路径使用同一套 E820 解析;只有 BIOS 不支持 E820 时才回退 `mem_upper=32MB`。ISO 引导同时用 BIOS `INT 10h`(VBE 4F00/4F01/4F02)设置线性帧缓冲,并把模式描述符留在 `0x6F00`;内核启动后映射这段显存,把 80×25 文本网格(8×8 字模纵向放大 2 倍)居中画到 800×600。`-kernel` 路径没有 VBE,继续用 VGA 文本模式(两条路径共用同一套 `vga_*` 接口)。

## Ring3 用户程序

内核启动时把 `user/hello.c` 编译成静态 ELF32(i386,链接地址 `0x08048000`),再作为二进制块嵌进内核镜像。Shell 中输入:

```text
muos> run                 # 运行内核内嵌的 hello
muos> exec hello.elf      # 从 RAM FS 读取并运行同一个 ELF
muos> run at              # *at 族测试:mkdirat/openat/fstatat64/renameat/unlinkat
muos> run append          # O_APPEND 追加写 + fcntl(F_GETFL/F_SETFL) + 只读 fd 拒写 + 3MB 容量短写
muos> run rand            # getrandom(355) 与 /dev/urandom 随机源、非法 flags 拒绝
muos> run mmapfile        # 文件 mmap + MAP_SHARED/msync + mprotect(PROT_NONE/未映射页)/munmap、truncate/chmod/fsync/getrlimit、/proc/self/maps VMA 校验
muos> run poll            # poll/select/pselect6/ppoll 就绪语义测试
muos> run extra           # nanosleep/readlink/chown/getrusage/times 测试
muos> run p1              # 目录 rename/fd 生命周期/poll HUP/waitid 测试
muos> run sig             # 信号:handler+sigreturn、阻塞掩码、SIGTERM/SIGKILL 默认动作
muos> run thread          # clone(CLONE_VM) 两个线程共享全局变量,waitpid 回收
muos> run futex           # futex WAIT/WAKE/REQUEUE/ETIMEDOUT + robust list 退出清理
muos> run abi             # prctl/madvise/fadvise64/affinity/tkill/tgkill/sched_yield + nonblock/CLOEXEC/mremap/mincore/clock_nanosleep/getcpu
muos> run blkpoll         # 真阻塞 poll:子进程写管道唤醒 / PIT 超时唤醒
muos> run pie             # ET_DYN(PIE) 镜像:内核 bias + R_386_RELATIVE 重定位
muos> run dyn             # 动态链接:PT_INTERP + 共享库 libmu.so(DT_NEEDED/符号解析)
muos> run tls             # 静态 TLS:initial-exec(TPOFF)+ global-dynamic(__tls_get_addr)
muos> run perm            # uid/gid 与文件权限:非 root 读 0600 被拒、读 0644 成功
muos> run net             # 网卡:raw ICMP echo + UDP DNS 查询(QEMU -nic user,model=rtl8139|e1000|virtio-net-pci)
muos> run tcp             # TCP:双连接回显 + getsockname/getpeername + listen/accept 自连接 + socketpair(8KB/写满阻塞)/msghdr/shutdown/非阻塞 socket
muos> sound               # AC'97 播放 440Hz 测试音(sound off 停止,sound info 诊断)
muos> cpus                # SMP:LAPIC/IOAPIC 地址、AP 数量与心跳
muos> usb                 # USB:UHCI 设备、HID 键盘与报告计数
muos> pixel               # 像素窗口管理器(仅 ISO/VBE):拖动/聚焦/关闭、滚动条、按钮/输入框/列表/下拉菜单、双缓冲合成
muos> run fsata           # MuFS 持久文件:创建/写/fsync/回读(重启后 run fsread)
muos> run ata             # /dev/hda 写入并回读 PERSIST-DATA
muos> disk                # ATA 型号、扇区数与 MuFS generation
muos> part                # 打印 MBR/GPT 分区表(起始 LBA/扇区数/类型)
muos> fatls /             # 只读 FAT32 目录(8.3 + VFAT 长名/子目录)
muos> fatcat /HELLO.TXT   # 读取 FAT32 文件
muos> fatwrite /NEW.TXT OK # 创建/覆盖 FAT32 文件(8.3 名,写穿)
muos> ext2ls /            # 列 ext2 目录
muos> ext2cat /hello.txt  # 读取 ext2 文件(直接块 + 单/双/三级间接)
muos> ext2write /NEW.TXT OK # 创建/覆盖 ext2 文件(位图分配 + 目录项插入)
muos> ls /fat             # 挂载的 FAT32 卷(读写)
muos> cat /fat/HELLO.TXT  # 通过 VFS 路径读取分区文件
muos> ls /ext2            # 挂载的 ext2 卷(读写)
muos> run vfs             # 挂载卷 open/read/write/stat/getdents 验证(含 ext2 300KB 双间接读、512KB 双间接写)
muos> poweroff            # ACPI S5 关机(无 FADT 时用 QEMU 0x604/0xB004 端口)
muos> run fault           # 故意写 0xC0000000,验证用户态 Page Fault 只杀进程
muos> run nullpage        # 零页不可映射:mmap(0) 失败、子进程解引用 NULL 以 139 退出
```

hello 演示:CS 寄存器(确认 0x1B)、argc/argv、C 计算、brk 堆、`uname`、RAM FS 打开/读取/创建/写入/回读、匿名 `mmap`、键盘 `read`、正常 `exit`;`run at` 另外验证以目录 fd 为基准的 `*at` 路径解析,`run append` 验证 `O_APPEND` 追加、`fcntl` 标志切换、只读 fd 拒写与 64KB 容量下的短写(70KB 写入返回 65536),`run nullpage` 验证零页不可映射(NULL 解引用只杀子进程),`run rand` 验证 `getrandom(355)` 与 `/dev/urandom`,`run mmapfile` 验证文件映射、`MAP_SHARED`+`msync` 写回、`mprotect`(`PROT_NONE` 读写违规、对未映射页先缺页再施加保护)/`munmap`、截断/同步/限额调用,以及 `mmap/mprotect/munmap` 后 `/proc/self/maps` 的输出随地址空间 VMA 表更新,`run poll` 验证 pipe/stdio 的读写就绪位,`run extra` 验证睡眠、资源统计与所有权调用,`run p1` 验证目录改名、打开后 unlink、pipe HUP、超时等待与 `waitid`。`run sig/thread/blkpoll` 覆盖 P2 的进程模型,`run futex` 验证 `futex(240)` 的 WAIT/WAKE、值不匹配 `EAGAIN`、超时 `ETIMEDOUT`、`REQUEUE` 把等待者迁移到第二个地址并唤醒,以及线程退出时按 robust list 清零仍持有的锁字并唤醒等待者(`set/get_robust_list`);`run abi` 覆盖 `prctl/madvise/fadvise64/affinity/tkill/tgkill/sched_yield/O_NONBLOCK/FD_CLOEXEC/mremap/mincore/clock_nanosleep/clock_getres/getcpu`,`run pie` 覆盖 P3 的 ET_DYN 装载,`run dyn` 覆盖 P3 的动态链接(PT_INTERP → ld-mu.so → libmu.so),`run tls` 覆盖静态 TLS(主程序 local-exec、库 initial-exec 与 global-dynamic `__tls_get_addr`),`run ata` 覆盖 P4 的 ATA 块设备(配合 `build/test_ata.py` 做两次启动的持久化验证),`run net` 覆盖 P4 的网卡与 socket ABI(ICMP ping + UDP DNS),`run tcp` 覆盖 TCP 握手/双连接回显/真实 socket 名/非阻塞 connect+`poll(POLLOUT)`/accept 自连接/AF_UNIX socketpair(2KB 大块收发、8KB 写满阻塞与唤醒、socket `poll` 就绪、`fcntl` 非阻塞)/msghdr 收发/`shutdown(SHUT_WR)` 半关闭后对端读 EOF,`run baccept` 覆盖阻塞 accept(子进程延迟连接时父进程让出 CPU,由握手事件唤醒),`pixel` 启动像素窗口管理器(仅 ISO 路径;四个窗口、拖动/关闭/聚焦、滚动条、按钮/输入框/列表/下拉菜单、裁剪栈、任务栏与鼠标箭头)。

- 用户地址空间固定为 `0x08048000` 起 **64MB(构建期可配)**的**虚拟**窗口(经典 Linux i386 ET_EXEC 地址),每个进程拥有**私有页目录**,但**不再预分配整块物理内存**:页目录初始只映射只读 sigreturn trampoline,其余页在首次访问时由缺页处理分配零页(按需分页);调度器切换 CR3 即可切换进程。fork 用页级 COW 共享已有物理页,exec 前释放全部用户页再按新镜像重新缺页装入。
- 进入 Ring3 使用 TSS.esp0 切换内核栈;`int 0x80`(DPL3 门)按 Linux i386 ABI 分发(eax=号,ebx/ecx/edx 传参);Ring3 进程可被 IRQ0 抢占,`wait4/waitid/poll/read` 阻塞时让出 CPU;退出/故障时若无其他可运行进程则恢复 `user_enter` 保存的内核上下文返回 Shell。
- 已实现调用(按用途分组):
  - 进程/stdio:`exit(1)`、`exit_group(252)`、`fork(2)`、`vfork(190)`、`clone(120,支持 CLONE_VM/FILES/SIGHAND/THREAD/SETTLS/PTID/CTID)`、`waitpid(7)`、`wait4(114)`、`waitid(284)`、`execve(11)`、`pipe(42)`、`pipe2(331)`、`poll(168)/ppoll(309,阻塞)`、`select(82)`、`_newselect(142)`、`pselect6(308)`、`kill(37,真实投递)`、`getpid(20)`、`getppid(64)`、`gettid(224)`、`setpgid/getpgrp/setsid/getpgid/getsid`、`read(3)`、`write(4)`、`readv(145)`、`writev(146)`、uid/gid 及其 32 位变体(24/47/49/50、199-202)、`getgroups(80/205)`;`close(6)` 可关闭 0/1/2
  - 信号:`signal(48)`、`sigaction(67)`、`rt_sigaction(174)`、`sigprocmask(126)`、`rt_sigprocmask(175)`、`sigsuspend(130)/rt_sigsuspend(179)`、`sigreturn(119)/rt_sigreturn(173)`、`alarm(27)`;pending/blocked 位图 + handler + 默认终止动作
  - 同步/杂项:`futex(240,WAIT/WAKE/WAIT_BITSET/WAKE_BITSET/REQUEUE/CMP_REQUEUE)`、`sched_yield(158)`、`set/get_robust_list(311/312,退出时按 robust list 清零锁字并唤醒)`、`prctl(172)`、`sched_set/getaffinity(241/242)`、`madvise(219)`、`fadvise64(250)`、`tkill/tgkill(238/270)`
  - 文件/目录:`open(5)`、`close(6)`、`lseek(19)`、`llseek(140)`、`sendfile(187/239)`、`dup(41)`、`dup2(63,含 stdio 重定向)`、`fcntl(55/221)`、`access(33)`、`getcwd(183)`、`chdir(12)`、`mkdir(39)`、`rmdir(40)`、`unlink(10)`、`rename(38)`、`chmod(15)`、`fchmod(94)`、`chown(16)/lchown(182)/chown32(212)/lchown32(198)`、`fchown(95/207)`、`fchownat(298)`、`truncate(92/193)`、`ftruncate(93/194)`、`fsync(118)`、`fdatasync(148)`、`sync(36)`、`readlink(85)`;`*at` 族 `openat(295)`、`mkdirat(296)`、`fstatat64(300)`、`unlinkat(301,含 AT_REMOVEDIR)`、`renameat(302)`、`readlinkat(305)`、`fchmodat(306)`、`faccessat(307)`
  - 目录/元数据:`getdents(141)`、`getdents64(220)`、`stat/lstat/fstat(106-108)`、`stat64/lstat64/fstat64(195-197)`、`statx(383)`、`statfs/fstatfs(99/100)`、`statfs64/fstatfs64(268/269)`;`utimes(271)`、`futimesat(299)`、`utimensat(320)` 校验路径后返回成功(时间戳暂未持久化)
  - 内存/其他:`brk(45)`、`old_mmap(90)`、`mmap2(192)`、`munmap(91)`、`mremap(163)`、`mprotect(125)`、`msync(144)`、`mincore(218)`、`getrandom(355)`、`clock_getres(266)`、`clock_nanosleep(267)`、`getcpu(318)`、`uname(122)`、`sysinfo(116)`、`set/get_thread_area(243/244)`、`modify_ldt(123,ENOSYS)`、`getrlimit(76)/ugetrlimit(191)/setrlimit(75)/prlimit64(340)`、`nanosleep(162)`、`times(43)`、`getrusage(77)`、`time(13)`、`gettimeofday(78)`、`clock_gettime(265/403)`
  - 设备:`/dev/hda`(ATA PIO 块设备,`read/write/lseek/fstat` 与 `S_IFBLK` 语义),`/dev/null|zero|urandom|random|console`
  - 未知调用返回 `-ENOSYS` 并在串口记录编号,便于用真实二进制驱动后续补齐。
- fd 表统一管理 0..10:`0/1/2` 初始为 stdin/stdout/stderr,`dup/dup2` 可把任意文件/设备 fd 重定向到 0..2(或反之);文件 fd 映射 RAM FS 槽位并维护字节偏移,目录 fd 保存绝对路径与目录项序号。文件槽位带引用计数:`unlink` 后数据保留到最后一个 fd 关闭,`dup/fork` 快照都会计数;每条 fd 记录还保存打开标志与描述符标志:`O_APPEND` 写入从 EOF 开始,`O_NONBLOCK` 使 console/pipe 读写立即返回 `EAGAIN`,`fcntl(F_GETFL/F_SETFL)` 可读取/切换,`FD_CLOEXEC` 在成功 `execve` 后自动关闭,`FILE/EXT` 按 `O_ACCMODE` 拒绝越权读写。
- `mmap` 支持匿名与文件映射:匿名走沙箱 bump 区;文件映射把 RAM FS/`/proc` 快照内容按页拷入沙箱并零填充尾部,`old_mmap` 偏移按字节、`mmap2` 偏移按页;`MAP_FIXED` 在沙箱范围内允许覆盖(动态加载器可自行选址)。**`MAP_SHARED` 写回**已实现:`msync(144)`、`munmap` 或进程退出时把映射页写回文件(受 `fs_write_at` 的 64KB 上限约束);`munmap` 真正释放页帧/交换槽;`mprotect` 支持 `PROT_NONE`(读写都按违规故障杀掉进程,PTE bit10)与只读保护(PTE bit9),未映射页先由缺页处理建立零页再施加保护。地址空间同时维护一张按 start 排序的 VMA 表(24 项,记录范围/保护位/MAP 标志/文件偏移):fork 复制、`CLONE_THREAD` 共享、`execve` 清空,mmap/mremap/munmap 与 mprotect 均更新它,`/proc/<pid>/maps` 直接由该表生成。
- 动态链接:`PT_INTERP` 镜像由内核只映射段(不自行重定位),再把解释器 `ld-mu.so` 映射到 `0x08200000`、以 auxv 的 `AT_PHDR/AT_ENTRY/AT_BASE` 传给用户态链接器;`ld-mu.so` 按 `DT_NEEDED` 从 `/lib` 读 `.so`(SysV `.hash` **与 `.gnu.hash`** 均可解析符号)、应用 `R_386_RELATIVE/32/PC32/GLOB_DAT/JMP_SLOT/COPY/IRELATIVE`,最后跳到 `AT_ENTRY`。`run dyn` 会先把内嵌的 `ld-mu.so`/`libmu.so` 写入 MuFS 再运行(其中 libmu.so 使用 GNU hash 构建,用来覆盖 `.gnu.hash` 路径);解释器路径优先取 MuFS,缺失时回退到内嵌 blob。
- 静态 TLS(i386 变体 II):`ld-mu.so` 解析每个对象的 `PT_TLS`,在 `0x08780000` 的 TLS 区按“主程序最靠近 TP、其余库向下排列”布局,复制 `.tdata`、清零 `.tbss`,把自指针写入 `gs:0` 并通过 `set_thread_area(243)` 设置 GDT 槽 6、加载选择子 `0x33`。支持 `R_386_TLS_TPOFF/IE/GOTIE/LE/IE_32/LE_32/TPOFF32`(负偏移)与 `R_386_TLS_DTPMOD32/DTPOFF32`,并提供 `%eax` 传参约定的 `__tls_get_addr` 入口;`run tls` 实测 initial-exec 与 global-dynamic 两种模型(`TLS-OK`)。符号版本化:解析 `DT_VERSYM/DT_VERDEF/DT_VERNEED`,按 `verneed` 的版本名筛选提供者、隐藏版本位(`0x8000`)生效;自研 `.so` 无版本表时按未版本化兼容。真实 musl(见下节)与**真实 glibc 2.36**(Debian 12 i386,`tools/test_glibc.py`)都已端到端跑通。
- 网络:`pci.c` 用 0xCF8/0xCFC 枚举,`net.c` 先试 RTL8139(10EC:8139),找不到再试 Intel E1000(8086:100E);RTL 路径轮询 ISR 处理 32K RX 环与 4 个 TX 描述符,E1000 路径把 BAR0(128KB)以 uncached 方式映射到 `0xE0000000`、用 16 项 RX / 8 项 TX 描述符环(2KB 缓冲,描述符地址经 `mm_virt_to_phys`)与 EEPROM 读取 MAC,轮询描述符 DD 位收发;两种驱动共享同一套协议栈。实现了 ARP 缓存/请求应答、IPv4 收发与校验和、ICMP echo 应答、UDP、**DHCP 客户端**(DISCOVER/OFFER/REQUEST/ACK,开机自动配置 10.0.2.x,失败时回退静态 10.0.2.15)以及**TCP**(SYN/SYN-ACK/ACK 握手、PSH 数据、FIN/ACK 关闭、**8 段发送队列 + 队列头 RTO 重传/指数退避**、**慢开始 + CUBIC 拥塞避免(整数实现,C=0.4/beta=0.7)**、**接收端乱序重排队列(4 段,按 rcv_nxt 连续推进)**、**对端通告窗口跟踪**、**SACK 选项(发送队列记分板,重传跳过已确认收到的段)**、**时间戳选项(TSval/TSecr 协商与回显)**、**零窗口 persist 探测(1 字节探针,不缩窗、不放弃连接)**)和 127.0.0.1 回环;内核内置 port 7 echo 服务用于自测。socket ABI 提供 `socket/bind/connect/listen/accept/send/recv/sendto/recvfrom/shutdown/getsockname/getpeername`(以及旧式 `socketcall(102)`),并补充 **`socketpair`(AF_UNIX 内核内成对收发队列,8KB 环形缓冲,无需网卡)**、**`sendmsg/recvmsg`(iovec 聚合/散射)** 与 **`getsockopt/setsockopt`(SO_TYPE/SO_ERROR/SO_RCVBUF/SO_SNDBUF/TCP_NODELAY)**,fd 16–23 对应 8 个 socket 槽;`run net` 实测 ICMP ping 与 UDP DNS,`run tcp` 实测两条并发连接的握手/回显、真实 `getsockname/getpeername`、`bind/listen/accept` 自连接的双向收发,以及 `socketpair`+`getsockopt`+`sendmsg/recvmsg`+`shutdown(SHUT_WR)`(`shutdown` 让 AF_UNIX 对端在排空后读 EOF,`close` 也置对端 EOF 标记);8KB 环满时 `send` 阻塞,对端 `recv` 腾出空间后由内核替阻塞方完成发送并唤醒;socket fd 支持 `poll/select` 就绪(数据/空间/EOF-HUP)与 `fcntl(F_GETFL/F_SETFL)` 的 `O_NONBLOCK`(TCP 窗口满时 send、非阻塞 connect 返回 `EINPROGRESS` 并在握手后由 `poll(POLLOUT)` 报告就绪);启动时另跑一次纯内存乱序重排自检(`TCP-REORDER-OK`)、CUBIC 参数/曲线自检(`TCP-CUBIC-OK`),以及 SACK 记分板与时间戳协商自检(`TCP-SACK-OK`/`TCP-TS-OK`)。DHCP 等待期间每个时钟 tick 让出 CPU(`sti; hlt; cli`),让 QEMU 主循环/slirp 能处理报文。`-nic user,model=rtl8139`、`model=e1000` 或 `model=virtio-net-pci` 均可启用;网卡默认走 **IRQ 模式**(读 PCI 配置 0x3C 的 interrupt line,handler 只置位并屏蔽线路,下一时钟 tick 收包后解屏蔽;无可用线路时回退每 tick 轮询),串口打印 `[net] IRQ line N enabled` 与首次投递确认;`tools/test_e1000.py`/`tools/test_virtio.py` 分别验证两代驱动的 `NET-OK`/`TCP-OK`/`BACC-OK` 与中断投递。
- 音频:Intel 82801AA AC'97(QEMU `-device AC97`,`8086:2415`),BAR0 为混音器、BAR1 为总线主控;冷复位后轮询 `GLOB_STA` 的 primary-codec-ready,设置主音量/PCM 输出 0dB 与 48kHz 采样率,32 项描述符表指向 64KB 静态缓冲并循环播放 440Hz 方波;总线主控到达 LVI 会置 DCH 停住,`audio_tick()` 在 100Hz tick 中检测并重新挂环。`sound` 播放、`sound off` 停止、`sound info` 打印 CR/SR/CIV/PICB;`tools/test_audio.py` 用两次采样证明 DMA 位置推进且无 DCH/FIFO 错误。
- SMP/APIC:`smp_init` 解析 ACPI MADT(LAPIC 基址、首个 I/O APIC、启用 CPU 的 APIC id、IRQ Source Override),把 LAPIC 以 uncached 映射并写 SVR 打开;此后对每个 AP 用 INIT-SIPI-SIPI 启动,`ap_boot.s` 跳板(物理 0x8000,参数块 0x7F00)从实模式切到保护模式、装载内核 CR3 并跳到高半区 `ap_entry`;**AP 装载内核 IDT、开启本地 LAPIC、运行 periodic LAPIC 定时器(向量 0x40)后 `sti; hlt` 空闲**,`cpus` 显示每 AP 的 spin/tick;**外设中断改由 I/O APIC 投递**:按 GSI(IRQ0→GSI2)编程红边表、向量 0x20+n、目标 BSP LAPIC,MADT 未指定的 PCI INTA–D 按 level/active-low,8259 掩蔽并改发 LAPIC EOI;`tools/test_smp.py` 与 `tools/test_ioapic.py` 在 `-smp 2` 下校验(BSP 仍是唯一调度者)。
- USB:UHCI(PIIX3 `8086:7020`)控制器初始化后复位并启用根端口,用 setup/data/status TD 链完成控制传输(按端点 max packet 分包、数据翻转位跟踪),读取设备/配置描述符、`SET_CONFIGURATION`,把 HID 键盘切到 boot 协议并设置 idle;之后每个 PIT tick 重新挂载 interrupt-IN TD 并解析 8 字节报告,keycode 经 `keyboard_push_char` 进入 PS/2 键盘共用的环形缓冲。`-usb -device usb-kbd` 下 `usb` 打印设备数与报告计数,`tools/test_usb.py` 注入按键校验计数增长。两个 UHCI 编码细节:token 的 max-length 与 TD 状态的 actual-length 都按 `N-1` 存储,`wValue` 低字节是索引、高字节是描述符类型。
- 帧缓冲:ISO 引导在实模式设置 VBE 模式(优先 800×600×32,回退 1024×768×32 / 800×600×24/16),把 PhysBasePtr/分辨率/bpp/pitch 写到 `0x6F00`;内核在开分页后用 `mm_map_page` 以恒等、uncached 方式映射显存,`vga_*` 改为维护 80×25 影子单元数组并按 8×8 字模(纵向 2 倍)渲染;桌面/编辑器不再直接写 `0xB8000`,统一走 `vga_put_cell`。`-kernel` 路径无 VBE,自动保持 VGA 文本模式。
- 窗口管理器(源码 `wm.c`):`pixel` 命令进入 `wm_run()`,分配全屏 32-bit 屏幕缓冲与每个窗口的 body 后备缓冲;合成器按 z-order 画阴影/边框/标题栏/关闭按钮/任务栏,再 `fb_blit32` 一次性提交。四个窗口(Terminal/System/Editor/Widgets):标题栏拖动、关闭、点击聚焦置顶;文本窗口右侧有按内容比例伸缩的滚动条(点击/拖动轨道更新起始行),换行与逐行绘制由 `body_render_text` 处理;Widgets 窗口绘制两个按钮与单行输入框,按钮把消息追加到 Terminal 或清空日志,输入框接收键盘并以回车发送;ESC 退出并恢复 80×25 文本控制台。文本窗口首行标题用 3 倍字号(24px)渲染、正文 8×16,菜单标题 2 倍;`tools/test_wm.py` 校验列表选择高亮、菜单弹层与标题 3 倍像素。
- `poll/select` 的**就绪检查**:文件/设备(含 `/dev/hda`)恒可读写,pipe 读端在缓冲区有数据时 `POLLIN`、无写端时 `POLLIN|POLLHUP`、写端在还有空间时 `POLLOUT`,stdin/console 仅在键盘缓冲已有字符时 `POLLIN`,坏 fd 返回 `POLLNVAL`。`poll/ppoll` 在用户进程里会真正阻塞(`PROC_WAIT_POLL`):唤醒方(pipe 写、键盘 IRQ、PIT 超时)用目标进程保存的 fd 表计算 `revents`,把结果写进它的内存并置 `eax`,再唤醒它;没有其他可运行进程时退回 `sti; hlt` 有界等待。`select/pselect6` 仍是即时扫描 + 有界等待,`pselect6/ppoll` 忽略 sigmask。
- 阻塞 `read`:pipe 读端为空且仍有写端、stdin/console 无字符时,用户进程阻塞在 `PROC_WAIT_READ`;写端写数据或 `close`(最后一次 `pipe_writer_add`)、键盘 IRQ 会替它完成读取(直接写进它的沙箱内存并置 `eax`)。所有阻塞点都可被信号打断,返回 `-EINTR`。
- 信号投递:每个进程有 `sig_pending/sig_blocked` 位图与 `signal/sigaction` 表;返回 Ring3 前或 tick 时投递,handler 运行在用户栈上的 sigframe,返回地址是内核窗口顶页的只读 trampoline(`mov eax,173; int 0x80`)或 libc 的 `SA_RESTORER`;`SIGKILL/SIGTERM/SIGINT/...` 默认终止(状态 128+sig),`SIGCHLD/SIGCONT/SIGWINCH` 默认忽略,`SIGKILL/SIGSTOP` 不可捕获/阻塞。
- 线程:脚本 `muos_thread_start(fn,arg,stack)` 调 `clone(VM|FILES|SIGHAND|THREAD)`,子线程在给定栈上 `call fn(arg)` 后 `exit`;地址空间/页目录按引用计数共享,线程退出只减引用,最后一个退出才释放;`gettid` 与 `getpid` 区分。
- `nanosleep` 在单进程/没有其他可运行进程时用 `sti; hlt` 等 PIT tick(100Hz),整机暂停到时间到期;`times` 返回 tick 数,`getrusage` 返回全零结构,`chown/lchown/fchown/fchownat` 只校验目标(不跟踪所有权),`readlink` 对非符号链接返回 `EINVAL`。
- `*at` 路径解析:绝对路径忽略 dirfd;相对路径在 `AT_FDCWD(-100)` 时按 cwd,在目录 fd 时拼接该 fd 的绝对路径;`fstatat64` 空路径 + `AT_EMPTY_PATH` 直接 stat dirfd,`unlinkat` 的 `AT_REMOVEDIR` 走 rmdir 语义。VFS 暂无符号链接,`readlinkat` 对已存在目标返回 `EINVAL`。
- 路径统一规范化:支持绝对/相对路径、`.` 与 `..`(父目录越界时停在 `/`)。命名空间 = 扁平 RAM FS 根目录 + `/dev`、`/proc`、`/etc` 虚拟目录;`open` 支持 `O_CREAT/O_TRUNC/O_DIRECTORY`。
- 沙箱要求物理 RAM 大于窗口末端地址(默认 64MB 窗口,256MB 内存即可);ISO 路径现在通过自建 E820 info 获得真实内存图,内存足够时 `exec` 可正常运行,内存不足时才提示并优雅拒绝。沙箱大小在构建期可配(`-SandboxMB`,默认 64);fork 使用页级 COW(帧引用计数 + 写故障内存复制),用户页按需分配(缺页时零页装入);MuFS 盘(无分区表/FAT/ext2)还会在磁盘尾部启用交换区,空闲页低于 128 时按 100Hz 调度节拍换出未共享用户页,`swaptest` 验证写盘→换出→缺页读回,`swapstress` 在 3 个临时地址空间各换出/读回 200 页(共 600 页)并逐字节校验。

## 真实 Linux 二进制(BusyBox)

除内嵌/RAM FS ELF 外,内核支持 Multiboot modules,可直接把外部静态 ELF 作为 `-initrd` 传给 QEMU:

```powershell
qemu-system-i386 -kernel build\kernel.elf -initrd E:\github\muos\build\alpine\busybox -m 256M
```

```text
muos> mods
1 module(s)
  [0] 0x22B000-0x32B000  1049856B  E:\github\muos\build\alpine\busybox
muos> execmod 0 echo hi
hi
muos> execmod 0 ls /
hello.elf
notes.txt
readme.txt
muos> execmod 0 cat /notes.txt
MuOS v1.3 - x86 Microkernel
Built with GCC 15 + NASM
```

已验证对象是 Alpine v3.20 的 **busybox-static 1.36.1-r31(i386, musl 静态)**。
`busybox-static-1.36.1-r31.apk` 解包后的 `bin/busybox.static`。为跑通它补齐了 i386 TLS(`set_thread_area` + GDT slot 6)、`exit_group`、`set_tid_address`、uid32、`ioctl`、`dup2`、`envp`/`auxv` 初始栈,以及扁平 VFS 的 `getdents64`/`stat64`/`statx`/`writev`/`sendfile64` 等调用。

已实测 applet:`ls`(含 `-l`)、`cat`、`pwd`、`id`、`uname`、`wc`、`grep`、`head`、`tail`、`sort`、`sed`、`cut`、`od`、`md5sum`、`stat`、`du`、`date`、`cp`、`rm`、`mv`、`touch`、`chown`、`sleep`、`free`、`df`、`dd`、`uptime`、`ps`;不存在的路径会正确返回 `ENOENT`。

### 真实 musl 动态链接(.so 端到端)

除静态 BusyBox 外,也验证了**真实 musl 动态链接器 + libc.so + 动态 BusyBox**:

```powershell
# 从 Alpine v3.20 i386 包中取出三个文件(APK 是 gzip 的 tar 数据段)
build\alpine\files\bin\busybox                     # 820500B,PT_INTERP 为 /lib/ld-musl-i386.so.1
build\alpine\files\lib\ld-musl-i386.so.1           # 657160B,真实 musl 动态加载器
build\alpine\files\lib\libc.musl-x86.so.1          # 同一文件的 libc 别名
python tools\test_realso.py
```

源码包:`https://dl-cdn.alpinelinux.org/alpine/v3.20/main/x86/musl-1.2.5-r4.apk` 与 `busybox-1.36.1-r31.apk`。内核把 `-initrd` 模块按文件名暴露成 `/lib/<name>` 只读文件,`interp_find` 也按基名查找解释器;随后由 musl 自己解析 `DT_NEEDED`、映射 libc 并运行 applet。实测 `execmod 0 echo REAL-SO-OK`、`uname -a`、`ls /` 全部通过。

```text
muos> execmod 0 free
              total        used        free      shared  buff/cache   available
Mem:         262016       13776      248240           0           0      248240
muos> execmod 0 df
Filesystem           1K-blocks      Used Available Use% Mounted on
/dev/root                 1024       192       832  19% /
proc                      1024       192       832  19% /proc
devtmpfs                  1024       192       832  19% /dev
muos> execmod 0 dd if=/dev/zero of=/z.bin bs=16 count=1
1+0 records in
1+0 records out
```

注意:
- BusyBox 静态包约 1MB,OS 模块只接受外部 `-initrd`,不放进 MuFS(单文件上限 3MB,已可容纳 1MB 级程序,但模块路径更省 RAM)。
- RAM FS 已支持多级目录(`mkdir/rmdir`、`mkdir -p`、跨目录 `cp/mv`),虚拟 `/dev`、`/proc`、`/etc`、`/bin` 只读;`*at` 族支持 dirfd 相对路径,目录 `rename` 整棵子树改名。进程是**每进程地址空间 + 抢占并发**:fork 页级 COW 共享物理页、用户页按需缺页分配;`clone(CLONE_VM)` 支持线程,`kill` 真实投递信号(含 SIGTERM/SIGKILL 默认终止)。
- BusyBox shell 已能通过虚拟 `/bin/<applet>` → BusyBox 模块执行外部 applet,并跑通管道:`sh -c 'echo hi | cat'`、`sh -c 'ls | wc -l'`(管道读端为空时会阻塞,直到写端写入或关闭)。`pipe/pipe2` 是 8 个 4KB 环形缓冲,管道写满会截断返回部分写入。
- 时间戳来自 CMOS RTC。无磁盘时文件系统是纯 RAM(重启丢失);带 `-drive` 时 MuFS 把命名空间与文件数据写到盘上,`date`/`ls -l`/`stat` 显示真实时间,`touch`/`utimensat` 会实际修改 atime/mtime 并持久化。
- MuFS 布局(**v3**):块 0 超级块(`MUFS` 魔数 + 版本 + generation),块 1 块位图,块 2–4 inode 表(64 项 × 144B),块 5 目录表(32 项),块 6–11 元数据日志,块 12 起为 4KB 数据块(共 4MB)。每个 inode 有 8 个直接块 + 1 个单间接块,单文件最大 3MB;每次 `create/write/truncate/delete/rename/mkdir` 写穿 inode/位图,结构性变更走日志,`fsync(118)/sync(36)` 触发全量刷新。磁盘首次使用时自动格式化;交换区从 LBA 8192 之后开始,不会与 MuFS 重叠。
- 首次运行会分配 257 页连续内存做模块副本;256MB 内存下正常。

### 真实 glibc 动态链接(Debian 12 i386)

除 musl 外,也把**真实 glibc 2.36** 的加载器与 libc 跑通:

```powershell
# 从 Debian 12 i386 包中取出四个文件(ar + data.tar.xz,脚本 build\glibc\extract.py)
build\glibc\files\bin\true                    # 34664B,PT_INTERP 为 /lib/ld-linux.so.2
build\glibc\files\bin\echo                    # 38760B
build\glibc\files\lib\ld-linux.so.2           # 212472B,真实 glibc 动态加载器(ET_DYN)
build\glibc\files\lib\libc.so.6               # 2225200B,真实 glibc
python tools\test_glibc.py
```

源码包:`libc6_2.36-9+deb12u14_i386.deb` 与 `coreutils_9.1-1_i386.deb`(deb.debian.org)。`execmod 0` 映射 `true` 后,内核按 `PT_INTERP` 从模块里找到 `ld-linux.so.2`,把它映射到 `0x08200000`;glibc 加载器自己完成自重定位、用 `openat/statx/mmap2/mprotect` 把 `libc.so.6` 映射进沙箱并按 `DT_NEEDED` 链接,最后跳到 `AT_ENTRY`。实测 `true` 退出码 0,`execmod 1 GLIBC-OK` 打印 `GLIBC-OK`(`tools/test_glibc.py` PASS)。

为跑通 glibc 补齐的内核行为:
- **解释器只映射段**:`elf32_map_only()` 不应用任何重定位,glibc `ld.so` 由自己完成 RELATIVE/RELR/TLS 自举(它对 `R_386_TLS_DTPMOD32` 的自重定位内核并不实现)。
- **mmap 支持模块文件**:`ld.so` 用 `mmap2(fd=3)` 映射 libc,而该 fd 是 `-initrd` 模块(`USER_FD_MODULE`),do_mmap 现在直接从模块物理地址拷贝。
- **bump 区从解释器末尾起算**:mmap 匿名区起点改为 `max(主程序, 解释器) image_end`,否则默认的堆地址会覆盖 `0x08200000` 的解释器镜像(第一版故障就是这里)。
- **开启 SSE/SSE2**:glibc 的 `memchr` 等函数直接使用 `movd/pxor`,需要清 `CR0.EM/TS`、置 `CR0.MP` 与 `CR4.OSFXSR|OSXMMEXCPT`(BSP 在 `mm_enable_paging`,AP 在 `ap_boot.s`)。

## 自检套件

内核启动时在进入 Shell 前自动运行 `tests_run()`(src\test.c,VGA + 串口双输出,失败会打印 `SELF-TEST FAILED`),覆盖:

- 物理分配器:分配/释放计数、多页连续分配
- 内核堆:16 字节对齐、哨兵写入、kcalloc 零化、100 块随机分配释放、双重释放防护、超过 1MB 的大块分配触发按需增长并可用、超出 16MB 上限返回 NULL
- 分页:4MB 以上帧的写读 + `mm_virt_to_phys` 恒等校验
- mmap:位图覆盖加载器报告的全部 RAM
- fs / vga / keyboard / pit / task
- RAM FS 偏移 API:write_at 追加、fd size、read_at 偏移校验、truncate
- RAM FS 重命名:改名后旧名消失、新名指向同槽、重名被拒绝、内容保留
- 时间:1970-01-01 / 2000-03-01(闰年)/ 2026-10-29 的 epoch 换算,以及 FS atime/mtime/ctime
- 进程表:pid/ppid 分配、`proc_find`、`proc_reap` 释放槽位;ELF 预校验接口
- 管道 ring buffer:create/write/fill/read 与 FIFO 顺序
- 多级目录:mkdir、子目录文件、子项枚举、非空目录 rmdir 拒绝、空目录删除
- 内嵌 ELF:存在性、ELF32/i386/ET_EXEC 头校验、入口点位于用户沙箱

## 踩坑备忘

| 问题 | 原因 | 解决 |
|------|------|------|
| QEMU 报 `Error loading uncompressed kernel without PVH ELF Note` | 新版 QEMU 不能 `-kernel` 加载 multiboot2 ELF | 用 boot.s 的 Multiboot1 裸 ELF 方案 |
| ISO 启动黑屏/三重故障 | multiboot 头被链接到镜像最前,0x100000 处是魔数不是代码 | boot.s 已改为入口 `jmp` 跨头;头仍在前 8KB 内 |
| 链接神秘报 `undefined reference to memcpy/memset` | `-ffreestanding` 下 GCC 仍会为结构拷贝/清零隐式生成这两个调用 | 提供 string.c(标准名实现) |
| string.c 自己的循环被编译成调用自己 | GCC 在 -O2 可能将字节循环识别为 memcpy/memset 模式 | 全局加 `-fno-tree-loop-distribute-patterns` |
| 中断处理里裸 `sti` 破坏调用方临界区 | cli/sti 应成对保存/恢复 EFLAGS(pushfl/popfl),而不是盲目开中断 | keyboard.c 的 kbd_lock/kbd_unlock 模式 |
| 物理分配器发 4MB 以上帧却 Page Fault | 分页只恒等映射了前 4MB(旧版) | mm_init 现在恒等映射全部 RAM |
| multiboot mmap 字段读出来是垃圾 | mmap_length/mmap_addr 在偏移 44/48,截断的结构体少定义了 syms[4] | 用 include\multiboot.h 的完整定义 |
| panic 寄存器全是乱码 / 中断随机错派甚至野跳转 | `registers_t` 字段序与 isr_stubs.s 压栈序不一致(段寄存器压栈序 ds→es→fs→gs,gs 在最低地址) | 结构体必须按 gs,fs,es,ds 开头,与汇编严格对齐;irq 分发处再加 `irq < 16` 边界防护 |
| panic 后如何定位到源码行 | 只有寄存器地址,没有符号 | panic 现在会打印 EBP 链回溯并提示 `i686-elf-addr2line -f -e build/kernel.elf <addr>`(构建带 `-g`) |
| 下载 qemu-w64-setup-20250424.exe 404 | 上游只保留最近几个版本 | setup-tools.ps1 已指向当前版本;旧版本号需手动更新 |
| 进入 Ring3 第一条指令就 #GP | `iret` 不会重载 DS/ES/FS/GS,仍留着 DPL0 的 0x10 | `user_enter` 在 iret 前把 DS/ES/FS/GS 置 0x23,返回时恢复 0x10 |
| `int 0x80` 里 read 键盘死锁 | 中断门自动清 IF,键盘环形缓冲永远进不了数据 | `keyboard_getchar` 内部 `sti; hlt; cli` 等待(本次直接复用) |
| 用户页置了 PTE_USER 仍不可访问 | U/S 检查同时看 PDE,页目录项还是 supervisor | `mm_user_map_range` 同时置 PDE_USER/PTE_USER 并重载 CR3 |
| 用户程序退出后内核栈/寄存器错乱 | 同特权级 iret 不会恢复 ESP/SS | `user_enter` 保存 callee-saved + ESP,`user_return_to_kernel` 恢复后 ret |
| 用户 ELF 地址与内核物理页冲突 | 早期恒等映射下 VA=PA,沙箱页必须先物理预留 | 改为按需分页:用户窗口只映射 trampoline,缺页时从通用帧池分配并以任意物理地址映射 |
| 编辑器底栏右侧出现别的字符串 | `draw_help` 按 i=0..78 无条件索引字符串,越过 `\0` 读到 .rodata 下一条字面量 | 先 `strlen`,超界补空格(见 editor.c) |
| 键盘/鼠标中断偶发丢事件 | kbd_irq_handler 和 irq.c 都发 EOI(双重 EOI 会提前放行低优先级 IRQ) | EOI 只在 irq.c 发一次;IRQ12 走同一 8042 路由并解蔽 IRQ2 级联 |
| 鼠标数据被当键盘扫描码 / 鼠标无反应 | 8042 输出缓冲共用,状态位 bit5 才标识 aux;未解蔽 IRQ12/IRQ2 | keyboard.c 统一 drain,按 bit5 分流 `mouse_handle_byte`;初始化时同步读掉 ACK |
| 任务栏/窗口阴影写坏下一行 | `fd/ft` 未裁剪,最大化窗口的 x+w+1 越过 79 会回卷到下一行 | 所有绘制统一裁剪到 0..79/0..24,阴影不覆盖任务栏 |
| Multiboot `-initrd` 的 ELF 魔数变成 BAD | 位图原本放在 `_kernel_end` 后,正好压掉 QEMU 紧贴内核放置的模块头 | 位图移入内核 BSS(`bitmap_storage`),mm_init 先预留模块页 |
| 真实 libc 启动时把字符串当指针,Page Fault | 初始用户栈缺少 envp NULL 与 auxv AT_NULL 终止符 | 按 Linux 布局压 `argc/argv/NULL/envp NULL/AT_NULL/strings` |
| BusyBox 启动即 GPF | musl 需要 i386 TLS:`set_thread_area` + DPL3 GDT 段 | GDT slot 6 TLS 描述符,返回 entry 6(选择子 0x33);`mov %gs` 可用 |
| BusyBox `ls` 退出 0 但没有任何输出 | musl stdio 用 `writev` 刷缓冲,未实现时整批输出丢失 | 实现 `writev(146)`/`readv(145)`,按 iovec 复用 do_write/do_read |
| `od` 读完后报 `standard input: Bad file descriptor` | od 会关闭 fd 0,而旧的 fd 表把 0/1/2 当作永远打开 | stdio 增加 open 状态;read/write/close/fstat/fcntl/statx 均检查 |
| musl 先调 `statx(383)` 再退回 stat64 | 新版 musl 的 `fstatat` 优先使用 statx | 按 256 字节 `struct statx` 填 basic stats,空路径支持 AT_EMPTY_PATH |
| `df` 只打印表头(`can't find mount point`) | BusyBox 跳过 `rootfs` 行,需要真实设备名 | `/proc/mounts` 与 `/etc/mtab` 输出 `/dev/root / ext2`、`proc /proc`、`devtmpfs /dev` |
| `dd` 报 `can't duplicate file descriptor` | dd 会 `dup2(if_fd, 0)`,旧实现把 0/1/2 当作固定 stdio | fd 表统一管理 0..10,`dup/dup2` 复制任意条目(含 stdio 重定向) |
| `ps` 打印表头后 Page Fault | `/proc/<pid>/stat` 字段数不足且缺少尾随空格,解析器越过字符串扫到 `USER_END` | 输出 Linux 的 52 字段并以空格结尾 |
| fork 子进程不并发,只在 waitpid 时运行 | 早期只有单地址空间 | 每进程私有页目录 + CR3 切换;页级 COW 共享物理页;tick 抢占调度 |
| 信号返回后进程崩溃/栈被踩 | 早期打算把 trampoline 也压进用户栈,handler 的向下栈增长会覆盖它 | 窗口最后一页映射只读 trampoline(vDSO 方案);sigframe 存在 handler 栈之上 |
| `clone` 线程一启动就 `ret` 到野地址 | 子线程的 esp 没有返回地址,直接复用父栈 | 汇编 `muos_thread_start` 在子栈上先放参数,子线程 `call fn(arg)` 后 exit |
| higher-half 内核一启动就三重故障 | e_entry 写成 0xC0100000,而装载器/CPU 关分页时跳到虚拟地址;或只映射了高半区却没保留 identity | `ENTRY(entry_phys)` 让 e_entry=0x100000;boot.s 保留 0..8MB identity 映射,再用绝对地址跳高半区;mm_init 建立全 RAM 的 0xC0000000 别名 |
| shell 管道子进程 `mov %gs:0` Page Fault | `user_enter_regs` 把 GS 重置为 0x23,丢失 0x33 TLS 选择子 | 保存/恢复子进程 FS/GS 选择子,并按进程保存 GDT TLS base |
| `sh -c ls` 报 `ls: not found` | BusyBox 通过 PATH 执行外部 applet,但没有 `/bin/busybox` | 虚拟 `/bin/*`、`/usr/bin/*`、`/sbin/*` 全部映射到 Multiboot module 0 |
| 增量构建全部 “up to date” 时 `run.bat` 却报 `build failed` | `build.ps1` 没有执行任何外部命令,调用者的 `$LASTEXITCODE` 仍是 `$null`,而 `$null -ne 0` 为真 | `build.ps1` 结尾显式 `exit 0`;`run.ps1`/`release.ps1` 用 `if ($LASTEXITCODE -and $LASTEXITCODE -ne 0)` 判失败 |

## 版本

当前 **v1.3**(2026-10-31):在 v1.2 的 Ring3/TSS/`int 0x80`/ELF32 加载器与 RAM FS 基础上,已加入 **higher-half 内核(0xC0100000)**、每进程页目录 + 抢占调度、**页级 COW fork** 与可配置沙箱(`-SandboxMB`)、**用户页按需分页**、信号与 `clone` 线程、**ATA PIO + MuFS 持久化(元数据日志)**、MBR/GPT + **FAT32 读写(含长名创建)** 与 **ext2 读写(创建/覆盖/删除)**、**PT_INTERP 动态链接 + 静态 TLS + 符号版本化**、RTL8139/E1000 + ARP/ICMP/UDP/DHCP + **TCP(8 段发送队列/退避/拥塞窗口/接收乱序重排/窗口缩放/快速重传/阻塞 accept)**、**uid/gid 与文件权限检查**、SMEP + 弱 ASLR、**ACPI 关机/重启**、**VBE 帧缓冲 + 8×16 字体 + 合成器窗口管理器(`pixel`,含裁剪栈、列表与下拉菜单)**、**可增长内核堆(1MB→16MB)**、**munmap/mprotect 与 MAP_SHARED 写回**、**TCP SACK/时间戳选项**。v1.3 同时把 Shell 帮助重写为分组命令表(`help <cmd>` 详情、Tab 补全命令与 `run` 模式、未知命令提示),启动/`logo` 界面升级为带边框、渐变与投影的立体 MuOS 字标,桌面命令统一为 `desktop`(保留 `gui` 别名),ext2 增加创建/覆盖/删除写入(块与 inode 位图分配、目录项插入与合并),FAT32/ext2 以 `/fat`、`/ext2` 挂载接入 VFS(open/read/write/stat/getdents/unlink/rename/mkdir/rmdir,文件与目录均可改名,O_CREAT/O_TRUNC,写为整文件回写),并提供批处理启动模式与 `release.bat` 打包。

**v1.2 发布后主线进展**:Multiboot `-initrd` 外部 ELF → `mods`/`execmod` → i386 TLS/uid32/ioctl/dup2 → 真实静态 i386 BusyBox 跑通 `echo` → 扁平 VFS(根目录 fd、`getdents(64)`、`stat(64)`/`statx`、`writev`、`sendfile`、`unlink`/`rename`、可关闭的 stdio)→ 20+ applet 实测通过 → **虚拟 `/dev`+`/proc`+`/etc`、统一 0..10 fd 表、`statfs`/`sysinfo`**,`free`/`df`/`dd`/`uptime` 通过 → **CMOS RTC→epoch 与 RAM FS atime/mtime/ctime**,`date`/`ls -l`/`stat`/`touch` 显示真实时间 → **fork/execve/waitpid 进程模型 + `/proc/<pid>`**,`run fork` 完成父 fork → 子 execve `/hello.elf` → 子 exit 42 → 父 waitpid 收尸,`ps` 显示 kernel/busybox → **虚拟 `/bin/*`、`pipe/pipe2`、shell 管道、`/proc` loadavg/stat/maps**,`sh -c 'echo hi | cat'` 与 `ls | wc -l` 通过 → **多级 RAM FS(`mkdir/rmdir/mkdir -p`、跨目录 `cp/mv`、子目录枚举)** → **`*at` 族(dirfd 相对路径、`AT_EMPTY_PATH`、`AT_REMOVEDIR`)** → **文件 mmap、truncate/chmod/fsync、getrlimit/prlimit64** → **poll/select 非阻塞就绪语义** → **nanosleep/times/getrusage/chown 族/readlink** → **P1 收尾** → **每进程页目录 + 抢占调度** → **信号投递(pending/blocked + sigreturn trampoline)、`clone` 线程、阻塞 poll/read** → **ET_DYN/PIE 装载与重定位 + auxv** → **ATA PIO 块设备与跨启动持久化** → **higher-half 内核(0xC0100000,自举页表 + 全 RAM 别名)** → **MuFS 持久化文件系统(ATA 写穿 + 开机挂载)** → **动态链接:`PT_INTERP` + 用户态 `ld-mu.so`(`DT_NEEDED`/SysV hash 符号解析/共享库映射)** → **RTL8139 + ARP/IPv4/ICMP/UDP 与 socket ABI** → **VBE 线性帧缓冲文本控制台(ISO 引导 800×600×32)** → **DHCP 自动配置 + 最小 TCP(SOCK_STREAM)与回环** → **`.gnu.hash`/`R_386_COPY` 支持 + 像素桌面原型(`pixel`)** → **Intel E1000(82540EM)驱动,与 RTL8139 共存(`tools/test_e1000.py`)** → **内核堆按需增长 + munmap/mprotect/MAP_SHARED 写回 + TCP SACK/时间戳**。

## 参考资源

- [OSDev Wiki](https://wiki.osdev.org/) — 交叉编译器、Multiboot、VGA、PIT、PS/2
- [Multiboot 0.6.96 规范](https://www.gnu.org/software/grub/manual/multiboot/multiboot.html)
- [Linux x86 boot protocol / i386 System V ABI](https://refspecs.linuxbase.org/elf/abi386-4.pdf) — Linux ABI 兼容工作的规范基础
- 代码细节与设计意图:[CODE_LOGIC.md](CODE_LOGIC.md);演进计划:[ROADMAP.md](ROADMAP.md)
