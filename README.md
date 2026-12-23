<p align="center"><img src="assets/muos-brand.svg" alt="MuOS · i386 BIOS · ISO + VM" width="100%"></p>

<p align="center">
  <a href="https://github.com/WuXiaoMuer/muos/releases/latest"><img alt="Release" src="https://img.shields.io/github/v/release/WuXiaoMuer/muos?label=release&amp;color=257767"></a>
  <a href="docs/ARCHITECTURE-ROADMAP.md"><img alt="Architecture i386" src="https://img.shields.io/badge/arch-i386-336586"></a>
  <a href="docs/INSTALL.md"><img alt="BIOS boot" src="https://img.shields.io/badge/boot-BIOS-e3ad60"></a>
  <a href="https://github.com/WuXiaoMuer/muos/releases"><img alt="Downloads" src="https://img.shields.io/github/downloads/WuXiaoMuer/muos/total?color=507d95"></a>
  <a href="LICENSE"><img alt="GPL v3" src="https://img.shields.io/badge/license-GPLv3-346d70"></a>
</p>

**MuOS 是用 C 和汇编开发的 32 位 x86 实验操作系统。** 从 BIOS 引导、内存管理、设备驱动到图形桌面和应用 SDK，都在这个仓库里。v1.5 可以从光盘镜像直接体验，也可以从独立虚拟硬盘启动，保存笔记和桌面偏好。

<p align="center">
  <a href="https://github.com/WuXiaoMuer/muos/releases/download/v1.5/muos-v1.5-i386-vm.zip"><b>下载虚拟机包</b></a>　·　
  <a href="https://github.com/WuXiaoMuer/muos/releases/download/v1.5/muos-v1.5-i386.iso"><b>下载 ISO</b></a>　·　
  <a href="docs/INSTALL.md">安装指南</a>　·　
  <a href="https://github.com/WuXiaoMuer/muos/releases/tag/v1.5">版本说明与校验值</a>
</p>

<p align="center"><img src="assets/muos-desktop.png" width="800" alt="MuOS v1.5 在 QEMU 中的默认桌面，显示日期、时钟、驱动状态与应用栏"></p>

| 显示设置 | 设备状态 | 文本桌面 |
| :--: | :--: | :--: |
| [![壁纸、亮度和时钟](assets/muos-display.png)](assets/muos-display.png) | [![网卡、IDE、输入和音频](assets/muos-devices.png)](assets/muos-devices.png) | [![80 列文本工作区](assets/muos-text.png)](assets/muos-text.png) |

桌面和各窗口均为 QEMU 截图。设备页使用附加了 USB 键盘和虚拟硬盘的配置。顶栏中的 `RAM` 表示文件只保存在内存中，`MuFS` 表示已挂载数据卷。

## 启动

**想保存文件，选虚拟机包。** 安装 QEMU 后，将 `muos-v1.5-i386-vm.zip` 完整解压到可写目录。Windows 双击 `Start-MuOS.cmd`，Linux 或 macOS 在解压目录运行 `sh start-muos.sh`。首次启动会创建 `muos.img`，以后继续使用它。升级前请备份这个文件。

**只想看看桌面，选 ISO。** 下载后在所在目录运行下面的命令。

```sh
qemu-system-i386 -m 256M -cdrom muos-v1.5-i386.iso -boot d -rtc base=localtime -nic user,model=rtl8139 -usb -device AC97
```

启动菜单默认使用 800 × 600。按 `2` 选择 1024 × 768，按 `3` 选择 640 × 480，按 `4` 进入文本控制台。图形模式以固件实际提供的分辨率为准。

## 桌面操作

| 快捷键 | 用途 |
| --- | --- |
| F1 / F2 | 查看[系统信息](assets/muos-system.png)，或调整壁纸、软件亮度、指针、12/24 小时制与秒钟显示 |
| F3 / F4 | 查看实际识别的设备、网络地址和系统版本 |
| F5 / F6 | 浏览文件或编辑 `notes.txt`，按 Ctrl+S 保存 |
| F7 / Tab | 查看本次桌面活动，或切换已打开的窗口 |
| Esc | 逐层关闭预览和窗口，在空桌面返回命令行 |

拖动标题栏可移动窗口，点击应用栏可最小化或恢复。命令行输入 `desktop` 回到桌面，`textdesk` 打开文本工作区，`help` 查看命令。文本桌面用 F8 查看显示与驱动，用 F9 编辑笔记。

## 系统范围

| 部分 | 已实现的路径 |
| --- | --- |
| 内核 | i386、分页、内核堆、进程调度、Ring 3 和 ELF32 加载 |
| 显示和输入 | 传统 VGA、VBE 线性帧缓冲、PS/2 键鼠、UHCI USB 启动键盘 |
| 网络与音频 | RTL8139、E1000、VirtIO 网络驱动，IPv4 协议栈和 AC’97 音调播放 |
| 存储 | RAM 文件系统、IDE PIO、MuFS v3、部分 FAT32 和 ext2 文件操作 |
| 应用 | Linux i386 系统调用子集、[应用 SDK](sdk/) 和 [provider 接口](docs/AI-PROVIDER-API.md) |

当前版本面向 QEMU 的 i386 BIOS 环境。虚拟机包提供预装系统的虚拟硬盘。实体硬盘分区、安装、升级和恢复向导尚未实现。请勿接入重要数据盘。IA-32 EFI 加载器仍处于实验阶段，x86_64、AArch64 与 RISC-V 64 的移植计划见[架构路线图](docs/ARCHITECTURE-ROADMAP.md)。

## 从源码构建

Windows 需要 PowerShell、Python 3、pycdlib、NASM 和 i686-elf GCC/binutils。[安装指南](docs/INSTALL.md)列出了工具链目录和启动参数。

```powershell
python -m pip install pycdlib
.\setup-tools.ps1
.\build.ps1 -Iso
```

构建会生成 `muos.iso`、`build/kernel.elf` 和 `build/muos-template.img`。`.\run.ps1 -Disk` 使用单独的 MuFS 数据盘启动 ISO。内核自检由命令行 `test` 显式触发。

- [内核和驱动](src/) · [接口](include/) · [用户态运行时](user/) · [开发工具](tools/)
- [代码导读](CODE_LOGIC.md) · [技术报告](docs/TECHNICAL_REPORT.md) · [发布记录](docs/PROGRESS.md)
- [GNU GPL v3](LICENSE) · [授权说明](NOTICE) · [桌面字形许可](assets/LICENSE_DEJAVU)
