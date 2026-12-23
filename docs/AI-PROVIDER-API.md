# 应用层 provider 接口

`sdk/include/muos_ai.h` 定义了一个带版本号的 C 结构，用于应用和 provider adapter 交换请求与响应。它目前只是接口约定，不会调用 MuOS 系统服务，也不包含模型、网络传输、加密、凭据管理或流式响应。

## 约定

- 应用填写 `muos_ai_request_t`，文本按 UTF-8 字节传递，并将 `abi_version` 设为 `MUOS_AI_ABI_V1`。
- provider 只能向输出缓冲区写入不超过 `capacity` 的字节，并设置实际写入的 `length`。响应不保证以 NUL 结尾。
- provider 返回 `muos_ai_status_t`。调用方需要自行检查错误码和输出长度。
- `userdata` 由 provider 管理，MuOS 不解释其内容。
- 应用和 provider 都应检查输入、输出长度。头文件中的常量不代表系统预留了对应内存。

凭据和网络策略应由将来的用户态 broker 或 provider 管理，不能写入内核、源码、ISO 或公开发布信息。provider 返回的数据应当按不可信输入处理。

## 当前限制

当前没有 provider 注册服务或系统实现。应用可以据此开发适配器，但不能假设 MuOS 已提供 `muos_ai_complete` 系统调用。进程权限、取消、配额和界面集成仍未实现。
