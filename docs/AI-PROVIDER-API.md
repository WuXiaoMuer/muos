# 应用层 provider 接口

应用通过 `sdk/include/muos_ai.h` 的 `muos_ai_complete` 在当前进程中调用指定的适配器。v1.5 为同步接口，适配器由应用传入。系统不自动联网，也不附带模型、账户或凭据。

## 调用约定

- 请求和适配器的 `abi_version` 均设为 `MUOS_AI_ABI_V1`。适配器填写 `struct_size`、`complete` 以及可选的 `userdata`，请求的 `flags` 设为零。
- `prompt` 必填，`context` 可为空。文本按 UTF-8 字节传递，输入合计不超过 65536 字节。调用方提供容量为 1 至 65536 字节的输出缓冲区。
- 适配器应在写入前检查容量，按实际写入字节数设置 `length`。输出没有隐含的 NUL 结束符，适配器不得更换缓冲区或更改容量。
- 成功返回 `MUOS_AI_OK`。未提供回调返回 `MUOS_AI_ENOSYS`，参数或 ABI 不兼容返回 `MUOS_AI_EINVAL`，超限返回 `MUOS_AI_EOVERFLOW`。适配器篡改输出描述符时返回 `MUOS_AI_EIO`。失败时调用方看到的输出长度为零。

## 编译示例

在仓库根目录执行 `.\sdk\build.ps1 -Example provider`，输出 `build\sdk\provider.elf`。示例 `sdk/examples/provider.c` 用本地回显函数演示请求传递和按长度读取输出，可以替换成自己的回调。

回调与应用共享地址空间，必须来自可信代码。长度检查不能隔离越界写入。内核不提供推理系统调用、跨进程注册、密钥存储或远端传输。请勿在源码、ISO 或发布包里写入密钥。
