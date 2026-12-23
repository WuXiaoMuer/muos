# MuOS v1.5 · 桌面与虚拟硬盘

**首次使用建议下载 [虚拟机包](https://github.com/WuXiaoMuer/muos/releases/download/v1.5/muos-v1.5-i386-vm.zip)。** 安装 QEMU，完整解压后在 Windows 双击 `Start-MuOS.cmd`，在 Linux 或 macOS 执行 `sh start-muos.sh`。启动脚本从模板创建 `muos.img`，保存的笔记和桌面设置都在这份工作盘里。

[下载 ISO](https://github.com/WuXiaoMuer/muos/releases/download/v1.5/muos-v1.5-i386.iso) · [开发包](https://github.com/WuXiaoMuer/muos/releases/download/v1.5/muos-v1.5-i386-bundle.zip) · [SHA-256 清单](https://github.com/WuXiaoMuer/muos/releases/download/v1.5/muos-v1.5-SHA256SUMS.txt) · [安装指南](https://github.com/WuXiaoMuer/muos/blob/v1.5/docs/INSTALL.md)

![MuOS 桌面](https://raw.githubusercontent.com/WuXiaoMuer/muos/v1.5/assets/muos-desktop.png)

## 桌面

- BIOS 图形模式默认进入桌面。新增湖景壁纸、常驻时钟、日期、网络和存储状态，应用栏支持鼠标和 F1 至 F7。
- 启动时可选 800 × 600、1024 × 768、640 × 480 或文本控制台。F2 调节软件亮度、壁纸、指针、时钟格式和秒钟显示。
- F3 查看网卡、IP、IDE、PS/2、USB 和音频状态。F5 预览文件，F6 编辑笔记，Ctrl+S 保存。F7 显示桌面活动。
- 新增 `textdesk` 命令，进入 80 列文本工作区。F8 查看设备和显示选项，F9 编辑笔记。

## 系统

- 增加可独立引导的 IDE 虚拟硬盘，保留 Live ISO。仅对已识别的 MuFS 卷启用持久化和交换空间，移除未知整盘的自动格式化。
- 缩小引导期装载内容，构建时检查低内存边界。修正鼠标应答检测、USB 键盘控制键和 VBE 显示模式检查。
- 启动时跳过自检，命令行 `test` 可按需执行。SDK 新增带参数和长度检查的 provider 调用接口与离线示例。

## 使用范围与检查记录

发行目标为 i386 BIOS。开发包附实验性 IA-32 EFI 文件。x86_64、AArch64 和 RISC-V 仍在规划中。没有实体硬盘安装向导，请只使用专用虚拟盘。

已编译内核和 SDK 示例，并在 QEMU 中查看 ISO 与虚拟硬盘的启动画面。未执行本版自动化套件、重启持久化验证或实机兼容性测试。
