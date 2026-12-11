# MuOS 代码逻辑(v1.3)

本文对应重构后的代码现状:multiboot mmap 解析、全 RAM 恒等映射、内核堆、Ring3 用户态(int 0x80 + ELF32/ET_DYN)、每进程页目录 + 按需分页 + 抢占调度、信号与 clone 线程、阻塞 poll/read、ATA 块设备、PS/2 鼠标 + RTC 桌面、90 项自检。演进计划见 ROADMAP.md。

## 一、总体结构

```
启动(汇编)          内核入口              硬件抽象                系统服务              用户可见
boot.s          →   kernel.c         →   gdt/idt/isr/pic/irq  →  mm.c  kheap.c  →  shell.c(41 个命令名)
boot_cd.s           初始化序列            pit keyboard mouse         string.c fs.c      editor.c
isr_stubs.s                              vga serial rtc ata         task.c test.c      win7.c(桌面)
                                                                      tss/elf/proc/syscall/user → user/hello.c
```

- `src/` 平铺 29 个 `.c` + 3 个 `.s`;`include/` 配对头文件,guard 统一 `MUOS_*` 前缀。
- `linker.ld`:内核加载到 `0x100000`,`_kernel_end` 供内存管理使用。
- 两条启动路径最终都把控制权交给 `kernel_main(magic, mb_info)`。

## 二、启动流程

### 2.1 boot.s(QEMU -kernel 路径)

```asm
start:          jmp real_start      ; 入口 = 镜像第一个字节(物理 0x100000)
align 4                             ; Multiboot1 头:magic/flags/checksum
                dd 0x1BADB002 ...   ; (在前 8KB 内,满足规范)
real_start:     cli
                mov esi, eax        ; 保存 multiboot magic
                ; 建自举页目录:PT0/PT1 identity 0..8MB,PDE[768]->PT0
                ; 填 PT、PDE[0]/[1]/[768],mov cr3, 打开 CR0.PG|PE
                mov eax, high_entry
                jmp eax             ; 绝对跳转到 0xC01xxxxx 继续
high_entry:     mov esp, stack_top  ; 16KB 内核栈(高地址)
                push ebx            ; multiboot_info
                push esi            ; 魔数
                call kernel_main
```

**为什么入口必须在第一个字节**:ISO 路径把 flat binary 拷到 0x100000 后直接 `jmp 0x100000`,若 multiboot 头排在最前,魔数 `02 B0 AD 1B` 会被当指令执行(旧版的真实故障)。`jmp` 跨头让两条路径共用同一镜像布局。

**higher-half 的入口约定**:链接地址 0xC0100000 但 ELF `e_entry` 必须是物理地址,链接脚本用 `entry_phys = ADDR(.text) - 0xC0000000`;boot.s 在低地址(identity 映射)执行完自举后,用绝对地址跳到高半区,后续所有 C 代码/静态数据都运行在 0xC0xxxxxx。

### 2.2 boot_cd.s(El Torito 光盘路径)

1. BIOS 加载引导扇区(boot.img 前半,由 make_iso.py 在偏移 4092 处补丁内核大小)到 0x7C00
2. 实模式:读光盘其余部分到 0x8C00 → 开 A20 → **VBE 4F00/4F01/4F02 设置线性帧缓冲(0x6F00 处留下描述符)** → 建平坦 GDT → 置 PE 进入保护模式
3. 把内核 flat binary 拷到 0x100000,远跳 `(0x08, 0x100000)`
4. **自建 Multiboot info**:`boot_cd.s` 在进入保护模式前用 `INT 15h, AX=E820` 收集内存图,写到 `0x5800`(每项带 4 字节 size=20 前缀),再在 `0x5600` 填 `flags=MEM|MMAP`、mem_lower/mem_upper、mmap_length/mmap_addr;EBX 指向 `0x5600`。内核据 0x6F00 的 `VBE1` 魔数启用帧缓冲(与是否有多 mem 信息无关)

### 2.3 kernel_main 初始化序列

```
serial → vga → GDT → IDT(256 项)→ PIC(重映射+全屏蔽)
→ modules_init(mb)                [Multiboot -initrd 模块表提前解析]
→ mm_init(mb, kernel_end)         [mmap 解析 + 位图 + 全 RAM 恒等映射 + 模块页预留]
→ mm_enable_paging()              [CR0.PG|WP]
→ fb_enable() + vga_repaint()     [仅 ISO 路径:映射 VBE 显存并重绘影子网格]
→ kheap_init()                    [1MB 起步,按需增长到 16MB]
→ tss_init()                      [TSS + 8KB Ring0 入口栈 + ltr]
→ PIT 100Hz + IRQ0 → ATA 探测(primary master)→ keyboard → mouse(8042 aux / IRQ12)
→ task_init + task_register("kernel")
→ tests_run()                     [90 项自检,失败打印 SELF-TEST FAILED]
→ 启动动画 → shell_run()(内核栈上)
```

### 2.4 UEFI 路径(efi/main.c)

- `build.ps1` 用 mingw-w64(`x86_64-w64-mingw32-gcc -m32` + `ld -m i386pe`)把加载器编成 PE32 `build\esp\EFI\BOOT\BOOTIA32.EFI`(subsystem 10、ImageBase 0x10000、`--enable-reloc-section`),内核 flat 镜像经 `objcopy -I binary -O pe-i386` 作为二进制块链接进去;ESP 用 QEMU 的 `fat:rw:build/esp` 合成,`startup.nsh` 在 edk2 内建 shell 里自动启动它。
- 加载器流程:COM1 直接初始化并输出日志 → `SetWatchdogTimer(0)` → `LocateProtocol(GOP)` 取模式并 `SetMode(0)`,把帧缓冲基址/宽高/pitch 写成 `0x6F00` 的 `VBE1` 描述符 → 从 ConfigurationTable 找 ACPI 2.0/1.0 RSDP 并写到 `0x6F20` → `AllocatePool + GetMemoryMap`(缓冲不足就扩容重试)→ `ExitBootServices`(失败时重取 key 再试)→ 把 EFI 描述符逐条转成 Multiboot mmap(20 字节 size 前缀,EFI 1/2/3/4/7 映射为可用,9/10 → ACPI reclaim/NVS)→ 写 info 到 `0x70000`(flags=MEM|MMAP、mem_lower=639、mem_upper 按可用区累计、mmap 在 `0x72000`)→ 内核 flat 拷到 `0x100000` → `cli`、清 CR0.PG、EAX=0x2BADB002、EBX=info、跳 0x100000。
- 内核侧只多认一个 RSDP 提示(`acpi.c` 先检查 `0x6F20` 的 16 字节对齐与 `RSD PTR ` 签名/校验和,BIOS 路径的残留值不会误判);帧缓冲、多核、网络等其余路径与 BIOS 完全相同。

## 三、中断体系

- **IDT 256 项全覆盖**:0–31 异常、0x20–0x2F IRQ、**0x30–0xFF 填充 `isr_ignore` 桩(纯 iret)**——未预期向量/伪中断安静返回,不会 #NF 级联。**0x80 覆盖为 DPL3 系统调用门**(flags 0xEE),入口 `syscall_entry`。
- **调用链**:`ISR/IRQ 桩(压栈)→ isr_common/irq_common(保存全寄存器+段)→ C handler → 恢复 → iret`。
- **irq.c**:分发到 irq_handlers[16](IRQ0 timer、IRQ1 键盘、IRQ12 鼠标共享 8042 drain),处理伪 IRQ7/15(ISR 寄存器检查),每 IRQ 只发一次 EOI。kbd_irq_handler 自己不再发 EOI(旧版双重 EOI 会提前放行低优先级中断)。
- **8042 路由**:键盘与鼠标共用输出缓冲,状态位 bit5 标识 aux;IRQ1/IRQ12 都进同一个 handler,按 bit5 分流到 `kbd_process_scancode` 或 `mouse_handle_byte`。IRQ12 必须先解蔽主片 IRQ2 级联。
- **isr.c**:CPU 异常一律致命 → 打印异常名 + EIP/CS/EFLAGS/通用寄存器 dump → 停机。`crash` 命令即走此路径。
- **EFLAGS 纪律**:内核里禁止裸 `cli…sti` 对(会破坏 IRQ 上下文和调用方临界区)。keyboard.c 的 `kbd_lock/kbd_unlock`(pushfl/popfl)是标准模式,新代码请照抄。

## 四、内存管理(mm.c)

### 4.1 mmap 解析

- `include/multiboot.h`:完整的 `multiboot_info_t`。**mmap_length 在偏移 44、mmap_addr 在偏移 48,中间隔着 syms[4]**——截断定义会读错位。
- Pass 1:遍历 mmap 条目(`p += entry->size + 4`),type==1 的区域取最高 end,clamp 到 `MM_MAX_RAM_MB`(3GB;物理 RAM 必须留在 0xC0000000 以下,给 higher-half 留出虚拟空间),得到 `ram_top`。
- 无 mmap(例如 BIOS 不支持 E820)→ 回退 `mem_upper + 1MB`;boot_cd.s 在 E820 失败时会把 mem_upper 填成 32MB,因此仍能启动。
- >4GB 条目:base 在 ram_cap 之外直接不计,跨越部分截断。

### 4.2 物理位图分配器

- 位图是内核 BSS 里的静态数组 `bitmap_storage`(不是放 `_kernel_end` 后):QEMU 会把 `-initrd` 模块紧贴内核镜像放置,运行时位图会覆盖模块头(ELF 魔数变 BAD)。**先全置 1(used),再把可用区间清 0**——1MB 以下传统区、BIOS/EBDA、mmap 空洞天然保持 reserved。位图尾部越界位也置 1(total_pages 非整除 32 时安全)。
- `mm_init` 在分配页目录/页表与内核堆之前,遍历 `modules_get()` 预留所有模块页;`modules_init()` 必须在 `mm_init()` 之前调用(此时分页未开、直接读物理地址)。
- `mm_alloc_page / mm_alloc_pages(count)`:first-fit;count==0/超总量/超空闲直接 NULL(**无符号下溢已修**)。
- `mm_free_page / mm_free_pages`:校验对齐与范围,坏指针静默忽略。

### 4.3 分页:全 RAM 恒等映射

```
mm_init 末尾:for pfn in [0, total_pages):
    若 PDE[pde] 无表 → mm_alloc_page() 新页表并清零
    PTE[pfn&0x3FF] = pfn*4096 | PRESENT|WRITABLE
```

- **自举为什么可行**:mm_init 在 boot.s 已打开自举分页之后运行;自举页表 identity 映射 0..8MB,而 first-fit 从内核镜像之后(≈1.4MB)升序发帧,页目录 + 全部页表都在 8MB 内,写完再切到新页目录(它把全 RAM identity + 0xC0000000 映射)。
- 这消除了旧版"分配器发放 4MB 以上帧但分页只映射前 4MB"的失配——任何越线访问立刻 Page Fault(当年任务栈交接崩溃的真实根因,详见 §六)。
- `mm_map_page` 返回 `bool_t`(拒绝重复映射/分配失败),`mm_virt_to_phys`/`mm_unmap_page` 是未来用户态的基础原语。
- **higher-half 别名**:映射完 identity 后,只把 PDE[0..3](物理前 16MB,内核镜像 + BSS)复制到 PDE[768..771](`0xC0000000 + phys` 指向同一物理页);高窗口其余部分保持未映射,`kheap_va_base()` 才能在 1GB 以上内存的机器上找到空闲的 16MB 堆窗口。内核镜像链接在 0xC0100000,物理装载在 0x100000;boot.s 用自举页目录(identity 0..8MB + PDE[768] -> 物理 0..4MB)完成这段切换。RAM 上限 3GB,所有帧仍通过低 identity 映射直接访问。
- 物理内存仍可通过 identity 地址直接访问(页表、内核堆、trampoline 页等内核结构都返回物理地址)。**用户页是例外**:它们只存在于进程私有页目录中,内核不再用恒等地址访问,而是 `mm_user_translate(pd, va)` 取物理地址(详见 §7.1)。

### 4.4 内核堆(kheap.c)

- 区域:起步 `mm_alloc_pages(256)` = 1MB,映射在独立的 16MB 虚拟窗口(`kheap_va_base()` 从 `0xD0000000` 起按 4MB 跳过已映射的 RAM 别名/MMIO);耗尽时 `kheap_grow()` 逐页 `mm_alloc_page` + `mm_map_page(PAGE_KERNEL)` 追加 256KB,并与尾部空闲块合并,上限 16MB。窗口是 CPU-only 内存,不能交给 DMA。
- 结构:first-fit 自由链表;**16 字节块头**(magic 'KHEO'/size/used/pad),负载 16 字节对齐;分配按 16 取整;释放时前后向合并(O(n) 回扫,块数极少可接受)。
- 防护:magic 校验(野指针)、双重释放忽略、区间外指针忽略;超出 16MB 上限或物理页不足时返回 NULL。
- 使用者:`task_register`(替代每任务 4KB 整页浪费)。**非可重入**:IRQ 上下文使用需外面包 cli/sti。

### 4.5 页面换出(swap.c)

- 交换区:仅在 ATA 存在且无分区表、无 FAT32/ext2 卷(MuFS 盘)时启用;MuFS v3 占用前 4MB(LBA 0–8191),交换区从 LBA 8192 之后取磁盘剩余空间的一半(上限 32MB),一页(4KB = 8 扇区)一个槽,槽位位图在 RAM 中,重启即清空。
- 换出:`mm_user_swap_out(pd, va)` 只接受 present 且帧引用 ≤1 的页;`swap_alloc_and_write` 先把 4KB 写到 ATA 槽,再把 PTE 改成非 present 的 `(slot << 12) | 0x2`,随后 `page_unref` 归还帧。
- 缺页:`mm_user_fault` 识别“非 present + bit1”的交换 PTE(bit1 同时是 PTE_WRITABLE,必须先看 present 位),分配新帧、从槽读回、释放槽并恢复 present|RW。
- 自动化:IRQ0 每 10 tick 检查 `mm_get_free_pages() < 128`,由 `proc_swap_out_one` 轮转扫描 8 个进程的用户窗口,最多换出 8 页;COW 共享页、zombie/free 进程跳过。
- fork 前 `mm_clone_user_pd` 会把父进程的交换页先读回,避免父子共享同一个槽;exec/进程回收会 `swap_free_slot` 释放槽。
- `swaptest` 用临时页目录完成“写入 → 换出(校验帧归还与槽释放) → 缺页读回(逐字节比对)”闭环;`swapstress` 在 3 个临时页目录各处理 200 页(共 600 页),校验全部槽占用、逐页读回内容与槽位归零。`tools/test_ata.py` 两次启动要求 `SWAP-OK`,boot1 还要求 `SWAP-STRESS-OK`。

### 4.6 音频(audio.c,AC'97)

