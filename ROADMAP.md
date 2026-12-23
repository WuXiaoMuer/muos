# MuOS 演进路线图

目标:**运行真实的静态链接 i386 Linux 二进制**(Linux ABI 兼容),保持 32 位 x86。NT/Win32 兼容作为长期远景(见末节)。

本文描述的是已确认的架构方向;每阶段的具体设计在动工时再细化,避免过早设计。

```
阶段 0(已完成)            阶段 1                  阶段 2                  阶段 3                  阶段 4
启动/中断/内存/堆    →     higher-half 内核   →    int 0x80 syscall   →    ELF32 加载器      →     运行 Linux 二进制
多任务地基 + mmap          Ring3 用户态             基础 POSIX 语义           fork/execve              (busybox/hello)
```

## 当前进度快照(2026-12-23)

- 当前发布版本 **v1.4** 聚焦桌面界面收整、仓库首页与安装说明、版本化 i386 发布包和 SHA-256 校验文件。此轮没有运行自动化测试。
- 当前可交付架构仍为 **32 位 x86**。ISO 是 BIOS/El Torito 启动镜像，不含硬盘安装器。x86_64、AArch64 与 RISC-V 仍为规划目标。
- `sdk/include/muos_ai.h` 提供应用层 provider contract。尚无系统服务、provider、模型运行时或网络传输实现。

以下 v1.3 进度细节是 **2026-10-31 的历史快照**，不代表 v1.4 自动化测试已运行。

- 版本 **v1.3**:Shell 帮助改为分组命令表(35 条命令 + 3 个别名,`help <cmd>` 详情、Tab 补全命令与 `run` 模式、未知命令提示);启动/`logo` 界面为带边框、竖向渐变与右下投影的立体 MuOS 字标;桌面命令统一为 `desktop`(`gui` 别名);ext2 增加创建/覆盖写入;新增 `run.bat` 模式化启动与 `release.bat`/`release.ps1`(构建 → 冒烟 → `release/muos-<ver>` 与 zip)。

