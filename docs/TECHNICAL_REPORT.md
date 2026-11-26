# MuOS 技术汇报:真实 glibc 2.36 端到端

- 日期:2026-11-26
- 版本:v1.3(本地 tag)
- 相关代码:`src/elf.c`、`src/user.c`、`src/syscall.c`、`src/mm.c`、`src/ap_boot.s`、`include/elf.h`
- 相关测试:`tools/test_glibc.py`、`build/glibc/extract.py`

---

## 1. 目标与约束

目标:在 MuOS 的 Ring3 沙箱里直接运行 **真实 Debian i386 glibc 动态可执行文件**,不使用自研 `ld-mu.so`,不修改 glibc 二进制。

约束:

- 只本地提交、不 push;每项完成走 build → 回归 → 文档 → commit → tag → release。
- 不得夸大:只有 `tools/test_glibc.py` PASS 才算完成。

---

## 2. 测试物料与装载路径

### 2.1 物料

从 Debian 12 i386 包提取(`ar` → `data.tar.xz` → `tarfile`):

| 文件 | 大小 | 关键属性 |
|---|---|---|
| `ld-linux.so.2` | 212,472 B | ET_DYN,entry 0x1B5C0,9 个 phdr,含 `PT_INTERP` 路径的目标 |
| `libc.so.6` | 2,225,200 B | ET_DYN,4 个 PT_LOAD:vaddr 0 / 0x22000(RX)/ 0x19B000 / 0x21B2F4 |
| `true` | 34,664 B | ET_EXEC,`PT_INTERP=/lib/ld-linux.so.2` |
| `echo` | 38,760 B | 同上 |

四个文件都以 Multiboot module 传入:

```
qemu-system-i386 -kernel build\kernel.elf -initrd true,echo,ld-linux.so.2,libc.so.6 ...
```

内核把模块按基名暴露为 `/lib/<name>`(见 `module_find_name` / 模块 fd),因此 `PT_INTERP` 的 `/lib/ld-linux.so.2` 与 glibc 的 `openat("/lib/libc.so.6")` 都能命中模块。

### 2.2 装载流程

```
execmod 0
  └─ user_exec_image(true)
       ├─ elf32_load_program(true)      映射主程序段,has_interp=1 → 跳过 RELATIVE
       ├─ interp_find("/lib/ld-linux.so.2") → 模块 2
       ├─ elf32_map_only(ld.so, 0x08200000, USER_END-64KB)
       │     ET_DYN bias = 0x08200000 - min_vaddr(0) → entry = 0x0821B5C0
       ├─ li.image_end = max(主程序, 解释器) = 0x08234000 → brk/mmap 区起点
       ├─ build_user_stack():auxv AT_PHDR/AT_ENTRY(主程序)、AT_BASE=0x08200000
       └─ iret 到 0x0821B5C0(glibc _start)
```

glibc `_dl_start` 负责:自重定位 → 解析 auxv → `openat`/`read`/`statx` 找 libc → `mmap2` 预留 + 分段 `MAP_FIXED` → `mprotect` → 处理 `DT_NEEDED` → 跳到 `AT_ENTRY`。

---

## 3. 定位过程(三轮故障)

### 3.1 第一轮:`[user] interpreter rejected`

现象:主程序映射成功,解释器加载返回 `-6`(即 `elf32_load_ex` 失败)。

分析:`elf32_load_ex` = `elf_map_segments` + `elf_apply_dynamic`。解析 `ld.so` 的 `PT_DYNAMIC` 得到:

```
DT_REL(0x11)=0xAEC  DT_RELSZ(0x12)=0x8   → .rel.dyn 1 条:R_386_TLS_DTPMOD32 (0x2A)
DT_JMPREL(0x17)=0xAF4 DT_PLTRELSZ=0x8    → .rel.plt 4 条:R_386_JMP_SLOT
```

`elf_apply_rel_array` 对 `R_386_TLS_DTPMOD32` 走 `default` → `ELF_ERR_RELOC(-5)`。glibc 的 `ld.so` 由自己完成自举重定位(Linux 内核也只映射段),所以内核不该替它重定位。

