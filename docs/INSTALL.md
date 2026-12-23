# MuOS v1.5 安装与启动

## 选择下载文件

| 文件 | 用途 |
| --- | --- |
| `muos-v1.5-i386-vm.zip` | 预装系统的 16 MiB 虚拟硬盘，带 Windows 和 POSIX 启动脚本 |
| `muos-v1.5-i386.iso` | BIOS 光盘启动，未挂 MuFS 时文件只在内存中 |
| `muos-v1.5-i386-bundle.zip` | 源码、SDK、文档、构建工具脚本和 `muos-i386.iso` |
| `muos-v1.5-SHA256SUMS.txt` | 上述三个下载文件的 SHA-256 清单 |

从 [v1.5 发行页](https://github.com/WuXiaoMuer/muos/releases/tag/v1.5) 下载文件。解压前可用 PowerShell 计算校验值，与清单中对应的文件名逐一核对。

```powershell
Get-FileHash .\muos-v1.5-i386-vm.zip -Algorithm SHA256
Get-FileHash .\muos-v1.5-i386.iso -Algorithm SHA256
```

## 预装虚拟机

1. 安装带 x86 系统模拟器的 QEMU。启动器会查找 `qemu-system-i386` 或 `qemu-system-x86_64`。Windows 也会查找 `Program Files\qemu`。两种模拟器启动的都是 32 位 MuOS。
2. 将虚拟机包完整解压到自己的可写目录。Windows 双击 `Start-MuOS.cmd`。Linux 或 macOS 打开终端，进入解压目录后执行 `sh start-muos.sh`。
3. 首次启动时脚本从 `muos-template.img` 复制出工作盘 `muos.img`。桌面右上角显示 `MuFS` 后，F6 可编辑笔记，Ctrl+S 保存到工作盘。F2 的偏好保存在 `desktop.cfg`。
4. 退出前先保存笔记，再点击 Shell，输入 `poweroff`。关闭虚拟机后备份 `muos.img`。在新目录解压新版本，旧工作盘包含旧内核，不会自动升级。

手动启动时也可以先复制模板，再在同一目录执行下面的命令。不要把模板本身作为可写工作盘。

```sh
qemu-system-i386 -machine pc -m 256M -rtc base=localtime -boot c -drive file=muos.img,format=raw,if=ide,index=0 -nic user,model=rtl8139 -usb -device AC97
```

工作盘采用 MuOS 专用布局。第一个扇区是 BIOS 引导代码，第二个扇区保存 MuFS 超级块。MuFS 占用开头的 4 MiB 区域，内核从 LBA 8192 开始，交换区位于磁盘尾部。文件大小上限为 3 MiB，最多 64 个文件和 32 个目录。主机提示格式化时请取消。请勿让多个虚拟机同时写入同一文件。

## ISO 体验

```sh
qemu-system-i386 -m 256M -cdrom muos-v1.5-i386.iso -boot d -rtc base=localtime -nic user,model=rtl8139 -usb -device AC97
```

ISO 可挂在虚拟光驱上。要额外试用 USB 键盘，可以在带 `-usb` 的命令后添加 `-device usb-kbd`。AC’97 当前提供音调播放。默认输入使用 PS/2。若 QEMU 没有音频后端，可去掉 `-device AC97`。

独立的 ISO 默认使用内存文件系统。需要单独的空白数据盘时，在源码目录运行 `python tools/make_mufs.py muos-data.img`，再为 QEMU 添加 `-drive file=muos-data.img,format=raw,if=ide,index=0`。工具只创建新文件，已有文件会被拒绝。独立数据盘不含引导程序。

## 显示和输入

BIOS 启动时约有两秒钟可以选择模式。按 `1` 或 Enter 使用 800 × 600，`2` 选 1024 × 768，`3` 选 640 × 480，`4` 选文本控制台。固件缺少目标模式时会尝试备用模式，图形模式不可用时回到文本控制台。

- F1 查看当前屏幕、处理器、内存和存储。F2 中用上下键选择项目，左右键切换，或直接点击一行。亮度通过软件调整，分辨率需要重启选择。
- F3 查看设备，F4 查看版本，F5 打开文件，F6 打开笔记，F7 查看桌面活动。Tab 切换窗口，Esc 关闭当前窗口。点击应用栏中的 Shell 直接返回命令行。
- 笔记编辑器支持 4096 字节的可打印 ASCII 与换行。更长的文件和其他编码可在 Files 中只读预览。未保存的笔记在关闭时会提示保存或放弃。
- 在命令行输入 `desktop` 或 `gui` 打开首选桌面，`pixel` 要求图形模式，`textdesk` 始终打开文本桌面。文本桌面 F6 是计算器，F7 浏览文件，F8 调整对比度和时钟，F9 进入文本编辑器。
- 顶栏读取虚拟机 RTC。启动脚本使用主机本地时间，RTC 读取失败时显示开机时长。QEMU 窗口里的鼠标可用 Ctrl+Alt+G 释放。

## 从源码构建

在 Windows 上准备 Python 3 和 PowerShell，将 i686-elf GCC、链接器和 objcopy 装到 PATH 或仓库 `toolchain\bin` 下。`setup-tools.ps1` 用于准备 NASM、QEMU 等工具。已提交栅格字形及背景数据，常规构建无需 Pillow。

```powershell
python -m pip install pycdlib
.\setup-tools.ps1
.\build.ps1 -Iso
```

构建产物为 `muos.iso`、`build\kernel.elf` 和 `build\muos-template.img`。可用 `.\run.ps1 -NoBuild` 直接启动 ISO，或用 `.\run.ps1 -NoBuild -Disk` 创建并挂载单独的 MuFS 数据盘。`.\run.ps1 -Kernel` 直接加载 Multiboot ELF 并进入命令行。仅当需要重新绘制内置资源时，才需用 Pillow 运行 `python tools/artwork.py <DejaVu字体目录>`。

## 平台和数据安全

当前发行目标是 i386 BIOS。开发包里的 `esp/EFI/BOOT/BOOTIA32.EFI` 是实验性 IA-32 加载器。未验证物理机或 Secure Boot。x86_64、AArch64 和 RISC-V 暂无发布镜像。

ISO 不含通用硬盘安装器或 USB 混合引导布局。请勿把 ISO 或虚拟盘直接写入实体磁盘。内核不再自动格式化未知磁盘，但会写入已识别的 MuFS 卷，部分命令也能进行原始扇区和外部文件系统写入。仅连接专用虚拟盘。