- 内核自检 **90/0**;`tools/verify_release.py` 的 kernel 与 ISO 两条路径均 PASS。
- `src/syscall.c` 已定义 **120+ 个 Linux i386 系统调用号**,覆盖进程/stdio、信号、文件与目录(`*at`)、管道、poll/select、mmap(匿名+文件)、stat/statfs、时间/RTC、rlimit、chown/chmod、nanosleep。
- 真实 Alpine 静态 i386 BusyBox 1.36.1(musl)可运行:`ls/cat/ps/free/df/dd/mkdir/touch/cp/mv/rm/chown/sleep/ulimit/sh` 与 shell 管道实测通过。
- 验证用例:`run`(内嵌 ELF)、`run pie`(ET_DYN/PIE)、`run dyn`(PT_INTERP + 共享库 libmu.so)、`run tls`(静态 TLS:initial-exec + global-dynamic)、`run net`(RTL8139/E1000 + ICMP/UDP socket ABI;`tools/test_e1000.py` 用 `model=e1000` 复测)、`run tcp`(双连接回显 + 真实 getsockname/getpeername + listen/accept 自连接)、`part/fatls/fatcat/fatwrite/ext2ls/ext2cat/ext2write`(MBR/GPT FAT32 与 ext2 读写)、`run vfs`(/fat、/ext2 挂载的 open/read/write/stat/getdents64,`tools/test_fs_read.py`)、`exec hello.elf`、`run fork/pipefork/execbin/sched`、`run sig`(信号)、`run thread`(CLONE_VM 线程)、`run blkpoll`(阻塞 poll)、`run at/mmapfile/poll/extra/p1`、`run ata` + `run ataread`(两次启动验证磁盘持久化)。ISO 路径额外用 QMP `screendump` 验证 VBE 文本渲染。
- 进程模型:每进程页目录 + **按需分页用户窗口**(首次访问分配零页,无预分配物理块)、Ring3 抢占式轮转调度、`clone` 线程(共享地址空间/fd 表)、信号投递(pending/blocked、handler + sigreturn trampoline、默认动作)、阻塞 `wait4/waitid/poll/read`。
- 内核为 **higher-half**(链接 0xC0100000,物理装载 0x100000,引导期自举页表 + 全 RAM 0xC0000000 别名)。
- 持久化:ATA 块设备 `/dev/hda` + **MuFS v3**(4KB 块分配 + 块位图 + 8 直接块/单间接块 + 元数据日志,4MB 区域支持 64 文件/32 目录、单文件 3MB,写穿 + 开机挂载),`tools/test_ata.py` 两次启动验证小文件、1MB 文件 + 40 个小文件与裸扇区数据都保留。
- 仍有限制:动态链接器是自研 `ld-mu.so`(SysV/GNU hash、COPY、IRELATIVE、静态 TLS 与 `.gnu.version` 已支持),并已用真实 musl loader + libc.so 与**真实 glibc 2.36** 端到端验证;网络支持 RTL8139 与 Intel E1000(先试 RTL,再试 8086:100E;E1000 为 MMIO BAR0 + 16/8 项描述符环)+ ARP/ICMP/UDP/DHCP + TCP(8 段发送队列/RTO 退避/慢开始 + 整数 CUBIC 拥塞避免、接收端 4 段乱序队列、对端窗口与 WS 缩放、3 次重复 ACK 快速重传、SACK 记分板(重传跳过已收段)与时间戳选项(TSval/TSecr)、零窗口 persist 探测、阻塞 accept);FAT32/ext2 已以 `/fat`、`/ext2` 挂载进 VFS(open/read/write/stat/getdents/unlink/rename/mkdir/rmdir,文件与目录可改名,O_CREAT/O_TRUNC),写路径为整文件回写(暂存缓冲按需从内核堆分配,8MB 上限);ext2 支持创建/覆盖/删除文件与目录(位图分配、目录项插入与合并,读单/双/三级间接,写直接+单/双级间接);MuFS 已升级为块分配 + 位图 + 单间接块,但暂无双/三级间接、无碎片整理;页面可换出到 MuFS 盘尾部(有单页与 600 页压力自检,但无 swapon 控制、无换出优先级,也未在真实低空闲内存下压测调度换出);UEFI(edk2 IA32)引导、USB HID 键盘、音频(AC'97 PCM 播放)与 SMP(LAPIC + ACPI MADT + INIT-SIPI-SIPI 启动 AP)均已实现;USB 存储未实现;帧缓冲仅在 ISO 引导路径可用(`-kernel` 仍是 VGA 文本模式),`pixel` 是像素窗口管理器。

## 后续计划(建议顺序)

- [x] 最小 SDK:`sdk/include/muos.h`(int 0x80 封装)+ `sdk/start.s` + `sdk/linker.ld` + `sdk/examples/hello.c`,`sdk/build.ps1` 用同一 i686-elf 工具链产出 ET_EXEC;`tools/test_sdk.py` 以 `-initrd` 模块运行并校验 `SDK-HELLO-OK`/argv/退出码
- [x] 包管理器 `mpkg`:宿主 `tools/mkmpk.py` 生成 MPK1 v2 包(包头含安装前缀 + 64 字节条目 + FNV-1a),MuOS 内 `mpkg install/list/info/remove` 默认装到 `/opt/<name>/`、清单写 `/pkg/<name>.list`;`tools/test_mpkg.py` 两次启动验证安装、运行、持久化、列表/信息/卸载
- [x] 仓库索引与依赖:`tools/mkrepo.py` 生成文本索引 MREPO2(名称/版本/大小/整包 FNV-1a/前缀/依赖/归档 + 条目区 HMAC-SHA256),`tools/repo_sign.py` 升级为 **MREPO3(RSA-2048 + SHA-256 PKCS#1 v1.5 签名,公钥模数编译进 mpkg)**;`mpkg repo/search/install <name>` 支持验签、`>=`/`>`/`<=`/`<`/`=` 约束下选最高版本、依赖递归安装(深度 8)与整包校验,篡改包返回 `MPKG-CHECKSUM`、篡改索引/验签失败返回签名错误、无解约束返回 `unsatisfied`;`/lib/repo.idx` 自动加载,`tools/test_repo.py` 校验签名/依赖顺序/版本选择/持久化/三类拒绝
- [x] 应用集(真实 glibc coreutils):`tools/test_apps.py` 把 `ld-linux.so.2`+`libc.so.6`(前缀 `/`)与 `echo/cat/pwd/uname/head/wc/true/false`(前缀 `/opt/coreutils`)打成 MPK 包装进 MuFS,重启后无 `-initrd` 模块直接运行;`exec` 支持多参数与 `/opt/<pkg>/bin` PATH 查找
- [x] WASM MVP:`sdk/examples/wasm.c` 用户态解释器(type/import/function/table/memory/export/elem/code/data 段,i32/**i64** 算术/比较/移位,load/store,call,**call_indirect**,select,block/loop/if/else/br/br_if/br_table/return,**f32/f64** 算术与转换,WASI `fd_write`),`tools/mkwasm.py` 生成 462B 模块,`tools/test_wasm.py` 校验 `HELLO-WASM`/`LOOP-OK`/`FLOAT-OK`/`INDIRECT-OK`/`I64-OK`/`ALL-OK`;SIMD/JIT 待做
- [x] 设备内 tcc(Debian i386 0.9.27):glibc 运行时 + tcc 包(二进制/`libtcc1.a`/头文件/**SDK 的 `muos.h`**)装进 MuFS,`tcc -B/opt/tcc/lib/tcc -nostdlib` 编译 freestanding C(含**双文件一次编译链接**),重启后再次编译与运行;`tools/test_tcc.py` 校验 `TCC-ON-DEVICE-OK`/`TCC-MULTI-OK`
- [x] 工具链放到外部卷:`mpkg install ... /ext2` 把 tcc 套装到 ext2,内核 `exec` 新增 `fat/`、`ext2/` 分支(4MB 内核暂存 → 同一 ELF 装载路径),`execve(11)` 支持 `VFS_T_EXT`;`tools/test_tcc_ext.py` 从 `/ext2/t/bin/tcc` 直接编译并在 `/ext2/h` 运行,校验 `TCC-ON-DEVICE-OK`

### P1 收尾 ABI 小缺口(低风险,继续按真实二进制驱动)
- [x] 目录 `rename/renameat`(源为目录时整棵子树改名,拒绝移入自身)
- [x] fs fd 引用计数(`unlink` 后数据保留到最后一个 fd 关闭,`dup/fork` 快照计数)
- [x] `waitid(284)`(SIGCHLD/CLD_EXITED siginfo,支持 WNOHANG)
- [x] `/proc/stat` 全量字段(`cpu/cpu0/intr/ctxt/btime/processes/procs_running/blocked`),BusyBox `top -b -n 1` 实测通过
- [x] `poll` 的真正阻塞等待(`PROC_WAIT_POLL` + 唤醒方按保存的 fd 表填充 `revents`,PIT 到期唤醒;无其他可运行进程时退回 `sti; hlt` 有界等待)
- [x] fd 打开标志:`O_APPEND` 每次写从 EOF 开始,RAM FS 与 `/fat`、`/ext2` 均支持;`O_NONBLOCK` 让 console/pipe 读写立即返回 `EAGAIN`;`fcntl(F_GETFL/F_SETFL)` 读写/切换,`F_GETFD/F_SETFD` 跟踪 `FD_CLOEXEC` 并在成功 `execve` 后关闭;`FILE/EXT` 按 `O_ACCMODE` 拒绝越权读写;`run append`/`run abi` 实测
- [x] 熵源:`getrandom(355)` 用 xorshift32(RTC/PIT 种子,单次上限一页,接受 GRND_NONBLOCK/RANDOM/INSECURE);`/dev/urandom` 与 `/dev/random` 读取随机字节/写丢弃,`run rand` 实测 `RAND-OK`
- [x] 剩余 ABI:`mremap(163,MAYMOVE/FIXED 移动复制)`、`mincore(218)`、`clock_nanosleep(267,相对/绝对)`、`clock_getres(266,10ms)`、`getcpu(318)`;`run abi` 一并实测 `ABI-OK`

### P2 进程模型升级(结构性)
- [x] 每进程页目录 + 按需分页用户窗口(CR3 切换);**fork 页级 COW**(物理帧引用计数,父/子页表只读,写故障复制单页并重载 CR3),exec 前释放全部用户页再重新缺页装入
- [x] 可配置沙箱:`build.ps1 -SandboxMB`(默认 64,>=8 且 4MB 倍数),`USER_SIZE` 由宏派生,窗口边界按沙箱尺寸取整(仅虚拟地址,物理页按需分配)
- [x] 按需分页(用户页首次访问由缺页处理分配零页;页目录初始只映射 trampoline)
- [x] 页面换出/swap:MuFS 盘(无分区表且无 FAT/ext2)尾部约一半空间作为交换区(上限 32MB),空闲页低于 128 时调度节拍换出未共享用户页(PTE 存槽号,COW 共享页不换出),缺页从槽读回并释放槽;`swaptest` 验证单页闭环,`swapstress` 在 3 个临时地址空间各换出/读回 200 页(共 600 页)并逐字节校验
- [x] higher-half 内核:链接 0xC0100000,`AT()` 指定物理装载 0x100000;boot.s 自举页目录(identity 0..8MB + 0xC0000000),mm_init 全量 identity 映射物理 RAM(上限 3GB)并只把前 16MB 别名到 0xC0000000,高窗口其余部分留给内核堆;`-m 2G`/`-m 3G` 实测启动 + 90 项自检通过
- [x] 抢占调度:Ring3 进程 100Hz 轮转,`waitpid` 阻塞让出 CPU(内核 shell 不参与调度)
- [x] `clone` 线程(`CLONE_VM/CLONE_FS/CLONE_FILES/CLONE_THREAD/CLONE_SETTLS`)、每线程内核栈与 TLS
- [x] 信号投递:pending/blocked 掩码、`signal/sigaction/rt_sigaction/sigprocmask`、handler + sigreturn trampoline(或 libc restorer)、默认终止动作(SIGKILL/SIGTERM 等)、`alarm`
- [x] 阻塞 `read`(pipe/console)与阻塞 `poll`,均由写端/键盘 IRQ/PIT 唤醒
- [x] 线程同步:`futex(240)` 的 WAIT/WAKE、WAIT_BITSET/WAKE_BITSET、REQUEUE/CMP_REQUEUE(仅同一地址空间内按用户字唤醒,值不匹配返回 EAGAIN,超时返回 ETIMEDOUT,REQUEUE 可把等待者迁移到第二个地址),`sched_yield(158)`、`set/get_robust_list(311/312,线程退出时遍历 robust list 清零仍持有的锁字并唤醒等待者)`;`run futex` 实测 `FUTEX-OK`
- [x] libc 启动小项:`prctl(172)` 的线程名/DUMPABLE/KEEPCAPS、`sched_set/getaffinity(241/242)`(单 CPU 掩码)、`madvise(219)`、`fadvise64(250)`、`tkill/tgkill(238/270)`;`run abi` 实测 `ABI-OK`

### P3 动态链接与更大程序
- [x] `ET_DYN`/静态 PIE 加载:load bias、`PT_DYNAMIC`、`R_386_RELATIVE/GLOB_DAT/JMP_SLOT/32` 重定位
- [x] 完整 auxv(`AT_PHDR/PHENT/PHNUM/PAGESZ/BASE/ENTRY`);`run pie` 实测 `PIE-RELOC-OK`
- [x] `PT_INTERP` 解释器路径解析(MuFS `/lib/...` 优先,回退内嵌 blob),解释器映射到 `0x08200000`,`AT_BASE` 指向其 load bias
- [x] 共享库(`ET_DYN .so`)映射 + 动态链接器 `ld-mu.so`(`DT_NEEDED` 递归装载、SysV hash **与 .gnu.hash** 符号解析、`R_386_RELATIVE/32/PC32/GLOB_DAT/JMP_SLOT/COPY/IRELATIVE`);`run dyn` 实测 `DYN-OK`(libmu.so 用 GNU hash 构建)
- [x] 静态 TLS:`PT_TLS` 解析 + 变体 II 布局(TP `0x08780000`,主程序块贴 TP、库向下)、`.tdata/.tbss` 复制清零、`gs:0` 自指针、`set_thread_area(243)` + 选择子 `0x33`;支持 `R_386_TLS_TPOFF/IE/GOTIE/LE/IE_32/LE_32/TPOFF32/DTPMOD32/DTPOFF32` 与 `%eax` 传参的 `__tls_get_addr`;`run tls` 实测 `TLS-OK`
- [x] 真实 musl 动态链接:Alpine i386 动态 BusyBox + `ld-musl-i386.so.1` + `libc.musl-x86.so.1` 以 `-initrd` 模块进入,内核以 `/lib/<module>` 只读文件暴露大于 64KB 的库,`interp_find` 按基名找到解释器,musl 自行解析 `DT_NEEDED` 并运行 `echo/uname/ls`(`tools/test_realso.py`);交互式 shell 尚未验证
- [x] 真实 glibc 动态链接:Debian 12 i386 `libc6_2.36` 的 `ld-linux.so.2`/`libc.so.6` + `coreutils` 的 `true/echo` 作为 4 个 `-initrd` 模块,内核只映射解释器段(`elf32_map_only`),glibc 自行完成 RELATIVE/RELR/TLS 自举、`openat/statx/mmap2/mprotect` 映射 libc;`tools/test_glibc.py` 校验 `mods count=4`、加载器入口、`true` 退出码 0、`echo GLIBC-OK` 且无 fault

### P4 平台外设
- [x] ATA PIO(primary master,28-bit LBA)块设备 `/dev/hda`,读/写/部分扇区 RMW;`tools/test_ata.py` 两次启动验证持久化
- [x] 持久化文件系统 MuFS v3:块 0 超级块、块 1 块位图、块 2–4 inode 表(64×144B)、块 5 目录表、块 6–11 元数据日志、块 12 起 4KB 数据块;每 inode 8 直接块 + 1 单间接块(单文件 3MB),64 文件/32 目录;数据写穿、结构性变更走日志,`fsync/sync` 全量刷新,开机挂载或首次格式化;`run fsata`/`run fsbig` → 重启 `run fsread`/`run fsbigread` 验证(含 1MB 文件与 40 个小文件)
- [x] 网络:PCI 枚举 + RTL8139(轮询 ISR,32K RX 环)+ Intel E1000(82540EM,BAR0 128KB uncached MMIO、16 项 RX / 8 项 TX 描述符环、EEPROM MAC、轮询 DD)回退链 + ARP/IPv4/ICMP echo/UDP + DHCP 客户端;`run net` 实测 ping 网关与 DNS 查询成功,`tools/test_e1000.py` 在 `model=e1000` 下验证 `NET-OK`/`TCP-OK`/`BACC-OK`
- [x] 分区与真实文件系统:MBR 4 项 + GPT(保护性 MBR → LBA1 头/LBA2 表项,Basic Data GUID);FAT32 读取(8.3/VFAT 长名/簇链/子目录)与**写入**(创建/覆盖 8.3 文件、簇分配与释放、双 FAT 写穿);ext2 读取(超级块/组描述符/直接块 + 单/双/三级间接)与**写入**(块/inode 位图分配、目录项插入/分裂/合并、覆盖前释放旧块、删除文件并回收块与 inode、空闲计数更新);有分区表时 MuFS 拒绝格式化;`part/fatls/fatcat/fatwrite/ext2ls/ext2cat/ext2write` + `tools/test_fs_read.py`(MBR/GPT FAT32 + ext2 镜像含 300KB 双间接文件 + 二次启动写入持久化)实测通过
- [x] MuFS 元数据写前日志:提交前把 meta/dir 副本写到扇区 10–15 并置扇区 9 头魔数,真实表写完后清除;挂载时发现有效头即重放。槽位引用计数归零后回收(空间回收已随 unlink 生效)
- [x] FAT32/ext2 接入 VFS:`/fat`、`/ext2` 挂载,路径解析落到卷内文件;用户态 `open/read/write/stat/lseek/getdents64/unlink/rename/mkdir/rmdir` 直接读写分区文件(open 支持 `O_CREAT/O_TRUNC`,写为整文件回写,暂存缓冲按需从内核堆分配、8MB 上限;ext2 写路径为直接块 + 单/双级间接,`run vfs` 512KB 写实测),`rename` 保留数据簇、`unlink` 回收簇链/inode 并清理 LFN 项,目录删除前校验仅剩 `.`/`..` 并回收目录簇/inode,目录改名会同步修正 `..` 与链接数;`ls /fat`、`cat /fat/<file>` 与 `run vfs` 实测通过
- [x] socket ABI:i386 `socket(359)/bind(361)/connect(362)/listen(363)/accept4(364)/sendto(369)/recvfrom(371)/shutdown(373,SHUT_RD/SHUT_WR/SHUT_RDWR 半关闭)/getsockname(367)/getpeername(368)` + `socketcall(102)` + **`socketpair(360,AF_UNIX 内核内成对队列,8KB 环形缓冲)`、`sendmsg/recvmsg(iovec 聚合/散射)`、`getsockopt/setsockopt(SO_TYPE/SO_ERROR/SO_RCVBUF/SO_SNDBUF/TCP_NODELAY)`**;fd 16–23 映射到 8 个 socket 槽,`poll/select` 支持 socket 数据/空间/EOF-HUP 就绪,`fcntl(F_SETFL,O_NONBLOCK)` 让 recv/accept/TCP send 直接返回 EAGAIN、非阻塞 connect 返回 EINPROGRESS 并由 poll(POLLOUT) 报告完成;AF_UNIX 8KB 环满时 send 阻塞,对端 recv 后由内核补发并唤醒
- [x] TCP(SOCK_STREAM):SYN/SYN-ACK/ACK、PSH 数据、FIN/ACK,127.0.0.1 回环 + 内核 port 7 echo;8 段发送队列 + 队列头 RTO 指数退避(最多 5 次)、ACK 逐段退休、慢开始 + 整数 **CUBIC 拥塞避免**(C=0.4、beta=0.7,`cubic_k=100*cbrt(0.75*W_max/MSS)` ticks,目标窗口按 `dt³/2500` milli-MSS 计算);接收端 4 段乱序队列(按 `rcv_nxt` 连续推进)、对端窗口跟踪与 **WS 窗口缩放协商**(SYN/SYN-ACK 带 shift=4,按对端 shift 放大 `snd_wnd`);**快速重传**:连续 3 个重复 ACK 立即重传队头、按 CUBIC beta 收缩(`ssthresh=0.7*cwnd`)、`cwnd=ssthresh+3*MSS` 进入快速恢复,完整 ACK 后退出并回落到 `ssthresh`;`accept` 在无待完成连接时阻塞(由握手完成事件唤醒,`run baccept` 实测);启动自检 `TCP-REORDER-OK`/`TCP-WSCALE-OK`/`TCP-FASTRETX-OK`/`TCP-CUBIC-OK`;`getsockname/getpeername` 返回真实四元组;`run tcp` 实测双连接回显、真实 socket 名、`listen/accept` 自连接(`TCP-OK`/`ACCEPT-OK`)与 `socketpair`/`getsockopt`/`sendmsg·recvmsg`(`pair-ok`)、2KB 大块收发(`big-ok`),以及 `shutdown(SHUT_WR)` 半关闭后对端在排空缓冲后 `recv` 返回 0(`shutdown-ok`);**SACK/时间戳**:SYN 协商 MSS/SACK-permitted/TS/WS,ACK 携带 SACK 块(最多 2 段),发送队列按 `sacked` 标记,快速重传与 RTO 跳过已收段;时间戳回显 `TSecr`;自检 `TCP-SACK-OK`/`TCP-TS-OK`
- [x] VBE 线性帧缓冲:ISO 引导(`boot_cd.s`)用 INT 10h 4F00/4F01/4F02 设置 800×600×32(回退 1024×768×32 / 800×600×24/16),描述符写 0x6F00;内核 `fb.c` 恒等映射显存并把 80×25 影子文本网格用 8×8 字模渲染;`-kernel` 路径仍为 VGA 文本模式
- [x] 像素窗口管理器(`pixel`,ISO/VBE):4 个窗口(Activity/System/Editor/Workspace),每窗口 32-bit 后备缓冲 + 合成器 + 全屏双缓冲(`fb_blit32`);鼠标拖动标题栏/关闭/聚焦置顶,文本窗口可拖动滚动条,Workspace 提供消息输入、追加与清除活动记录、可选择/滚动的列表控件和下拉菜单;绘制使用 8 级裁剪栈(列表视口、菜单弹层、任务栏文本均受限);键盘输入到焦点窗口,任务栏与 8×16 文字(8×8 字模纵向 2 倍);ESC 返回文本 shell;`tools/test_wm.py` 是此前的验证脚本,本次 v1.4 未运行
- [x] 其他网卡:新增 **virtio-net**(现代 virtio 1.0 PCI:解析厂商 capability 取 common/notify/device 配置区,BAR 映射 uncached,协商 `VIRTIO_F_VERSION_1`+MAC,分离的 desc/avail/used 队列,RX 回收与 TX used-ring 同步,12 字节 `virtio_net_hdr`);初始化回退链 RTL8139 → E1000 → virtio,`tools/test_virtio.py` 在 `model=virtio-net-pci` 下验证 `NET-OK`/`TCP-OK`/`BACC-OK`
- [x] 更多字体尺寸:文本窗口首行标题用 3 倍字号(24px 高,8×8 字模 ×3)绘制,正文保持 8×16;菜单标题 2 倍;`tools/test_wm.py` 统计 System 窗口标题区近白像素(`system heading 3x`)

## 阶段 0:地基(已完成,2026-09)

- [x] multiboot mmap(E820)解析,物理位图分配器边界修复
- [x] 全 RAM 恒等映射(消除分配器/分页 4MB 失配)
- [x] 内核堆 kmalloc/kfree/kcalloc
- [x] 调度器死代码清理,task_t 入堆;IDT 256 项全覆盖(0x80 现为系统调用门)
- [x] 公共字符串库(标准名,防 freestanding 隐式调用链接失败)
- [x] 键盘/中断 EFLAGS 纪律;自检套件扩到 46 项(含 >4MB 分页、堆、mmap;当前 90 项)
- [x] ISO 启动路径修复(入口=镜像首字节);构建脚本零硬编码路径

## 阶段 1:内核与用户态隔离(基本完成)

目标:内核搬到 3GB+ 高地址,进程跑在 Ring 3,具备真正的上下文切换。

- [x] higher-half 内核:linker.ld 虚拟地址 0xC0100000、`AT()` 物理 LMA 0x100000;boot.s 自举页表;mm_init 建立全 RAM 的 0xC0000000 别名(内核代码/数据/静态区都跑在高地址)
- [x] 每进程页目录;内核映射区在所有页目录中共享(拷贝内核 PDE;用户窗口 PDE 32–34 私有)
- [x] TSS(仅 ESP0/SS0,单 CPU 不需要任务门);GDT 中加载
- [x] 系统调用入口桩:`cli → int 0x80 → 切换内核栈(从 TSS)→ 保存用户寄存器`
- [x] Ring3 进入/退出:`iret` 到用户代码段 0x1B/数据段 0x23,时钟中断可从 Ring3 正常返回
- [x] `fork`:页级 COW 共享父进程物理页 + fd/cwd/brk 快照,子进程立即 READY,由抢占调度并发运行
- [x] 抢占调度:IRQ0 每 tick 在 Ring3 进程间轮转,阻塞的 `wait4/waitid/poll/read` 让出 CPU
- 验收:`run sched` 两个 Ring3 子进程输出交错、`run thread` 两个线程共享全局变量

**2026-10 进展**:首个 Ring3 C 程序(`user/hello.c`)已跑通 —— 用户窗口固定为 0x08048000 起 8MB **虚拟**窗口,每个进程有私有页目录与按需分页的用户页,CR3 切换而不是搬移快照;`run fork` 父 fork → 子 execve → 子 exit 42 → 父 waitpid 收尸;`run sched` 两个子进程被 100Hz tick 抢占交错执行,`run thread` 验证 `clone(CLONE_VM)` 线程共享地址空间。

## 阶段 2:系统调用框架(基础调用已跑通)

目标:稳定的内核/用户边界,i386 Linux syscall 语义。

- [x] int 0x80 分发器:eax=调用号,ebx/ecx/edx 传参,返回值 eax;错误约定 `-errno`;未知号返回 `-ENOSYS` 并串口记录
- [x] 第一批中的 `exit(1) read(3) write(4) open(5) close(6) getpid(20) getuid(24) brk(45)`;`fork(2)`、`waitpid(7)/wait4(114)`、`execve(11)` 已实现(每进程地址空间 + 抢占调度)
- [x] 用户态堆:brk 与匿名 mmap 在沙箱内 bump(页级 vmm 分配待做);文件 mmap 已支持(见阶段 4)
- [x] poll/select 就绪语义:`poll(168)/ppoll(309)/select(82)/_newselect(142)/pselect6(308)` 返回当前可读/可写状态;`poll`/`ppoll` 真正阻塞,由 pipe 写端/键盘 IRQ/PIT 唤醒(唤醒方按目标进程保存的 fd 表填 `revents`)
- [x] 用户 fd 表:stdio 0/1/2 + 文件 fd 从 3 起,映射 RAM FS 槽位并维护偏移;随进程切换保存/恢复(`proc_fd_state`),线程可经 `CLONE_FILES` 共享
- [x] fs 句柄引用计数(open 计数/close 释放),防止文件被删除后 fd 悬空
- [x] 信号:pending/blocked 掩码、handler + sigreturn、默认终止动作;`wait4/poll/read` 可被信号打断返回 EINTR
- 验收:`user/hello.c` 已通过 int 0x80 打印字符串、读键盘、文件读写、uname、mmap 并正常退出;下一步用真实 i386 二进制补调用清单

## 阶段 3:ELF32 加载器与进程模型

目标:从"文件系统里的 ELF"创建进程。

- [x] ELF32 头解析:program headers、p_type=LOAD 段载入沙箱、bss 清零;支持 ET_EXEC 与 ET_DYN(PIE,带 load bias 与动态重定位)
- [x] 初始栈:argc/argv 按 System V i386 布局压栈,`_start` 进入 `main`
- [x] ELF 来源:内核内嵌 blob + RAM FS 文件 + Multiboot `-initrd` 模块(`execmod`)
- [x] `execve` 系统调用:预校验 ELF → 释放全部用户页(按需分页)→ 重载段/栈,保留 fd/cwd/brk,同一 pid 原地替换
- [x] 命令行参数传入(argv 数组/字符串从用户空间拷贝);stdin/stdout/stderr 由 fd 表预开
- [x] waitpid/exit 收尸:`PROC_ZOMBIE` + exit status 编码;父进程 `wait4` 运行子进程并回收
- [x] shell 改造:虚拟 `/bin/<applet>` → busybox 模块 + PATH 查找 + fork+execve;`sh -c 'ls'`、`echo hi | cat` 通过
- 验收:`run fork` 完成 fork→execve→exit→waitpid;`ps` 读取 `/proc/<pid>/stat|cmdline`

## 阶段 4:Linux ABI 兼容面

目标:运行真实 Linux 静态二进制(如 busybox i386 静态构建)。

- [x] 起步:`old_mmap/munmap(90/91)`(匿名 + 文件映射)、`uname(122)`、`lseek(19)`、uid/gid
- [x] 真实静态 i386 BusyBox 1.36.1 进入 Ring3 并运行 `echo`(i386 TLS、exit_group、uid32、ioctl、dup2、envp/auxv 栈)
- [x] BusyBox `ls/cat` 需求集:根目录 fd + `getdents(141)/getdents64(220)`、`stat/lstat/fstat(64)`、`statx(383)`、`access(33)`、`getcwd(183)`、`writev/readv(145/146)`、`rt_sigaction(174)`、`fcntl(64)`、`llseek(140)`、`sendfile(64)`、可关闭的 stdio fd
- [x] 扁平 VFS 文件变更:`unlink(10)`、`rename(38)`、`fs_rename`;`utimes/futimesat/utimensat` 校验路径后成功(时间戳不持久化)
- [x] 元数据/截断/同步:`chmod(15)/fchmod(94)`、`chown(16)/lchown(182)/chown32(212)/lchown32(198)`、`fchown(95/207)/fchownat(298)`、`readlink(85)`、`truncate(92/193)/ftruncate(93/194)`(增长零填充、缩小改 size)、`fsync(118)/fdatasync(148)/sync(36)`;`getrlimit(76)/ugetrlimit(191)/setrlimit(75)/prlimit64(340)`,`ulimit -n` 实测返回 11
- [x] 睡眠/统计:`nanosleep(162)`(`sti; hlt` 等 PIT tick)、`times(43)`、`getrusage(77)`;BusyBox `sleep 0.1` 与 `chown 0 /notes.txt` 实测通过
- [x] 文件 mmap:RAM FS 槽位与 `/proc` 快照按页拷入沙箱并零填充,`old_mmap` 字节偏移、`mmap2` 页偏移,`MAP_FIXED` 在沙箱内允许;`MAP_SHARED` 在 `msync(144)`、`munmap`、进程退出时回写文件
- [x] 验收:`ls /`、`cat /notes.txt`、`pwd`、`id`、`uname -a` 与 20+ applet(含 `ls -l`、`wc`、`grep`、`sed`、`od`、`cp/rm/mv/touch`)全部通过;`ENOENT`/`ENOTDIR`/`EBADF` 路径也符合 Linux 行为
- [x] 设备与虚拟文件:`/dev/null` `/dev/zero` `/dev/console` 内核态字符设备;`/proc/{meminfo,uptime,version,cpuinfo,mounts}`、`/etc/mtab` 只读快照
- [x] `statfs/fstatfs(99/100)`、`statfs64/fstatfs64(268/269)`、`sysinfo(116)`;统一 0..10 fd 表后 `dup/dup2` 支持 stdio 重定向,`free/df/dd/stat -f` 实测通过
- [x] 进程 ABI:`fork(2)`、`waitpid(7)/wait4(114)`、`execve(11)`(每进程独立页目录 + 按需分页用户页,抢占并发)
- [x] 管道 ABI:`pipe(42)/pipe2(331)`、fd 表 PIPE_READ/WRITE、shell 管道 `echo hi | cat`
- [x] 真正并发:`clone` 线程(CLONE_VM/FILES/THREAD/SETTLS)、信号投递、抢占调度、每进程页目录
- [x] 目录层级:`mkdir/rmdir`、子目录路径解析、直接子项枚举、跨目录文件 `rename`;`mkdir -p`/`cp`/`mv` 实测通过
- [x] `*at` 族:`openat(295)`、`mkdirat(296)`、`fstatat64(300)`、`unlinkat(301,含 AT_REMOVEDIR)`、`renameat(302)`、`readlinkat(305)`、`fchmodat(306)`、`faccessat(307)`;绝对路径/`AT_FDCWD`/目录 fd 三种解析,`AT_EMPTY_PATH` 支持;`run at` 用例与 BusyBox `mkdir/touch/ls/rm` 回归通过;目录 rename 已支持整棵子树改名
- [x] `/proc/<pid>/{stat,status,comm,cmdline}` 与动态 PID 目录;`ps` 显示 kernel/busybox
- [x] `/proc/loadavg`、`/proc/stat`、`/proc/self/maps`(maps 由地址空间 VMA 表生成,随 mmap/mprotect/munmap/mremap 更新)
- [x] `vmstat/top` 所需的 CPU 统计字段(`/proc/stat` 全量,`top -b -n 1` 通过);内存统计已有 `/proc/meminfo`
- [x] errno 起步对齐(EBADF/EFAULT/EINVAL/ENOENT/ENOTDIR/EISDIR/ENOMEM/ENOSYS 等);`uname` 已回报 MuOS/muos/i386
- [x] `stat` 族返回 MuOS 假 identity:根目录 `S_IFDIR|0755`、文件 `S_IFREG|0644`、`st_dev=1`、块大小/块数按 MuFS 4KB 块计算
- [x] errno 与 Linux 做一次全量审计(尤其 `statx` flags/mask 与 `sendfile` 边界):`statx(383)` 现在接收 flags/mask 并校验(未知位 EINVAL、空路径需 `AT_EMPTY_PATH`),`sendfile` 校验 in_fd 类型/同 fd/负偏移并对 count 做 Linux 上限截断;`run abi` 增加 `statx=-22/-22/-2/0/2047 sendfile=0/-22/1` 断言
- [x] RTC 读取(CMOS,桌面任务栏时钟);`time(13)`/`gettimeofday(78)`/`clock_gettime(265/403)` 返回真实 UTC epoch
- [x] RTC → epoch 换算(CMOS 年月日 + 世纪寄存器 + 闰年 civil-days 算法),RAM FS 记录 atime/mtime/ctime,`date/ls -l/stat/touch` 显示真实时间
- [x] 零页/地址布局:用户窗口从 `0x08048000` 起,`mm_user_fault` 与 `mmap(MAP_FIXED)` 都拒绝低于 `USER_BASE` 的地址,因此 NULL 解引用必然触发页故障;`run nullpage` 验证 `mmap(0)`/`mmap(0x08047000)` 均失败、`/proc/self/maps` 不含 `00000000-` 行,且子进程解引用 NULL 以 139(SIGSEGV)退出而父进程继续运行
- [x] 方法学落地:每个真实二进制暴露的缺失 syscall 即刻补齐,串口只记录一次未知号;本轮 BusyBox 已驱动出完整 VFS 元数据面与 `/dev`/`/proc` 基础
- 验收:`echo/ls/cat/free/df/dd` 已通过;下一步以 `sh -c`、管道、`ps` 暴露的 `fork/pipe/proc` 需求作为清单

**方法学**:不要预先实现"完整 Linux"——用真实二进制当测试驱动,qemu 串口 + panic dump 定位缺失调用,逐个补齐。

## 阶段 5(远景):NT/Win32 兼容

仅记录依赖关系,不入排期。Linux ABI 优先的原因:规范公开、syscall 面小且稳定、有海量现成二进制可测;Win32 是用户态 API 家族(数百个 DLL 导出函数),必须先有进程/内存/句柄基础设施。

前置依赖:阶段 1–3 全部完成 + VFS 抽象层 + 句柄/对象管理器(Object Manager 语义)。

- PE/COFF 加载器(与 ELF 加载器并列的另一前端)
- Win32 子系统进程模型(csrss/服务于窗口的形态简化为单内核模块)
- 关键 DLL 子集:kernel32(进程/内存/文件)、user32/gdi32(接 win7.c 桌面)——工作量按 wine/reactos 经验是 Linux ABI 的一个数量级以上

## P6–P10 完善路线(2026-12 规划)

定位:MuOS 已能运行真实 glibc 二进制、带包管理与设备内工具链。"完善"按三层推进:**正确性与地基 → 真实软件兼容面 → 设备/桌面生态**,最后补安全与工程化。每项都给出可验证的验收条件。

### P6 内核正确性与存储地基(最高优先)

- [x] **FPU/SIMD 每进程上下文**:`fxsave/fxrstor` 512B 保存区(16B 对齐)、首次运行默认 FCW=0x37F/MXCSR=0x1F80、exec 不重置;验收:父子进程各跑 SSE 循环并被 100Hz 抢占交错,结果仍精确(`run sse` → `SSE-OK`,关闭 fxsave 时同一测试变 `SSE-BAD`)。
- [x] **外设中断走 I/O APIC**:解析 MADT IRQ Source Override(IRQ0→GSI2 等)、按 GSI 编程 0–15 号红边表(向量 0x20+n、PCI 9–11 level/active-low、其余 edge/high)、中断结束发 LAPIC EOI 并掩蔽 8259;修复 MADT type-1 表项 IOAPIC 地址偏移(+4,原 +8 读到 GSI base);验收:`-smp 2` 下定时器/键盘/网卡/ATA 全部经 I/O APIC 工作(`tools/test_ioapic.py`)。
- [x] **AP 独立中断与本地定时器**:AP 装载内核 IDT、开启自己的 LAPIC、编程 LAPIC 定时器(periodic、向量 0x40、除数 16)后 `sti; hlt` 空闲,每 CPU 计数在 `cpus` 中显示;验收:`tools/test_smp.py` 校验 AP 心跳与 LAPIC tick 都推进。
- [ ] **AP 参与用户调度**:每 CPU TSS/GDT、每 CPU 运行队列与负载均衡、IPI(唤醒/TLB shootdown)、调度器与内核堆自旋锁;验收:`-smp 2` 下两 CPU 都跑用户进程、90 项自检 + 网络回归通过。
- [ ] **统一块层 + 页缓存**:4KB buffer cache、脏页延迟回写、预读;FAT32/ext2/MuFS 共用;简单 IO 调度(电梯/合并);验收:`dd` 大文件读写吞吐提升且断电前 `sync` 语义正确。
- [ ] **VFS 抽象**:inode/dentry、符号链接/硬链接、mount 表、`file_operations` 多态;tmpfs/devtmpfs;验收:`ln -s`/`ln`/`mount` 语义、BusyBox 相关 applet 通过。
- [ ] **内存完备**:PAE + NX(W^X)、OOM 回收策略、mmap 回写一致性、栈 guard page;验收:JIT/WASM 代码页可写不可执行切换、OOM 下不 panic。

### P7 真实软件兼容面

- [ ] **多线程 glibc**:`libpthread` 的 mutex/cond/join、动态 TLS、信号栈切换;验收:一个 i386 多线程测试程序稳定跑完。
- [ ] **dlopen/IFUNC**:`ld.so` 对共享对象的完整路径,用 tcc `-shared` 产 `.so` 做插件测试。
- [ ] **进程会话/终端**:tty/termios/控制终端、进程组与会话、作业控制(shell `&`/`fg`/`bg`)。
- [x] **epoll 子集**:`epoll_create1/create`、`epoll_ctl(ADD/DEL/MOD)`、`epoll_wait/epoll_pwait`(level-triggered,支持超时与 EPOLLHUP/ERR,epoll fd 纳入用户 fd 表,关闭时释放实例);`run epoll` + `tools/test_epoll.py` 校验。**未做**:EPOLLET/EPOLLONESHOT。
- [x] **eventfd/timerfd**:`eventfd/eventfd2`(64 位计数、`EFD_SEMAPHORE`、非阻塞语义)与 `timerfd_create/settime/gettime`(一次性/周期、相对与 `TFD_TIMER_ABSTIME`),两种 fd 均接入 poll/epoll 就绪判定并在关闭时释放实例;`run evfd` + `tools/test_evfd.py` 校验。
- [x] **signalfd**:`signalfd/signalfd4`(掩码含 SIGKILL/SIGSTOP 剥离、重复调用改绑掩码、`SFD_NONBLOCK/SFD_CLOEXEC`),读返回 128 字节 siginfo(仅填 `ssi_signo`);就绪 = owner 进程的 pending & 掩码,阻塞读走 `PROC_WAIT_READ` 真阻塞,匹配信号由 `proc_signal_send` 直接完成读(eax=128),不匹配信号仍按 EINTR 唤醒;`run sigfd` + `tools/test_sigfd.py` 校验。**未做**:inotify、`sendmsg/recvmsg`。
- [ ] **更多文件系统**:ext4(只读起步)、ISO9660、procfs 可写项。
- 验收:Debian coreutils 全量 + 多线程程序 + dlopen 插件 + `wget` 走 DNS。

### P8 网络与设备

- [ ] **TCP 完整状态机**:RTT 估计/重传/窗口/半关闭/`TIME_WAIT`;DNS 解析器;DHCP 续租;loopback。
- [ ] **驱动模型**:PCI 枚举 + 驱动注册表;virtio-blk、AHCI、USB 存储;验收:挂载并读写虚拟磁盘。
- [ ] **显示/输入**:framebuffer console、多分辨率、输入设备扩展;验收:VBE 下文本控制台可滚动。

### P9 桌面与应用生态

- [ ] **桌面**:合成器、字体、终端模拟器、文件管理器、桌面会话启动。
- [ ] **WASM/tcc**:SIMD/JIT、WASI 文件预打开;tcc 完整头文件与多文件(已起步)。
- [ ] **仓库工程化**:每包独立签名、密钥轮换/吊销、多仓库优先级、CI 构建与镜像产物。

### P10 安全与可维护性

- [ ] setuid exec、capabilities、umask 落盘、审计日志。
- [ ] 内核加固:stack canary、只读内核段、SMAP、加强 ASLR。
- [ ] 测试基建:QEMU 矩阵(BIOS/UEFI/SMP/2–3GB)、syscall fuzz、故障注入、覆盖率统计。
- [ ] 文档:架构手册、驱动移植指南、发布与回滚流程。

### 明确不做/降级

- Win32/NT 子系统:保持阶段 5 远景,不排期。
- x86_64 重写:现有 i386 ABI 是最大兼容性资产,暂不迁移。
- 真实 GPU 驱动:保留 VBE framebuffer 与软件合成。

### 推荐执行顺序

1. P6-1 XMM 上下文(正确性隐患,改动小)
2. P6-2 锁/IOAPIC 多核
3. P6-3 块层/页缓存 → P6-4 VFS
4. P7-1 多线程 glibc → P7-2 dlopen
5. P8-1 TCP 完整化 → P8-2 存储驱动
6. P9 桌面/生态 → P10 安全与工程化

## 附:近期工程债(不阻塞主线)

- [x] fs 短写告警:`fs_write_at` 按 `FS_MAX_SIZE`(3MB)截断并返回实际写入量,`write(2)` 原样返回该短计数(不谎报全量成功);`run append` 用 3MB+4KB 写入验证返回 3145728 且 `stat` 大小同步
- [x] 内核堆 Grow:1MB 起步,耗尽时按 256KB 追加映射新页(独立虚拟窗口,跳过 RAM 别名/MMIO),16MB 上限;大块分配自检通过
- [x] higher-half 内核(0xC0000000),用户窗口 PDE 私有、其余 PDE 共享内核 identity + high 映射
- [x] 网卡(RTL8139 + Intel E1000 + virtio-net)+ IPv4 socket ABI(ARP/ICMP/UDP)+ DHCP + 最小 TCP(SOCK_STREAM);[x] VBE 线性帧缓冲(ISO 路径);[x] IRQ 驱动方式(PCI interrupt line → PIC,handler 只置位+屏蔽,下一 tick 收包后解屏蔽;无中断线时回退轮询);MuFS 仍是整槽布局,无块分配位图/碎片整理
- [x] 符号版本化:解析 `DT_VERSYM/DT_VERDEF/DT_VERNEED`,按版本名筛选提供者并处理隐藏版本位;未版本化 `.so` 仍兼容
- [x] 动态链接器兼容真实 libc 产物:真实 musl(Alpine BusyBox + `ld-musl-i386.so.1`,`tools/test_realso.py`)与真实 **glibc 2.36**(Debian 12 i386 `ld-linux.so.2` + `libc.so.6` + coreutils `true/echo`,`tools/test_glibc.py`)均端到端跑通;为此新增解释器只映射(`elf32_map_only`,glibc 自行重定位)、模块 fd 的 `mmap2`、mmap bump 区从解释器末尾起算、SSE/SSE2 启用
- [x] `MAP_SHARED` 写回文件;`munmap` 释放页帧/交换槽;`mprotect` 支持只读(PTE bit9)与 `PROT_NONE`(PTE bit10,读写均按违规故障),未映射页先缺页建立零页再施加保护(`run mmapfile` 的 `mprotect-remap-ok`)
- [x] 安全基础:SMEP(CPUID leaf7 EBX bit7 时置 CR4 bit20);弱 ASLR(栈顶 0..7 页、`AT_RANDOM` 使库基址偏移 0..31 页)
- [x] uid/gid 与文件权限:MuFS 元数据保存 owner/mode(v2),`getuid/getgid/setuid/setgid` 生效,open/access 按 rwx 检查(目录需 x),chmod/chown 落盘;`run perm` 实测非 root 读 0600 被拒、读 0644 成功
- [x] 真 PS/2 鼠标驱动(8042 aux 初始化、IRQ12 与键盘共享 drain、文本光标、点击/拖拽)
- [x] panic 打印带 addr2line 说明(已加 -g):`isr_handler` 在寄存器 dump 后遍历 EBP 链输出最多 8 帧返回地址(只接受 higher-half 地址,指针不前进即停止),并打印 `i686-elf-addr2line -f -e build/kernel.elf <addr>` 提示
- [x] ISO 路径构造最小 mb_info:`boot_cd.s` 用 BIOS INT 15h/E820 收集内存图,生成带 MEM|MMAP 的 Multiboot info(0x5600/0x5800)并交给内核;仅 BIOS 无 E820 时才回退 32MB
- [x] ACPI:RSDP(EBDA/0xE0000) → RSDT/XSDT → FADT,取 PM1a_CNT;`poweroff` 写 SLP_TYPa=5|SLP_EN(回退 QEMU 0x604/0xB004),`reboot` 走 8042 复位线。表头按 36 字节标准布局解析(旧版结构体偏移错误导致 FADT/MADT 永远找不到),表指针允许 4 字节对齐,ACPI 表位于可用 RAM 之上的保留尾部,读取前按需 `mm_map_page` 恒等映射
- [x] 基础音频:Intel 82801AA AC'97(QEMU `-device AC97`),NAM/NABM 双 I/O BAR,冷复位 + 主/PCM 音量 0dB + 48kHz,32 项描述符环 + 64KB 静态缓冲的 440Hz 方波;tick 检测 DCH 重新挂环,`sound`/`sound off`/`sound info`,`tools/test_audio.py` 校验 DMA 位置推进
- [x] SMP/APIC:LAPIC 映射并启用(SVR)、ACPI MADT 解析(首个 I/O APIC 地址 + 启用 CPU 的 APIC id + IRQ override)、真实模式跳板(0x8000/参数块 0x7F00)执行 INIT-SIPI-SIPI 启动 AP;**AP 装载内核 IDT、开启本地 LAPIC 与 periodic LAPIC 定时器(向量 0x40)后 `sti; hlt` 空闲**,心跳与 tick 可在 `cpus` 查看;**外设中断改走 I/O APIC**(红边表 0x20+n、LAPIC EOI、8259 掩蔽);`tools/test_smp.py` 在 `-smp 2` 下校验 2 CPU、心跳/tick 推进与 90 项自检,`tools/test_ioapic.py` 校验定时器/键盘/网卡/ATA 经 I/O APIC 工作;BSP 仍是唯一调度者
- [x] UEFI 引导:IA32 `BOOTIA32.EFI`(mingw-w64 编 PE32,内核 flat 镜像内嵌);GOP 帧缓冲 → `0x6F00` VBE1 描述符、RSDP → `0x6F20`、`GetMemoryMap/ExitBootServices` → Multiboot mmap(0x72000)/info(0x70000) → 关闭分页后按 Multiboot 约定跳 0x100000;`tools/test_uefi.py` 用 QEMU edk2-i386 固件实测 GOP/自检 90 项/网络全通过
- [x] USB HID:UHCI(PIIX3 `8086:7020`)控制器初始化、端口复位/使能、控制传输(setup/data/status TD 链,按端点 max packet 分包)、设备/配置描述符解析、HID boot 协议键盘的 interrupt-IN 轮询,按键经 `keyboard_push_char` 进入内核键盘队列;`-usb -device usb-kbd` 下 `tools/test_usb.py` 校验枚举与报告计数增长。关键细节:UHCI token 的 max-length 与 TD 状态的实际长度都按 `N-1` 编码,`wValue` 低字节是索引、高字节才是描述符类型
- [ ] USB 存储 未实现(远期)
