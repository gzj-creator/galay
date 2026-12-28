---
name: galay-framework
description: Use when integrating or extending the galay C++23 coroutine networking framework. Covers the runtime and Task model, build and linking conventions, error handling, and module APIs.
---

# galay 框架使用指南

## 概述

galay 是一个基于 **C++23 协程** 的高性能异步网络与协议框架，从协程运行时内核到各类协议客户端/服务端一站式覆盖。所有 IO（网络/文件/TLS/协议）都是协程化的，可用 `co_await` 组合；错误通过 `std::expected<T, E>` **显式传播，不用异常**。

- 在含 `mcpp.toml` 和 `build.mcpp` 的 Galay 仓库根目录执行命令。
- C++ 模块位于 `src/cpp/galay-*`，命名空间为 `galay::*`。
- 完整文档：每个模块在 `docs/cpp/modules/<name>/`（`00-快速开始` / `01-架构设计` / `02-API参考` / `03-使用指南` / `04-示例代码` …）。
- 可运行示例：`examples/cpp/<module>/include/*.cc`（头文件模式）与 `examples/cpp/<module>/mcpp/*.cc`（C++23 module 模式）。

## 何时使用本 skill

- 在 galay 上写服务端 / 客户端 / 中间件，或新增协议处理逻辑。
- 需要正确的 include 路径、mcpp feature、命名空间、构建开关。
- 需要 Runtime / `Task<T>` / 调度器 / channel / 定时器等运行时原语的用法。
- 需要某个协议模块（http/http2/ws/redis/mysql/mongo/etcd/rpc/mcp/tracing/ssl）的 API 入口。

## 参考文件（按需加载，勿一次性全读）

- **[references/cpp-api.md](references/cpp-api.md)** — 13 个 C++ 模块的公开类型、方法签名与最小示例。写 C++ 时按模块查这一份。

编码前先读本页“核心心智模型 + 约定”，再打开对应参考文件的目标模块小节；需要更深内容时才进 `docs/` 与 `examples/`。

## 核心心智模型

1. **Runtime 是入口。** 创建 `Runtime`（或 `RuntimeBuilder`），把 IO 根协程用 `block_on_io` / `spawn_io` 提交，把纯计算根协程用 `block_on_cpu` / `spawn_cpu` 提交。Runtime 管理 IO 调度器、compute 调度器、阻塞线程池。
2. **业务逻辑写成 `Task<T>` 协程。** IO 操作返回 awaitable，用 `co_await` 取 `std::expected<...>`；判 `if (!result)` 处理失败，`result.error().message()` 拿原因。
3. **不抛异常。** 可恢复错误用 `std::expected<T, E>`。所有非 void 返回值必须处理（见仓库 `CLAUDE.md` 准则 5、6）。
4. **禁止把协程逻辑拆成多余的返回 `Task`/`Task<T>` 的短 helper**（会产生额外协程帧/调度点）；关键控制流留在调用点附近。**严禁编写协程 lambda**（含 `co_await`/`co_return`/`co_yield` 的 lambda 会因闭包对象提前析构引发 UAF，也会破坏 GCC C++23 模块序列化）；回调绑定上下文时只能用普通非协程 lambda 直接 `return` 命名协程并将上下文按值传入命名协程参数。
5. **客户端模块常见形态**：`XxxClientBuilder().scheduler(sched).build()` → `co_await client.connect(...)` → `co_await client.<op>(...)` → `co_await client.close()`。数据类客户端多为异步 + 连接池，部分提供 `sync/` 同步变体。
6. **服务端模块常见形态**：`XxxServerBuilder().host().port()...build()` → 注册 handler/router → `server.start(...)`。HTTP handler 签名 `Task<void>(HttpConn&, HttpRequest)`。

### 最小可运行骨架（kernel + TCP）

```cpp
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-kernel/async/async_tcp.h>
using namespace galay::kernel;
using namespace galay::async;

Task<int> fetch() {
    auto sock = AsyncTcpSocket::create();                 // std::expected<AsyncTcpSocket, IOError>
    if (!sock) co_return -1;
    sock->option().handle_non_block();
    if (auto c = co_await sock->connect(Host(IPType::IPV4, "127.0.0.1", 8080)); !c)
        co_return -1;
    co_await sock->send("ping", 4);
    char buf[256]{};
    auto n = co_await sock->recv(buf, sizeof(buf));   // std::expected<size_t, IOError>
    co_await sock->close();
    co_return n ? static_cast<int>(*n) : -1;
}

int main() {
    Runtime rt = RuntimeBuilder().io_scheduler_count(1).build();
    auto r = rt.block_on_io(fetch());                   // std::expected<int, RuntimeError>
    return r.value_or(-1) >= 0 ? 0 : 1;
}
```

