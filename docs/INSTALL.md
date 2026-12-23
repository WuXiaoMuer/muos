# 安装与启动

## 当前镜像

当前发布镜像 `muos-v1.4-i386.iso` 面向 **32 位 x86**，使用 BIOS/El Torito 启动，可用于 QEMU 和兼容的 BIOS x86 设备。镜像启动后直接运行 MuOS，不会把系统安装到硬盘。

目前没有分区、安装、升级或恢复向导。会话内容不保证在重启后保存。Secure Boot、x86_64、AArch64 和 RISC-V 启动均不在当前发布范围内。

## QEMU 启动

下载 ISO 后，在文件所在目录运行：

```powershell
qemu-system-i386 -m 256M -cdrom .\muos-v1.4-i386.iso -boot d
```

在 MuOS 命令行输入 `desktop` 打开文本桌面，输入 `pixel` 打开 framebuffer 窗口管理器。像素桌面需要 ISO 启动路径和 VBE 显示模式。

## 实机启动

将 ISO 刻录到 CD/DVD，或通过虚拟光驱挂载，然后在固件启动菜单中选择光驱。兼容性取决于设备是否支持传统 BIOS 启动以及其 VGA/VBE 实现。

该文件是光盘 ISO，不是可直接写入 U 盘的混合磁盘镜像。当前没有 USB 混合布局，也没有安装到 U 盘的流程。

## Windows 下构建

需要 Python 3、NASM 和 `i686-elf` GCC/binutils 交叉工具链。`setup-tools.ps1` 可下载 NASM 和 QEMU。交叉编译器可从 i686-elf-tools Windows 包获取并解压到仓库 `toolchain\` 目录。

```powershell
.\setup-tools.ps1
.\build.ps1 -Iso
```

构建产物为仓库根目录下的 `muos.iso`。构建过程不会运行自动化测试，除非另行调用验证脚本。

## 磁盘注意事项

ATA、分区、FAT32、ext2 和 MuFS 功能仍在实验阶段。探索这些功能时请使用一次性 QEMU 磁盘镜像，重要数据盘不要连接到测试环境。启动 ISO 本身不会改写或分区硬盘。

## UEFI

仓库提供 IA-32 UEFI 加载器源码。该路径与 ISO 的 El Torito 启动路径分开，也不支持 x86_64 UEFI。每个 Release 说明会标明是否附带对应的 EFI 文件。
