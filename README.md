# galay

galay 是一个基于 C++23 协程的高性能异步网络与协议框架，提供从运行时内核到各类协议客户端/服务端的一站式异步能力。

Galay 11.0.0 使用 **mcpp** 构建。升级前请查看[版本迁移说明](docs/release_note.md#v1100)和[验收记录](docs/release-acceptance-v11.0.0.md)。正式版以远端 `v11.0.0` 标签及对应验收结果为准。

```bash
git clone --recurse-submodules https://github.com/gzj-creator/galay.git
cd galay
```

## 特性

- **C++23 协程运行时**：统一调度器、reactor（io_uring / epoll / kqueue）、task、channel、定时器。
- **全链路异步**：网络/文件 IO、TLS、协议解析、客户端连接池均基于协程，可 `co_await` 组合。
- **多协议支持**：HTTP/1.1、HTTP/2、WebSocket、TLS，以及 Redis / MySQL / PostgreSQL / MongoDB / etcd / RPC / MCP 等客户端。
- **可观测性**：内置 `tracing` 链路追踪模块（span、sampler、OTLP 导出、日志关联）。
- **结构体序列化**：通过独立 serde 依赖，普通结构体可免注册进行 JSON/TOML 编解码，也可显式声明字段契约；错误通过 `std::expected` 返回。
- **模块化构建**　通过 [mcpp.toml](mcpp.toml) 的 feature 选择组件。可使用公开头文件和 C++23 命名模块。

## 模块

| 模块 | 说明 |
| --- | --- |
| `galay-kernel` | 协程运行时内核：Runtime、调度器、reactor、task、channel、定时器 |
| `galay-utils` | 通用工具：算法、缓存、配置、加密、编码、进程、熔断/限流/负载均衡 |
| `galay-serde` | 结构体与 JSON/TOML 转换，支持嵌套结构、容器和可选字段 |
| `galay-ssl` | 基于 OpenSSL 的异步 TLS：socket、上下文、握手 |
| `galay-net` / `galay-tcp` / `galay-udp` / `galay-arp` | 独立 Ethernet II、IPv4、ICMPv4、TCP、UDP 和 ARP 协议模块，包含 TCP 状态机 |
| `galay-dpdk` | Linux 用户态网卡收发、每核轮询、UDP 单播与组播接收、TCP 端点，默认关闭 |
| `galay-http` | HTTP/1.1：server/client、路由、静态文件、chunk、range/etag、黑名单插件 |
| `galay-doc` | 可选 API 文档生成模块：从类型化路由和 serde 契约生成 OpenAPI 3.1，并提供离线 Swagger UI |
| `galay-ws` | WebSocket：server/client、ws/wss、帧编解码 |
| `galay-http2` | HTTP/2：h2c/h2、多路复用、HPACK、流控 |
| `galay-redis` | Redis 客户端：异步、连接池、集群拓扑、TLS、pipeline/pubsub |
| `galay-rpc` | RPC 框架：一元/流式调用、服务发现 |
| `galay-mysql` | MySQL 客户端：异步、协议、认证、连接池、prepared、pipeline |
| `galay-postgres` | PostgreSQL wire protocol v3 客户端：同步/异步、SCRAM/MD5、prepared、事务、连接池、pipeline |
| `galay-mongo` | MongoDB 客户端：BSON、协议、pipeline、command、CRUD |
| `galay-etcd` | etcd 客户端：kv、lease、watch、sync/async |
| `galay-mcp` | MCP（Model Context Protocol）：server/client，stdio / http 传输 |
| `galay-tracing` | 链路追踪：span、sampler、exporter、OTLP、日志关联 |

## 环境要求

Linux 使用 mcpp 和 GCC 16 或更高版本（清单默认 `gcc@16.2.0`），macOS 默认使用 `llvm@23.1.3`，测试环境使用 mcpp 2026.12.13.2。已有仓库请先运行 `git submodule update --init --recursive` 获取 [serde](thirdparty/serde)。

- Linux 默认使用 epoll 和 libaio，要求 glibc 2.35 及 Linux 5.11 以上。通过 `backend-io-uring` 选择 io_uring，需安装 pkg-config 和 liburing 开发包。macOS 使用 kqueue。
- mcpp 解析 libaio 与 OpenSSL。Boost.Asio 对照程序需要 Boost 开发头文件。Linux 网卡收发另需 [DPDK 23.11 以上](docs/cpp/modules/dpdk/00-快速开始.md)。
- 仓库包含 concurrentqueue 和 macOS 使用的 fast_float。`include/galay` 将公开头文件映射到源码目录。

## 快速开始

在仓库根目录运行。首次解析依赖时需要访问 mcpp 索引。仓库锁文件对应 Linux `full` 依赖集。裁剪配置会改变依赖解析结果，建议在独立工作区验证。

```bash
mcpp build --release --features full
mcpp run --release --features full test_full_import
mcpp test --list
mcpp test --profile release --no-run
MCPP_JOBS=1 mcpp test --profile release
# 切换后端时建议使用独立工作区
mcpp test --profile release --features full,test-scheduler,backend-io-uring --no-run
MCPP_JOBS=1 mcpp test --profile release --features full,test-scheduler,backend-io-uring
```

GCC 16.2 的模块扫描器在含中文的绝对路径上可能报告 `INCLUDE-TRANSLATE`。此时可将命令开头的 `mcpp` 换为 `scripts/common/107_mcpp.py`。它使用指向工作区的 ASCII 路径启动同一个 mcpp，源码无需复制。

| 任务 | 命令 |
| --- | --- |
| 查看并运行内核测试 | `mcpp test --list kernel/` 和 `mcpp test --profile release kernel/` |
| 运行单个测试 | `mcpp test --profile release kernel/t237_async_dns` |
| 运行示例 | `mcpp run --release --features kernel,examples example_kernel_import_task_basic` |
| 构建普通示例、压测、外部服务测试 | `mcpp build --release --features full,examples,benchmarks,integration` |
| 构建 TCP、UDP 与 Asio 对照 | `mcpp build --profile benchmark --features kernel,benchmarks,asio` |
| 运行脚本契约测试 | `scripts/common/101_verify_examples_tests_benchmarks_scripts_style.sh` |

`mcpp test` 默认启用 `full` 和测试专用调度钩子，Release 测试保留断言。显式传入 `--features` 时请同时列出 `full,test-scheduler`。依赖外部服务、特定后端或独立模块映射的程序在清单中单列，使用 `mcpp run` 指定对应 feature 和程序名。测试文件名保留编号，按路径子串筛选。详细命令见[构建与测试](docs/build.md)。

### 作为 mcpp 依赖

默认只启用 utils。以下示例使用相邻的 Galay 工作区。

```toml
[dependencies]
gzj-creator.galay = { path = "../galay", features = ["http", "ssl"] }
```

Linux 默认使用 epoll。独立应用选用 io_uring 时，请按[外部工程](docs/build.md#外部工程)配置 liburing 的头文件路径。

按需选择 `kernel`、`ssl`、`http`、`http2`、`websocket`、`doc`、`rpc`、`rpc-etcd`、`mcp`、`tracing` 和数据库等 feature。独立网络协议可选择 `net`、`tcp`、`udp`、`arp`。`full` 包含这些常用组件，`dpdk` 与 `tracing-spdlog` 需要单独开启。使用索引版本前请确认索引已提供对应源码包。

## 目录结构

```
galay/
├── src/cpp/galay-*/ # C++ 功能模块源码
├── examples/        # 各模块使用示例
├── test/            # 单元和集成测试
├── benchmark/       # 性能基准测试
├── thirdparty/      # 随 Galay 分发的第三方源码与许可证
├── docs/cpp/modules/# C++ 模块文档
├── mcpp.toml        # 包、feature 与可执行目标
├── build.mcpp       # 平台后端与系统依赖探测
├── mcpp.lock        # 依赖锁文件
└── scripts/         # 辅助脚本
```

## 文档

[Benchmark 压测报告](docs/benchmark/bench.md) 汇总 epoll、io_uring、Boost.Asio 协程与 DPDK 的对比，包含协议、文件 I/O、调度和数据库测试。每次更新压测数据时同步维护此页。

[2026-12-16 缺陷复核与回归记录](docs/regression-2026-12-16.md) 按审计编号列出修复内容、对应测试和双后端验证范围。

每个模块的完整文档位于 [`docs/cpp/modules/`](docs/cpp/modules/)，覆盖快速开始、架构设计、API 参考、使用指南、示例代码、性能测试、高级主题与常见问题。

版本与发版记录见 [CHANGELOG.md](CHANGELOG.md) 与 [docs/release_note.md](docs/release_note.md)。

`v7.0.0` 将类型化 API 统一到 HTTP、HTTPS、h2c 和 H2 原生 Builder，删除独立的
`ApiBuilder` / `ApiServer` 等旧接口；MCP JSON 与 Schema 处理移交 serde。
消费者须迁移调用并重新编译，详见 [发布说明](docs/release_note.md)。

`v6.2.0` 将 Galay 自有函数统一为 `snake_case`，不保留旧名包装。消费者须同步修改
调用并重新编译，不可混用旧 C++ 共享库；命名对照、优化取舍与验证边界见
[重构评估](docs/cpp/modules/kernel/21-重构评估.md)。