## 约定速查

### include 前缀与命名空间

公开头文件使用 `<galay/cpp/galay-<module>/...>`，各模块的命名空间见下方模块地图。

### mcpp 构建和引用

使用 GCC 16 或更高版本。在外部工程的 `mcpp.toml` 中引用已初始化子模块的相邻仓库。

```toml
[dependencies]
gzj-creator.galay = { path = "../galay", features = ["http", "ssl"] }
```

在 Galay 根目录执行以下命令。

```bash
git submodule update --init --recursive
mcpp build --release --strict --features full
mcpp run --release --features full test_full_import
mcpp test --profile release --no-run
MCPP_JOBS=1 mcpp test --profile release
```

`full` 包含常用模块。添加 `examples`、`benchmarks`、`integration` 分别构建示例、压测和外部服务测试。Linux 默认 epoll，开启 `backend-io-uring` 需 liburing 开发包。macOS 使用 kqueue。外部项目的头文件配置和模块导入见仓库 `docs/build.md`。

使用 `ssl` 启用 TLS，`rpc-etcd` 启用 etcd 服务发现，`tracing-http` 启用 OTLP HTTP，`tracing-spdlog` 启用 spdlog 适配。使用 `import galay.kernel;` 导入内核，异步 socket 类型位于 `galay::async`。WebSocket 模块为 `galay.websocket`。

## 模块地图

| 模块 | 用途 | mcpp feature | C++ 命名空间 | 参考 |
| --- | --- | --- | --- | --- |
| kernel | 协程运行时：Runtime、调度器、`Task<T>`、TCP/UDP/文件 IO、channel、mutex、定时器 | `kernel` | `galay::kernel` / `galay::async` | cpp-api.md |
| utils | 工具：字符串/编码/加密、缓存、算法、限流/熔断/负载均衡、配置 | 默认 | `galay::utils` | cpp-api.md |
| ssl | 基于 OpenSSL 的异步 TLS：`SslContext` / `SslSocket` / 握手 | `ssl` | `galay::ssl` | cpp-api.md |
| http | HTTP/1.1 server/client、路由、builder、静态文件、HTTPS | `http` | `galay::http` | cpp-api.md |
| http2 | HTTP/2 h2c/h2、多路复用、HPACK、流控 | `http2` | `galay::http2` | cpp-api.md |
| ws | WebSocket server/client、ws/wss、帧编解码 | `websocket` | `galay::websocket` | cpp-api.md |
| redis | 异步 Redis/Rediss 客户端、连接池、pipeline、pub/sub | `redis` | `galay::redis` | cpp-api.md |
| mysql | 异步 MySQL 客户端、prepared、pipeline、事务、连接池 | `mysql` | `galay::mysql` | cpp-api.md |
| mongo | 异步 MongoDB 客户端、BSON/OP_MSG、command、pipeline | `mongo` | `galay::mongo` | cpp-api.md |
| etcd | 异步 etcd v3 客户端：kv、lease、watch、pipeline | `etcd` | `galay::etcd` | cpp-api.md |
| rpc | RPC 框架：unary + 流式、服务端/客户端、服务发现 | `rpc` | `galay::rpc` | cpp-api.md |
| mcp | Model Context Protocol：server/client，stdio/http 传输 | `mcp` | `galay::mcp` | cpp-api.md |
| tracing | 链路追踪：Span、Sampler、OTLP 导出、日志关联 | `tracing` | `galay::tracing` | cpp-api.md |

## 编码准则（本仓库强制，源自 `CLAUDE.md`）

1. **先思考再写**：不确定就提问；有多种解释就摆出来；有更简方案就指出。
2. **简洁优先**：用最少代码解决，不做投机性抽象/配置/错误处理。
3. **外科手术式修改**：只动必须动的，匹配现有风格，不顺手重构邻近代码。
4. **目标驱动**：把任务转成可验证目标，配合 TDD（先写失败测试）；测试放 `test/<module>`，压测/基准放 `benchmark/<module>`。
5. **异常禁用**：不新增 `throw`/`try`/`catch`；可恢复错误用 `std::expected` 传播。
6. **返回值必须处理**：所有非 void 返回值都要判断/传播；不得 void-cast 或裸调用丢弃。
7. **不过度拆 helper**：尤其不要把协程拆成返回 `Task`/`Task<T>` 的 helper；确需拆分先问用户。

写完代码后：按仓库 `code-review` 规范自检（可读性、函数 <50 行、文件 <800 行、错误处理、无硬编码密钥），并跑对应模块测试。