- Intel 82801AA(`8086:2415`,QEMU `-device AC97`)两个 I/O BAR:BAR0 = NAM 混音器、BAR1 = NABM 总线主控;`pci_enable_io_busmaster` 后先经 `GLOB_CNT(0x2C)` 冷复位并轮询 `GLOB_STA(0x30)` 的 PCR(bit8),再对 NAM 写 warm reset、master/PCM-out 音量 0dB、PCM 采样率 48kHz。
- PCM 输出用 32 项描述符表(`{u32 addr; u16 len; u16 flags}`,最后一项 BUP)指向 64KB 静态缓冲,内容是 48kHz/16bit/立体声的 440Hz 方波(109 样本周期);`PO_CR(0x1B).RPBM` 启动。
- **总线主控不会自动回绕**:CIV 到达 LVI 后置 DCH 并停住(首版只播 0.34 秒且 WAV 无数据的原因),因此 `audio_tick()` 在 100Hz tick 里检查 `PO_SR.bit0`,一停就重新写 BDBAR/LVI 并重启 DMA;`sound info` 打印 CR/SR/CIV/PICB/GLOB_STA,`tools/test_audio.py` 用两次采样证明 DMA 位置在推进且没有 DCH/FIFO 错误。
- 命令:`sound` 播放、`sound off` 停止、`sound info` 串口诊断。

### 4.7 SMP / APIC(apic.c + ap_boot.s)

- `smp_init`:CPUID(1).EDX bit9 确认本地 APIC → 从 MADT 取 LAPIC 基址、I/O APIC 地址(表项偏移 +4)与 IRQ Source Override → `mm_map_page(..., PAGE_KERNEL|PDE_PCD)` 映射到 `0xE2000000`/`0xE2100000` → 写 SVR 打开 LAPIC(spurious vector 0xFF)→ 读 LAPIC ID 得 BSP id。
- I/O APIC 路由:`ioapic_route_all` 读版本寄存器取红边表项数,对 ISA IRQ 0–15 用 `gsi_for()`(优先 MADT override,例如 IRQ0→GSI2)编程对应 pin:向量 0x20+n、目标 BSP LAPIC、MADT 指定极性/触发;无 override 时 PCI INTA–D(9–11)按 level/active-low,其余 edge/high。编程完成后 `pic_disable()` 掩蔽 8259,`pic_unmask` 在 IOAPIC 模式下变为空操作,避免双重投递。`irq_handler` 在 IOAPIC 模式下直接调 handler → `lapic_eoi()`(不再走 8259 的 spurious-ISR 检查)。
- AP 启动:把 `ap_boot.s` 的代码复制到物理 0x8000(SIPI vector 8),参数块在 0x7F00(自定义 GDT 描述符 + GDTR + CR3 + 每 AP 8KB 栈 + CPU 索引 + `ap_entry` 高半区地址)。对 MADT 里每个启用且非 BSP 的 APIC id 依次 INIT assert(0xC500)/deassert(0x8500)/SIPI(0x608)×2,轮询 200ms 等待 `ap_spin[index]` 被 AP 置位。
- 跳板在 16 位实模式里用寄存器寻址(`lgdt [bx+0x30]`)避免 16 位重定位,开 PE 后用 `66 EA` 手工编码远跳(偏移按运行地址 0x8000 计算),再在 32 位里装载 CR3/CR0.PG、切到高半区栈并 `call` `ap_entry`。
- AP 进入 `ap_entry` 后先 `idt_load_current()`(共享内核 IDT),写 SVR 开启自己的 LAPIC,再编程 LAPIC 定时器(除数 16、periodic、向量 0x40、初始计数 200000)并 `sti`,随后 `hlt` 空闲、每次定时器唤醒累加心跳;`irq_handler` 对 int_no==0x40 走 `ap_timer_irq()` + `lapic_eoi()` 的专用分支。`cpus` 打印 CPU 总数、LAPIC/IOAPIC 地址、每 AP 的 spin/tick;`tools/test_smp.py` 在 `-smp 2` 下校验启动横幅、2 CPU、心跳与 LAPIC tick 递增以及 90 项自检仍全通过;`tools/test_ioapic.py` 在同一配置下校验红边表、定时器 GSI2、键盘/网络/ATA 中断路径。
- 限制:外设中断已统一走 I/O APIC(定向 BSP LAPIC),AP 也已有内核 IDT 与本地 LAPIC 定时器,但仍不参与用户调度(无每 CPU TSS/运行队列/IPI);多核下网卡保持轮询(`smp_cpus()>1` 时不注册 IRQ handler)。真正的多核要每 CPU TSS/GDT、每 CPU 运行队列、IPI 与自旋锁。

### 4.8 USB(UHCI + HID 键盘,usb.c)

- 控制器:PIIX3 UHCI(`8086:7020`,ISA 桥的 function 2,所以 `pci_find` 必须扫全部功能),BAR4 为 I/O 空间;`USBCMD` 写 HCRESET 复位 → `USBSTS` 清 0x3F → `SOFMOD=64` → 1024 项帧列表(`ctrl_qh → int_qh → idle_qh` 链,每帧 1ms)→ 写 `FLBASEADD` 后 `CMD=RS`。
- 端口:`PORTSC` 里 PED/EN 是软件回写位,写 0 会关端口,因此复位流程是"清 PR 边沿 → 置 PR 60ms → 清 PR 同时回写 PED 并清 CSC/ENC",再轮询 PED;QEMU 在控制器复位后不会重新给出低速位,故实际枚举靠"先探测哪个地址能应答"处理固件遗留地址。
- 控制传输:每条请求构造 setup/data/status TD 链,数据按端点 0 的 max packet 分包、数据翻转位从 1 开始交替,status 用反方向 PID DATA1;TD/QH 低 4 位标志(T/Q)与 16 字节对齐是 QEMU 接受的前提。
- **两个关键编码**(首版全部 STALL 的根因):UHCI token 的 max-length 字段与 TD 状态里的 actual-length 都是 `N-1`(QEMU 用 `((token>>21)+1)&0x7ff` 解码);`wValue` 是小端,低字节为描述符索引、高字节才是类型(首版写成"类型在前"导致设备回 `unknown type 0`)。
- HID:配置描述符里找 HID 接口的 interrupt-IN 端点,`SET_PROTOCOL(0)`/`SET_IDLE(0)` 后每个 PIT tick 用单 TD 重新挂载(`element = td`),完成则按实际长度解析 6 字节 keycode 数组,与上次报告比较只上报新按下的键,经 `keyboard_push_char` 写入 PS/2 键盘环形缓冲。
- `usb` 命令打印设备数/HID 报告计数/端口状态;`tools/test_usb.py`(`-usb -device usb-kbd`)断言枚举、`HID boot keyboard ready` 与注入按键后的报告计数增长。

## 五、字符串库(string.c)
标准名 `memset/memcpy/memmove/memcmp/strlen/strcmp/strncmp/strcpy/strncpy + u32_to_dec`:

- **名字是承重的**:`-ffreestanding` 下 GCC 仍会为结构拷贝/清零隐式生成 `memcpy/memset` 调用,缺标准名实现会链接失败。
- build.ps1 全局 `-fno-tree-loop-distribute-patterns`:防止 GCC 把 string.c 自己的字节循环优化成对 memcpy/memset 的调用(自递归)。
- 此前项目里有 4 套重复实现(fs.c str_*/mem_cpy、shell.c nts 系列、win7.c nts、test.c uitoa),已全部收敛。

## 六、任务模型(如实版)

- **内核 shell(pid 1)不参与调度**:它直接跑在内核栈上,PIT 中断只 tick + 驱动用户进程抢占;`task_t` 仅作 `tasks`/`ps`/自检的 introspection。
- **用户进程调度器**:`proc_t`(proc.c)固定 8 槽,每个进程/线程有私有页目录(用户页按需缺页)+ 8KB TSS 内核栈;IRQ0 每 tick 调 `proc_sched_tick`,保存当前 Registers_t 现场并改写同一中断帧切换到下一个 READY 进程(`iret` 直接进入它)。无 READY 进程时,`proc_exit_current` 切回内核页目录并用 `user_kernel_esp_launch` 返回 shell。
- 阻塞点(`wait4/waitid/poll/read/accept/sigsuspend`)把进程标为 BLOCKED 后让出;唤醒方(子进程 exit、pipe 写/关、键盘 IRQ、TCP 握手完成、PIT)直接把结果写进阻塞进程的保存现场(它的用户内存通过 `proc_user_ptr` 的 PD 翻译访问,必要时先缺页/私有化),或标记 READY 由调度器恢复。
- GDT 槽 3/4 是 Ring3 代码/数据段(0x1B/0x23),槽 5 是 TSS(0x28),槽 6 是 TLS(0x33)。

## 七、Ring3 用户态与系统调用

### 7.1 沙箱为什么是固定地址,以及按需分页

内核代码/数据跑在 higher-half,物理内存保留全 RAM 恒等映射用于访问内核结构;但用户窗口是**纯虚拟**区间,物理页从通用 frame 池按需分配,不再整段预留:

```
USER_BASE  = 0x08048000 (经典 Linux i386 ET_EXEC 地址)
USER_SIZE  = 64MB(构建期 -SandboxMB 可配),末端 64KB 留给用户栈,最后一页是只读 sigreturn trampoline
USER_SIGTRAMP = 0x08847000
```

