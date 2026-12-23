# MuOS 进度汇报

## v1.5 · 2026-12-23

- 增加 BIOS 显示模式选择菜单和预装虚拟硬盘，图形模式启动后直接进入桌面。
- 重绘图形与文本界面，加入时钟、文件预览、笔记、显示设置与设备状态。
- 更新输入设备、MuFS 挂载和镜像装载路径，内核自检改由命令触发。
- 发布文件、截图和验证范围见[发行说明](../RELEASE_NOTES.md)。

## v1.4 发布说明(2026-12-23)

- 桌面与帧缓冲界面已做一轮文案、层级、窗口阴影和裁剪整理。
- 补回仓库首页，新增安装、架构路线图和 provider API 说明。
- 发布包按 i386 命名，收录 SDK 与文档，并输出 SHA-256 校验值。
- 本轮未运行自动化测试。目标架构仍为 32 位 x86，ISO 仍是 live boot image，没有硬盘安装器。
- `sdk/include/muos_ai.h` 是接口定义，不包含 AI provider、模型、网络传输或系统服务实现。

以下内容记录的是 v1.3 的历史状态。

- 版本:v1.3(本地 tag)
- 日期:2026-11-26
- 代码库 [WuXiaoMuer/muos](https://github.com/WuXiaoMuer/muos)
- 本轮主题:**真实 glibc 2.36 端到端跑通** + 全量回归 + 文档收口

---

## 1. 一句话结论

MuOS 现在能让 **Debian 12 i386 的真实 `ld-linux.so.2` + `libc.so.6`** 在自己的 Ring3 沙箱里完成自重定位、解析 `DT_NEEDED`、映射并链接 libc,运行 coreutils 的 `true`(退出码 0)与 `echo GLIBC-OK`;`tools/test_glibc.py` 全项 PASS,`verify_release.py`、`test_realso.py`、`test_usb.py` 回归 PASS。

---

## 2. 规模指标(可复核)

| 指标 | 当前值 | 统计口径 |
|---|---|---|
| 源码行数 | **28,833 行** | `src/** + include/** + user/** + efi/**` 的 `.c/.h/.s`,共 **106** 个文件 |
| 内核 C 源 | **43 个 `.c`** | `src/*.c` |
| 系统调用 | **180 个 `SYS_*`** | `src/syscall.c` 中的常量与分发分支 |
| Shell 命令 | **41 条** | `src/shell.c` 命令表 |
| 内核自检 | **90 项** | 启动时 `tests_run()`,90 passed / 0 failed |
| 自动化测试脚本 | **24 套** | `tools/test_*.py`(apps/ata/audio/busybox/e1000/epoll/evfd/fs\_read/glibc/ioapic/mpkg/realso/repo/sdk/sigfd/smp/sse/tcc/tcc\_ext/uefi/usb/virtio/wasm/wm),另加 `verify_release.py` |
| 工具链/包管理 | SDK + MPK1 v2 + `mpkg` + **仓库索引/依赖/校验** + 真实 glibc 应用集 + WASM MVP(**控制流/浮点/间接调用**) + **设备内 tcc**(含 SDK 头文件/多文件、ext2 外部卷执行) | `test_sdk`/`test_mpkg`/`test_repo`/`test_apps`/`test_wasm`/`test_tcc`/`test_tcc_ext` |
| 启动路径 | **3 条** | QEMU `-kernel`(Multiboot1)、自研 El Torito ISO + VBE、UEFI IA32 `BOOTIA32.EFI`(edk2/OVMF) |

> 代码行数不含 `build/` 产物与第三方测试物料(`build/glibc/files/*`、`build/alpine/files/*`)。

---

## 3. 已完成能力(按子系统)

| 子系统 | 现状 | 验证方式 |
|---|---|---|
| 引导 | Multiboot1、El Torito + VBE 线性帧缓冲、**UEFI IA32**(GOP/RSDP/内存图 → Multiboot info → 跳 0x100000) | `verify_release.py`、`test_uefi.py` |
| 内存 | higher-half 内核、全 RAM 恒等映射、**物理 RAM 上限 3GB**(-m 2G/3G 实测)、物理位图分配器、内核堆(1MB→16MB)、每进程页目录、按需缺页、页级 COW、交换区 | 90 项自检含 >4MB 帧、堆、交换压力;`-m 2G/3G` 启动 + 自检 |
| 进程/调度 | 8 槽进程/线程、100Hz PIC 抢占、fork/vfork/clone(含 CLONE_VM/FILES/SIGHAND/THREAD/SETTLS)、阻塞 poll/read/accept/wait、信号投递与 sigreturn trampoline | 内嵌测试 + busybox 管道/shell |
| ABI | Linux i386 `int 0x80` 约定(ebx/ecx/edx/esi/edi/ebp)、180 个 syscall、`*at` 族 dirfd、32 位 uid/gid 变体 | 真实 musl/glibc 二进制驱动 |
| ELF/动态链接 | ET_EXEC/ET_DYN(PIE)、PT\_INTERP、SysV + GNU hash、`R_386_RELATIVE/32/PC32/GLOB_DAT/JMP_SLOT/COPY/IRELATIVE`、静态 TLS 变体 II、`.gnu.version` | `run pie/dyn/tls`、`test_realso.py`、`test_glibc.py` |
| 文件系统 | **MuFS v3**(4KB 块分配/块位图/8 直接块+单间接块/元数据日志,64 文件、32 目录、单文件 3MB)、FAT32 读写、ext2 读写、`/dev` `/proc` `/etc` `/bin` 虚拟层 | `test_ata.py`(小文件 + 1MB 文件 + 40 文件跨重启)、`test_fs_read.py` |
| 网络 | RTL8139 / E1000 / virtio-net 三驱动 + IRQ 模式、ARP/IPv4/ICMP/UDP/DHCP、TCP(SACK/TS/WS/快速重传/CUBIC/persist)、socket ABI、AF\_UNIX socketpair | `test_e1000.py`、`test_virtio.py`、`run net/tcp` |
| 音频 | AC'97 48kHz、32 描述符环、tick 检测 DCH 重挂 | `test_audio.py` |
| SMP | ACPI MADT/RSDT/XSDT、LAPIC/IOAPIC、INIT-SIPI-SIPI 起 AP、心跳 | `test_smp.py`(`-smp 2`) |
| USB | UHCI + HID boot 键盘(控制传输 + interrupt-IN + 报告解析) | `test_usb.py` |
| 图形 | VBE 帧缓冲 + 8×8 字模文本网格 + 3x 字号、像素窗口管理器(合成器/窗口/滚动条/列表/菜单/输入框) | `screendump.py`、`test_wm.py` |
| 工具链/SDK | `sdk/` 独立开发包(int 0x80 封装、NASM 入口、链接脚本、build.ps1),产物为 ET_EXEC,可直接 `execmod`/`exec` | `test_sdk.py` |
| 安全 | SMEP(可用时)、弱 ASLR、`PROT_NONE` 真实不可访问页、文件 owner/mode 检查 | 90 项自检 + `run perm` |

---

## 4. 本轮成果(glibc 端到端)

### 4.1 物料(真实 Debian 12 i386)

| 文件 | 大小 | 来源 |
|---|---|---|
| `ld-linux.so.2` | 212,472 B | `libc6_2.36-9+deb12u14_i386.deb` |
| `libc.so.6` | 2,225,200 B | 同上 |
| `true` | 34,664 B | `coreutils_9.1-1_i386.deb` |
| `echo` | 38,760 B | 同上 |

四个文件以 Multiboot module(`-initrd`)传给内核,内核把模块基名映射成 `/lib/<name>`,供 `PT_INTERP` 与 glibc 的 `openat` 使用。

### 4.2 验证结果

```
kernel self-tests: True
three modules: True
glibc loader entry: True   ([mods] count=4, entry=0x08…, size=212472)
true exits cleanly: True   ([user] exit code=0)
echo ran (argv/stdout): True  (GLIBC-OK)
no fault: True
RESULT: PASS
```

回归:`test_realso.py` PASS(musl 未受影响)、`test_usb.py` PASS、`verify_release.py` PASS(kernel 与 ISO 两条路径自检 90/0)。

### 4.3 为跑通 glibc 修的四个内核问题

1. **解释器自重定位冲突**:glibc `ld.so` 自带 `R_386_TLS_DTPMOD32` 等 TLS 自重定位,内核重定位器不支持 → 新增 `elf32_map_only()`,解释器只映射段,重定位交给 glibc。
2. **匿名 mmap 覆盖解释器**:堆 bump 区从主程序末尾起算,`mmap2` 一次把 0x0804E000–0x08276000 清零,正好盖住 `0x08200000` 的解释器 → 改为从 `max(主程序, 解释器) image_end` 起算。
3. **模块 fd 不能 mmap**:`ld.so` 用 `mmap2(fd=3)` 映射 libc,而 fd 是 `USER_FD_MODULE` → `do_mmap` 增加模块分支(直接按模块物理地址拷贝)。
4. **SSE 未启用**:glibc `memchr` 使用 `movd/pxor`,触发 #UD → 清 `CR0.EM/TS`、置 `CR0.MP`、开 `CR4.OSFXSR|OSXMMEXCPT`(BSP 与 AP 同时生效)。

---

## 4A. 大内存与文件系统(同日追加)

### 4A.1 现代大内存

- 物理 RAM 上限从 1GB 提升到 **3GB**(`MM_MAX_RAM_MB=3072`),`-m 2G` 串口实测 `[mem] total=2097024 KB`,留出 8MB 给固件/内核结构;`-m 3G` 实测 `total=3145600 KB`,均 90 项自检通过。
- higher-half 别名从「全部 1GB」改为只别名物理前 16MB(内核镜像+BSS),否则 1GB 以上机器的 `0xC0000000–0xFFFFFFFF` 全被占用,内核堆找不到 16MB 空闲窗口(`kheap unavailable`)。
- 用户沙箱默认从 8MB 提高到 **64MB**(`-SandboxMB` 仍可配),glibc/musl 动态链接回归全部通过。

### 4A.2 MuFS v3

| 项目 | v2 | v3 |
|---|---|---|
| 文件槽 | 16 | **64** |
| 目录槽 | 16 | **32** |
| 单文件上限 | 64KB | **3MB** |
| 存储 | 16×64KB 固定槽 | **4KB 块 + 块位图 + 8 直接块 + 单间接块** |
| 元数据 | 3KB 表 + 日志 | inode/目录表 + 位图 + 日志(块 6–11) |
| 交换区 | LBA 4096 起 | LBA 8192 起(不再与 MuFS 重叠) |

验证:`test_ata.py` 在 16MB 磁盘上两次启动,校验 `persist.txt`、**1MB big.bin(走单间接块)**、40 个 manyXX 小文件、裸扇区标记与 600 页 swap stress,全部 PASS;`test_fs_read.py`(FAT32/ext2)、`test_realso.py`、`test_glibc.py`、`verify_release.py` 同步回归 PASS。

---

## 4B. P3 包管理(同日晚些)

### 4B.1 组成

| 组件 | 位置 | 作用 |
|---|---|---|
| 打包器 | `tools/mkmpk.py` | 目录 → MPK1(32B 包头 + 64B 条目 + 数据,FNV-1a) |
| 包管理器 | `sdk/examples/mpkg.c` | 在 MuOS 内 install/list/info/remove |
| SDK 扩展 | `sdk/include/muos.h` | mkdir/unlink/getdents64/chmod 封装 |
| 测试 | `tools/test_mpkg.py` | 两次启动验证安装/运行/持久化/卸载 |

### 4B.2 设计与约定

- 安装布局 `/opt/<pkg>/<path>`(例如 `/opt/hello-1.0/bin/hello`),清单 `/pkg/<pkg>.list`;支持可选 `root`(`/ext2`)用于外部卷。
- 每项校验 FNV-1a,校验失败打印 `MPKG-BAD` 并跳过;成功打印 `MPKG-OK <name> files=N`。
- `list` 用 `getdents64` 枚举 `/pkg` 并去掉 `.list`;`remove` 逐行 unlink;`info` 回显清单。
- 避开只读虚拟 `/usr/bin`(内核把 `/usr/bin` 列为固定虚拟目录),因此不做 PATH 安装。

### 4B.3 验证与修复

- `test_mpkg.py`:boot1 安装 → `/opt/hello-1.0/bin/hello MPKG-RUN` 输出 `SDK-HELLO-OK`;boot2 仍可运行,`list/info/remove` 全通过。
- 过程中修掉一个 SDK 级真实问题:`sdk/start.s` 未把 ESP 对齐到 16 字节,SysV i386 ABI 被破坏,GCC `-O2` 展开的 `muos_putdec` 尾部循环越界并在某些栈地址下无限输出 0;对齐后稳定。

---

## 4C. P2 应用集(真实 glibc coreutils,同日)

- `tools/test_apps.py` 打包并安装两个 MPK:
  - `glibc-runtime`: `ld-linux.so.2` + `libc.so.6`,前缀 `/`(安装到 MuFS `/lib`)。
  - `coreutils`: `echo cat pwd uname head wc true false`,前缀 `/opt/coreutils`。
- 重启后**不需要任何 `-initrd` 模块**:`exec echo / cat / head / wc / uname` 全部由 MuFS 中的 glibc 运行时启动。
- 内核 shell 的 `exec` 升级为多参数 + PATH 查找(`bin/<name>`、`/opt/*/bin/<name>`)。
- `test_apps.py` 10 项检查全 PASS(boot1 安装/运行、boot2 无模块运行、无 fault)。

---

## 4D. P4 WASM MVP(同日)

- `sdk/examples/wasm.c`:用户态 WebAssembly 解释器(约 330 行),支持 type/import/function/memory/export/code/data 段与 I32 常量/局部变量/load/store/四则位运算/call/drop/return/end,单页 64KB 线性内存,导入 `wasi_snapshot_preview1.fd_write` 直通 MuOS `write`。
- `tools/mkwasm.py`:生成 130 字节 hello 模块(写 iovec → fd_write → 输出 `HELLO-WASM`)。
- `tools/test_wasm.py`:以 `-initrd` 传入 `wasm.elf` 与 `hello.wasm`,`execmod 0 /lib/hello.wasm` 校验 `HELLO-WASM`、`WASM-OK`、退出码 0。
- 范围说明:这是 MVP 种子,不含控制流、浮点、表/间接调用、WASI 文件预打开与 JIT。

---

## 4E. P5 设备内 tcc(同日)

- 物料:Debian bookworm i386 `tcc 0.9.27+git20200814`(312KB,依赖 ≤GLIBC_2.7)、`libtcc1.a`(6.5KB)、自带 `include/`(10 个小头文件)。
- 包:`tcc.mpk`(前缀 `/opt/tcc`)+ `glibc-runtime.mpk`(含 `libm/libpthread/libdl`)。
- 流程:`tcc -B/opt/tcc/lib/tcc -nostdlib -o /tcc-hello /opt/tcc/share/hello.c` → `exec /tcc-hello` 输出 `TCC-ON-DEVICE-OK`;第二次启动无模块,既运行已编出的程序,也重新编译 `/tcc2` 并运行。
- `tools/test_tcc.py` 7 项检查全 PASS。

### 4E-2. 工具链移到 ext2(外部卷执行)

- 内核 `exec` 新增外部卷分支:`fat/<p>`、`ext2/<p>` 用 4MB `kmalloc` 暂存区整文件读入,再走 `user_run_image_argv`(执行后 `kfree`);`execve(11)` 增加 `VFS_T_EXT` 同样处理。
- Shell 行编辑缓冲 `CMD_MAX` 由 128 提到 256,长命令行(`tcc -B... -o ...`)不再被截断。
- `tools/test_tcc_ext.py`:`mpkg install /lib/tcc-short.mpk /ext2` 把 tcc(前缀 `/t`)装到 ext2,`exec /ext2/t/bin/tcc -B/ext2/t/lib/tcc -nostdlib -o /ext2/h /ext2/t/h.c` → `exec /ext2/h` 输出 `TCC-ON-DEVICE-OK`;MuFS 只留 glibc 运行时。
- `tools/qmp_shell.py` 增加 `run_checked`:回读 Shell 的 `[cmd]` 串口回显校验整行输键,失键时退格清行重打,解决 QMP 长命令偶发丢字符。
- 回归:test_apps / test_mpkg / test_glibc / test_ata / test_fs_read / test_tcc 全部 PASS。

### 4F. 生态补强:仓库依赖、WASM 控制流/浮点、tcc 多文件(同日)

- **仓库索引**:新增 `tools/mkrepo.py`(MREPO1 文本索引,tools 内含条目区键控 FNV 校验);`mpkg` 增加 `repo/search/install <name>`,按依赖递归安装、整包大小/校验和验证,失败打印 `MPKG-CHECKSUM`;`/lib/repo.idx` 自动加载。`tools/test_repo.py` 10 项检查 PASS(dep→app 顺序、篡改拒绝、重启持久化)。
- **WASM**:解释器补上 block/loop/if/else/br/br_if/br_table/return/select、f32/f64 运算与转换、table/elem + call_indirect、i32 全部算术/比较/移位;修复参数与局部变量共用索引空间。`test_wasm.py` 10 项检查 PASS(`LOOP-OK`/`FLOAT-OK`/`INDIRECT-OK`/`ALL-OK`)。
- **tcc**:包内附带 SDK `muos.h`,`m1.c`+`m2.c` 一次编译链接,`test_tcc.py` 9 项检查 PASS(`TCC-MULTI-OK`)。

### 4G. 仓库 v2 与 WASM i64(同日)

- **仓库 MREPO2**:索引头由键控 FNV 升级为 **HMAC-SHA256**(mpkg 内置 SHA-256/HMAC,与 `mkrepo.py` 对拍);版本从文件名提取,依赖支持 `>= > <= < =` 约束并选最高满足版本;新增 `unsatisfied`/索引篡改拒绝路径。`test_repo.py` 13 项 PASS(含最高版本选择 dep 1.1、无解约束、篡改索引)。
- **WASM i64**:新增 i64.const/load/store、i64 比较与算术、`i32.wrap_i64`、`i64.extend_i32`、i64↔f32/f64 转换;64 位除余与浮点转换改用本机实现,消除 `__divdi3/__umoddi3/__fixdfdi` 依赖。`test_wasm.py` 11 项 PASS(新增 `I64-OK`)。

### 4H. 仓库公钥签名(同日)

- `tools/repo_sign.py`:RSA-2048 + SHA-256(PKCS#1 v1.5)签名 MREPO2 条目行,输出 `MREPO3 <count> <sig>`;演示私钥 `tools/repo_demo_key.json` 随仓库提交(仅测试用途),对应模数以 `RSA_PUB_N_HEX` 编译进 `mpkg`,篡改索引无法用自造密钥重签。
- `mpkg` 新增 SHA-256(上一轮已有)与 2048 位 Montgomery 模幂验签:64 limb、CIOS 乘法、`e=65537` 16 次平方 + 1 次乘;`R2` 由 4096 次模加倍现算;兼容 MREPO2 HMAC 索引。
- `MODULE_MAX` 8→12(测试需要 9 个 `-initrd` 模块)。
- `test_repo.py` 14 项 PASS:签名索引加载、HMAC 索引兼容、篡改索引验签失败、同前依赖/版本/归档校验。

### 4I. P6-1:FPU/SIMD 每进程上下文(同日)

- `proc_t` 增加 512B、16B 对齐的 FXSAVE 区域;`proc_save_ctx` 切出时 `fxsave`,`sched_load` 切入前 `fxrstor`;`proc_alloc` 预置 FCW=0x37F、MXCSR=0x1F80 默认环境。
- 新增 `run sse`:两个子进程各跑 5000 万次整数 SIMD 循环(x=x*3+1 mod 2^32,不同 seed),被 100Hz 抢占交错;与 C 侧期望值比对。`tools/test_sse.py` 4 项 PASS。敏感度已验证:临时禁用 `fxsave/fxrstor` 后同一测试输出 `SSE-BAD`,恢复后 `SSE-OK`。
- 回归:test_busybox 的 `run sched/thread/futex`、test_apps(glibc coreutils)、test_glibc 全部 PASS。
- 测试基建:`qmp_shell.Shell` 默认注入 `-accel tcg,tb-size=256`,避免 1GB TCG 缓冲在内存紧张的 Windows 宿主上提交失败(不影响被测内核)。

### 4J. P6-2a:外设中断改走 I/O APIC(同日)

- 修复 MADT type-1 表项 IOAPIC 地址偏移(应从 +4 读;原 +8 读到 GSI base,导致 IOAPIC 一直未被映射)。
- `acpi_madt_scan` 增加 IRQ Source Override(类型 2)输出;`apic.c` 按 GSI 编程 0–15 号红边表(向量 0x20+n、目标 BSP LAPIC、MADT 极性/触发,PCI 9–11 默认 level/active-low),随后 `pic_disable`,并让 `pic_unmask` 在 IOAPIC 模式下空操作。
- `irq_handler` 在 IOAPIC 模式下跳过 8259 spurious-ISR 检查,handler 后发 `lapic_eoi()`。
- 实测 QEMU MADT:IRQ0→GSI2、IRQ1→GSI1、IRQ11→GSI11、共 5 条 override;`-smp 2` 下定时器/键盘/网卡/ATA 均正常。
- 新增 `tools/test_ioapic.py` 9 项 PASS(路由日志、GSI2、双 CPU、键盘输入、自检、NET-OK、ATA)。回归:test_smp、test_sse、test_apps、test_ata 全部 PASS。
- 仍未做:AP 参与调度(每 CPU TSS/GDT/IDT、运行队列、IPI、自旋锁)。

### 4K. P6-2b:AP 独立 IDT + 本地 LAPIC 定时器(同日)

- `idt_load_current()` 把内核 IDT 装到 AP;AP 在 `ap_entry` 开启自己的 LAPIC(SVR)、编程 LAPIC 定时器(除数 16、periodic、向量 0x40、初始计数 200000),`sti; hlt` 空闲。
- 新增 0x40 向量桩 `ap_timer_entry`;`irq_handler` 对该向量走 `ap_timer_irq()` + `lapic_eoi()`,按 LAPIC ID 记到对应 AP 的 tick。
- `cpus` 增加每 AP 的 `tick`;`test_smp.py` 新增“AP LAPIC timer advances”检查(9 项 PASS)。
- 回归:test_ioapic、test_sse 全 PASS;`build.ps1 -Iso` + `verify_release.py` PASS(冒烟改用 `-m 224M` + `tb-size=128`,64MB 沙箱需要 >192MB 内存,同时避免 256MB TCG 缓冲在内存紧张的宿主上提交失败)。
- 仍未做:AP 运行用户进程(需要每 CPU TSS/GDT、运行队列、IPI 与自旋锁)。

### 4L. P7-4:epoll 子集(同日)

- `epoll_create1/create`、`epoll_ctl(ADD/DEL/MOD)`、`epoll_wait/epoll_pwait`(level-triggered):固定 4 实例 × 16 注册项,12 字节 event(events+data),超时用 PIT 轮询,pipe 无写者报 EPOLLHUP,socket 复用 `net_poll_*`。
- epoll fd 纳入用户 fd 表(`USER_FD_EPOLL`),关闭时释放实例;owner pid 校验防止跨进程使用。
- `run epoll` + `tools/test_epoll.py` 4 项 PASS;回归 `run pipe/pipefork`、test_apps、verify_release 全 PASS。
- 未做:EPOLLET/EPOLLONESHOT、inotify/eventfd/timerfd/signalfd、sendmsg/recvmsg。

### 4M. P7-4 扩展:eventfd + timerfd(同日)

- `eventfd(323)/eventfd2(328)`:64 位计数实例(8 个),`EFD_SEMAPHORE` 每次读消耗 1、否则读走整个计数并清零;`write` 累加(全 1 值 EINVAL、溢出时阻塞/非阻塞 EAGAIN);支持 `EFD_NONBLOCK/EFD_CLOEXEC`。
- `timerfd_create(322)/settime(325)/gettime(326)`:一次性/周期定时,相对时间与 `TFD_TIMER_ABSTIME`(MONOTONIC 直接映射 PIT tick,REALTIME 按 RTC 纪元折算),到期次数惰性折算后由 `read` 返回 8 字节计数,周期定时按错过的整周期累加。
- 两种 fd 作为 `USER_FD_EVENTFD/USER_FD_TIMERFD` 进入用户 fd 表(`ext_vol` 存实例 id),关闭时释放实例;就绪判定同时接入 `fd_read_ready/fd_write_ready`(poll/epoll)与阻塞 poll 快照路径;阻塞读用 PIT 轮询,遇信号返回 EINTR。
- `run evfd` + `tools/test_evfd.py` 4 项 PASS(计数/信号量、poll/epoll 就绪、一次性与周期定时、EAGAIN 与实例回收);回归 test_epoll、test_fs_read、`build.ps1 -Iso` + verify_release 全 PASS(test_apps 因 `build/glibc` 物料缺失未能运行,与本次改动无关)。
- 未做:inotify、signalfd、sendmsg/recvmsg;`dup` 出的 eventfd/timerfd 副本共享实例,关闭任一副本即释放。

### 4N. P7-4 扩展:signalfd(同日)

- `signalfd(321)/signalfd4(327)`:实例表(8 个)与 eventfd/timerfd 同构,fd 以 `USER_FD_SIGNALFD` 进入用户 fd 表,关闭时释放;掩码 32 位(SIGKILL/SIGSTOP 剥离),fd >= 0 时改绑;支持 `SFD_NONBLOCK/SFD_CLOEXEC`。
- 语义:就绪 = owner 进程 `sig_pending & 掩码`(signalfd 消费被阻塞的信号),`read` 返回 128 字节 siginfo(仅 `ssi_signo`),每次消费编号最小的匹配信号。
- **阻塞读改为 `PROC_WAIT_READ` 真阻塞**:内核态 `sleep_ticks` 自旋期间调度器不抢占(`proc_sched_tick` 只在 ring3 边界切换),等待其他进程投递会死锁;`proc_signal_send` 新增 signalfd 直通路径——目标阻塞在该 fd 上且信号匹配掩码时,由 `proc_read_signalfd` 直接写 siginfo 并以 eax=128 完成读,掩码不匹配仍走通用 -EINTR,同时 `proc_wake_pollers` 重估快照 poll。
- `run sigfd` + `tools/test_sigfd.py` 4 项 PASS(空读 EAGAIN、自投递 poll/epoll 唤醒、128 字节读取、子进程 kill 唤醒父进程阻塞读、实例回收);回归 test_evfd、test_epoll、`run blkpoll/poll/sig/pipe`(busybox 模式)、test_fs_read、`build.ps1 -Iso` + verify_release 全 PASS。
- 未做:inotify、sendmsg/recvmsg;eventfd/timerfd 的阻塞读仍是 PIT 自旋(等其他进程写会饿死对方,快照 poll 可用),后续与 epoll_wait 一起改真阻塞。

---

## 5. 与「Linux 级别」的距离(估算,按三层)

| 层次 | 完成度(估计) | 说明 |
|---|---|---|
| **ABI/二进制兼容** | ~65% | i386 `int 0x80` 主路径、常用 fs/net/ipc/信号/线程 syscall 可用;真实 glibc 2.36 与 musl 二进制可运行。缺:`clone3`/`futex` 全语义、`io_uring`、`inotify`、`seccomp`、命名空间、`ptrace`、`userfaultfd` |
| **内核功能对齐** | ~28% | 有抢占调度、**每进程 FPU/SIMD 上下文**、COW、按需分页、交换、SMP 启动 + **I/O APIC 中断路由 + AP 本地 LAPIC 定时器**、三种网卡、AC'97、USB HID、VBE/WM;缺:统一页缓存、完整 VFS(符号链接/硬链接/inode 语义)、ext4、块层/IO 调度、POSIX 定时器/多核调度、USB 存储、权限/能力模型 |
| **生态对齐** | ~20% | 有 SDK、MPK1 v2 包格式、`mpkg`(索引/依赖约束/最高版本/**RSA-2048 验签**)、真实 glibc 运行时/coreutils、WASM MVP(控制流/浮点/i64/间接调用)与**设备内 tcc**(多文件、SDK 头文件、ext2 执行);缺:复杂版本区间求解、密钥轮换/吊销与每包签名、WASM SIMD/JIT、动态链接器覆盖面(多线程 glibc、`dlopen`、IFUNC 用户库)、X11/Wayland、完整 shell 生态、驱动模型、文件系统工具链 |

**结论**:在「能不能跑真实 Linux 用户态二进制」这件事上,已从自研 ld.so/musl 走到 **真实 glibc 2.36**;在「作为通用操作系统替代 Linux」上仍是早期:调度、VFS/页缓存、驱动与安全模型是主要差距。

---

## 6. 已知缺口与风险(真实清单)

1. ~~**XMM 未做上下文保存**~~ 已在 P6-1 解决:`fxsave/fxrstor` 每进程保存,`run sse` 抢占交错校验通过。
2. glibc 路径覆盖范围有限:只验证 `true`/`echo` 这类单线程 coreutils;多线程 glibc、`dlopen`、IFUNC 用户库未验证。
3. `statx/stat64` 的结构字段按核心字段填充,时间精度、`st_blocks` 等仍是最小实现。
4. 用户窗口固定基址 + 弱 ASLR;无 guard page、无 KASLR。
5. SMP:外设中断已改走 I/O APIC(定向 BSP),AP 也有内核 IDT 与本地 LAPIC 定时器,但不参与用户调度;BSP 单核 100Hz 轮转,内核堆不可重入。
6. MuFS 是固定 4MB 区域、64 文件槽/32 目录槽(单文件 3MB,8 直接块 + 单间接块);没有双/三级间接、没有碎片整理;ext2 写路径为直接块 + 单/双级间接,写缓冲仍受 8MB 上限约束。
7. USB 只做了 UHCI + HID boot 键盘;无 USB 存储/热插拔。
8. 无页缓存,文件读写走「整文件回写」路径,大文件与大并发 IO 性能有限。

---

## 7. 下一阶段里程碑(建议顺序)

1. **XMM/FXSAVE 上下文 + 每进程浮点态**(补齐 SSE 启用的正确性缺口)。
2. **页缓存 + 统一块层**,把 FAT32/ext2/MuFS 读路径改为按块缓存;ext2 三级间接写。
3. **SMP 调度**:AP 本地 APIC 定时器 + 就绪队列锁 + 把网卡/键盘重定向到 IOAPIC。
4. **USB 存储(BOT/SCSI)+ 热插拔轮询**。
5. **安全收口**:guard page、seccomp 子集、`AT_RANDOM` 之外的栈/堆随机化。
6. **glibc 覆盖面扩展**:多线程程序、`dlopen`、常用 IFUNC 库(如 libm)。

---

## 8. 固定流程与产物

- 构建:`build.ps1`(含 UEFI `BOOTIA32.EFI`),ISO:`build.ps1 -Iso`
- 回归:`verify_release.py`、`test_realso.py`、`test_glibc.py`、`test_usb.py`(必要时 audio/smp/e1000/virtio/fs)
- 打包:`release.ps1 -NoBuild -NoVerify` → `release\muos-v1.3-win32-x86.zip`
- 约束:仅本地 commit,不 push;tag `v1.3`
