# MuOS

MuOS 是一个以 C 和 x86 汇编编写的操作系统项目。当前正式构建目标为 **32 位 x86（i386）**，包含命令行、文本桌面、VBE 像素桌面、Ring 3 用户程序和可启动 ISO。

## 当前支持

- i386 内核、BIOS/El Torito 光盘启动和 QEMU 启动路径。
- Linux i386 系统调用子集与 ELF32 用户程序。
- VGA/VBE 显示、PS/2 键盘和鼠标，以及 framebuffer 窗口管理器。
- RAM 文件系统、MuFS、FAT32 和 ext2 的部分读写能力。
- IA-32 UEFI 加载器源码。它不代表 x86_64 UEFI 支持。

x86_64、AArch64 和 RISC-V 目前仍是规划目标。当前 ISO 只用于直接启动运行 MuOS，没有硬盘安装器，也不保证会话数据在重启后保留。项目并非通用 Linux 发行版，Linux ABI 兼容范围有限。

更多说明见[安装指南](docs/INSTALL.md)、[路线图](ROADMAP.md)和[技术报告](docs/TECHNICAL_REPORT.md)。

## 下载并启动

从 [GitHub Releases](https://github.com/WuXiaoMuer/muos/releases) 下载 `muos-v1.4-i386.iso`。该镜像使用 BIOS/El Torito 启动，可在 QEMU 或兼容的 BIOS x86 机器上启动。

```powershell
qemu-system-i386 -m 256M -cdrom .\muos-v1.4-i386.iso -boot d
```

启动后输入 `desktop` 进入文本桌面，输入 `pixel` 进入 VBE 像素窗口管理器。像素桌面需要从 ISO 启动并由固件提供 VBE 帧缓冲。

当前没有向硬盘安装、分区或升级的向导。MuOS 的 ATA、分区和文件系统功能仍属实验性，测试时请使用可丢弃的虚拟磁盘，避免接入重要数据盘。

## Windows 下构建

需要 PowerShell、Python 3、NASM 和 `i686-elf` GCC/binutils 交叉工具链。`setup-tools.ps1` 可安装 NASM 和 QEMU。交叉编译器准备方式见[安装指南](docs/INSTALL.md)。

```powershell
.\setup-tools.ps1
.\build.ps1 -Iso
```

生成的 ISO 位于仓库根目录 `muos.iso`。`.\run_iso.bat` 可启动 ISO，`.\build.ps1 -Run` 可启动 VGA 文本模式。

## 目录

- `src/` 内核、设备驱动、命令行和桌面代码。
- `include/` 内核头文件。
- `user/` 用户态运行时和示例程序。
- `sdk/` 应用 SDK，含 `include/muos_ai.h`。
- `efi/` IA-32 UEFI 加载器源码。
- `tools/` 构建与可选验证工具。
- `docs/` 安装、架构和技术说明。

## AI provider 接口

`sdk/include/muos_ai.h` 定义了应用层 provider 接口。它目前只是接口声明，MuOS 尚未包含 provider、模型运行时、网络传输或凭据服务。调用方不能假设系统已提供加密通信或安全的密钥管理。

## 发布

发布页提供带架构标识的 ISO、源码包和 SHA-256 校验文件。运行 `release.ps1 -NoVerify` 可构建并打包，同时跳过自动化验证。本次 v1.4 没有运行测试。

## 许可

MuOS 以 GPL-3.0-or-later 发布。详见 [LICENSE](LICENSE) 和 [NOTICE](NOTICE)。