修复:新增 `elf32_map_only()`(仅 `elf_map_segments`),`user_load_for_exec` 的解释器分支改用它。同时把 `li->image_end` 扩展到解释器末尾。

结果:进入 Ring3,但立即 Page Fault:
`EIP=0x08223AED CR2=0xFFFFFFED`。

### 3.2 第二轮:解释器代码页被清零

打开 `-d int,guest_errors` 后 QEMU 给出权威记录:

```
v=0e e=0004 i=0 cpl=3 IP=001b:08223aed pc=08223aed SP=0023:0884307b CR2=ffffffed
```

即:错误码 4(用户态读、页不存在),但栈指针是正常的 `0x0884307B`,而 CR2 = `0xFFFFFFED`。矛盾点说明 **0x08223AED 处已经不是原来的 `pop %ebp`**,而是被改写的字节。

syscall 追踪(临时串口打印)显示故障前的调用序列:

```
45 brk(0)
33 access("/etc/ld.so.preload")
295 openat(AT_FDCWD, "/etc/ld.so.cache") → -ENOENT
295 openat(AT_FDCWD, "/lib/libc.so.6")  → fd 3
3  read(3, buf, 0x200) → 512
383 statx(3, "", AT_EMPTY_PATH) → 0       (size=2225200)
192 mmap2(0, 0x2000, RW, ANON, -1, 0)     → 0x08234000
192 mmap2(0, 0x22791C, R, PRIVATE, fd=3, 0)
     └─ 返回 -ENODEV,但返回前 usermode 内存已被清零
```

根因:匿名 mmap 的 bump 指针来自 `brk_current`,而 `brk_current` 只按**主程序**的 `image_end`(≈0x0804C000)对齐。第二次 `mmap2` 请求 0x228000 字节,`user_mmap_anon()` 把 `brk_current` 推到 0x0804E000+0x228000 = 0x08276000,并 `memset(..., 0, rounded)`,正好覆盖 `0x08200000–0x08234000` 的 glibc 解释器镜像。`pop %ebp` 的字节 `5D` 被清零成 `00 00`(即 `add [eax],al`),而此刻 `EAX=-19`,于是读 `[0xFFFFFFED]` 触发缺页 —— 与 CR2/EIP 完全吻合。

修复:

1. `user_load_for_exec` 在解释器加载后执行 `if (ii.image_end > li->image_end) li->image_end = ii.image_end;`,让堆/mmap 起点落在解释器之后。
2. `do_mmap` 的 fd 类型增加 `USER_FD_MODULE`:直接用 `modules_get()` 的物理地址作数据源。此前该分支落到 `ERR_ENODEV`(第二处真实缺陷:glibc 映射 libc 必然失败)。

复测后 glibc 正常完成映射:

```
192 mmap2(0, 0x22791C, R, PRIVATE, fd=3)     → 0x08237000(预留)
192 mmap2(0x08259000, 0x179000, RX, FIXED, fd=3, off=0x22000)
192 mmap2(0x083D2000, 0x80000,  R, FIXED, fd=3, off=0x19B000)
192 mmap2(0x08452000, 0x3000,  RW, FIXED, fd=3, off=0x21B000)
192 mmap2(0x08455000, 0x991C,  RW, FIXED|ANON)   ← .bss 零页
6  close(3)
125 mprotect(...) ×3
```

地址关系与 glibc `_dl_map_segments` 的公式一致:`reservation + (p_vaddr - min_vaddr)`,说明沙箱映射语义正确。

### 3.3 第三轮:`Invalid Opcode` @ 0x082EB964

下一处故障:EIP 落在 libc 的 RX 段内,反汇编为:

```
b4960: mov 0x4(%esp),%ecx
b4964: movd 0x8(%esp),%xmm1     ← #UD
b496b: pxor %xmm2,%xmm2
```

根因:内核从未开启 SSE。i386 上 `movd` 属 SSE 指令,若 `CR0.EM=1` 或 `CR4.OSFXSR=0`,第一条 SSE 指令就是 `#UD`。

修复:

- BSP:`mm_enable_paging()` 中清 `CR0.EM(bit2)/TS(bit3)`、置 `CR0.MP(bit1)`、置 `CR4.OSFXSR(bit9)|OSXMMEXCPT(bit10)`。
- AP:`ap_boot.s` 的 `ap_pm` 做同样设置,保证 SMP 下任一 CPU 上运行的用户程序都能用 SSE。

---

## 4. 代码改动清单

| 文件 | 改动 |
|---|---|
| `include/elf.h` | 新增 `elf32_map_only()` 声明 |
| `src/elf.c` | 新增 `elf32_map_only()`:仅 `elf_map_segments`,不应用动态重定位 |
| `src/user.c` | 解释器加载改用 `elf32_map_only`;`li->image_end` 扩展到解释器末尾;故障 dump 增补 `EAX`/`UESP` |
| `src/syscall.c` | `do_mmap` 支持 `USER_FD_MODULE`(模块文件 mmap2) |
| `src/mm.c` | `mm_enable_paging()` 开启 SSE/SSE2 |
| `src/ap_boot.s` | AP 保护模式入口同步开启 SSE |
| `tools/test_glibc.py` | 新增 glibc 端到端测试(QMP 端口 4494,校验 6 项) |
| `build/glibc/extract.py` | deb → ar → data.tar.xz → 提取 4 个文件(不入库,`build/` 为产物目录) |

---

## 5. 验证结果

`python tools\test_glibc.py`:

```
kernel self-tests: True
three modules: True
glibc loader entry: True
true exits cleanly: True
echo ran (argv/stdout): True
no fault: True
RESULT: PASS
```

关键串口证据:

```
[mods] count=4
[mods] 2 ... size=212472
[user] enter ring3 app=true entry=0x0821B5C0 size=34664
[user] exit code=0
muos> execmod 1 GLIBC-OK
GLIBC-OK
```

回归:

- `tools/test_realso.py` PASS(musl 路径未被破坏)
- `tools/test_usb.py` PASS
- `tools/verify_release.py` PASS(kernel + ISO 均 90 passed / 0 failed)
- 构建无 warning 新增,`BOOTIA32.EFI` 正常生成

---

## 6. 设计权衡与遗留

1. **解释器不做内核重定位**:符合 Linux 语义(内核只映射 PT_LOAD),也让 glibc 的 RELR/TLS 自举原样工作;代价是内核不再替解释器兜底,若某加载器不自重定位则无法运行。
2. **XMM 未保存**:开启 SSE 后没有新增 `FXSAVE/FXRSTOR` 上下文。当前测试均为单进程顺序执行,不受影响;多进程并发使用 SIMD 时存在状态污染风险,已列入下一阶段第一项。
3. **模块 mmap 是拷贝语义**:`mmap2` 对模块 fd 走 `memcpy` 而非页表直映射,`MAP_SHARED` 写回对模块无意义(模块是只读镜像),与 glibc 的只读映射用法一致。
4. **未覆盖**:多线程 glibc(`NPTL` 依赖的 `futex` 全语义)、`dlopen`、用户库 IFUNC、`ld.so.cache`(当前直接 `ENOENT` 回退到搜索 `/lib`,行为正确)。
5. **`statx` 最小字段**:glibc 只用 size 做映射长度计算,已足够;`st_blocks`/纳秒精度仍为空。

---

## 7. 复现步骤

```powershell
# 1) 取物料(需联网;build\glibc\ 下放两个 .deb)
python build\glibc\extract.py

# 2) 构建(含 UEFI)
.\build.ps1

# 3) 端到端
python tools\test_glibc.py

# 4) 回归 + 打包
python tools\test_realso.py
python tools\test_usb.py
python tools\verify_release.py
.\build.ps1 -Iso
.\release.ps1 -NoBuild -NoVerify
```

---

## 8. 结论

真实 glibc 2.36 在 MuOS 上完成了一次完整的「解释器 → 库映射 → 重定位 → 运行 → 正常退出」闭环。暴露并修复的四个问题(解释器自重定位、堆区覆盖镜像、模块 fd mmap、SSE 未开启)都属于加载器/地址空间层面的真实缺陷,不是为测试特判;其中前两项与第三项对任何真实 libc 二进制都通用,SSE 则是运行现代 libc 的必要前提。