- `mm_create_user_pd(tramp_phys)`:复制内核页目录(内核 PDE 共享),把 PDE 32–34 的用户窗口项清零,只为 `USER_SIGTRAMP` 分配一个页表并映射只读 trampoline。进程刚创建时用户窗口**没有任何物理页**,`p->mem = NULL`、`mem_pages = 0`。
- 零页策略:`mm_user_fault` 只接受 `[USER_BASE, USER_SIGTRAMP)` 内的地址,`mmap(MAP_FIXED)` 也拒绝低于 `USER_BASE` 的目标,所以地址 0 永远不可映射(NULL 解引用必然 #PF);`run nullpage` 验证 `mmap(0)` 失败、`/proc/self/maps` 无 `00000000-` 行、子进程解引用 NULL 以 139 退出且父进程不受影响。
- 首次访问(用户态取指/读写,或内核经 `proc_user_ptr` 写用户缓冲)触发 #PF:ISR 判定"当前 CR3 ≠ 内核页目录且 CR2 落在 `[USER_BASE, USER_SIGTRAMP)`",调 `mm_user_fault(pd, va, write)`。缺页处理按需分配页表(PDE 为空时)与零页帧,置 `USER|RW`,然后 iret 重试原指令。
- 写故障命中只读页(COW)走 `mm_user_make_writable`:帧引用计数 >1 时新分配一页、memcpy、改 PTE;否则只恢复 RW 位。
- fork 用 `mm_clone_user_pd` 复制父进程**当前** PTE(只为已映射页),`mm_user_write_protect` 两侧清 RW,并对每个已映射帧 `mm_page_ref_inc`;子进程未映射的页同样按需缺页。
- `execve` 前 `proc_reset_current` → `mm_user_reset_pages`:遍历用户窗口逐页 `page_unref` 并清 PTE,释放全部旧页;新镜像的段再按需缺页装入。`run` 路径不再 memset 整段沙箱——那会一次性触发 2047 次缺页,等于退回整块分配。
- 调度器 `mm_switch_pd(pd_phys)` 切 CR3;同一虚拟地址在不同进程指向不同物理页。内核不使用恒等地址访问用户页,而是 `mm_user_translate(pd, va)` 拿到物理地址(必要时先缺页/私有化)。

收益:空闲进程几乎不占物理页,8 个槽位不再需要 64MB 常驻,也不再要求 RAM > 128MB;代价:首次访问有缺页开销,且尚无文件页缓存(页面换出见 §4.5)。

### 7.2 进入/退出 Ring3(isr_stubs.s)

- `user_enter(entry, user_stack)`:`cli` → 保存 ebp/ebx/esi/edi 与 ESP 到 `user_kernel_esp_save` → **DS/ES/FS/GS 置 0x23**(iret 不会重载它们,DPL0 选择子会立刻 #GP)→ 压 SS=0x23/ESP/EFLAGS=0x202/CS=0x1B/EIP → `iret`。
- 进入 Ring3 后,TSS.esp0(8KB 专用栈)接管所有中断/int 0x80 的 Ring0 入口;PIT 100Hz 在用户态照常运行。
- `user_return_to_kernel()`:exit/故障时**丢弃 TSS 栈**,恢复保存的 ESP 与 callee-saved 寄存器、段寄存器回到 0x10,`sti; ret` 回到 `user_run_embedded`。注意同特权级 iret 不会恢复 ESP/SS,所以不能用 iret 回内核。
- `registers_t` 布局对 Ring3 帧额外包含 useresp/ss,与 isr_stubs.s 的压栈顺序一致。

### 7.3 int 0x80 分发(syscall.c)

- `syscall_entry`:push 0/0x80 → 与 isr_common 相同的保存序列 → `syscall_handler(registers_t*)` → `regs->eax` 即返回值 → iret 回用户。
- Linux i386 ABI:eax=调用号,ebx/ecx/edx(以及 esi/edi/ebp)传参;错误用 `-errno`。
- 已实现(按用途分组):
  - 进程/stdio:`exit(1) exit_group(252) read(3) write(4) readv(145) writev(146) getpid(20) getppid(64) gettid(224) getuid/getgid/geteuid/getegid(24/47/49/50) 及其 32 位变体(199-202) getgroups(80/205)`;`fork(2)/vfork(190)/clone(120)`(支持 CLONE_VM/FILES/SIGHAND/THREAD/SETTLS/PTID/CTID)、`wait4(114)/waitid(284)`、`execve(11)`;`pipe(42)/pipe2(331)`、`poll(168)/ppoll(309)`(真阻塞)、`select(82)/_newselect(142)/pselect6(308)`;`kill(37)` 真实投递;`modify_ldt(123)` 返回 ENOSYS(由 set_thread_area 取代)
  - 信号:`signal(48)`、`sigaction(67)`、`rt_sigaction(174)`、`sigprocmask(126)`、`rt_sigprocmask(175)`、`sigsuspend(130)/rt_sigsuspend(179)`、`sigreturn(119)/rt_sigreturn(173)`、`alarm(27)`
  - 同步/杂项:`futex(240) sched_yield(158) set/get_robust_list(311/312) prctl(172) sched_set/getaffinity(241/242) madvise(219) fadvise64(250) tkill/tgkill(238/270) mremap(163) mincore(218) clock_nanosleep(267) clock_getres(266) getcpu(318)`(prctl 支持线程名/DUMPABLE,affinity 固定 CPU0,madvise/fadvise 为建议性成功,mremap 只做移动式扩缩,mincore 按翻译结果报告驻留,mremap 的 5 参走内部 edi 约定)
  - 文件:`open(5) close(6) lseek(19) llseek(140) dup(41) dup2(63,含 stdio 重定向) fcntl(55/221) access(33) getcwd(183) chdir(12) unlink(10) rename(38) sendfile(187/239) chmod(15) fchmod(94) chown(16)/lchown(182)/chown32(212)/lchown32(198) fchown(95/207) fchownat(298) readlink(85) truncate(92/193) ftruncate(93/194) fsync(118) fdatasync(144) sync(36)`;`*at` 族:`openat(295) mkdirat(296) fstatat64(300) unlinkat(301) renameat(302) readlinkat(305) fchmodat(306) faccessat(307)`
  - 目录/元数据:`getdents(141) getdents64(220) stat/lstat/fstat(106-108) stat64/lstat64/fstat64(195-197) statx(383) statfs/fstatfs(99/100) statfs64/fstatfs64(268/269) utimes(271) futimesat(299) utimensat(320)`
  - 内存/其他:`brk(45) old_mmap(90) mmap2(192) munmap(91) mprotect(125) getrandom(355) uname(122) sysinfo(116) set/get_thread_area(243/244) getrlimit(76)/ugetrlimit(191)/setrlimit(75)/prlimit64(340) nanosleep(162) times(43) getrusage(77) time(13) gettimeofday(78) clock_gettime(265/403)`
  - 未知号返回 `-ENOSYS(-38)` 并在串口打印一次编号,作为 ROADMAP 阶段 4 的待办清单。
- fd 表在 user.c 统一管理 0..10:启动时 0/1/2 是 `USER_FD_STDIN/STDOUT/STDERR`,其余条目可为 RAM FS 文件、目录、`/dev` 节点、`/proc` 快照或已关闭(FREE)。每条记录保存打开标志(`O_ACCMODE/O_APPEND/O_NONBLOCK`)与描述符标志(`FD_CLOEXEC`),`dup/dup2` 原样复制,成功 `execve` 后调用 `user_fd_close_cloexec` 关闭带 CLOEXEC 的条目。新 fd 从 3 起分配;`dup(41)` 复制任意条目,`dup2(63)` 可把文件/设备重定向到 0..2(或反向),`dd` 的 `dup2(if_fd,0)` 由此可用。
- 路径解析 `vfs_normalize`:以进程 cwd(`user_cwd_get/set`,启动时 `/`)为基准处理绝对/相对路径、`.`、`..`(越界停在 `/`),输出规范绝对路径。命名空间:`/` 是 RAM FS(支持多级目录,路径去掉前导 `/` 后存于 fs.c),另有虚拟 `/dev`、`/proc`、`/etc`、`/bin`。
- `*at` 族共用 `at_resolve_raw`:绝对路径直接透传;`AT_FDCWD(-100)` 保留相对路径交给 `vfs_normalize`;目录 fd 则把 `user_fd_dir_path(fd)` 与相对路径拼成绝对路径(非目录 fd 返回 ENOTDIR,坏 fd 返回 EBADF)。`at_path` 额外拒绝空路径(ENOENT)。`do_fstatat` 单独处理空路径 + `AT_EMPTY_PATH`(stat dirfd),`do_unlinkat` 的 `AT_REMOVEDIR` 转 rmdir;`do_readlinkat` 对已存在目标返回 EINVAL(无符号链接);`fchmodat` 对真实文件/目录返回成功(RAM FS 无 mode 位)。
- 虚拟文件:`/dev/null` 读 EOF/写丢弃,`/dev/zero` 读零/写丢弃,`/dev/urandom` 读内核 xorshift32 随机字节(写丢弃),`/dev/console` 接键盘与 VGA+串口;`/proc/{meminfo,uptime,version,cpuinfo,mounts}`、`/proc/<pid>/{stat,status,comm,cmdline}` 与 `/etc/mtab` 在 `open` 时由内核生成快照存入 fd,`/proc/meminfo` 取 mm 页统计,`uptime` 取 PIT 100Hz;`/proc/<pid>/stat` 输出 Linux 的 52 字段(尾部保留空格),BusyBox `ps` 可解析。`/proc/stat` 输出 `cpu`/`cpu0` 十个时间字段(由 PIT tick 近似切分 user/system/idle)、`intr`、`ctxt`、`btime`、`processes`、`procs_running/blocked` 与 `softirq`,`top -b -n 1` 可显示 CPU 利用率。
- `getdents/getdents64` 按目录 fd 的绝对路径枚举 `.`、`..`、RAM FS 文件以及 `dev/proc/etc` 虚拟子目录,分别按 i386 `linux_dirent`(10 字节头)与 `linux_dirent64`(19 字节头)打包;`d_off` 写下一项序号,缓冲区不足时保留偏移。
- `stat` 族:`stat64` 写 96 字节 i386 布局,旧 `stat` 写 64 字节布局;目录 `S_IFDIR|0755`/nlink 2,文件 `S_IFREG|0644`,设备 `S_IFCHR|0666`,`/proc` 快照 `S_IFREG|0444`,`st_dev=1`;三类时间来自 RAM FS 的 atime/mtime/ctime。`statx(383)` 写 256 字节 `struct statx`(stx_mask=STATX_BASIC_STATS),并校验 flags(`AT_SYMLINK_NOFOLLOW/AT_NO_AUTOMOUNT/AT_EMPTY_PATH/AT_STATX_SYNC_TYPE`)与 mask(仅 `STATX_ALL` 内有效),未知位置 EINVAL;空路径只在 `AT_EMPTY_PATH` 下合法(否则 ENOENT),此时改为 stat dirfd。
- `statfs/fstatfs(99/100)` 与 `statfs64/fstatfs64(268/269)` 按 MuFS v3 容量(64 文件槽 / 4MB 块区)与空闲块/槽位填充,`df`/`stat -f` 可用;`sysinfo(116)` 回报 uptime/内存/任务数。`/proc/mounts` 输出 `/dev/root / ext2` 等真实设备行,BusyBox `df` 会跳过 `rootfs` 伪设备。
- `write/read` 按 fd 类型分发:`STDIN`/`DEV_CONSOLE` 读先阻塞等待(见下),无其他可运行进程时退回 `keyboard_getchar`(内部 `sti; hlt; cli`);`STDOUT/STDERR/DEV_CONSOLE` 写 VGA+串口,`FILE` 走 `fs_read_at/fs_write_at`(超出 64KB 槽容量时 `fs_write_at` 截断并返回实际字节数,`write(2)` 如实返回该短计数),`VFILE` 读内核快照、写返回 EACCES,`DEV_NULL/DEV_ZERO/DEV_URANDOM` 分别 EOF/零填充/随机填充与丢弃写入,`DEV_ATA` 走 `ata_read_bytes/ata_write_bytes`(按 fd 偏移,部分扇区读改写)。`FILE/EXT` 按打开模式校验:O_RDONLY 写、O_WRONLY 读返回 EBADF;`O_APPEND` 使每次写入从当前 EOF 开始(EXT 先取文件大小再整文件回写),`O_NONBLOCK` 让 console/pipe 的空读与满写立即返回 EAGAIN,`fcntl(F_GETFL/F_SETFL)` 读写/切换这两个标志;`F_GETFD/F_SETFD` 跟踪 FD_CLOEXEC。所有用户缓冲区先用 `user_ptr_ok` 校验。
- `writev/readv` 按 iovec 顺序复用 `do_write/do_read`,部分成功时返回已处理字节数。musl 的 stdio 缓冲正是用 `writev` 刷出——这是 BusyBox `ls` 能打印的关键。
- `sendfile(187)/sendfile64(239)` 从 in_fd(可选用户 offset 指针)读入内核缓冲并写 out_fd,更新偏移;in_fd 必须是普通文件(否则 EINVAL)、不能等于 out_fd,负偏移 EINVAL,count 按 Linux 上限 `0x7ffff000` 截断;BusyBox 的 fd 拷贝优先用它,失败再退回 read/write。
- `poll/select` 就绪规则:`fd_read_ready` 中文件/VFILE/目录/`/dev/null|zero|urandom|hda` 恒真,pipe 读端看 `pipe_fill>0` 或无写端(EOF),stdin/console 看 `keyboard_haschar()`;`fd_write_ready` 中文件/stdio/console/null/zero/urandom/hda 恒真,pipe 写端看缓冲区未满。`poll(168)` 逐项填 `revents`(请求的 `POLLIN/POLLOUT`、pipe 无写端附加 `POLLHUP`、坏 fd 给 `POLLNVAL`)。
- **阻塞 poll**:用户进程且当前有可运行目标时,`do_poll` 调 `proc_block_current_ext(PROC_WAIT_POLL, fds, nfds, deadline)` 后立即退回汇编 iret 到下一个进程;唤醒方 `proc_wake_pollers` 用 `user_fd_state_events(p->fd_state, fd, events)` 在**保存的 fd 表**上重算,把 `revents` 经 `proc_user_ptr` 的 PD 翻译写进阻塞进程的用户数组,置 `p->eax=ready` 后标记 READY;PIT 到期 `proc_poll_expire` 置 0。没有其他可运行进程(或 pid1 shell)时退回旧的 `sti; hlt` 有界循环。
- **阻塞 read**:pipe 读端为空且有写端、stdin 无字符时同样阻塞(`PROC_WAIT_READ`,记录 fd/缓冲/长度);`pipe_write/pipe_writer_add/读端消费` 与键盘 IRQ 调 `proc_wake_readers`,后者直接 `pipe_read` 到内核临时缓冲并 `memcpy` 进 `proc_user_ptr` 解析出的用户缓冲,stdin 则取一个键盘字符,置 `eax`。信号会把这些等待以 `-EINTR` 唤醒。
- `select/_newselect` 按 32 位 fd_set 字就地置位/清零;`pselect6` 立即扫描 + 有界 PIT 等待,`ppoll` 复用阻塞 poll;`pselect6/ppoll` 忽略 sigmask;nfds 上限 1024。
- `mmap` 是沙箱内模拟:匿名取 bump 区,文件映射把 RAM FS/`/proc` 快照按页拷入并零填充,`mmap2` 的 ebp 页号乘 4096,`MAP_FIXED` 校验页对齐与顶部 64KB 栈保留区。新增:①`MAP_SHARED` 文件映射登记到 `shared_maps[4]`(slot 用 `fs_ref` 保活),`msync(144)`/`munmap`/`exit`/`execve` 时按文件偏移写回(只写到 EOF,不扩文件);②`munmap(91)` 调 `mm_user_unmap` 真正清 PTE、`page_unref` 页帧或释放交换槽;③`mprotect(125)` 调 `mm_user_protect` 按 Linux `prot` 位处理:只读用 PTE bit9、`PROT_NONE` 用 PTE bit10(读/写故障都直接作为违规杀掉进程),后续写故障不再被 COW 放开;未映射页先 `mm_user_fault` 建立零页再施加保护(不建 VMA 表)。`truncate/ftruncate` 调用 `fs_truncate`(增长零填充、缩小只改 size),64 位变体在 hi 非零时返回 EFBIG;`fsync(118)/fdatasync(148)/sync(36)` 因 RAM FS 已在内核内存中直接成功。
- `nanosleep` 把秒/纳秒换算成 100Hz PIT tick,用 `sti; hlt; cli` 等待(不参与轮转,但中断仍可唤醒;换算全程 32 位避免 `__udivdi3`)。`times(43)` 返回启动以来 tick,`getrusage(77)` 校验 who 后清空 72 字节结构,`chown` 族复用 `do_chmod`/`do_fchmod` 只校验目标存在与类型,`readlink(85)` 对非符号链接返回 EINVAL。
- `uname` 按 Linux i386 的 6×65 字节 utsname 填充 MuOS/muos/1.2.0/i386;`unlink/rename` 真正修改 RAM FS;`utimes/futimesat/utimensat` 会写入 atime/mtime(支持 `UTIME_NOW/OMIT`),`fs_set_times` 同时刷新 ctime。
- 时钟:CMOS RTC 读出完整年月日(处理 BCD/12h/世纪寄存器),`rtc_datetime_to_epoch` 用 civil-days 算法换算 UTC 秒;`time(13)`、`gettimeofday(78)`、`clock_gettime(265/403)` 返回真实 epoch,monotonic 时钟用 PIT ticks,亚秒精度 10ms。

### 7.4 ELF32 加载器(elf.c)

- 接受 `ET_EXEC` 与 `ET_DYN` + `EM_386`;校验 class/data/version、e_phentsize/phnum 边界(p_offset+p_filesz 不越界)、每个 `PT_LOAD` 完全落在 `[USER_BASE, USER_END-64KB)`。
- `ET_EXEC` 按 link-time 地址装入;`ET_DYN` 先求 `min(p_vaddr)`,取 `bias = load_base - min_va`,所有段与入口加 bias —— 这就是内核内建的最小 PIE 装载。
- 逐段 `memcpy` + bss `memset`,记录最高装入地址作为 brk 起点;入口必须在沙箱内。
- `PT_DYNAMIC`:遍历 `DT_REL/DT_RELSZ` 与 `DT_JMPREL/DT_PLTRELSZ`(i386 `Elf32_Rel`),支持 `R_386_RELATIVE`、`R_386_GLOB_DAT`、`R_386_JMP_SLOT`、`R_386_32`;符号未定义(需要共享库)或 `COPY/IRELATIVE/TLS` 时返回 `ELF_ERR_RELOC`。这是 `run pie` 能工作的关键。
- `PT_INTERP`:读取解释器路径并回填 `elf32_load_info_t.interp`。`elf32_load_program` 在动态镜像只映射段、**不**应用重定位(交给用户态 ld.so);`user_load_for_exec` 随后按 `/lib/ld-mu.so`(MuFS 优先、内嵌 blob 回退)把解释器映射到 `USER_INTERP_BASE=0x08200000`,入口改为解释器 entry,`AT_BASE` 为其 load bias,`AT_ENTRY`/`AT_PHDR` 仍是主程序的值。`interp_find` 现在还会按基名查找 `-initrd` 模块,因此可直接装入真实 `ld-musl-i386.so.1`;musl 再通过 `/lib/<module>` 打开 libc 并自行完成重定位。
- 真实 glibc 2.36 的 `ld-linux.so.2` 带 `R_386_TLS_DTPMOD32` 自重定位,内核重定位器不支持;因此解释器改用 `elf32_map_only()`(只走 `elf_map_segments`,绝不 `elf_apply_dynamic`),由 glibc 自己完成 RELATIVE/RELR/TLS 自举。`user_load_for_exec` 同时把 `li->image_end` 扩到 `max(主程序, 解释器)`,让堆/mmap bump 区从解释器末尾起算(否则默认堆地址会覆盖 `0x08200000` 的解释器);`do_mmap` 增加 `USER_FD_MODULE` 分支,使 `ld.so` 的 `mmap2(fd, ..., libc)` 能直接按模块物理地址拷贝。
- SSE/SSE2:`mm_enable_paging` 清 `CR0.EM/TS`、置 `CR0.MP` 与 `CR4.OSFXSR|OSXMMEXCPT`(`ap_boot.s` 对 AP 做同样设置),因为 glibc 的 `memchr` 等例程使用 `movd/pxor`,未开启时第一条 SSE 指令即 #UD。
- 初始栈的 auxv 由 `build_user_stack(argc,argv,li,interp_base)` 按 `AT_PHDR/AT_PHENT/AT_PHNUM/AT_PAGESZ/AT_BASE/AT_ENTRY/AT_NULL` 写入。
- 镜像由 build.ps1 用同一交叉编译器链接到 0x08048000,再用 `objcopy -I binary -O elf32-i386` 变成 `hello_elf.o` 链进内核(`_binary_hello_elf_start/end`);运行前先 `proc_reset_current` 释放旧用户页、由新镜像按需缺页装入,重复 `run` 安全。
- 三个入口共用 `user_run_image_argv(image,size,argc,argv)`:`run` 用内嵌 blob,`exec <file>` 用 `fs_open` + `fs_fd_data/size` 从 RAM FS 读取,`execmod <n> [args...]` 用 Multiboot module。ELF 加载器只读源镜像,不依赖它在沙箱内。
- `exec` 还能执行挂载卷上的镜像:`exec fat/<p>`、`exec ext2/<p>` 先 `kmalloc` 4MB 暂存区,分别用 `fat_read_file`/`ext2_read_file` 整文件读入,再交给 `user_run_image_argv`(argv 仍是命令行全部 token),执行完 `kfree`。这使工具链可以整套放在 ext2、只把 MuFS 留给运行时库。`execve(11)` 同理由 `do_execve` 处理 `VFS_T_EXT`。
- `execmod` 先把模块镜像复制到 `mm_alloc_pages` 的连续内核页,再交给 `user_exec_image`(内部先释放旧用户页);模块页在 mm_init 已预留,不会被堆/页表覆盖。

### 7.5 用户程序(user/)

- `start.s`:`_start` 从内核构造的 System V 栈布局取 argc/argv,调用 `main`,返回值交给 `muos_exit`。
- 初始栈完整布局:`argc, argv[], NULL, envp NULL, auxv(AT_PHDR..AT_NULL), strings...`。真实 musl/glibc 会遍历 envp/auxv,缺终止符会把字符串字节当指针(busybox 曾因此在 `strcmp` 里 Page Fault)。
- `runtime.c`:内联 `int $0x80` 的 muos_* 封装、字符串/数字输出、memset/memcpy(用户镜像 -nostdlib 需要)。不是 libc。新增 `muos_kill/signal/sigprocmask/alarm/gettid`。
- `syscall6.s`:`muos_pselect6`(6 参必须走 ebp)与 `muos_thread_start`(clone 线程的汇编脚手架:在子栈放 arg,子线程 `call fn(arg)` 后 exit)。
- `hello.c`:打印 CS(验证 0x1B)、argc/argv、C 计算、brk、`uname`、RAM FS、匿名 `mmap`、键盘 read;子命令覆盖 `at/mmapfile/poll/extra/p1/fork/pipefork/execbin/sched`(P1)、`sig/thread/blkpoll`(P2)、`pie`(P3,PIE 指针经 `R_386_RELATIVE` 修正)、`ata/ataread`(P4)、`net`(P4,socket/ICMP/UDP);`run fault` 故意写 0xC0000000。
- `dyn.c` + `libmu.c`:`run dyn` 运行 `dyn.elf`,它只声明未定义的 `mu_hello()`;共享库里的实现通过 `DT_NEEDED` 由 `ld-mu.so` 在运行时装载并解析,输出的 `DYN-LIB-OK`/`DYN-OK` 证明跨对象符号绑定与 RELATIVE 重定位都生效。
- `linker.ld`(ET_EXEC,0x08048000)与 `linker_pie.ld`(ET_DYN,从 `SIZEOF_HEADERS` 开始、`load PT_LOAD FILEHDR PHDRS` + `dynamic PT_DYNAMIC`);build.ps1 用 `-fPIE -pie` 产出 `hello-pie.elf` 并作为第二个 blob 嵌入。
- **动态链接集**:`linker_so.ld`(共享对象,`FILEHDR PHDRS`,从 `SIZEOF_HEADERS` 起)产出 `libmu.so`(导出 `mu_hello`,数据指针经 `R_386_RELATIVE` 修正)与 `ld-mu.so`(`ld_start.s` 取原始 esp 调 `ld_main`);`linker_dyn.ld` 增加 `interp PT_INTERP` 与独立的 `.rel.dyn/.rel.plt`,配合 `-Wl,--dynamic-linker=/lib/ld-mu.so -L build -lmu` 产出 `dyn.elf`(DT_NEEDED libmu.so)。三者都以 `objcopy -I binary` 嵌入内核。
- `ldmu.c`(ld-mu.so,无依赖):从栈解析 auxv → 由 `AT_PHDR` + `PROG_BASE` 反推主程序 bias → 解析 `PT_DYNAMIC`/`PT_TLS` → 按 `DT_NEEDED` 从 `/lib/<name>` 用 `open/read` 读入 `fbuf` 并映射到 `0x08400000` 起的空位 → 符号解析(SysV `DT_HASH` 或 `DT_GNU_HASH`:gnu 走 bloom 过滤 + bucket/chain 链)→ `tls_setup()` 布局静态 TLS → 对依赖库和主程序依次应用 `RELATIVE/32/PC32/GLOB_DAT/JMP_SLOT/COPY/IRELATIVE`(COPY 按 `st_size` 从提供者复制数据;IRELATIVE 调用 `bias + addend` 处的 resolver 并写回结果)→ `jmp AT_ENTRY`(不改动栈)。未知重定位会打印 `unsupported relocation` 并退出,不再静默跳过。
- 符号版本化:`DT_VERSYM` 给出每个 dynsym 的版本索引;`ver_name` 先在 `DT_VERDEF`(导出)里匹配 `vd_ndx → verdaux.vda_name`,再在 `DT_VERNEED`(依赖)里匹配 `vernaux.vna_other → vna_name`。未定义符号用 `want_version` 取其所需版本名,`lookup_gnu/lookup_in/find_in` 对每个同名候选调用 `ver_ok`:提供者无 versym 视为兼容;索引 ≤1 为基版本;索引带 `0x8000`(hidden)只在不指定版本时拒绝;否则比较版本名。
- 静态 TLS 细节:`tls_setup` 以 `TLS_TP=0x08780000` 为线程指针,按对象顺序(主程序在前)从 TP 向下扣减对齐后的 `p_memsz`,记录每模块的负偏移与模块 id;把 `bias + p_vaddr` 的 `.tdata` 复制进块、`.tbss` 清零;`*(u32*)TP = TP` 写自指针,再 `set_thread_area(243, {base=TP, limit=0xFFFFF, flags=0x51})` 并 `mov %gs,0x33`。`R_386_TLS_TPOFF/IE/GOTIE/TPOFF32/IE_32` 只把模块偏移加到 GOT 里已就位的符号偏移(与 glibc i386 ld.so 的规则一致),`LE/LE_32` 完整解析;`DTPMOD32` 写模块 id、`DTPOFF32` 加符号块内偏移。`__tls_get_addr` 由 ld-mu 内建:汇编入口 `ldmu_tls_get_addr_entry` 按 i386 约定从 `%eax` 取 (mod,off) 二元组指针,压栈后调 `ldmu_tls_get_addr_c` 返回 `TP + 模块偏移 + off`。
- 用户态异常在 `isr_handler` 开头分流:`(regs->cs & 3) == 3 && user_is_active()` → `user_handle_fault` 打印 EIP/CS/CR2 后回 Shell,内核 panic 路径不受影响。内核 panic 依次打印 VGA 与串口两份寄存器 dump,再调 `panic_backtrace(regs->ebp)` 沿 `[saved ebp][ret]` 帧链上溯最多 8 层(只接受 `>= 0xC0000000` 的栈帧,`next <= fp` 即停止,避免坏帧二次故障),末尾提示用 `i686-elf-addr2line -f -e build/kernel.elf <addr>` 还原符号。

### 7.6 i386 TLS 与真实 libc 启动

- GDT 槽 6 是 DPL3 的 TLS 数据段(`gdt_set_user_tls`);`set_thread_area(243)` 读用户 `user_desc`(16 字节),接受 entry -1/6,写入 base/limit/flags,回填 `entry_number=6`。用户代码随后 `mov %gs,0x33`。
- 描述符:access 0xF2(可写数据)/0xF0(只读),gran 0x40(字节)或 0xC0(4KB);limit 取 20 位。
- `get_thread_area(244)` 回读;`exit_group(252)` 走 exit;`set_tid_address(258)` 返回 1;`getuid32/...` 返回 0;`ioctl` 返回 `-ENOTTY`;`dup/dup2` 复制 fd 表条目并可重定向 stdio。
- **验收**:Alpine static i386 BusyBox 1.36.1(musl)作为 `-initrd` 模块进入 Ring3;`echo`、`ls /`、`cat /notes.txt`、`pwd`、`id`、`uname -a` 及 20+ applet(含 `wc/grep/sed/od/stat/cp/rm/mv/touch`)实测通过,不存在的路径返回 ENOENT。
- **动态链接器的 TLS**:`tls.elf` 的主程序 `main_tls` 采用 local-exec,由静态链接器把偏移直接编码成 `addl $5,-4(%tp)`;`libtls.so` 中 `tls_add` 的 `ie_counter` 用 initial-exec(GOT 里是待修正的块内偏移,经 `R_386_TLS_TPOFF` 加上模块偏移),`tls_add_gd` 的 `gd_counter` 用 global-dynamic(`R_386_TLS_DTPMOD32/DTPOFF32` 填 GOT 二元组,调用 `__tls_get_addr`)。三者都落在 `tls_setup` 分配的静态块里,`run tls` 输出 `TLS-OK` 说明主程序/库/两种模型一致。

### 7.7 进程、线程与信号(proc.c)

- `proc_t` 固定 8 槽:pid/ppid/tgid、state、exit_code/faulted、`proc_space_t*`(mem/pd/tramp/refs,`CLONE_VM` 线程共享)、8KB 独立内核栈(每线程一个)、fd 表(`proc_fdstate_t` 引用计数,`CLONE_FILES` 可共享)、cwd/brk/TLS、完整寄存器组、阻塞等待字段(poll fds/deadline/read fd)、信号字段(pending/blocked/handler/flags/restorer/sigframe 栈)。
- `fork/clone`:分配槽位 + 内核栈;非 `CLONE_VM` 走**页级 COW**(`proc_space_cow`):克隆父进程当前页表(保留已 COW 的页映射)、两侧用户 PTE 清 RW、对每个已映射帧 `mm_page_ref_inc`;写故障在 `isr_handler` 里先于杀进程判定:用户在窗口内且错误码 bit1(写)→ `mm_user_make_writable`(帧引用>1 时分配新页 memcpy 并改 PTE,否则仅置 RW)后 iret 重试。内核经用户指针写(等待状态/poll revents/read 完成)走 `proc_user_ptr` 的 PD 翻译并先私有化,避免写到共享页。`execve` 前 `proc_reset_current` 释放全部用户页再按新镜像缺页装入。`CLONE_VM` 只加地址空间引用,子线程共享父页目录与已映射用户页;`CLONE_FILES` 共享 fd 表;`CLONE_SETTLS` 写入子线程 TLS;子线程 `eax=0`、`esp=stack`(由 `muos_thread_start` 预置),父进程返回 tid。`SIGCHLD` 语义由 wait4 处理。
- `wait4/waitid`:先找 ZOMBIE 直接收尸;否则 `proc_block_current` 保存现场并切到下一个 READY;子进程 `proc_exit_current` 经 `proc_wake_parent` 把 status/siginfo 写进父进程内存并置 `parent->eax=pid`,父进程恢复后如同 syscall 正常返回。
- `exit`:标记 ZOMBIE、释放 fd 快照引用、唤醒父进程;若无可运行进程则切回内核页目录并返回 shell。僵尸的地址空间在 `proc_reap`(父进程 wait 或 `proc_cleanup_children`)时按引用计数释放。
- `execve(11)`:先把 path/argv 拷到内核,`vfs_lookup` 找到 RAM FS 文件,`elf32_validate` 预校验;`user_exec_image` 先 `proc_reset_current` 释放全部用户页,再装载段+栈(缺页时分配,保留 fd/cwd),再把 syscall 的 iret 帧改成新 entry/esp——同一个 pid 原地替换。挂载卷同理:查到 `VFS_T_EXT` 时 `kmalloc` 4MB 暂存区,用 `fat_read_file`/`ext2_read_file` 读整文件后走同一装载路径,结束后 `kfree`。
- 信号:`proc_signal_send` 置 pending 位;若目标 BLOCKED,把 `eax=-EINTR`、清 wait_kind 并置 READY。`proc_signal_deliver` 在 syscall 返回前与 tick 中运行:handler 为空则执行默认动作(SIGKILL/SIGTERM 等终止,状态 128+sig;SIGCHLD/SIGCONT 忽略);有 handler 则把 12 个寄存器 + eip 存到用户栈(handler 栈之上),入口设为 handler、返回地址为 `USER_SIGTRAMP`(只读 `mov eax,173; int 0x80`)或 libc restorer,并记录 frame 供 `proc_sigreturn` 恢复。屏蔽位只推迟投递,不会丢弃 pending。
- `sched_load` 恢复 CR3/TSS.esp0/fd 表/cwd/brk/TLS/FPU 状态,并把 `registers_t` 全部改写后置 `frame_switched`;syscall/IRQ epilogue 的 `iret` 因此进入下一个进程。FPU/SIMD 用 `proc_t.fpu[512]`(`aligned(16)` 的 FXSAVE 区域):`proc_save_ctx` 每次切出都 `fxsave`,`sched_load` 切入选中的进程前 `fxrstor`;`proc_alloc` 预置 FCW=0x37F、MXCSR=0x1F80 的默认环境,因此 SSE 进程/线程互不污染(`run sse` 验证)。
- `/proc` 目录由 proc 表动态生成 PID 子目录;`/proc/self` 解析为当前进程。`ps` 读取 `/proc/<pid>/stat` 与 `cmdline`;另有 `/proc/loadavg`、`/proc/stat`、`/proc/self/maps`(由地址空间 VMA 表生成,格式 `start-end perms offset 00:00 0 [anon|file]`)。
- 虚拟 `/bin`、`/usr/bin`、`/sbin` 下的任意名字(以及 `/bin/busybox`)映射到 Multiboot module 0;`execve` 支持 `VFS_T_MODULE`,BusyBox shell 因此能按 PATH 重新执行自身 applet。
- `pipe(42)/pipe2(331)`:8 个 4KB 环形缓冲 pipe.c;fd 表新增 `PIPE_READ/PIPE_WRITE` 类型,`read/write/dup/dup2/close/fstat` 均支持;shell 的 `echo hi | cat`、`ls | wc -l` 已跑通。
- `epoll_create1(329)/epoll_create(254)/epoll_ctl(255)/epoll_wait(256)/epoll_pwait(319)`:固定 4 个实例 × 16 个注册项,`epoll_ctl` 支持 ADD/DEL/MOD 与 12 字节 event(events+data,packed);就绪判断复用 `fd_read_ready/fd_write_ready`、pipe writers=0 → EPOLLHUP、socket 走 `net_poll_*`;`epoll_wait` 超时用 PIT tick 轮询(每次 `sleep_ticks(1)`),level-triggered;epoll fd 作为 `USER_FD_EPOLL` 进入用户 fd 表,关闭时 `epoll_release` 释放实例,owner pid 防止跨进程误用。`run epoll`/`tools/test_epoll.py` 覆盖超时、data 标记、模块化删除与 EPOLLHUP。
- `eventfd(323)/eventfd2(328)/timerfd_create(322)/timerfd_settime(325)/timerfd_gettime(326)`:与 epoll 同构的静态实例表(eventfd 8 个、timerfd 8 个),fd 以 `USER_FD_EVENTFD/USER_FD_TIMERFD` 进入用户 fd 表并用 `ext_vol` 存实例 id,关闭时 `eventfd_release/timerfd_release` 释放。eventfd 是 64 位计数:`read` 取走整个计数(或 `EFD_SEMAPHORE` 每次 1)、`write` 累加(全 1 值 EINVAL、溢出阻塞/EAGAIN);timerfd 用 `{clockid, interval, next, expirations}` 表示,`settime` 支持相对与 `TFD_TIMER_ABSTIME`(MONOTONIC 直接映射 PIT tick,REALTIME 按 RTC 纪元折算),到期次数在就绪检查/读取时惰性折算(`timerfd_advance`),周期定时按错过的整周期累加。两种 fd 的就绪判定 (`eventfd_readable/writable`、`timerfd_readable`) 同时被 `fd_read_ready/fd_write_ready`(poll/epoll)和 `user_fd_state_events`(阻塞 poll 快照)复用,阻塞读用 PIT `sleep_ticks(1)` 轮询。`run evfd`/`tools/test_evfd.py` 覆盖计数/信号量、poll/epoll 就绪、一次性与周期定时、EAGAIN 与实例回收。
- `signalfd(321)/signalfd4(327)`:与 eventfd/timerfd 同构的实例表(8 个,fd 以 `USER_FD_SIGNALFD` 进入用户 fd 表,`ext_vol` 存实例 id,关闭时 `signalfd_release` 释放);掩码为 32 位(sigsetsize 取 4/8 字节,只读前 4 字节),SIGKILL/SIGSTOP 永远剥离,fd >= 0 时改绑掩码。就绪判定 = owner 进程的 `sig_pending & 掩码`(signalfd 消费的是被阻塞的信号;未阻塞信号由正常投递路径清位),被 `fd_read_ready`(poll/epoll)与阻塞 poll 快照复用;`read` 返回 128 字节 `signalfd_siginfo`(仅填 `ssi_signo`,MuOS 信号模型无队列),每次消费编号最小的匹配信号。**阻塞读走 `PROC_WAIT_READ` 真阻塞**(内核态 `sleep_ticks` 自旋不会被调度抢占,等待其他进程必须用阻塞模型):`proc_signal_send` 对阻塞在 signalfd 上的读者调用 `proc_read_signalfd` 直接以 eax=128 完成读,掩码不匹配的信号仍按通用 -EINTR 唤醒,并向 `proc_wake_pollers` 重估快照 poll。`run sigfd`/`tools/test_sigfd.py` 覆盖空读 EAGAIN、自投递 poll/epoll 唤醒、128 字节读取、子进程 kill 唤醒父进程阻塞读与实例回收。
- `clone(120)` 支持 `CLONE_VM` 线程与自定义栈,非 CLONE_VM 时等价 fork;`vfork(190)` 等同 fork;`kill(37)` 真实投递信号,SIGTERM/SIGKILL 默认终止进程;进程组调用暂时返回自身 pid(无 pgid 表)。
- 线程同步:`futex(240)` 新增 `PROC_WAIT_FUTEX`,`blk_ptr` 记录用户地址、`blk_deadline` 记录超时;WAIT 先比较用户字,不等返回 EAGAIN,相等则阻塞;WAKE 按 `pd_phys + 地址` 在同一地址空间内唤醒至多 val 个进程并置 `eax=0`;REQUEUE/CMP_REQUEUE 以 `uaddr2` 为第 5 参(edi)、CMP 的期望值为第 6 参(ebp),先唤醒至多 val 个、再把至多 val2 个等待者的 `blk_ptr` 改到 `uaddr2`(CMP 在用户字不匹配时返回 EAGAIN);PIT tick 把超时等待唤醒为 `-ETIMEDOUT`;`set_robust_list(311)` 把 12 字节 head 记入 `proc_t.robust_head`,线程退出时 `proc_robust_cleanup` 沿 `list.next` 遍历(最多 16 个节点,`list_op_pending` 不遍历),按节点后 4 字节的 `futex_offset` 定位锁字、缺页建立后清零并 `proc_futex_wake`;`get_robust_list(312)` 返回自身 head 与长度 12,`sched_yield` 单核轮转下返回 0。`run futex` 覆盖 WAIT/WAKE、EAGAIN、ETIMEDOUT、REQUEUE 迁移与 robust list 退出清理。

### 7.8 网络与 socket ABI(pci.c / net.c)

- `pci.c`:机制 #1 配置空间读写(0xCF8 地址、0xCFC 数据),`pci_find` 扫 bus 0–7/slot 0–31 定位 RTL8139(0x10EC:0x8139)或 Intel E1000(0x8086:0x100E);RTL 读 BAR0 得到 I/O 基址并置命令寄存器 bit0(I/O)+bit2(bus master),E1000 用 `pci_enable_mem_busmaster` 置 bit1(memory)+bit2(bus master)。
- `net.c` 驱动(RTL8139 先试,E1000 回退):RTL8139 软复位(0x37 bit4)后读 MAC(0x00–0x05),设置 RBSTART(0x30,物理地址由 `mm_virt_to_phys` 给出)、RCR=0x100F(全接收 + 32K 环)、TCR、CAPR、CMD=0x0C(RE|TE)。**CAPR 在 RTL8139/QEMU 中比内部读指针超前 16 字节**,因此写入 `rx_capr - 0x10`(初始 0xFFF0),否则 QEMU 会判定 16 字节可用并触发 RxOverflow。接收走轮询:`ISR(0x3E) & ROK`,先写 0xFFFF 应答,再按 4 字节头部(状态/长度)读环,长度含 4 字节 CRC;发送用 4 个描述符轮转(TSAD/TSD,轮询 bit15 完成),发送缓冲与接收环都是内核静态 BSS 的物理地址。
- E1000(82540EM):BAR0 是 memory BAR,按 32 页(128KB)以 `mm_map_page(..., PAGE_KERNEL|PDE_PCD)` 映射到 `0xE0000000`;CTRL.RST 软复位后**再**打开 PCI memory/master(复位会清命令寄存器);从 EERD 读 EEPROM 前 3 字取 MAC 并写入 RAL0/RAH0(AV 位);RX 16×16B 描述符环 + 16×2KB 缓冲,RCTL=EN|BAM|UPE|MPE|SECRC,TX 8 项描述符环,TCTL=EN|PSP|CT|COLD;轮询 RX `status.DD` 取包后把 RDT 写回刚消费的下标,发送填描述符→写 TDT→轮询 DD。`net_poll/net_send_frame` 按 `driver` 枚举(DRV_RTL8139/DRV_E1000/DRV_VIRTIO)分发,协议栈与驱动无关。
- virtio-net(现代 virtio 1.0 PCI):`pci_find(0x1AF4,0x1000)` 后校验 subsystem id=1,遍历 PCI capability(vendor 0x09)取 `common`(type 1)/`notify`(type 2)/`device`(type 4)配置区,把所在 memory BAR 以 16 页 uncached 映射到 `0xE1000000 + bar*64KB`。流程:写 status=0 复位 → ACK/DRIVER → `device_feature_select` 读低 32 位取 `VIRTIO_NET_F_MAC` → 写 `driver_feature` 低字=MAC、高字 bit0=`VIRTIO_F_VERSION_1` → status|=FEATURES_OK 并回读确认 → 逐队列 `queue_select`、读 `queue_size`、写 `queue_desc/avail/used`(64 位地址,desc/avail/used 分离)、读 `queue_notify_off`、`queue_enable=1` → 发布 16 个 RX 描述符(WRITE 标志,2KB 缓冲)→ status|=DRIVER_OK → 向通知区 `notify + off*multiplier` 写队列号。TX 用 8 个描述符轮转,发送后轮询 used->idx 变更再复用缓冲;RX 轮询 used 环,取出 `id/len`,跳过 **12 字节 `virtio_net_hdr`**(virtio 1.0 即使未协商 MRG_RXBUF 也按 12 字节消费,这是最初收不到包的原因)后交给 `net_handle_frame`,再把描述符重新挂回 avail 环。legacy(0.9.5 I/O BAR)路径保留为回退但未在 QEMU 11 验证。
- 开机时中断仍关闭,而 E1000 的**纯轮询**会让 QEMU 主循环得不到调度(DHCP 报文卡在 net 队列、slirp 不应答);`dhcp_wait` 因此每 10ms 执行 `sti; hlt; cli` 让出 CPU,OFFER/ACK 最多各等 1.5s/0.5s。
- 中断驱动:探测成功后读 PCI 配置 0x3C 的 interrupt line,落在 1–15 就注册 IRQ handler(`net_irq_mode`)。handler 只做三件事:计数、置 pending、`pic_mask` 屏蔽该(电平触发)线并应答设备(RTL 写 ISR=0xFFFF;E1000 读 ICR;virtio modern 读 ISR 状态字节、legacy 读 `VQ_ISR`)。真正的收包在下一个 PIT tick 的 `net_tick` 里完成,收完再 `pic_unmask`,因此轮询与中断共享同一收包路径、无重入问题;没有可用中断线时保持每 tick 轮询。使能方式:RTL `IMR=ROK|TOK`;E1000 `IMC=0xFFFFFF7E` + `IMS=RXT0|TXDW|RXO` + `RIT=500`(QEMU 的 RXT0 依赖接收定时器,RIT=0 时不会产生中断,这是 E1000 首版中断不触发的根因);virtio 无需额外屏蔽寄存器。串口输出 `[net] IRQ line N enabled` 与首次投递的 `[net] IRQ delivery confirmed`,`test_e1000.py`/`test_virtio.py` 断言这两行。**多核时该线可能被 8259 的 ExtINT 投递到 AP**(AP 关中断、不会处理),表现为首次中断后收包停滞,因此 `smp_cpus() > 1` 时网卡保持在每 tick 轮询模式并打印 `[net] SMP online, NIC stays in polling mode`;`net_init` 现在排在 `smp_init` 之后以便判断。
- 协议:ARP 缓存 4 项(请求/应答,收到请求且目标是自己时回 MAC);IPv4 20 字节头 + 校验和,按掩码判断是否经网关;ICMP echo 请求自动回 reply;UDP 无校验和。收到的报文按 socket 分发:RAW 存 IP 载荷(ICMP 消息),DGRAM 按本地端口存 UDP 载荷。
- socket 表 8 槽:`net_socket(type,proto)` 支持 DGRAM/RAW/STREAM(其他类型 ENOSYS),`bind/connect/listen/accept/sendto/recvfrom/getsockname/getpeername`;每个 socket 有 `nonblock` 标志,`fcntl(F_SETFL,O_NONBLOCK)` 后 `recvfrom`/`accept`/窗口满的 TCP `send` 不再轮询而直接返回 `NET_EAGAIN`;非阻塞 `connect` 发完 SYN 即返回 `EINPROGRESS`,握手由 tick 里的 `net_poll` 推进,完成后 `poll(POLLOUT)` 就绪。AF_UNIX 的 `getpeername` 返回 0.0.0.0:0 而不是 ENOTCONN。`poll/select` 通过 `net_poll_readable/writable/hup` 把 socket fd(16–23)纳入就绪检查;`proc_tick_all` 每 tick 重扫阻塞 poller,让 NIC 输入也能唤醒 socket poll。`recvfrom/accept` 在 syscall 内以 `sti; hlt; cli` 轮询约 3 秒,超时返回 `NET_EAGAIN`(-11),由 syscall 层转成 `-EAGAIN`。注意内核态轮询不会被 Ring3 抢占(见 7.7),因此两个进程的 client/server 并发还需后续用网络事件唤醒阻塞进程;当前 accept 用同进程自连接验证。对端地址结构按 i386 `sockaddr_in`(family/网络序 port/4 字节 IP)解析与回填。
- syscall:直接编号 `socket(359)/bind(361)/connect(362)/shutdown(373)/sendto(369)/recvfrom(371)`,以及旧式 `socketcall(102)`(1/2/3/4/5/9/10/11/12/13 等);socket fd 固定为 16–23,`close(6)` 会先识别该区间再释放 socket 槽。`listen(363)/accept4(364)/shutdown(373)` 也已接入;`send/recv` 复用 `sendto/recvfrom`(无地址参数)。固定兜底配置 10.0.2.15/24、网关 10.0.2.2、DNS 10.0.2.3(QEMU user-net 默认值)。
- shutdown:`net_shutdown(id,how)` 置 `shut_rd/shut_wr`;`SHUT_RD` 后 `recv` 立即返回 0,`SHUT_WR` 后 `send` 失败;TCP `SHUT_WR` 发 FIN(`close` 不再重复发),AF_UNIX `SHUT_WR` 置对端 `unix_peer_closed`,对端排空已缓冲字节后 `recv` 返回 0。`close` 释放槽位时也给对端置该标记,因此对端不再因 `unix_peer = -1` 落进 TCP 分支。
- AF_UNIX / socketpair:`net_socketpair` 在 socket 槽里建一对 `unix_peer` 互指的端点(不需要网卡,`net_sendto/net_recvfrom/net_close` 先看 `unix_peer >= 0 || unix_peer_closed`);STREAM 用 8KB 环形缓冲、DGRAM 复用单包槽,关闭时把对端 `unix_peer` 置 -1 并置 `unix_peer_closed`(对端读到 EOF)。`do_sendto` 对 AF_UNIX 放宽到 8KB,其他 socket 仍限 1400 字节;环满时挂入 `PROC_WAIT_UNIXWRITE`,`do_recvfrom` 成功后调用 `proc_unix_writers_try`,后者按页拷贝阻塞方用户缓冲、调用 `net_sendto` 补发并把返回值写入 `eax` 唤醒它(对端关闭时返回 `-EPIPE`)。
- msghdr 与选项:`sendmsg/recvmsg` 按 i386 `msghdr`(28 字节)聚合/散射最多 16 个 iovec(静态 1400 字节暂存;int 0x80 内不会被抢占,因此单缓冲安全);`getsockopt` 支持 SO_TYPE/SO_ERROR/SO_RCVBUF/SO_SNDBUF/TCP_NODELAY,`setsockopt` 接受 SO_REUSEADDR/SO_KEEPALIVE/SO_SNDBUF/SO_RCVBUF/TCP_NODELAY(不强制生效),未知项返回 ENOPROTOOPT。
- DHCP:开机 `net_init` 末尾调用 `dhcp_run()`:UDP 68→67 广播(源 0.0.0.0、以太网广播、不做 ARP)`DISCOVER`,等 OFFER(解析 yiaddr/option 53/54),再发 `REQUEST`,等 ACK 后写回 `my_ip/my_mask/gateway`;任何一步失败都保留静态地址。`ip_handle` 对 UDP dport 68 调用 `dhcp_input` 而不是 socket 分发。
- TCP:`net_sock_t` 维护 `tcp_state/snd_nxt/rcv_nxt/snd_una/cwnd/ssthresh/snd_wnd` 与 8 项发送队列,以及 4 项接收乱序队列(`rxq` 存 seq/len/data)和用户投递游标 `rx_delivered`。
  - 建链:SYN-ACK 子连接在**发送前**先把 `snd_nxt` 加一,避免同步回环时对端 ACK 在 `tcp_send_seg` 尚未返回时就到达、导致子连接停留在 SYN_RCVD。
  - `tcp_ack` 推进 `snd_una`、清除已确认的重传条目,并按慢开始(`cwnd < ssthresh` 时每 ACK 加 1 MSS)/拥塞避免扩张窗口。拥塞避免为整数 **CUBIC**(C=0.4、beta=0.7):丢包时 `cubic_wmax=当前 cwnd`、`ssthresh=0.7*cwnd`、`cubic_k=100*cbrt(0.75*W_max/MSS)` ticks,之后目标窗口 `W_max + 0.4*(dt秒)^3*MSS`(以 `dt³/2500` milli-MSS 计算);当前 cwnd 低于曲线时退回 Reno 加性增长,高于曲线时按 `cubic_acc` 累积到 `cwnd` 才加 1 MSS。`tcp_cubic_selftest` 校验 beta、K 和曲线目标。
  - `tcp_send_data` 以 `min(cwnd, 对端通告 snd_wnd)` 限制在途字节(未收到窗口值时只用 cwnd),窗口满时 `net_poll + sti/hlt/cli` 等待 ACK。
  - `tcp_timers` 在每次 `net_poll` 末尾检查 RTO:初次 100 ticks(1s),超时后指数退避到 800 ticks,最多重传 5 次后关闭该 socket;每次超时按 CUBIC 的 beta=0.7 收缩 ssthresh、`cwnd = 1 MSS`。
  - `tcp_input` 处理 SYN→新建子连接(SYN-ACK)、ACK→ESTAB、数据段(校验序号后交给接收队列)、FIN→CLOSE_WAIT;`tcp_send_seg` 只对携带序号空间的段(SYN/FIN/数据)布置重传,纯 ACK 不占用重传槽。SYN 到端口 7 且无监听者时创建 `echo_mode` 内核服务。
  - 接收乱序重排:`tcp_rx_store` 裁剪低于 `rcv_nxt` 的重复字节、丢弃重叠段,把段放入 4 槽队列后从 `rcv_nxt` 起扫描连续段并推进 ACK 序号;`tcp_rx_take` 只从 `rx_delivered` 处取数据,支持部分读取(缩小/搬移剩余段)。`recvfrom` 因此按序返回,槽位满时丢段并回当前 ACK(对端重传)。
  - 选项:SYN 携带 MSS(480)、SACK-permitted(4)、时间戳(8,TSval=pit ticks×10ms,TSecr=最近对端值)与窗口缩放(3,shift=4);其他段携带时间戳,SACK-permitted 的对端还能收到 SACK 块(kind 5,最多 2 块,来自 `rxq` 中 `seq >= rcv_nxt` 的乱序段)。`tcp_parse_opts` 解析 kind 3/4/8,`tcp_process_sack` 把落在 SACK 块内的发送队列条目标记 `sacked`。
  - SACK 重传:快速重传与 RTO 都通过 `tcp_first_unsacked` 选择第一个未被 SACK 覆盖的段,避免重传对端已收到的数据;ACK 退休后条目直接丢弃。
  - 零窗口 persist:对端通告 0 窗口时 `tcp_send_data` 不再按 cwnd 强发,而是等待;`tcp_timers` 在队列到期后发送 1 字节探针、延长到 `TCP_RTO_MAX`,既不缩 cwnd 也不因 5 次重试关闭连接;ACK 处理对零窗口公告也更新 `snd_wnd`。
  - 自检:`tcp_reorder_selftest` 在 `net_init` 里用同一 socket 队列压入 3 个乱序段并部分读取,校验拼接结果,串口输出 `TCP-REORDER-OK`;`tcp_sack_selftest` 手工构造 3 段发送队列 + 1 个 SACK 块,校验记分与首个空洞选择(`TCP-SACK-OK`);`tcp_ts_selftest` 喂入带 MSS/SACK/TS/WS 的 SYN,校验子连接记录 `ts_recent`/`sack_ok`(`TCP-TS-OK`)。
- `getsockname(367)/getpeername(368)`:直接返回 socket 表里的真实 `(ip,port)`(本地侧经 `local_ip_for`,回环时为 127.0.0.1;未 connect 的 `getpeername` 返回 `-ENOTCONN`),socketcall 6/7 也走同一实现。
- 用户侧 `hello.c net` / `tcp`:net 构造 ICMP echo(校验和按大端写入)发往 10.0.2.2,`recvfrom` 校验 type=0/id/seq;再用 UDP 向 10.0.2.3:53 发 DNS A 查询,校验事务号与 QR 位。tcp 依次验证:两条并发连接连到 127.0.0.1:7 的内核回显(交错收发)、`getpeername=127.0.0.1:7` 与 `getsockname` 的真实本地端口、以及 `bind(9000)/listen/connect/accept` 自连接(在 accepted socket 与 client socket 之间双向收发),最后打印 `ACCEPT-OK`/`TCP-OK`;socketpair 段还验证 `shutdown(SHUT_WR)` 后对端 `recv=0`(`shutdown-ok`)。

### 7.9 VBE 线性帧缓冲(fb.c / boot_cd.s)

- 引导:`boot_cd.s` 在实模式用 `INT 10h` 先 `4F00`(CX:DX='VBE2')取 VBE 信息(校验 `VESA` 魔数),再按 `0x114→0x117→0x113→0x116→0x112` 顺序 `4F01` 取模式信息,要求 attributes 的 bit7(LFB)与 bit0(supported)、bpp≥16,最后 `4F02` 带 `0x4000`(LFB)设模式。成功时把 PhysBasePtr/XResolution/YResolution/bpp/BytesPerScanLine/mode 写到 `0x6F00`,魔数 `'VBE1'` **最后写**,失败则不写(内核回退文本模式)。
- 内核:`fb_pending()` 只检查魔数与合理性;`fb_enable()` 在 `mm_enable_paging()` 之后把 `pitch*height` 按页 `mm_map_page(phys, phys, PAGE_KERNEL|PCD)` 恒等映射(uncached),设置原点把 640×400 文本区居中;按 bpp 写像素(32/24/16 bpp,16bpp 为 5-6-5)。字模来自 `include/font8x8.h`(公有领域 8×8),每个 8×8 字形纵向复制 2 次得到 8×16 单元。
- `vga.c` 现在维护 80×25 的 `cells[]` 影子网格:文本模式下同步写 `0xB8000`;有 VBE 但尚未映射时只写影子;`fb_active()` 后每个单元直接 `fb_put_cell`。滚动在影子上 memmove 后整屏重绘;光标在帧缓冲下画白色下划线并先重绘旧单元。`vga_repaint()` 用于 `fb_enable()` 之后把启动早期已写入影子的横幅补画到屏幕。
- 桌面/编辑器:所有 `0xB8000` 直写改为 `vga_put_cell/vga_get_cell`(`win7.c` 的 put_cell/fd/ft/ftn、鼠标反色保存恢复,`editor.c` 的行/状态/帮助/光标),因此两种显示后端行为一致。

### 7.10 像素窗口管理器(wm.c;gui.c 仅保留旧原型)

- `fb.c` 额外导出 `fb_pixel/fb_get_pixel/fb_fill_rect/fb_text/fb_palette`,按 bpp 读写任意像素;`mouse_get_pixels` 暴露 640×400 的原始鼠标坐标(文本桌面用的是 8×16 单元坐标)。
- `pixel` 命令进入 `wm_run()`:运行时用 `mm_alloc_pages` 分配全屏 32-bit 后备缓冲(屏幕尺寸×4)与每个窗口的 body 后备缓冲(378×237×4);窗口结构保存位置/标题/文本/开关/滚动行/输入框/列表选中与列表滚动,`order[]` 是 z-order;共 4 个窗口(Terminal/System/Editor/Widgets)。
- 合成:先把渐变桌面写入屏幕缓冲,再按 z-order 画窗口阴影/边框/标题栏(焦点窗口蓝色)/关闭按钮,逐像素拷入该窗口 body 缓冲;底部任务栏显示操作提示;最后画 10×14 鼠标箭头并 `fb_blit32` 一次性提交(16/24/32bpp 都支持)。
- 裁剪栈:8 级 `clip_stack`,每次 `body_render`/`compose` 从满幅开始,`clip_push` 与当前矩形求交,`buf_rect`/`buf_text` 的每个像素都再受当前裁剪矩形约束;窗口 body 合成、列表视口、任务栏文本分别 push/pop,保证控件内容不会越界绘制。
- 文本:`buf_text` 用 `font8x8_basic`,每个字模行重复两次得到 8×16;`buf_text_s` 按整数倍缩放字模(菜单标题用 2 倍 16×16);`body_render_text` 按窗口宽度预留右侧 10px 滚动条后换行,只绘制从 `scroll` 起的可见行并画绿色光标;`win_total_lines` 统计换行后的总行数,滚动条 thumb 高度按可视/总行数比例,点击或拖动轨道用 `scroll_drag` 反算起始行。
- 控件:Widgets 窗口的 `body_render_widgets` 绘制两个按钮(Say Hello / Clear Log)、单行输入框(含光标)、列表控件与 Menu 下拉菜单;点击按钮通过 `widget_button_at` 命中后把消息写入 Terminal 日志或清空日志;列表 `draw_list` 在 6 行视口内绘制 10 项(选中行蓝底),`list_clamp` 保证选中项可见,点击行设置 `list_sel`、点击/拖动右侧滚动条用 `list_scroll_drag` 设置起始行,状态行显示 `sel: <item>`;`draw_menu` 在按钮下方弹出 3 项菜单(2 倍字号标题),`menu_item_at` 命中后 `menu_choose` 执行 Say Hello/Clear Log/About 并关闭弹层;Widgets 获得焦点时键盘写入输入框(退格/字符,回车同时接受 `\r` 与 `\n` 并把内容发送到 Terminal),其他窗口继续直接编辑文本。
- 事件循环:每 10ms(PIT)读 `mouse_get_pixels`(640×400 缩放到屏幕)与按键;按下时按 z-order 命中窗口:关闭按钮关闭、标题栏开始拖动(下一次移动按偏移挪动并夹在屏内)、文本窗口右侧滚动条进入拖动、Widgets 菜单/按钮/列表行/列表滚动条立即处理、内容区聚焦并置顶;ESC 退出。
- 退出时保存的 80×25 文本单元经 `vga_put_cell` 恢复后 `vga_repaint()`。`-kernel`(无 VBE)下提示需要 ISO。

### 7.11 分区表与 FAT32 / ext2 读写(part.c / fat.c / ext2.c)

- `part.c`:读 LBA0;无 `0xAA55` 签名即“整盘卷”(MuFS 或裸 FAT),有签名则视为分区表。若某项类型为 `0xEE`(保护性 MBR),读 LBA1 的 GPT 头(`EFI PART`),用 header 的 entries LBA/数量/项大小遍历条目,只保留 Basic Data GUID(`A2A0D0EB-E5B9-3344-87C0-68B6B72699C7`,按磁盘小端字节比较),名字按 UTF-16LE 低字节转 ASCII;否则解析 MBR 4 个 16 字节条目。`part_is_partitioned()` 供 `fs.c` 判断“不要格式化这块盘”。
- `fat.c`:取第一个能通过 BPB 校验的分区(或整盘)。校验 512B/扇区、`fat_size16==0`、固定根目录项为 0、合法 spc(1..32 且 2 的幂)、FAT 数 1–2;计算 `fat_start = 分区起点 + reserved`、`data_start = fat_start + nfats*fsz32`。簇链读取:按 `cluster*4` 定位 FAT 扇区,取低 28 位。目录遍历把整个目录簇读入 16KB 缓冲;`0x00` 结束、`0xE5` 删除;`attr&0x3F==0x0F` 为 LFN 项,按序号把 UTF-16 字符写回 `(seq-1)*13` 位置,遇到短项时优先用 LFN 比较(否则 8.3 名),比较不区分大小写。`fat_read_file` 按 size 逐簇拷贝。`fat_list` 输出 `D/F size name` 行。写入路径(`fat_write_file`)只处理 8.3 名:路径拆成父目录 + 文件名,`make_short` 把名字规范成 11 字节(非法字符换 `_`),`dir_slot` 在父目录簇链里找同名项或第一个 `0xE5/0x00` 空槽(目录满时分配新簇并链接);覆盖时先 `free_chain` 释放旧簇链,再逐个 `alloc_cluster`(扫描 FAT 空项、置 EOC)、链接、按簇写数据;最后原地更新目录项的起始簇/大小。FAT 的每次修改都同时写所有 FAT 副本。
- `ext2.c`:`ext2_init` 只接受 0x83/GPT 分区(或整盘),读分区 +1024 的超级块校验 `0xEF53`,取 `1K<<log_block_size`、组大小/inode 大小(rev0 固定 128);组描述符表位于 `first_data_block+1`,按 `group*32` 字节偏移取 inode table 块号。`read_inode` 按 `(ino-1)/ipg` 与 `%ipg` 定位 128 字节 inode;目录项是 `{inode, rec_len, name_len, name}` 线性表。文件块支持 12 个直接块 + 单/双/三级间接(读路径 `inode_block` 逐级解引用,最大文件可达 `(12+ptr+ptr²+ptr³)` 块);写路径分配直接块、一级间接与**二级间接**(double-indirect 指针块 → 二级指针块 → 数据块,顺序写入时只保留当前二级块)。写入路径:`ext2_write_file` 拆父目录/文件名,已存在则先 `free_inode_blocks` 释放直接、单/双/三级间接树(清空指针),新文件用 `alloc_inode`(扫描 inode 位图)分配 inode 后 `dir_add` 插入目录项(复用空槽或分裂最后一项的 `rec_len` 余量,无余量则追加目录块);数据块由 `alloc_block` 扫描块位图分配,写零填充尾部,单/双间接块按需分配,最后更新 `i_size/i_blocks`,并同步超级块与组描述符的空闲计数。写路径使用静态 `mapbuf/indbuf_w/dindbuf_w/lvl2buf_w` 而不是 4KB 栈局部,避免嵌套调用压垮 8KB 内核栈。
- 集成:内核在 `ata_init` 后依次调用 `part_init/fat_init/ext2_init`;`fs_persist_mount` 看到分区表就保持内存模式,避免把 FAT/ext2 盘格式化成 MuFS。Shell 增加 `part/fatls/fatcat/fatwrite/ext2ls/ext2cat/ext2write`,并让 `ls`/`cat` 接受 `/fat`、`/ext2` 路径;`tools/make_fs_images.py` 生成带 MBR 或保护性 MBR+GPT 的 FAT32 镜像与一个 4MB ext2 镜像,`tools/test_fs_read.py` 多次启动覆盖 MBR FAT32、GPT FAT32、ext2 读写、VFS 挂载读写与二次启动持久化。
- VFS 挂载(syscall.c):`vfs_lookup` 在 `/fat`、`/ext2` 前缀处短路,用 `fat_stat/ext2_stat` 判断目录或文件;文件产生 `VFS_T_EXT`(id=卷号),目录产生 `VFS_DIR_FAT/VFS_DIR_EXT2`。`open` 对卷内文件分配 `USER_FD_EXT`(保存卷号与卷内路径),支持 `O_CREAT/O_TRUNC`(创建/截断直接调用卷写入);`read` 调用 `fat_read_at/ext2_read_at`(FAT 走簇链跳过整簇;ext2 直接按逻辑块定位)。`write` 是“读整文件 → 修改 → 整文件回写”:按 `max(旧大小, 偏移+长度)` 从内核堆 `kmalloc` 一个暂存缓冲(用完即 `kfree`),先 `*_read_at` 读入旧内容,按偏移覆盖并保留尾部,再调 `fat_write_file/ext2_write_file` 写穿;缓冲大小上限 8MB,超出返回 `EFBIG`。`stat/fstat/lseek` 通过卷内文件大小实现,`getdents64` 用 `fat_list/ext2_list` 的输出逐行枚举,让 `ls /fat`、BusyBox 等标准工具无需改动即可浏览挂载卷。`unlink` 转到 `fat_delete_file/ext2_delete_file`(FAT 标记 LFN 与短项为 0xE5 并释放簇链;ext2 合并目录项、释放数据块与 inode 位图),`rename` 转到 `fat_rename_file/ext2_rename_file`(在新目录写项、再删旧项,数据块不动;跨卷返回 `EXDEV`),`mkdir` 在父目录存在且为目录时调 `fat_mkdir/ext2_mkdir`(FAT 分配一个簇并写 `.`/`..`;ext2 分配 inode + 一个数据块并递增父目录链接数),`rmdir` 调 `fat_rmdir/ext2_rmdir`(只接受仅剩 `.`/`..` 的空目录:FAT 先扫描目录链再删除项并释放簇链,ext2 释放数据块/inode 位图并递减父链接数),目录 `rename` 调 `fat_rename_dir/ext2_rename_dir`(FAT 在主目录写新项、跨父目录时修正子目录 `..` 再删旧项;ext2 更新 `..` inode 与两侧链接数;两者都拒绝把目录移入自身子树)。`/lib/<name>` 还会按基名匹配 Multiboot `-initrd` 模块,产生 `VFS_T_BLOB`(只读、大小可超过 64KB RAM FS 槽),`/mod/<n>` 直接暴露模块 n,`read` 从模块的连续物理区间拷贝;这样真实 musl loader/libc 不必塞进 MuFS。根目录枚举在卷存在时额外列出 `fat`/`ext2`。

### 7.12 安全与 ACPI(acpi.c / mm.c / user.c)

- SMEP:开分页后读 CPUID leaf0 最大叶号,leaf7.0 EBX bit7 置位时把 CR4 bit20 置 1;内核不执行用户页。
- 弱 ASLR:`build_user_stack` 用 PIT tick 让栈顶下移 0..7 页;同时在栈上生成 16 字节随机数并以 `AT_RANDOM(25)` 传给 ld-mu,ld-mu 用它把首个共享库基址从 `0x08400000` 偏移 0..31 页。
- ACPI:扫描 EBDA(0x40E 段)与 `0xE0000–0xFFFFF` 找 `RSD PTR `(校验 20 字节和),读 RSDT/XSDT 指针,遍历表项找 `FACP`(FADT)与 `APIC`(MADT)。表头按 36 字节标准布局解析(`sig[4]/length/...`,旧版结构体把 length 读到偏移 16 导致表项数变成垃圾、FADT 永远找不到),表指针只要求 4 字节对齐(QEMU 的表如 0x0FFE2384 并非 16 字节对齐)。SeaBIOS 把表放在可用 RAM 之上的保留尾部,`ram_ok` 先查 `mm_virt_to_phys`,未映射就按需 `mm_map_page` 恒等映射,因此可以安全解引用。`poweroff` 向 PM1a 控制块写 `SLP_TYPa=5<<10 | SLP_EN(bit13)`,无 FADT 时回退 QEMU 端口 0x604/0xB004;`reboot` 走 8042 0xFE。
- 未实现:USB 存储、hub 与热插拔;权限只覆盖 owner/group/other 的 rwx 与 root 绕过,无 ACL/能力集。

## 八、Shell / FS / 桌面

- **shell.c**:256 字节行编辑(方向键/历史/Tab 补全),`tokenize` 支持单双引号并保留引号内空格,MAX_ARGS=16 硬边界;41 条命令 if/else 分发(命令表 `cmd_docs[]` 同时驱动分组 help、`help <cmd>` 详情与 Tab 补全;未知命令给出提示);`run [mode]` 运行内嵌 ELF(模式覆盖 fault/pie/dyn/tls/net/tcp/perm/vfs/fork/sched/thread/blkpoll/sig/poll/mmapfile/at/pipe/ata 等,`dyn` 先写 `/lib` 再跑动态程序),`desktop` 进入文本桌面、`pixel` 进入像素窗口管理器,`exec <file>` 运行 MuFS 中的 ELF(自动去掉前导 `/`,裸命令名依次查 `bin/<name>` 与 `opt/*/bin/<name>` 且全部参数作为 argv;`fat/...`、`ext2/...` 路径把外部卷上的 ELF 读入内核堆后执行),`mods`/`execmod <n> [args...]` 运行 Multiboot module;`ls [path]` 对 `/fat`、`/ext2` 走卷列表,对其他路径按 MuFS 前缀列出文件(并写串口)。启动时把内嵌 ELF 复制为 `hello.elf`;`cat` 按 fd 流式输出完整文件(上限 3MB)。
- **fs.c**:64 文件槽 + 32 目录槽;文件数据不在结构体内,而是按页动态分配(`file_reserve` 倍增到 3MB 上限、`mm_alloc_pages` 连续页),`fs_fd_data` 返回该缓冲指针,空文件为 NULL;`fs_init`/删除/最后引用释放时归还页。路径是相对 root 的多级字符串(如 `tmp/x`),`fs_mkdir/fs_rmdir/fs_dir_get/fs_parent_is_dir` 支持子目录、非空目录拒绝与直接子项枚举。文件槽位带 `refs` 与 `deleted` 标志:unlink 时若仍有 fd 打开则清空名字但保留数据与块,最后一个 `fs_unref` 才释放槽位;`fs_rename_dir` 整棵子树改名(先校验全部新名字长度、拒绝目标已存在/移入自身)。`fs_read_at/fs_write_at/fs_fd_truncate/fs_truncate` 供系统调用层按偏移读写,`fs_rename` 可跨目录改名/覆盖(重名校验、父目录校验、内容保留)。
- **MuFS v3 持久化(同一文件底部)**:磁盘布局 = 块 0 超级块(`MUFS`/版本/generation)、块 1 块位图、块 2–4 inode 表(64×144B)、块 5 目录表(32×80B)、块 6–11 元数据日志、块 12 起 4KB 数据块(共 4MB)。inode 有 8 个直接块 + 1 个单间接块(1024 指针),`file_block_alloc` 按逻辑块号分配并回写间接块。`fs_persist_mount()` 在 `fs_init` 后调用:日志头有效则先重放副本,再校验超级块(版本/块大小/容量/槽数),匹配则读入位图、inode/目录表并把文件体逐块读进页缓冲;否则(磁盘足够大且未分区)格式化为空。写路径 `persist_inode` 只写 144B 的 inode,`persist_data` 只写涉及的 4KB 块并更新位图;结构性变更(create/delete/rename/mkdir/rmdir/chmod/chown/truncate 归零)走 `persist_meta()` 日志提交:写位图/inode/目录副本 → 写日志头(`MUL3` + generation)→ 写真实块 → 清头。`fs_sync()` 递增 generation、重写超级块 + 全部元数据 + 全部文件块;`fsync(118)/sync(36)` 调用它。无盘时 `persist_active=false`,全部是内存操作。
- **editor.c**:128 行 × 79 列全屏编辑器;静态 10KB IO 缓冲(修复旧版 1KB 存盘截断),^S 保存 ^R 重载,PgUp/PgDn 翻页;运行时隐藏硬件光标、用反色单元作光标。
- **win7.c**:文本模式 Win7 风格桌面——行 0 标题、1..23 桌面、24 任务栏;窗口按 z-order 绘制(活动窗口最后),鼠标点击/标题栏拖拽/最小化/最大化/关闭,开始菜单鼠标/键盘双操作,桌面图标可见;任务栏显示实时内存与 CMOS RTC `HH:MM:SS`。`desktop`/`gui` 命令共用此实现;`run` 之外的 Text Editor/Calculator 可从菜单或图标启动(Calculator 聚焦时直接吃数字/运算符)。
- **mouse.c + rtc.c**:PS/2 鼠标初始化(0xA8/命令字节/0xF6/0xF4)与 3 字节包解析(9 位 dx/dy、溢出位、按键),映射为 80×25 文本单元;`rtc_read_time` 处理 UIP、BCD/12 小时制,失败时任务栏回退 `UP:MM`。
- **logo.c**:ASCII 立体字标(`muos_logo[]`,仅 0x20–0x7E,兼容 VGA 文本与 VBE 的 8×8 字模)。`logo_print_3d(row,col)` 先画右移 2 列、下移 1 行的深灰投影,再按行用白→青→蓝渐变覆盖字面;`logo_show()` 清屏并绘制 44×12 边框面板、版本/ABI 标语与操作提示,启动 shell 与 `logo` 命令共用,`MUOS_VERSION` 也在这里定义(win7 About 窗口用同一套字标)。
- **vga.c**:维护 80×25 影子 `cells[]`;文本模式同步写 `0xB8000`,VBE 模式下改由 `fb.c` 逐单元渲染;`vga_hide_cursor/show_cursor` 用 CRTC start/end 保存/恢复 BIOS 光标形状(仅文本模式),桌面与编辑器绘制自己的光标。

## 九、构建系统

- **build.ps1**:`-Clean/-Run/-Iso/-Jobs` 组合;工具探测顺序 PATH → toolchain\ → tools\ → 常见安装位置;编内核 `-m32 -ffreestanding -O2 -g -Wall -Wextra -fno-tree-loop-distribute-patterns -nostdinc`;链接经 `i686-elf-gcc -nostdlib -T linker.ld`(GCC 驱动而非裸 ld)。构建器按 `include/*.h` 最新时间戳做增量判断(`Test-ObjectFresh`),未过期的 `.o` 直接跳过;剩余 C 文件用 .NET `Process` 并行编译(默认 CPU 核数,可 `-Jobs N` 限制),失败时打印该进程的 stderr。
- 用户程序:`user/*.c` 用同款交叉编译器、`-fno-pic -fno-pie -nostdlib` 编译,`user/linker.ld` 链接到 0x08048000,`objcopy -I binary -O elf32-i386 -B i386` 生成 `hello_elf.o` 参与内核链接。
- **独立 SDK(`sdk\`)**:`sdk/include/muos.h` 提供 `int 0x80` 的 write/read/open/close/lseek/mkdir/unlink/getdents64/exit 内联封装,`sdk/start.s`(NASM)从初始栈取 argc/argv 并把 ESP 按 SysV i386 对齐到 16 字节后调 `main`(未对齐会让 GCC 的 `-O2` 展开循环越界,曾导致 putdec 无限输出 0),`sdk/linker.ld` 产出 0x08048000 的 ET_EXEC;`sdk/build.ps1` 复用同一 `i686-elf-gcc`/`nasm`,输出 `build/sdk/<example>.elf`。示例除 `hello.c` 外还有 `mpkg.c`。
- **包管理**:宿主 `tools/mkmpk.py` 把目录打成 MPK1 v2 (56B 包头含包名与安装前缀 + 每项 64B:48B 路径/大小/权限/FNV-1a + 数据);`sdk/examples/mpkg.c` 按条目顺序读包,建目录、写文件并累加 FNV 校验,目标路径 `<root><prefix>/<path>`(默认前缀 `/opt/<name>`,系统包可用 `/`),清单写 `/pkg/<name>.list`;`list` 用 `getdents64` 枚举并去掉 `.list` 后缀,`remove` 逐行 unlink 清单路径,`info` 回显清单。`tools/test_mpkg.py` 与 `tools/test_apps.py`(真实 glibc coreutils)用两次启动验证持久化。
- **仓库索引**:`tools/mkrepo.py` 生成 `MREPO2` 文本索引(首行 `MREPO2 <count> <hmac-sha256 hex>`,每行 `name ver size fnv prefix deps archive`;版本取自文件名);`tools/repo_sign.py` 读取条目行,用 RSA-2048 + SHA-256(PKCS#1 v1.5)签名并输出 `MREPO3 <count> <sig hex>`。`mpkg` 内置 SHA-256、HMAC 与 2048 位 Montgomery 模幂验签(`RSA_PUB_N_HEX` 编译进程序,`e=65537` 走 16 次平方 + 1 次乘;`R2=2^4096 mod n` 由重复加倍现算),`MREPO2` 走 HMAC 兼容路径。版本比较 `ver_parts/ver_cmp/ver_ok` 支持 `>= > <= < =`,依赖递归安装(深度 8、`repo_visited` 去重)并在同名条目里选最高满足版本;安装前整包大小 + FNV-1a 校验,不符打印 `MPKG-CHECKSUM <name>`;归档与索引同目录解析,启动时自动尝试 `/lib/repo.idx`。`tools/test_repo.py` 验证验签、版本选择、依赖先装、无解约束、篡改包/篡改索引与重启持久化。演示私钥 `tools/repo_demo_key.json` 仅用于测试。
- **WASM MVP**:`sdk/examples/wasm.c` 在用户态解析 type/import/function/table/memory/export/elem/code/data 段并解释 MVP 指令子集,64KB 线性内存;值栈为 8 字节 union(i32/i64/f32/f64 位型共用),控制流用 `wctrl_t` 帧栈(block/loop/if 记录入口 pc 与栈高),分支通过 `scan_ctrl` 前向扫描匹配 `else`/`end`(跳过各指令立即数);`call_indirect` 经 elem 填充的函数表;i64 除法/取余用移位减法手写,`f64↔i64` 用高低 32 位拆分,避免 `-nostdlib` 缺 libgcc 的 `__divdi3/__fixdfdi`;f64 `sqrt` 用牛顿迭代避免依赖 libm。`wasi_snapshot_preview1.fd_write` 直接读线性内存里的 iovec 调 `write(2)`;`tools/mkwasm.py` 生成 loop/浮点/i64/call_indirect 测试模块,`tools/test_wasm.py` 以 `-initrd` 运行。SIMD、bulk memory、多页内存与 JIT 尚未实现。
- **设备内 tcc**:`tools/test_tcc.py` 把 Debian i386 tcc 0.9.27(bookworm 包,依赖 ≤GLIBC_2.7)与 `libtcc1.a`、自带头文件、SDK 的 `muos.h` 装进 `/opt/tcc`,`tcc -B/opt/tcc/lib/tcc -nostdlib` 在 MuOS 内编译 freestanding C;另用 `m1.c`(包含 `muos.h`)+`m2.c` 一次编译链接验证多翻译单元;运行时还需 `/lib` 的 `libm.so.6`、`libpthread.so.0`、`libdl.so.2`。`tools/test_tcc_ext.py` 把同一套工具链经 `mpkg install ... /ext2` 装到 ext2 卷,从 `/ext2/t/bin/tcc` 直接运行(内核暂存后执行),产物 `/ext2/h` 也在 ext2 上再次执行,验证外部卷上的完整“编译→运行”闭环。
- **tools/make_iso.py**:PROJECT 取脚本所在目录;objcopy 出 flat kernel.bin,bootloader 在偏移 4092 补丁内核大小;pycdlib 打 El Torito ISO。测试驱动统一在 `tools/qmp_shell.py`(QMP 按键映射 + 等待 shell/exit/fault 标记)。
- ISO 路径实测:`-cdrom` 启动 → 自检全 PASS(修复前该路径直接把魔数当指令执行)。

## 十、关键全局量

| 符号 | 位置 | 说明 |
|---|---|---|
| `_kernel_end` | linker.ld | 内核镜像结束,位图起点 |
| `bitmap / total_pages / free_pages` | mm.c | 物理分配器状态 |
| `page_directory / page_dir_phys` | mm.c | 页目录(恒等映射全部 RAM) |
| `task_list_head / current_task / task_count` | task.c | 任务 introspection |
| `kbd_buffer/head/tail` | keyboard.c | 256 字节键盘环形缓冲 |
| `pit_ticks` | pit.c | 100Hz tick(uptime = ticks/100) |
| `tss / kernel_stack_top` | tss.c | Ring3→Ring0 的 TSS 与 8KB 入口栈 |
| `user_kernel_esp_save` | user.c | user_enter 保存的内核上下文 |
| `brk_base / brk_current` | user.c | 用户堆 bump 指针 |
| `_binary_hello_elf_start/end` | 链接器 | 内嵌用户 ELF 的起止地址 |
| `px / py / btn_*` | mouse.c | PS/2 鼠标虚拟像素坐标(640×400)与按键 |
| `mouse_cx/cy` | win7.c | 软件光标所在文本单元 |
| `cursor_scan_start/end` | vga.c | BIOS 光标形状(隐藏/恢复) |
| `modules[] / module_count` | module.c | Multiboot -initrd 模块范围与名称 |
| `bitmap_storage` | mm.c | 静态物理页位图(避免覆盖 initrd) |
| `tls_base/limit/flags` | gdt.c | GDT slot 6 用户 TLS 描述符 |
| `procs[] / current_proc / next_pid` | proc.c | 8 个进程/线程槽与调度器状态 |
| `frame_switched` | proc.c | 调度器是否已改写中断帧 |
| `present / sectors / model` | ata.c | ATA 主盘探测结果 |
| `_binary_hello_pie_elf_start/end` | 链接器 | 内嵌 ET_DYN(PIE)镜像起止 |
| `_binary_ld_mu_so_start/end` | 链接器 | 内嵌动态链接器 ld-mu.so 起止 |
| `_binary_libmu_so_start/end` | 链接器 | 内嵌共享库 libmu.so 起止 |
| `_binary_dyn_elf_start/end` | 链接器 | 内嵌动态链接测试程序 dyn.elf 起止 |
| `_binary_libtls_so_start/end` | 链接器 | 内嵌 TLS 共享库 libtls.so 起止 |
| `_binary_tls_elf_start/end` | 链接器 | 内嵌 TLS 测试程序 tls.elf 起止 |
| `tls_tp / tls_mod_off[] / tls_mod_id[]` | user/ldmu.c | 静态 TLS 线程指针、各模块 TP 偏移与模块 id |
| `KERNEL_VBASE / KERNEL_BASE / KERNEL_PHYS_BASE` | mm.h | higher-half 虚拟基址、链接地址、物理装载地址 |
| `entry_phys / _kernel_end` | linker.ld | ELF 入口物理地址、内核虚拟结束地址 |
| `persist_active / persist_gen` | fs.c | MuFS 挂载状态与 generation |
| `meta_buf / dmeta_buf` | fs.c | 写穿的元数据暂存表 |
| `frame_refs[]` | mm.c | 物理帧引用计数(fork COW) |
| `parts[] / nparts / partitioned` | part.c | MBR/GPT 分区表与“不要格式化”标志 |
| `vol / dirbuf` | fat.c | FAT32 卷参数与 16KB 目录簇缓冲 |
| `vol / blkbuf` | ext2.c | ext2 卷参数与块缓冲 |
| `io_base / present / mac_addr / driver` | net.c | RTL8139 I/O 基址、探测结果、MAC 与当前驱动枚举 |
| `rx_buffer / tx_buffer` | net.c | RTL 32K 接收环与发送 DMA 缓冲(物理地址交给网卡) |
| `e_mmio / e_rx_ring / e_tx_ring` | net.c | E1000 MMIO 虚拟基址与 RX(16)/TX(8) 描述符环 |
| `e_rx_buf / e_tx_buf` | net.c | E1000 每描述符 2KB 收发缓冲(DMA 物理地址) |
| `socks[] / arp_cache[]` | net.c | 8 个 socket 槽与 4 项 ARP 缓存 |
| `shared_maps[]` | syscall.c | 最多 4 个 `MAP_SHARED` 文件映射的回写登记 |
| `info / fb / active` | fb.c | VBE 模式信息、恒等映射后的显存指针与启用状态 |
| `cells[] / pending` | vga.c | 80×25 影子文本网格与"等待帧缓冲"标志 |

### 7.13 权限、TCP 发送队列与 FAT 长名

- `fs_file_t/fs_dir_t` 增加 `uid/gid/mode`;MuFS 元数据 v2 保存这些字段(旧的 v1 盘在挂载时因版本不匹配被重新格式化)。新建文件 0644、目录 0755;`fs_perm_path/fs_perm_slot` 供 syscall 层读取,`fs_chmod_*`/`fs_chown_*` 校验后落盘。
- `proc_t.uid/gid` 默认 0(root),fork/clone 继承;`getuid/getgid/geteuid/getegid` 返回真实值,`setuid/setgid` 允许 root 任意切换、非 root 只能设成自身。`perm_ok` 按 owner/group/other 取 rwx 位;root 对读写直接放行、执行仍需任一 x 位;目录的读写检查附带 x(遍历)。`open` 对已存在文件按 O_ACCMODE 检查 r/w,`O_CREAT` 检查父目录 w+x;`access` 用 X/W/R_OK 位;`chmod/fchmod/chmodat` 与 `chown/fchown/fchownat` 只允许 root 或文件 owner(改所有者仅 root)。
- TCP 发送队列与接收重排:`net_sock_t` 内 8 项 `txq`(seq/end/flags/data),`tcp_send_seg` 入队并立即发送;`tcp_ack` 按 `ack >= end` 逐段退休并重置 RTO;`tcp_timers` 只重传队头,超时重置 cwnd/ssthresh。接收侧 4 项 `rxq` 缓存乱序段,`tcp_rx_store` 推进 `rcv_nxt`、`tcp_rx_take` 按 `rx_delivered` 投递;数据段不再因“序号不连续”直接丢弃。SYN/SYN-ACK 带 WS 选项(kind 3,shift=4),`tcp_parse_ws` 解析对端 shift,`snd_wnd = 窗口字段 << snd_shift`,发送窗口再受 `TXQ_MAX*MSS` 限制;`NET-FD` 连接的 `accept` 在无 ESTAB 子连接时进入 `PROC_WAIT_ACCEPT`,子连接握手完成时 `proc_wake_accept` 调 `net_accept_now` 取走子 socket 并把 fd 写入阻塞进程 eax;PIT 每个 tick 调 `net_tick()` 轮询网卡,因此阻塞期间仍能收到 SYN/ACK。重复 ACK 处理:`tcp_ack` 在 `ack == snd_una` 且队列非空时累计 `dupacks`,第 3 个立即重传队头并进入 `fast_recover`(`ssthresh=cwnd/2`、`cwnd=ssthresh+3*MSS`),后续重复 ACK 继续膨胀 cwnd,完整 ACK 退出恢复并回落到 `ssthresh`;RTO 超时会清空恢复状态。
- FAT32 长名写入:名字不是纯 8.3 时生成 `NAME~1.EXT` 短别名,`dir_find` 同时按 LFN 与短名匹配,`dir_free_run` 找连续 `need` 个空槽(目录满则追加簇),`dir_write_long` 按序号降序写 LFN(含 11 字节短名校验和)再写短项。

## 十一、已知局限(真实清单)

1. 用户窗口仍是**固定虚拟地址** `0x08048000`(每进程独立页目录,内核已 higher-half,但用户态无地址随机化);窗口大小构建期可配(`-SandboxMB`,默认 64MB),最多 8 个进程/线程槽;用户页按需分配并可换出到 MuFS 盘尾部(单页与 600 页压力自检已过,但无文件页缓存、无 swapon 控制与换出优先级)
2. 调度器是单核 100Hz 轮转,无优先级/时间片配额;`nanosleep` 仍独占 CPU(不参与轮转);`kill` 的进程组语义只支持 pid/0/-1;等待唤醒路径上报的子进程要等父进程下一次 wait 才真正 reaped(`last_wait_pid`)
3. 动态链接由自研 `ld-mu.so` 完成:SysV/GNU hash、`R_386_COPY`、`R_386_IRELATIVE`、静态 TLS(TPOFF/IE/LE/DTPMOD32/DTPOFF32 + 内建 `__tls_get_addr`)与 `.gnu.version`(VERSYM/VERDEF/VERNEED)已支持;真实 musl(`tools/test_realso.py`)与真实 glibc 2.36(`tools/test_glibc.py`:Debian 12 i386 `ld-linux.so.2`+`libc.so.6`+coreutils)均已端到端跑通——glibc 路径下解释器由 `elf32_map_only` 只映射、自重定位由 glibc 完成;尚未覆盖多线程 glibc、`dlopen` 与带 IFUNC 的用户库;遇到未知重定位会明确报错;`MAP_SHARED` 已在 msync/munmap/exit 写回(`PROT_NONE` 已为真实不可访问页,未映射页会先缺页);FAT32/ext2 已以 `/fat`、`/ext2` 接入 VFS(读写、文件与目录的删除/重命名/建目录,整文件回写,暂存缓冲按需从内核堆分配、8MB 上限),ext2 读已支持直接块 + 单/双/三级间接(300KB 双间接文件实测),写支持直接块 + 单/双二级间接(512KB 写实测)
4. MuFS 是整槽布局(16×64KB,无块分配位图/碎片整理),只支持 16 文件 + 16 目录,元数据表每次全量重写(≈3 扇区),元数据提交有写前日志;FAT32/ext2 已挂载到 `open/read/write/stat/getdents/unlink/rename/mkdir/rmdir`(O_CREAT/O_TRUNC;写为整文件回写,暂存缓冲按需分配、8MB 上限),文件与目录均可改名;ext2 支持创建/覆盖/删除文件与目录(位图分配、目录项插入与合并;读路径单/双/三级间接,写路径直接+单/双二级间接);FAT32 只识别第一个卷;网络为 RTL8139 或 Intel E1000(先试 RTL 再回退)+ ARP/ICMP/UDP/DHCP + TCP(8 段发送队列/RTO 退避/慢开始 + 整数 CUBIC 拥塞避免(C=0.4、beta=0.7)/4 段接收乱序队列/WS 缩放/3 次重复 ACK 快速重传/SACK 记分板/时间戳选项/零窗口 persist 探测/阻塞 accept);VBE 帧缓冲只在自研 ISO 引导路径可用,`-kernel` 仍是 VGA 文本模式;显存按 uncached 恒等映射,桌面依旧是 80×25 字符网格(8×8 字模),并非真正的图形 UI
5. 内核堆可增长但不可重入(IRQ 上下文需手工加锁),增到 16MB 后不再扩展
6. 有 32 目录槽、64 文件槽,单文件 3MB,路径/名称上限 64 字符;无盘时文件系统重启即失(有盘时 MuFS 持久化);`write` 超过 3MB 会短写并返回实际字节数;`/dev`、`/proc`、`/etc`、`/bin` 为只读虚拟层
7. 键盘仅 US QWERTY;PS/2 鼠标在文本桌面按 8×16 单元粗粒度移动,在 `pixel` 中映射到像素坐标;无滚轮/右键菜单/双击标题栏最大化
8. 桌面是 80×25 字符网格(ISO 路径经 VBE 帧缓冲渲染,`-kernel` 为 VGA 文本);`pixel` 是合成器窗口管理器(每窗口后备缓冲 + 拖动/关闭/聚焦 + 滚动条 + 按钮/输入框/列表/下拉菜单 + 8 级裁剪栈 + 3 倍字号文本窗口标题/2 倍菜单标题),但仍无工具栏与完整排版控件
9. 外设中断已统一走 I/O APIC(红边表定向 BSP LAPIC、LAPIC EOI、8259 掩蔽),AP 装载内核 IDT 并运行自己的 LAPIC 定时器,但仍不参与用户调度(无每 CPU TSS/运行队列/IPI),用户进程只在 BSP 上由 IRQ0 抢占,内核 shell 仍在启动栈上协作运行
10. 无内核栈溢出保护(16KB 栈,GUI 深调用链靠它撑着;用户态入口另有 8KB TSS 栈)
11. 无 guard page / 无 KASLR / panic 信息为寄存器 dump + EBP 链回溯(有 -g,可 addr2line)
12. NT/PE 兼容尚未开始:执行前端目前只有 ELF32(ROADMAP 阶段 5)
13. 包管理是自定义归档(MPK1,非 tar/deb):已支持仓库索引(MREPO2 HMAC / MREPO3 RSA-2048 验签)、版本约束与依赖递归安装、整包校验;缺每包独立签名、密钥轮换/吊销、复杂区间求解与多仓库优先级;卸载只删除清单文件,不回收空目录
14. epoll 是 level-triggered 子集:4 个实例 × 16 个注册项,无 EPOLLET/EPOLLONESHOT/EPOLLEXCLUSIVE,`epoll_wait` 用 PIT 10ms 轮询而非等待队列;eventfd/timerfd/signalfd 已实现(eventfd/timerfd 各 8 个实例,`dup` 出的副本共享实例但关闭任一副本即释放;eventfd/timerfd 的阻塞读仍是 PIT 自旋轮询,等待其他进程写 eventfd 会饿死对方,signalfd 已改真阻塞),inotify 与 `sendmsg/recvmsg` 未实现
