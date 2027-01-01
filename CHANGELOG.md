# Changelog

本项目所有显著变更均会记录在本文件中。

## 如何维护

- **版本规则**：稳定版本遵循 `major.minor.patch`，预发布版本在其后追加 `-alpha`、`-beta` 或 `-rc.N` 后缀。大改动（架构/目录重组/核心接口变更）升 `major`；新增功能升 `minor`；修复 bug、文档、配置、chore 等小修补升 `patch`。
- **更新时机**：每次提交前都必须更新本文件。未发版的变更写入 `## [Unreleased]` 节；发版时把 `Unreleased` 收束为新的版本节，并在最上方补一个空的 `## [Unreleased]`。
- **标题格式**：`## [vX.Y.Z] - YYYY-MM-DD`；预发布可使用 `## [vX.Y.Z-beta] - YYYY-MM-DD`。
- **内容粒度**：按 `Added` / `Changed` / `Removed` / `Fixed` / `Docs` / `Chore` 等小节归纳，只记录最重要的变更，不逐行抄写 diff。

## [Unreleased]

## [v11.0.0-rc.3] - 2027-01-01

候选版本（计划用于 `v11.0.0` 稳定版验收）。构建系统、客户端类型和配置接口有破坏性变更，升级时请重编全部消费者，参见[迁移说明](docs/release_note.md#v1100)和[验收记录](docs/release-acceptance-v11.0.0.md)。

### Changed

- `io_uring` 对连续的 `read_exact` 使用标量读取上下文，按剩余长度接收短帧。等待者变更时保留未消费的数据。新增跨等待者回归与 [ARM64 配对复测](docs/benchmark/bench.md#colima-arm64-跨版本复测)。
- **跨调度器与核心协议收敛**：新增共享 `CrossSchedulerCloseAwaitable`、`configured_io_timeout`、`RpcServerCore`、`EtcdSlotPool`、`ResultArena`、`SnapshotCell` 与 `scram_sha256` 等共享原语；`H2cClient` / `H2Client` 去除冗余 `RingBufferBackendStrategy` 模板参数，`Http2StreamManager::start_with_scheduler` 支持缺省空流回调；`McpHttpClient` 通过 Pimpl 解耦底层 HTTP/HTTPS 传输头文件依赖；全仓清除协程 lambda，统一改为命名协程函数。
- **性能与内存优化**：一致哈希快照读路径隔离优化，HTTP/1.1 与 HTTP/2、MySQL、PostgreSQL、MongoDB 协议缓冲增长策略改进，消除 `HttpServer::start(HttpRouter&&)` 与客户端关闭路径的多余协程帧与原子引用计数开销。

### Removed

- 清理 `galay-http`（`http_body`、旧 `.inl`）、`galay-http2`（未接线的 `flow_control` / `frame_dispacher` / `h2_core` / `out_scheduler`）、`galay-mcp`（v1 残留公共编解码与旧基类）、`galay-rpc`（旧 `rpc_discovery.h` 与 `client_awaitable`）、`galay-kernel`（旧 `balancer.hpp`）和 `galay-utils`（旧 `config/parser.hpp`）等过时文件与无效配置字段。

### Fixed

- 修复 `io_uring` 下 `SslOperationDriver::prepare_read_buffer()` / `release_read_buffer()` 在取消或超时等待读时误触发 `mark_read_corrupted()` 导致 HTTP/2 TLS 连接中断的问题，统一所有后端复用线程局部密文读暂存缓冲。
- HTTP/2 与内核向量读写回环测试改用系统分配的监听端口，修复并行测试和本机服务占用端口时的误连。Linux GCC 的 `asan` 配置静态链接 ASan 与 UBSan，消除测试程序重复加载 C++ 运行库的问题。
- 修复 Linux GCC 16 下 WebSocket 模块客户端读取 TLS 套接字模板失败、共享库缺少 libaio 符号版本节点及 io_uring 消费者请求共享链接时被强制切换到静态库的问题。外部工程脚本覆盖两种链接方式。
- MySQL、Redis 和 Rediss 将跨调度器关闭交给套接字所属调度器执行，重复提交返回 `kNotReady` 和 `EALREADY`。etcd 拒绝从当前 Watch 回调等待自身退出，并阻止关闭前完成的连接和认证请求在关闭后恢复旧套接字。
- HTTP/2 客户端按值保存延迟连接的主机名。Tracing 批处理器在每批导出前检查关闭期限，后续关闭调用无法延长已到期的排空操作。
- 修复 MongoDB 连接池等待者取消与许可归还、PostgreSQL 扩展查询批次缺少 `Sync`、RPC 请求发出后意外跨端点重试等问题。TLS 关闭时报告底层读写失败与提前 EOF。
- 修复 HTTP 会话移动后的缓冲区引用、HEAD 错误响应、WebSocket 分片累计长度、MCP SSE 事件边界和 API 字段默认值校验。补齐 `Buffer` 尾零、LRU 滑动过期、MVCC 清空时事务失效及追踪上下文恢复的回归用例。
- 修正 TCP 丢包恢复时的发送额度、跨队列 ARP 应答学习与缺少网关时的错误返回。混合建连测试在收到连接确认后关闭服务端，检查每轮收发和关闭结果。
- 完成 8 轮跨后端（kqueue / epoll / io_uring / DPDK）代码审查与缺陷闭环：修复 HTTP/2 发送通道关闭、动态表编码顺序与流池跨线程释放，SPSC 无界通道等待世代，定时器唤醒令牌，Redis 主从/集群批处理串行化，MongoDB 跨调度器异步关闭，DPDK 通道池回收，日志 `ConsoleSink` 背压，`co_yield true` 发布时点，`Task` 混合等待，etcd 服务注册轮询锁，RPC 停机排空，HTTPS/SSL 套接字销毁与部分密文输入，以及 `Trie`/滑动窗口/连接槽调度失败边界问题。
- 修复 Linux GCC 16.2.0 下 `mongo_protocol.cc`、`mysql/protoc/builder.cc`、`postgres_protocol.cc` 缺少 `<algorithm>` 导致的编译错误，以及 `galay.http` / `galay.http2` / `galay.rpc` / `galay.mcp` 在 GCC 16 C++23 命名模块构建时的跨模块 BMI cluster 读取与递归懒加载错误。
- 修复 HTTP 路由与 MCP HTTP 服务端回调中捕获式协程 lambda 的闭包生命周期隐患。

### Chore

- 恢复与包声明一致的 Apache-2.0 许可证文件。为 macOS 上的 ASan 和 TSan 构建分别选择系统链接器和动态 libc++abi。

## [v11.0.0-rc.2] - 2026-12-19

这是 v11 的第二个候选版，移除 CMake 与 Bazel 构建入口并完成 macOS `llvm@23.1.3`（kqueue）全模块适配与回归验证。升级与构建迁移说明见[发布记录](docs/release_note.md#v1100-rc2---2026-12-19)，发版验收状态与正式版剩余门禁见[验收记录](docs/release-acceptance-v11.0.0-rc.2.md)。

### Changed

- Galay 统一由 mcpp 构建。Linux 默认工具链升至 `gcc@16.2.0`（基线 GCC 16），macOS 默认工具链固定为 `llvm@23.1.3`。模块、测试、示例和压测目标见 [mcpp.toml](mcpp.toml)，后端和依赖选择见[构建与测试](docs/build.md)。
- io_uring 对 TCP 短帧按剩余长度读取、暂存短写并批量提交。UDP 连续同步收包达到轮换上限后让其他接收协程取得进展。吞吐、延迟和资源差异见[回显复测](docs/benchmark/bench.md#mcpp-回显复测)。
- `galay-utils` `ThreadPool` 队列任务包装改为无异常内联 32 B SBO 的 move-only `TaskFn`，同时兼容 `libstdc++` 与 `libc++`，识别空函数指针、空 `std::function` 与空 `std::packaged_task` 且不吞任务异常；`galay-ws` 在 macOS 直接使用 `arc4random_buf` 生成掩码随机数。

### Removed

- 移除 Galay 原有的 CMake 和 Bazel 工程、预设、安装导出及对应的脚本入口。

### Fixed

- 修复定时器与等待者发布、停机回收、通道消息归还和 epoll AIO 批次生命周期问题。修正虚拟机上硬件计数器校准时的取样偏差。
- 修复 MCP 订阅取消、连接池析构、异步日志排空和线程池放弃任务时的资源释放。调整日志及一致性哈希的快照回收顺序。
- 修正 TLS 对端身份校验、HTTP 头字段和多段响应、HTTP/2 推送与静态文件头部顺序，以及 WebSocket 升级时的接收窗口。
- 修复 etcd 长连接与租约恢复、服务发现订阅、RPC 响应保留、MySQL 认证状态和 MongoDB 握手及锁错误处理。Linux 双后端复核记录见[复核记录](docs/regression-2026-12-16.md)。
- 修复 macOS（kqueue）下 `RpcServer`、`RpcStreamServer` 与 `RpcTlsServer` 空闲监听 `stop()` 因 `shutdown()` 返回 `ENOTCONN` 无法唤醒 `accept` 的问题，改为启动期预分配绑定所属 IO 调度器的关闭协程并在停机时无分配投递恢复。
- 修复 Clang 23 C++23 命名模块与跨平台兼容问题：模块前导头对 `<immintrin.h>` 增加 x86 架构宏守卫、`WithTimeout` 在友元作用域判定 `mark_timeout()`、`RedisArrayView` 转换运算符外提、模块导出模板改用非依赖型 `make_raw_nothrow<T>` 与智能指针成员判空/裸指针比较、异步 DNS 对 IPv4 字面量配 `IPV6` 提示快速返回参数错误，以及 MongoDB 连接在缺少 `SOCK_CLOEXEC` 平台回退 `FD_CLOEXEC`。

## [v11.0.0-rc.1] - 2026-12-13

这是 v11 的首个候选版。公开 TOML 接口和部分连接池类型有破坏性变更，升级前请阅读[迁移说明](docs/release_note.md#v1100-rc1---2026-12-13)。

### Docs

- 补充 [DPDK 回显测试](docs/cpp/modules/dpdk/05-性能测试.md)，区分软件回环、虚拟链路与原生网卡，记录客户端轮询和 RX 批量对尾延迟的影响。
- 新增 [Benchmark 压测报告](docs/benchmark/bench.md)，集中维护双后端和竞品实测结果，记录各批次的测量条件、校验结果与复现方法。

### Added

- 新增 `benchmark_dpdk_echo_roundtrip` 和四项 CTest，用两个 `net_ring` 端口验证 100 路、256 B 的 TCP/UDP 回显吞吐及 RTT P10、P50、P95、P99。
- `galay-kernel`、`galay-ssl`、`galay-http`、`galay-ws`、`galay-rpc`：新增批量与借用视图收发接口，共用环形缓冲区切帧扫描和分段写入原语。
- `RpcServer` 和 `RpcStreamServer` 新增 `bound_port()`，配合 `.port(0)` 获取系统分配的监听端口。

### Changed

- Redis 与 Rediss 的连接池和拓扑客户端改为模板特化的类型别名。MySQL 与 PostgreSQL 连接池共用槽位管理逻辑。
- `galay-rpc` 的 `load_rpc_config` 改用 serde 解析 TOML，保留原有配置键和缺省值，支持点分键与内联表。构建 RPC 需启用 `GALAY_BUILD_SERDE`，调用方链接 `galay::rpc`。
- `galay-serde`：将 `thirdparty/serde` 固定到上游 `v1.0.0`（`eb869b6f`）。JSON 映射解码统一重复键策略；复用解析器时，即使新输入超限，旧文档和子节点也会失效。
- `galay-kernel`、`galay-http2`：MPSC 批量接收按已发布的消息数预留空间并分块搬运；MPMC 回收链表在锁外扫描；HTTP/2 流归还时统一清理状态，复用时不再重复构造帧通道。
- `galay-redis`、`galay-rpc`：Redis 拓扑命令在返回任务前完成编码，支持字符串视图参数；RPC 方法查找使用 `std::string_view`，底层写状态延迟绑定写入向量。

### Removed

- 移除 `galay-utils/config/toml.hpp`、`TomlParser` 以及 `ParserManager` 对 `.toml` 的默认注册。TOML 直接使用 `toml::deserialize<T>`，工厂继续支持 `.conf`、`.ini` 和 `.env`。

### Fixed

- 修复 io_uring 重入时重复处理完成事件、AIO 批次取消后残留事件、通道超时唤醒竞态和 MongoDB 异步关闭时的会话生命周期问题。
- 修复 Bazel 9 构建 utils 时遇到空头文件匹配，以及 RPC 配置消费者通过相对路径找不到 kernel 和 utils 头文件的问题。新增 `//test/cpp/rpc:config` 回归测试。
- RPC 配置拒绝重复键和未知表，修复 `retry.max_attempts` 超出 32 位上限后回绕及读取失败时误用默认配置的问题。
- 修正网络回显压测的在途请求、超时续读和停止逻辑，文件压测按实际传输与回读结果计时、校验并报告失败。
- 修复 io_uring 在非阻塞轮询时无法交付延迟完成的 accept，并改用 liburing 2.5 也提供的公开 CQE 遍历接口。
- 修复 RPC 异步处理器挂起后请求视图失效、TCP 数据段错误附加 SACK、分散载荷切片丢失数据及单块发送丢失原始所有权的问题。
- 修复 Redis 同步收发超时被清除、拓扑连接状态并发访问和连接池关闭期间遗漏等待者的问题。
- 修复 HTTP 连接追踪超出全局上限、HTTP/2 静态路由变更后查找错误和 WSS 部分发送进度下溢的问题。
- 修复 Linux epoll 构建错误，并在 io_uring 所属线程停止时注销缓冲环和已注册的环描述符。

## [v10.1.0] - 2026-12-08

### Added

- `galay-redis`：`RedisClient` 与 `RedissClient` 新增接收可复用输出缓冲 `std::vector<RedisValue>& out` 的 `command(...)` / `batch(...)` 零分配重载（返回 `std::expected<size_t, RedisError>`）；`b1_async_client_throughput` 新增 `--io-threads` 参数以支持单核压测配置。

### Changed

- `galay-kernel`：消除 `mpsc::BoundedChannel` 与 `mpsc::UnboundedChannel` 的跨核缓存行伪共享；有界分片物理槽位按 2 的幂向上对齐以消除非 2 幂分片的 64 位整数除法，支持延迟批量提交 `released` 与分片整块 `drain_to`；无界通道在 Linux 下引入进程级非对称内存屏障（消除稳态发送每条消息 2 次 `seq_cst` 原子写）及按 `Block` 切片搬运的批量 `drain_to`。
- `galay-redis`：将借用式命令与批量发送接口统一并入 `command(...)` / `batch(...)` 重载集，并优化 `inspect_encoded_commands` 编码头部扫描。
- 将 CMake、Bazel、mcpp 版本统一升级至 `10.1.0`，同步 `README.md` 消费示例。

### Removed

- `galay-redis`：移除 `command_borrowed` 与 `batch_borrowed` 后缀命名，统一使用 `command` / `batch` 重载。

## [v10.0.0] - 2026-12-07

### Changed

- **全仓去异常化与错误收敛**：将 `galay-utils`（`Huffman`、`BloomFilter`、`LoadBalancer`、`Bytes`、`ThreadPool` 等）历史抛异常构造与方法全面迁移至 `std::expected` 契约，不保留向后兼容包装；全仓 C++ 生产代码实现零 `throw` 与零新增 `try`/`catch`。
- **C++23 命名模块完善**：补齐 `galay-doc` 的 C++23 模块接口（`import galay.doc;`），同步 `mcpp.toml` 与全仓 20 个模块的 `module_prelude.hpp`；消除 `host.hpp`、`rpc_tls.h`、`galay-dpdk` 及 `serde` 交互中的 GCC 15 `-O3 -fmodules-ts` TU-local 暴露问题。
- **核心热路径性能优化**：协程帧分配器尺寸分级扩展至 `4096B`（`+54.2%`）；`IOUringReactor` 改为连接级 `SqeHandleArena` 弱引用追踪与无 `0ns` 内核定时器的 SQ 批量提交；`galay-redis` 移除 `std::regex` 并加速 RESP3 浮点解析（`2.87x`）；`galay-mysql` 新增零分配行视图解析（`1.91x`）；`galay-postgres` 优化 `DataRow` 视图解析（`+16.5%`）；`galay-rpc` Unary 回环吞吐提升 `+14.0%`、`P99` 降低 `-20.5%`；`galay-mcp/v2` 协议吞吐提升 `+34.8%`；`serde` 子模块升级至 `v1.0.0`。
- kernel epoll 后端改用 `epoll_pwait2` 以纳秒精度等待，删除 `GALAY_KERNEL_IO_POLL_TIMEOUT_MIN_MS` 的 1ms 下限；epoll 后端要求 glibc ≥ 2.35（配置期检查）与 Linux ≥ 5.11（调度器启动时以 ENOSYS 失败）。
- kernel IO scheduler 的本地时间轮默认 tick 由 1ms 改为 1µs（`GALAY_KERNEL_TIMER_WHEEL_TICK_NS`）；事件循环按下一个到期槽位等待，空闲开销不变。`RuntimeBuilder::io_timer_tick(...)` 可按纳秒或微秒设置，tick 为 0 时 `Runtime::start()` 返回 `kInvalidConfig`。
- kernel `TimerScheduler::start()` 改为接收可选配置并返回 `std::expected<void, TimerSchedulerError>`：进程内第一次启动的配置生效，不同配置返回 `kConfigConflict`，启动失败不持有使用权；`Runtime::start()` 以 `RuntimeErrorCode::kTimerSchedulerStartFailed` 返回失败，原因见 `RuntimeError::timer_error()`。
- kernel 两个时间轮管理器改用共用引擎 `detail::TimerWheelCore`：到期 tick 存在 `Timer` 上，占用位图让推进只访问到期槽位和非空级联点，开销与经过的 tick 数无关。
- kernel IO 事件循环的 poll 超时与 `TimerScheduler` 线程都等到下一个需要处理的 tick 边界，不再逐 tick 唤醒；`TimerScheduler` 去掉 1ms 下限、默认 tick 改为 1µs，提交更早的定时器时才唤醒定时器线程。1µs tick 下空等一个 30s 定时器，IO 线程的 CPU 在 macOS 由约 310ms/s 降到 0.03ms/s、Linux io_uring 由 999ms/s 降到 2.7ms/s、epoll 由 17ms/s 降到 0.03ms/s；CPU 路径 `sleep(1ms)` 晚触发 p50 在 macOS 由约 270µs 降到 16µs、Linux 由约 107µs 降到 86µs。
- 多队列 RSS 使用标准 Toeplitz 和按设备生成的对称密钥；默认启用受容量约束的每核 mbuf 缓存。
- TCP 端点绑定队列，IPv4 分发器支持纯 TCP 装配；拆分 TCP 收发和定时实现，统一报文写入返回值并区分 DPDK 错误原因。
- Ethernet、IPv4、TCP、UDP 和 ARP 迁入独立的 `net`、`tcp`、`udp`、`arp` 模块。DPDK 的 mcpp `dpdk` feature 和 CMake `GALAY_BUILD_DPDK` 直接启用网卡收发。安装后通过 `find_package(galay CONFIG REQUIRED COMPONENTS dpdk)` 加载收发目标。

### Fixed

- **内核与网络协议缺陷清零**：完善 `AsyncMutex`、`AsyncWaiter` 与 6 类通道在协程帧提前销毁时的无损消息归还及 `Runtime::stop()` 非 accept 挂起协程唤醒；修复 `galay-ssl` BIO 零拷贝与 EOF 收敛；修复 `galay-http` RFC 同名请求头折叠与 `USE_EPOLL` 静态文件校验；修复 `galay-ws` 大单帧流式读取、增量 UTF-8 校验及升级头 `heap-use-after-free`；修复 `galay-http2` `Upgrade: h2c` Stream 1 投递、`m_next_stream_id = 3` 推进、0-RTT Prior-Knowledge 及静态文件 LRU 迭代器失效；修复 `galay-mcp/v2` 慢 SSE 订阅者阻塞 `stop()` 死锁并补齐 Bearer 鉴权与 HTTPS 客户端验证；修复 `galay-rpc` `ActiveTaskGuard` 下溢与业务协程内自调用 `stop()` 死锁；修复 `galay-tracing` `BatchSpanProcessor::WorkerControl::wait_for` 纳秒转换有符号整数溢出 UB；修复 `galay-redis` URL RFC 3986 解码、集群 `refresh_slots` Singleflight 与从库 `READONLY` 路由；修复 `galay-mysql`/`galay-postgres` 跨调度器连接池重连归属与 `CLIENT_DEPRECATE_EOF` 握手；修复 `galay-etcd` PUT `Content-Length` 1 字节偏差与 401 自动刷新；修复 `galay-tcp` `pipe >= cwnd` SACK 快速重传阻塞与 `galay-dpdk` `net_ring` 多段散聚能力识别。
- TCP 整窗超时后按窗口连续补发，独立配置最小 RTO；短暂 TX 背压、报文池耗尽和 ARP 待发队列满时有界重试。
- TIME_WAIT 不再占用活跃连接额度；被动半开握手到期释放监听名额。

### Removed

- 彻底移除 `galay-mcp/v1` 目录、构建目标及模块导出，全仓统一收敛至 `galay-mcp/v2`。
- 删除未落地的协程接入方案、形态和验收文档；删除 65536 槽 UDP handler 表、冗余 RSS 配置项及 endpoint 连接调用中的端口/队列参数。
- 删除 `dpdk-io` feature 和 `GALAY_DPDK_ENABLE_IO` 开关。独立协议按模块启用。

### Added

- 新增 `galay-kernel` 非阻塞异步 DNS 基础设施（`async_resolve_host` / `resolve_host_sync`），在 `await_ready()` 零分配直通 IPv4/IPv6 字面量、`localhost` 及 256 槽无锁 TTL 缓存，仅缓存未命中时卸载至 `BlockingExecutor`，并全面接入全部异步与同步客户端。
- kernel `TimerScheduler` 新增忙轮询模式（`TimerSchedulerConfig`，经 `RuntimeBuilder::timer_scheduler(...)` 传入）。绑核方式 `cpu_policy` 分为 `kBind`（指定核）、`kAuto`（自动选择，默认只选 isolcpus 中未被认领的核）、`kUnbound`（不绑核，macOS 可用）。可选 CPU 计数器时钟（x86 要求 invariant TSC）。Linux 虚拟机上回调型定时器 p99 约 2µs、忙等消费者 p99 约 3µs。
- kernel `TimerSchedulerConfig::timer_slack_ns` 可调定时器线程的 timer slack（仅 Linux，默认保持内核 50µs）。
- 新增默认关闭的 Linux `galay-dpdk` 模块，提供不依赖网卡和 DPDK 库的零拷贝 Ethernet II、IPv4、UDP、TCP 报文解析、构造及校验和处理。
- 接入 DPDK EAL、端口与对称 RSS、mempool/mbuf 所有权和每核模板轮询；新增 `net_ring` 测试、UDP echo 示例、收发微基准及 C++23 模块接口。
- 新增每队列 ARP 表与跨队列学习广播、ICMP echo、IPv4 单播过滤和 UDP 端口分发，支持不复制载荷的原地 UDP 应答。
- 新增独立于 DPDK 的 IPv4 TCP 核心与每队列轮询端点，支持 NewReno、重传与乱序重组、窗口探测、半关闭、RX mbuf 引用和 RSS 源端口选择；增加虚拟链路故障注入及 Linux TAP 互通、长稳验证。
- mcpp 支持 `import galay.dpdk;`、模块导入测试和 UDP ring 示例。默认及 `full` 构建仍需显式选择 DPDK。
- 新增单队列 `run_app` 入口、IPv4 UDP 单播和组播接收器及 UDP 往返延迟对照基准。
- 公开 `PollThread::bind()`，支持调用方自管 DPDK 轮询线程的 CPU 亲和性和 lcore 注册，由绑定线程负责恢复亲和性并清理自身注册；不接入 Galay 协程或 fd 后端。

### Docs

- 将 CMake、Bazel、mcpp 版本统一升级至 `10.0.0`，同步 `README.md` 消费示例与 `serde` `v1.0.0` 依赖版本。
- 在头文件记录 DPDK 接口的所有权、调用前提和错误返回，精简 TCP 实现中重复的注释。
- 明确 DPDK 独立网络 I/O 的边界和未采用协程接入的原因，保留 Linux 原生 TCP 经 TAP/veth 的长流、并发与弱网验收记录。

## [v9.0.0] - 2026-11-18

### Removed

- 移除 Galay 的 C ABI 封装、C 协程运行时及配套示例、测试、基准和文档；删除 `GALAY_BUILD_C_API` 开关，不再安装 `include/galay/c` 或导出 `galay::c-*` 目标。

### Changed

- 根 CMake 项目仅声明 `CXX`，`consumer-minimal` 预设只构建 utils 和 kernel；配置与安装测试验证核心构建不启用 C、安装包不含 C ABI，并从 Linux 执行矩阵中移除 C 专用规则。
- serde 子模块及 Bazel 依赖更新至 `v0.6.0`；普通和嵌套结构体可免注册读写 JSON、TOML，显式协议契约不变。快速开始与双格式示例展示子结构体及结构体数组。

### Chore

- 将 CMake、Bazel 和 mcpp 版本统一为 `9.0.0`，同步 README 消费示例与 RDTSC 文档的适用版本。

## [v8.0.0] - 2026-11-17

### Added

- 新增两个默认禁用的内核已知缺陷复现测试：跨调度器预绑定子任务在错误线程执行，以及 `ParallelScheduler` 空闲时跨线程恢复等待 1 ms 超时；同步明确 SPSC 无界通道的 Inline 直恢复仅用于无 scheduler 的手工驱动任务，不进入 `m_queued` 队列协议。

### Changed

- 将 MySQL 与 Postgres 连接池 acquire/lease awaitable 中重复的创建、排队、唤醒和租约状态机收敛到 `galay-utils/common/connection_pool_awaitable.hpp`，协议差异通过 MySQL/Postgres traits 注入；删除两个 `pool_awaitable.inl`，保留现有错误文本、建连失败回收、排队等待和返回值语义，并同步模块 prelude 与安装布局。
- 将 MPMC、MPSC、SPSC 六个通道实现中重复的平台 CPU pause、指数退避和 waiter 状态定义收敛到 `concurrency/detail/channel_cpu_pause.h`、`channel_backoff.h` 与 `channel_waiter_state.h`；统一使用九态 `ChannelWaiterState` 超集和分级 `ChannelBackoff`，保留 Apple AArch64 有界/MPMC 无界通道的 ISB 以及 MPSC/SPSC 无界通道的 YIELD 平台行为，删除旧内部枚举、退避类、重复 intrinsics include 和不再需要的 `<thread>` 依赖。行为保持不变。
- 将 `awaitable.h` 中重复的 `ReadvIOContext` / `WritevIOContext` 实现收敛为 `detail::VectorIOContext<Event>`，保留两个公开源码名称，并统一借用计数校验、参数错误结果和 io_uring `msghdr` 初始化；`awaitable.inl` 的 21 处完成结果尾部收敛到公共 helper，继续区分需重试的 `kNotReady` 与最终结果。
- 将 epoll、kqueue、io_uring 调度器的构造/析构、平台 poll 超时转换、readiness flush 和配置容量入口收敛到公共 `detail::IOSchedulerAdapter` 模板，删除三个只承载相同生命周期的后端 `.cc`；保留 kqueue 与 epoll/io_uring 的 accept 接口差异，以及 io_uring 不执行 readiness flush 的语义。同步为 `uring_reactor.h` 补齐 `std::unordered_map` 的直接头文件依赖。
- 合并 IO 调度器四个任务投递入口的 owner/跨线程分派骨架，保留恢复任务的专用无分配队列和延迟任务的 FIFO 语义；将 epoll、kqueue、io_uring 三份停止排空循环收敛为一个 helper，io_uring 继续以空 `flush_backend()` 跳过 readiness 提交。
- 将单线程与多线程时间轮重复的五层容量、层选择、槽位、级联边界和绝对到期 tick 计算合并到 `detail::TimerWheelGeometry`；两套管理器继续各自维护定时器队列、计数和 tick 协议，单线程级联的向下取整与多线程的向上取整语义保持不变。新增几何边界测试并同步模块 prelude 与安装布局。
- 合并 `task.h` 中 `void` 与有返回值类型的重复骨架：`Task<T>` 统一承载 `Task<void>` 的等待、移动和生命周期语义；`JoinHandle<void>` 复用通用结果句柄；`TaskPromise` 的帧分配、返回对象、初始/最终挂起、异常处理和状态清理移入 CRTP 基类，两个 promise 特化只保留 `return_value` / `return_void`。协程执行与等待语义保持不变，`Task<void>::then()` 的最终移除见本节 Removed。
- 将 `task.h` 拆分为 `task_ref.h` 与 `ready_entry.h`：`TaskState`、`TaskRef` 和调度器绑定辅助进入轻量任务状态头，`TaskResumeQueue`、`ReadyEntry` 及其恢复入口只由调度器和对应测试显式依赖；`task.h` 不再暴露 ready queue 内部类型，`Waker` 只依赖 `TaskRef`。同步更新安装布局与头文件边界检查。行为保持不变；本次保留该拆分的依据是结构边界与耦合降低，单次干净构建及针对性语法测量均未证明稳定编译加速。
- 将内部 `scheduler_thread_id` 查询移入 `task.cc` 的匿名命名空间，移除 `task.h` 中对应的声明和 `<thread>` 依赖；至此 `task.h` 不再包含 `<mutex>`、`<condition_variable>` 或 `<thread>`，线程相关实现仍保留在需要它的源文件中。
- 将 `TaskCompletionState<T>` 与 `void` 特化的 `spawn_blocking` 完成通知从互斥量加条件变量改为原子完成状态与 `wait`/`notify_all`；生产者以 release 发布结果或错误，并发 `take()` 通过原子交换保证只有一个消费者取得结果，并移除 `task.h` 对 `<mutex>` 和 `<condition_variable>` 的依赖。
- 为 193 个常规内核测试和 10 个测试调度器适配用例各提供一份共享标准库 PCH，覆盖常用容器、并发、协程和输入输出头；只有一个源文件的测试复用同一份预编译产物，带额外警告参数的 `t122_taskresult_storage` 继续保持独立编译。
- 将 `galay::utils::kCacheLineSize` 从 `galay-utils/common/defn.hpp` 下沉到只依赖架构宏和 `<cstddef>` 的 `cache_line.hpp`，并让定义 `TaskState` 的 `task_ref.h` 直接包含该轻量头文件；AArch64 的 128 B 与其他架构的 64 B ABI 值保持不变，`defn.hpp` 继续向既有调用方暴露同一常量。
- 将 OpenAPI 文档生成模块从 `galay-api` 统一重命名为 `galay-doc`，同步源码目录、CMake/Bazel target、CMake 构建选项、mcpp feature、公开 include 前缀及示例、测试和消费文档；文档模式模板参数统一为 `EnableDocs`，不保留旧名兼容入口。
- 将 `TaskState` 的 `m_then`、`m_next` 从 `std::optional<TaskRef>` 改为 `TaskRef`，去掉两个 8 B 的可选包装并复用任务引用的空状态；`sizeof(TaskState)` 仍为 128 B，`co_await Task` 行为保持不变。

### Removed

- 删除公开的 `Task<void>::then()` 两个重载及其专用 `m_then` continuation 状态、`attach_task_continuation`、runtime/scheduler 传播和完成分派路径；根任务串行组合统一改为在父协程中依次 `co_await`，删除仅锁定旧接口的 `t54_then` / `t62_then`，并同步 API、协程和运行时文档。`TaskState` 在本机仍为 128 字节、64 字节对齐，不据删除字段声称尺寸或性能改善。
- 删除 IO 调度器间任务窃取路径及 `ChaseLevTaskRing`，本地就绪队列改为 owner 线程独占、无原子操作的 `LocalReadyStack`；同步删除窃取域配置、窃取统计、跨线程窃取测试与 `shared-*` 基准样本。
- 删除公开的 `Runtime::stats()` 与 `RuntimeStats`，运行时不再暴露 IO 窃取计数；删除仅供窃取路径使用的 `m_resume_owner_only` 状态和 C 协程 `ReadyEntryHooks::resume_owner_only` 钩子。
- 删除 `WakeCoordinator` 的 3 个诊断计数器、5 个零调用访问器及每次唤醒的原子累加；删除 `SchedulerCoreStage`、`run_loop_iteration` 和仅测试使用的 `process_pending_tasks` 包装，测试辅助改为直接驱动 `run_ready_pass`。
- 删除 `TaskRef` 版本的任务结果初始化/写入重载、`AsyncWaiterAwaitable<void>` 与 `AsyncMutexAwaitable` 的 `await_suspend(Waker)` 重载、SPSC 有界通道未读取的 `wakeIssued`、`IOContextBase::type()` 动态事件方向虚钩子，以及 `WaitRegistration` 的代数计数。
- 删除 `GALAY_IOURING_WAIT_TIMEOUT_NS` 兼容别名、六个 `HighPerformance*` / `LowLatency*` 调度器别名，以及零引用的 `Infallible` 和 `TimerFlag::kTimeout`。

### Fixed

- 修复任务链的稳定每节点回退：promise 析构直接清空非拥有 `TaskRef` view；结果消费标志、错误和存储形态恢复为独立字段，成功结果发布不再执行原子位域读改写，消费资格恢复为单次原子交换。`TaskState` 保持 128 字节，任务 API 与单次消费语义不变。

### Docs

- 记录 `TaskState` 热/冷字段重排的 A/A + A/B 实验：4 个场景中 3 个收益区间跨过 1，按预定门槛回退代码，保留原字段布局并写明测量边界。
- 为类型化 API 错误、操作元数据、Schema、参数绑定、请求上下文和原生路由注册补充中文 Doxygen 契约注释，并将文档模块实现注释统一为中文。

### Chore

- CMake、Bazel、mcpp 包版本统一提升为 `8.0.0`，README 消费示例与 RDTSC 文档适用版本同步更新；`mcpp.lock` 补充 full feature 的 OpenSSL 依赖解析记录。

### Validation

- 本次发版在 Linux x86_64 / LLVM 22.1.8 / mcpp 2026.10.11.1 上分别完成 epoll 与 io_uring 的 `full` Release 全模块构建，各 217 个编译单元，34 个可执行目标全部生成。epoll 下 21 个 mcpp 回归目标中 19 个通过、2 个 io_uring 专属用例跳过、0 失败；io_uring 下 21 个目标全部返回成功，其中 2 个 epoll 专属用例在程序内跳过、0 失败。
- 版本元数据更新后完成严格 mcpp configure，CMake、Bazel、mcpp 版本一致为 `8.0.0`，62 个本地 Markdown 链接全部可解析，`git diff --check` 通过。
- 修复后的 B43 在固定 CPU 2 上完成 40 对复测：深度 4 比 `43917218` 快约 4.3%，深度 16 快约 2.1%；相对 `af2c33c0` 的 20 对中心值为 1.005 / 1.003，两个区间均跨过 1。`try_take_task_result` 由 `0xc6` 降至 `0xa5` 字节，六项任务回归及 TSan `t208_task_result_state` 通过。
- 阶段 4e 使用固定 CPU 2、20 对 A/A、独立 40 对 A/A 和 40 对 A/B 验证 `TaskState` 热/冷字段重排；B43 的 0/4/16 层子链与 B35 任务 churn 覆盖约 1–2% 级变化，3 个场景的 95% 区间跨过 1，候选代码已回退；候选和回退后的 `t208` 均通过，`git diff --check` 通过。
- 阶段 4b 的 Release 全目标构建通过 928/928 步；206 项已注册内核 CTest 中 201 项执行通过、3 项按环境跳过、2 项已知缺陷用例禁用、0 失败；任务 API、`co_await` 串行恢复和生命周期相关的 10 项 TSan 测试通过，8 项配置门禁、6 项脚本门禁、`TaskState` 尺寸与旧接口引用检查及 `git diff --check` 通过。TSan 构建仅有 vendored `concurrentqueue` 的 `atomic_thread_fence` 工具限制告警。
- 阶段 4d 的 Release 全目标构建通过 886/886 步；208 项已注册内核 CTest 中 206 项执行通过、3 项按环境跳过、2 项已知缺陷用例禁用、0 失败；新增结果状态、结果存储、任务生命周期和完成等待 4 项 TSan 定向测试通过，8 项配置门禁、6 项脚本门禁、旧字段引用检查及 `git diff --check` 通过。TSan 构建仅有 vendored `concurrentqueue` 的 `atomic_thread_fence` 工具限制告警。
- 阶段 7 第 9 项的模块化 Release 构建通过；MySQL/Postgres 36 项 CTest 中 20 项通过、16 项因未配置数据库而是跳过、0 失败；安装 include 布局、内核内部相对 include、模块 prelude 和样式 4 项门禁通过；最终增量构建、`git diff --check` 及 MySQL/Postgres 中旧 `pool_awaitable.inl` 引用检查通过。
- 阶段 7 第 8 项的最终清理后 Release 增量构建通过；235 个已注册内核 CTest 中 230 项通过、3 项按环境跳过、2 项已知缺陷用例禁用、0 失败；通道与拓扑相关 17/17 项 TSan 测试、8 项配置门禁、6 项脚本门禁和 `git diff --check` 通过。TSan 构建仅有 vendored `concurrentqueue` 的 `atomic_thread_fence` 工具限制告警。
- 阶段 7 第 7 项的 Release 全量构建通过 588/588 步；235 个已注册内核 CTest 中 230 项通过、3 项按环境跳过、2 项已知缺陷用例禁用、0 失败；8 项配置门禁、6 项脚本门禁、io_uring 后端干净编译及最终增量复编译和 `git diff --check` 通过。最终源码上的 readv/writev、sequence 与 socket 路径 8 项 TSan 用例通过，仅有 vendored `concurrentqueue` 的 `atomic_thread_fence` 工具限制告警。
- 阶段 7 第 5 项的 Release 全量构建通过 645/645 步；235 项内核 CTest 无失败，其中 3 项按环境跳过、2 项已知缺陷用例禁用；8 项配置门禁、6 项脚本门禁、io_uring 后端干净编译和 `git diff --check` 通过。适配层相关 7 项调度器测试在 TSan 下全部通过，仅有 vendored `concurrentqueue` 的 `atomic_thread_fence` 工具限制告警。
- 阶段 7 第 6 项的 Release 全量增量构建通过；235 项内核 CTest 无失败，其中 3 项按环境跳过、2 项已知缺陷用例禁用；调度器投递与停止路径 7 项定向用例、8 项配置门禁、6 项脚本门禁及 `git diff --check` 通过。TSan 使用 `setarch x86_64 -R` 运行 `epollacc`、`followpass`、`wokenown`、`scheduler_static_dispatch`、`runtime_pending_accept_lsan` 5/5 通过，仅有 vendored `concurrentqueue` 的 `atomic_thread_fence` 工具限制告警。
- 阶段 7 第 4 项的 Release 全量增量构建通过；235 项内核 CTest 中 233 项执行通过、3 项按环境跳过、2 项已知缺陷用例禁用、0 失败。8 项配置门禁、6 项脚本门禁、模块 prelude 检查、安装 include 布局和 `git diff --check` 通过；TSan 下 `wheel`、`timer_deadline_after_idle` 与新增的 `timer_wheel_geometry` 3/3 通过，仅有 vendored `concurrentqueue` 的 `atomic_thread_fence` 工具限制告警。
- 阶段 7 第 1 项最终调整后的 Release 增量构建完成 892 步。234 项内核 CTest 首轮有 1 项定时边界用例在并行负载下提前 1 ms 触发，其余 228 项通过、3 项按环境跳过、2 项已知缺陷用例禁用；该用例随后连续 20 次复跑全部通过。6 项脚本门禁、8 项配置门禁、`t52` 的 `then()` 类型边界和 `git diff --check` 通过。最终调整后重新构建的 ASan/UBSan/LSan 与 TSan 各六项定向回归（`joinhandle`、`then_runtime`、`then_surface`、`await_task`、`taskapi`、`coroutine_frame_allocator`）全部通过；TSan 使用 `setarch x86_64 -R`，仅有 vendored `concurrentqueue` 的 `atomic_thread_fence` 工具限制告警。
- 阶段 8 第 5 项（同时完成阶段 7 第 2 项）的同配置干净 Release 构建完成 1613 步，墙钟 481.61 秒、用户态 CPU 时间 1494.16 秒、Ninja 任务累计 1928.526 秒；与上一条 423.00 秒单次基线对比时不声称编译加速。仅包含 `task.h` 的预处理文本从 60346 行降至 60048 行，`-fsyntax-only` 中位数从 1.190523 秒变为 1.194501 秒，基本持平。234 项内核 CTest 中 229 项通过、3 项按环境跳过、2 项已知缺陷用例禁用、0 失败；6 项脚本门禁、3 项配置门禁和 `git diff --check` 通过。
- 阶段 8 第 2 项的同配置干净 Release 构建完成 1613 步；墙钟从 455.50 秒记录为 423.00 秒，用户态 CPU 时间从 1417.37 秒记录为 1329.64 秒，Ninja 任务累计从 1822.437 秒记录为 1691.804 秒。以上是单次前后记录，不作为稳定性能结论。
- 阶段 8 第 2 项的 234 项内核 CTest 中 229 项通过、3 项按环境跳过、2 项已知缺陷用例禁用、0 失败；6 项脚本门禁、t5 优化测量脚本 15/15 和 `git diff --check` 通过。
- 阶段 7 第 3 项的 Release 全量增量构建通过；新增 `t206` 连续运行 20 次通过，覆盖多等待者、并发单次消费、值发布顺序、错误唤醒和 `void` 路径；234 项内核 CTest 中 229 项通过、3 项按环境跳过、2 项已知缺陷用例禁用、0 失败，6 项脚本门禁通过。
- 阶段 7 第 3 项的 ASan/UBSan/LSan 与 TSan 各运行 `blocking_completion`、`spawnblk` 2/2 通过；TSan 使用 `setarch x86_64 -R`，新增完成态测试在该模式下重复 20 次均通过。
- 阶段 8 第 3 项的同配置干净 Release 构建完成 1609 步；墙钟从 497.07 秒记录为 448.97 秒，用户态 CPU 时间从 1473.01 秒记录为 1343.30 秒，Ninja 任务累计从 1986.000 秒记录为 1794.384 秒，204 个内核测试对象合计从 1059.077 秒记录为 914.560 秒；两份共享 PCH 合计约 156 MB。以上是单次前后记录，不作为稳定性能结论。
- 阶段 8 第 3 项的增量重配置通过；233 项内核 CTest 中 228 项执行通过、3 项按环境跳过、2 项已知缺陷用例禁用、0 失败；6 项脚本门禁、t5 优化测量脚本 15/15 和 `git diff --check` 通过。
- 阶段 8 第 1 项的同配置干净 Release 构建完成 1601 步；Ninja 任务累计为 1986.000 秒、用户态 CPU 时间为 1473.01 秒、墙钟为 497.07 秒，迁移前对应为 2131.307 秒、1509.33 秒和 531.68 秒；这些是单次构建记录，不作为稳定性能结论。
- 阶段 8 第 1 项的增量重建通过；233 项内核 CTest 中 228 项执行通过、3 项按环境跳过、2 项已知缺陷用例禁用、0 失败；6 项脚本门禁、t5 优化测量脚本 15/15 和 `git diff --check` 通过。
- GCC 14 的 CMake 构建、9 项 API 单元测试、安装后独立 consumer、配置矩阵、启动和 HTTP/HTTPS/h2c/H2 传输验收通过；`mcpp build --features doc --configure-only --offline` 与 `git diff --check` 通过。未运行 Bazel 构建。
- 标准内核 Release 构建通过；231 项内核 CTest 中 228 项通过、3 项按环境跳过、0 失败。
- ASan/UBSan/LSan 与 TSan 各运行 7 项定向测试，均 7/7 通过；TSan 使用 `setarch -R` 规避容器地址空间映射限制，仅有 vendored `concurrentqueue` 的 `atomic_thread_fence` 工具限制告警。
- 阶段 4a 的 9 项协程与生命周期定向测试在 ASan/UBSan/LSan 和 TSan 下均 9/9 通过；TSan 继续使用 `setarch -R`，仅有 vendored `concurrentqueue` 的 `atomic_thread_fence` 工具限制告警。
- 阶段 5 的两个已知缺陷复现用例各连续运行 20 次均稳定失败，SPSC Inline 行为确认用例通过；两项已知缺陷用例当前默认禁用，解除禁用前必须先修复生产行为。
- 阶段 5 的 Release 全量构建通过；233 项内核 CTest 中 228 项执行通过、3 项按环境跳过、2 项已知缺陷用例禁用、0 失败。
- 6 项脚本门禁全部通过；`python3 test/scripts/t5_optimization_measurement.py` 15 项通过；`b42 --sample owner-64`、`b28` smoke 通过；`TaskState` 尺寸仍为 128 字节；`git diff --check` 通过。

## [v7.1.1] - 2026-11-09

### Changed

- 精简现有 `Task` 热路径：为不超过 64 字节的协程帧增加独立回收桶，子任务 awaiter 借用其已持有的引用，并跳过空结果存储的无效清零和独占最后引用的原子减计数；新增子任务链 benchmark 与生命周期、帧回收边界测试。

### Fixed

- 修复跨线程 Waker 请求与协程完成清空 handle 并发读写产生的数据竞争；以完成状态和 owner 执行入口检查取代外部线程读取非原子 handle。

### Docs

- 新增 Task 局部减重报告，记录性能测量限制、main 基线问题、io_uring 正确性与 sanitizer 验证结果；本次继续使用现有 `Task`，未增加 TinyTask 或新 Scheduler。

### Chore

- CMake、Bazel、mcpp 包版本统一提升为 `7.1.1`，README 消费示例与 RDTSC 文档的适用版本同步更新。

## [v7.1.0] - 2026-10-26

### Added

- 新增 mcpp `kernel` feature，独立承载 `galay-kernel` 实现与 `galay.kernel` 模块接口；需要内核模块的消费者可显式启用该 feature，HTTP、SSL、Redis、数据库、RPC 和 tracing feature 会自动传递启用。

### Changed

- mcpp 默认 `[build].sources` 收窄为 `galay-utils`；默认构建、`import galay.utils` 消费不再编译 kernel 源码，也不再解析 Linux libaio。现有直接 `import galay.kernel;` 的 mcpp 消费者须增加 `features = ["kernel"]` 或启用相应上层 feature。
- 将 libaio 挂到 `[target.linux.feature-deps.kernel]`，并为全部 kernel-only 测试与 benchmark 增加 `required_features = ["kernel"]`；同步 libaio 锁记录 hash。
- CMake、Bazel、mcpp 包版本统一提升为 `7.1.0`，README 的包名、版本及 kernel feature 消费示例同步更新。

### Docs

- utils 快速开始、架构设计和常见问题补充 mcpp 默认 utils-only 边界、kernel feature 启用方式及上层 feature 的传递关系。
- README 明确默认只启用 utils，RDTSC 文档的适用版本同步至 `7.1.0`。

### Validation

- `mcpp run test_utils_import --offline` 通过；默认生成的 `build.ninja` 中 kernel 源文件和 libaio 引用均为 0。
- 独立 path 消费者仅导入 `galay.utils` 时构建运行成功；启用 `features = ["kernel"]` 后同时导入 `galay.utils` 与 `galay.kernel` 构建运行成功。
- `mcpp run test_kernel_taskresult_storage --features kernel --offline` 通过；默认与 kernel 配置均通过 `mcpp build --configure-only --strict --offline`。
- CMake 7.1.0 的 utils-only 配置和构建通过；`git diff --check` 通过。未重跑完整 CTest、Bazel、macOS 或其他 mcpp feature 组合。

## [v7.0.2] - 2026-10-13

### Added

- 新增 `galay::utils::Rdtsc` 硬件计数器，支持 GCC/Clang 的 x86-64 TSC 与 AArch64 Generic Timer。初始化显式返回 `std::expected`，检查硬件、Linux 线程权限和频率；提供原始读取、有序起止读取及带溢出检查的 Q32 纳秒换算，不隐式回退到标准时钟。
- 新增时间源成本 benchmark，为 RPC 同步路由 benchmark 增加显式 `--clock steady|rdtsc`；RDTSC 测量要求核验单 CPU affinity，初始化、tick 回退和换算失败明确终止，保留标准时钟对照和九轮交替样本。

### Changed

- 删除 utils 的 `core/` 目录，字符串和类型名工具归入 `common/`，随机数归入 `algorithm/`，原有时间工具归入 `system/`；同步总头、模块导出、安装布局测试与消费者文档，不保留旧路径转发头，原工具 API 和时间语义保持原实现。
- 将 RDTSC 初始化实现接入 utils 库及 Bazel 源码清单，补充硬件计数器、总头和原生模块消费验证。
- 按用户指定的修订版本发布，CMake、Bazel 和 mcpp 版本统一为 `7.0.2`，同步 README 包消费示例与 RDTSC 文档的适用版本；utils 旧头文件路径的删除仍需要消费者修改 include。

### Docs

- 同步 utils 架构、API、示例、性能与 RPC 计时说明，新增 RDTSC 权限、排序、精度和错误契约，以及固定 CPU 的原始 benchmark 证据。
- 完成生产时间源审查：现有候选受跨线程传递、调度/等待、业务共享时间或公开 chrono 时间点契约限制，生产路径保留标准时钟；本次提交提供计时工具与微基准验证，没有完成生产路径的 RDTSC 接入。
- 明确 Galay 不属于名称以 `gts-` 开头的 GTS 系列仓库，不适用 `gts-docs-rag` 文档门禁或 `gts-mcpp-dependencies` 依赖路径规范；删除此前误用门禁新增的 `docs/maintenance.md` 及 README 导航，根目录工程准则同步明确作用范围。

### Chore

- 接入指向同级 `gts-ai/.codex` 的共享 skill 软链接；共享入口不扩大 GTS 专属规则的适用范围，不改变当前依赖声明、生产行为或公开 API。本地 `mcpp.lock` 内容哈希变化保留未提交。

### Validation

- Linux / GCC 14.2 / epoll / Release 的 `build/rdtsc-eval` 全量构建通过；完整 CTest 注册 292 项，289 通过、3 项因 io_uring 条件跳过、0 失败，`utils.rdtsc` 单独执行通过。首次 RPC 并发测试曾遇到端口占用，单独重跑和第二次完整运行通过。
- GCC Debug 的 28 个 utils CTest、安装头文件布局与包消费、LLVM 22.1.8 的 `mcpp run test_utils_import --locked --offline` 已通过；模块 prelude、受影响文档链接/示例及 `git diff --check` 已验证。CPU 0/1 的九轮微基准及 RPC 九对交替样本已归档，仅证明测量成本变化；AArch64、macOS、其他 CPU 与 Bazel 构建未实测。
- `v7.0.2` 发版重新配置并构建 `build/rdtsc-eval`（Linux / GCC Release / epoll / utils、kernel、RPC），292 项 CTest 中 289 通过、3 项 io_uring 条件跳过、0 失败；核对 CMake、Bazel、mcpp 与生成包版本一致，文档元数据和 68 个本地链接有效。共享 mcpp skill 结构校验通过；本次未重跑 mcpp 原生模块构建或性能采样。

## [v7.0.1] - 2026-10-11

### Fixed

- mcpp 清单显式声明 `namespace = "gzj-creator"`，Galay 的源码引用和生成包描述统一识别为 `gzj-creator.galay`；serde 同步固定为 `gzj-creator.serde`。

### Changed

- CMake、Bazel、mcpp 版本统一为 `7.0.1`，serde 子模块和 Bazel 依赖同步至 `0.5.1`，保留该依赖已有的 macOS fast_float 修复。

### Docs

- README 补充通过包名和版本跨仓库复用依赖的原生命令，明确全局存储、离线锁定构建和索引发布条件；不要求消费者运行自定义打包脚本。

### Validation

- CMake 重新配置生成 `7.0.1` 包版本，配置测试 4/4 通过；Linux / LLVM 22.1.8 的 mcpp 原生模块 import smoke 构建和运行通过，依赖图识别 `gzj-creator.galay@7.0.1` 和 `gzj-creator.serde@0.5.1`。serde Linux 无异常构建及包含安装消费者的 7 项 CTest 通过，两个仓库 `git diff --check` 通过。未重跑 Galay 全量测试、macOS 或 Bazel，未更新公共 mcpp 索引。

## [v7.0.0] - 2026-10-11

### Added

- 类型化 API 和 OpenAPI/Swagger 扩展到 HTTPS（HTTP/1 over TLS）、h2c prior knowledge 和 HTTP/2 over TLS，保留 HTTP/1 明文能力。四种传输复用同一份 DTO、路由登记、参数绑定、校验、JSON 编解码和错误契约。
- HTTP、HTTPS、h2c、H2 原生 Builder 统一提供 `add_api`、`add_handler` 和 `add_request_handler`，共用 `ServerRoutes<EnableSwagger>`，默认关闭文档；相同注册函数可用于四种传输和两个文档模式。
- 为原生 `HttpRouter` 增加返回自持响应的 request handler；HTTP/2 原生请求适配处理真实 stream 的完整请求及 HEADERS/DATA 响应，保留 `ApiContext` 借用语义和原生路由器，不引入第二套反射系统。

### Changed

- CMake、Bazel 和 mcpp 版本元数据统一为 `7.0.0`。原生 Builder 取代独立 API 公开接口及 MCP 编解码入口变更属于不兼容变更，按主版本发布；消费者须迁移调用并重新编译。
- 跟进 serde `v0.5.0` 发布，更新子模块至该版本提交，并将 Bazel 的 serde 依赖声明同步为 `0.5.0`。
- C++ MCP 的通用 JSON 解析、动态值、序列化与 JSON Schema 构建全部移交 serde；MCP 仅保留协议类型、反射字段映射及语义校验。v1/v2 客户端、HTTP/stdio 服务端直接使用 serde，协议编解码入口统一为 `encode` / `decode`，Schema 使用 `<serde/json/schema.hpp>` 的 `json::SchemaBuilder`，同步更新 serde 子模块引用。
- HTTP chunk 编码改用 `std::to_chars` 写入栈缓冲，按十六进制前缀、两组 CRLF 与 payload 完整预留输出空间，避免追加末尾 CRLF 时再次分配并复制 payload；服务端 header 指针查找直接使用小写 key 的 `std::string_view`，仅对含大写的 key 构造规范化副本。
- Swagger UI 5.17.14 的 JS、CSS、favicon 和许可证等九项资源直接固化到 `galay-api/ui_assets.cc`，CMake、Bazel 和 mcpp 直接编译源码；构建、安装及默认运行均不再依赖外部资源目录或预生成步骤，保留完整显式自定义资源目录入口。
- kernel 任务完成通知以单个 32 位原子状态统一未完成、已注册阻塞等待者和已完成三种状态，替代 `m_done` 与惰性 `TaskWaiter` 的跨原子握手；完成方使用 release exchange，仅有等待者时通知，等待方使用 acquire CAS / `atomic::wait`，移除完成路径的 mutex/CV 及等待器分配，保持结果可见性和不丢唤醒语义。同步迁移完成状态查询及源码契约，`TaskState` 在本机仍为 128 字节、64 字节对齐。
- 四种传输统一提供 OpenAPI 3.1.0、内嵌 Swagger UI 5.17.14 及离线静态资源。`EnableSwagger=false` 保留 typed binding、运行期校验、serde 编解码和业务错误，但不保存文档专用状态、不生成或挂载文档，也不提供 `docs` / `export_openapi`；开启模式支持离线导出及显式资源目录，缺资源明确失败，不升级资源或回退 CDN。
- 原生 Builder 的 `build()` 返回 `ApiResult<std::unique_ptr<NativeServer>>`，预检路由、文档和资源后才构造服务；失败可修正重试，成功冻结注册。managed `start()` 显式报告重复启动、socket/bind/listen、Runtime 和 TLS/ALPN 错误，不破坏已通过低层接口运行的服务；配置导出统一使用 `build_config()`。
- typed/request 路由停止时先关闭 listener、在连接 IO owner 上中断收发并异步排空 handler，最后停止 Runtime；排空期间保留定时器，不抢占任意业务协程。连接 handler、协议升级及自定义 fallback 保留原有生命周期责任。
- 轻量契约移入 HTTP server 目录，绑定、serde codec、OpenAPI 和资源实现保留在可选 API 模块；API 不再传递依赖 HTTP2，使用者显式链接 `galay::http2`。同步 CMake、Bazel、mcpp 的 feature 定义、模块 prelude、安装消费及 HTTP/HTTP2/WS 示例、测试和 benchmark 调用点，纯 HTTP 不引入 API、serde 或 Swagger。

### Removed

- 删除 MCP 自有 `json_parser`、`mcp_json`、`JsonDocument`、writer 包装及 Schema 构建实现，不保留兼容入口；通用文档生命周期与分配回归、解析吞吐 benchmark 移至 serde 目录。
- 删除 `assets/swagger-ui` 目录、构建期资源生成脚本及对应生成器测试，不再安装额外的 `share/galay/swagger-ui` 目录。
- 删除公开的 `ApiBuilder`、`ApiServer` / `ApiServerConfig`、`PreparedApi`、文档 policy 和独立 API HTTP/2 adapter；构建产物收为内部 `PreparedRoutes`，不保留旧名别名、兼容包装或 fallback。

### Fixed

- 修复 timer wheel 在空闲 tick 后提交任务时提前触发的问题，按实际 deadline 放入时间轮；新增空闲后提交、短于 tick 的延迟和跨层级 deadline 回归。
- 修复 macOS/kqueue 全量构建与 Runtime 关闭路径，补齐 aarch64 C 协程汇编、pending accept 清理、浮点解析及 benchmark 线程放置验证；`fast_float` 源码依赖和安装仅在 macOS 启用。
- 锁定 MCP 迁移后的协议边界：空结果数组仍显式编码，缓存字段仅出现在相应结果中，业务字段不能覆盖保留的 `_meta`；拒绝非法 null 错误、参数及 header 注解，保留 null result 的存在语义、v2 Tool Schema 校验及直接 serde 序列化的完整 JSON-RPC envelope。serde 解码的动态值独立持有存储，避免后续解析或源文档释放使结果失效。
- 修复 HTTP/1 HEAD 响应按 `Content-Length` / chunked 等待实际响应体的问题；响应解析接收请求方法，TCP/SSL 会话及预序列化请求在完整响应头后返回空 body，保留长度与传输元数据，不消费后续响应，`clone()` / `reset()` 同步维护完成状态。
- 修复 HTTP 代理转发 HEAD 请求时按响应长度等待不存在的响应体，改为在收到完整上游响应头后继续转发，避免代理协程挂起。
- HTTP methods 测试等待全部请求结束并检查连接、响应状态、HEAD 空 body 和清理结果；新增自带 HTTP/1.1 服务的验收，核对成功、HTTP 500、响应前断连及服务不可达的退出码与完成计数，避免仅打印失败却返回成功。新增 HEAD 分段头、TCP/SSL、后续 GET 响应与 clone/reset 回归。
- 修复 C bounded-channel benchmark 在空队列读取后观察生产完成、遗漏最后发布消息的排空竞态，新增确定性回归；样本消息数与同组 benchmark 对齐为两百万，保留超时、计数与校验和检查并补充失败诊断。RPC managed-client 回环测试改用系统分配的空闲端口，避免 PID 推算端口导致 `EADDRINUSE`。
- 修复 io_uring `SEND_ZC` 在 notification CQE 释放借用 buffer 前恢复协程的问题；等待结果与 notification 后交付原始发送结果，覆盖 CQE 顺序、过期 generation、部分发送及无 notification 的终态，避免 TLS 复用 buffer 导致密文损坏。定时 sequence `RECV` 改为可读事件驱动，仅由有效 owner 执行非阻塞接收，避免超时后的旧请求消耗数据或访问已释放 buffer。
- 修复多个 Runtime 共用全局 TimerScheduler 时，一个 Runtime 停止会关闭其他使用者定时器的问题；启停在控制线程串行计数，最后一个使用者释放时才停止线程，消除 HTTP/2 停机期间定时器失效造成的 IO 饥饿。
- 修复七个 etcd awaitable 的 `await_ready` / `await_suspend` 递归调用，显式派发至对应基类；RPC channel 关闭先 shutdown 中断收发，保留 IOController 至后台 reader/writer 排空后再 close，避免挂起读取恢复时 use-after-free，并保留主动关闭的 UNAVAILABLE 错误契约。
- HTTP/2 客户端启动时发送配置的连接接收窗口 WINDOW_UPDATE；静态文件 benchmark 按文件大小配置连接与 stream 窗口并校验全部响应字节，保留默认窗口不足时的既有 fallback。TCP 公平性 benchmark 保留超时前的部分读取并收完整回复后再发送；UDP benchmark 校验 payload、客户端身份、长度与计数守恒，单独报告压力丢包；所有权 benchmark 改为检查惰性 timer 的配置状态。
- 新增 SEND_ZC 完成、sequence 接收超时、共享定时器生命周期、客户端连接窗口、etcd awaitable 派发及 RPC close 生命周期六项回归，扩展可变发送 buffer 复用检查；API transport 验收等待客户端 close 事件，大 PUT 测试客户端重试 EINTR，保留超时与响应断言。
- HTTP/2 静态文件缓存移除 deprecated shared_ptr 原子自由函数，改用标量原子状态一次性发布不可变普通 shared_ptr，release/acquire 后只读，读者不自旋或阻塞；不使用原子共享指针或诊断屏蔽消除 warning。
- 修复 HPACK 动态表扩容后的索引顺序、trailing HEADERS 重复派发 handler，以及新建/pool stream 未应用已协商初始流控窗口导致 Swagger 大资源发送停滞的问题。
- 修复停止活跃连接时挂起协程及 TLS/stream 资源泄漏、默认 HTTP/1 fallback keepalive 排空超时，以及 stream pool 与 enable_shared_from_this 控制块的所有权循环。
- 修复 `TaskResumeQueue` 移动 borrowed 引用后的空状态访问，以及 `Bytes` 隐藏终止字节分配的长度溢出；新增对应崩溃及边界回归，保留既有分配失败契约。
- 修复 API=OFF 配置检查因 fixture 绝对路径包含 galay-api 字样产生的误报，改为检查实际 Ninja target rules。
- 原生 Builder 统一检查普通/typed/文档路由冲突、重复 operationId、参数改名及不可比较路径重叠；多方法注册失败不留下部分路由，保留 native exact 路径的 slash 区别与 wildcard/parameter/exact precedence，HTTP/2 请求路由不可与 native stream/active handler 或 static mounts 混用。
- 修复启停压力发现的 kernel 任务完成丢唤醒：waiter 发布、完成标记、完成方读取 waiter 和等待方睡前检查采用统一的 `seq_cst` 顺序，避免任务已完成但同步 `wait()` / `join()` 永久阻塞；新增有界压力回归，不新增锁、异常或 TaskState 字段。

### Docs

- 更新 MCP 架构、API 参考与 agent C++ API 指引，明确 serde 的 JSON/Schema 所有权及协议边界错误转换；同步迁移示例和 benchmark 调用点。
- 补全 C/C++ 生产代码、测试、示例与 benchmark 的已有函数文档注释，为具名参数添加 `@param`，为返回值添加 `@return`；展开需要补充契约的行尾注释，并为 Base64 编码声明补齐既有参数名称，不改变执行逻辑。
- 按实现纠正链式 setter 返回引用、SSL/Redis/RPC 状态机布尔值、owner scheduler 约束、send_zc 路径选择、协程分配失败及 SPSC 入队枚举的返回说明；修正输出引用/输出流、Redis 哈希字段和 Unicode 码点的参数说明。
- 补充 HTTP 会话 `head(...)` 入口及响应头完成、空响应体、元数据保留和预序列化 HEAD 请求语义。
- 更新 API 构建、安装和资源使用文档，新增内置 Swagger UI 来源、许可证及升级说明；保留历史验收记录并补充删除资源目录后的验证结果。
- 更新协程文档并新增任务完成通知协议说明，记录单原子修改序与 release/acquire 的正确性依据、多等待者及生命周期边界、验证证据和本地性能测量限制。
- 更新 API 快速开始、参考、使用指南、示例、能力表及 Swagger 资源说明，统一为原生 Builder 入口；记录文档开关、依赖边界、h2c 浏览器限制、TLS 测试证书、停止与重试语义，以及实际失败复现和最终验收证据。没有实现 `.api` parser/generator。

### Validation

- 2026-10-11 发版检查：macOS/arm64 现有 Debug 构建目录重新配置通过，生成的 CMake 包版本为 `7.0.0`，与 Bazel、mcpp 一致；timer deadline 目标增量构建及 timer deadline、模块 prelude、样式审计三项 CTest 全部通过，`git diff --check` 通过。本轮仅修改版本元数据和发布文档，未重跑全目标构建或全量测试。
- 2026-10-10 MCP/serde 迁移以单任务构建、串行测试完成：C++ MCP 21/21、serde unit 13/13、serde 安装消费者 1/1、C MCP 5/5，上游 serde 无异常模式 6/6、Clang C++ modules 7/7 均通过。相关 HTTP/stdio 示例及 benchmark 构建通过，解析与 v2 协议 benchmark 各运行 100 次测量迭代作为 smoke；MCP 源码无旧 parser/DOM/writer 包装或直接 simdjson 使用，两个仓库 `git diff --check` 通过。未重跑全仓测试，etcd 关闭时未运行 shared-backend 集成测试；不据 smoke 宣称性能改善。
- 2026-10-10 函数注释检查识别全仓 5614 个已有函数文档注释，具名参数标签与返回标签无缺失、无过时参数名；275 个源码变更文件的 token 对比确认仅 Base64 声明增加参数名，无执行逻辑变更或新增 C/C++ 解析错误。独立 agent 复核已确认的语义修正，未逐条人工审查所有函数实现；两项 C 源码边界检查、样式审计共 3/3 CTest 与 `git diff --check` 通过，未为此次注释变更执行全量构建或完整 CTest。
- 2026-10-10 HTTP 热路径优化补齐落盘回归：chunk 的 12 个长度、文本与二进制 payload、两个重载及结束块共 96 个输出检查通过；64 KiB chunk 两个重载均只分配一次，服务端长小写 common/map header 命中与缺失均零分配，大小写及客户端查找语义通过。Linux / GCC14 / C++23 / io_uring / Release / `-Werror` 相关构建及 HTTP/HTTP2/MCP 的 98 项 unit CTest 全部通过；临时还原 `reserve(... + 2)` 或旧 header 规范化副本时，新分配回归均按预期失败，样式审计与 `git diff --check` 通过。
- 2026-10-09 Linux / GCC14 / epoll / Release / C/C++ `-Werror` 全目标构建通过；修复后完整 CTest 655 项：614 通过、36 跳过、5 禁用、0 失败。HEAD、methods 验收与 RPC 端口回归各连续 10 次通过；此前 207 个 benchmark 全量执行记录保留，修复后全部 12 个 HTTP benchmark 目标复跑通过。响应体校验的 HTTP/HTTPS 30 秒负载分别完成 258,099 / 155,938 次请求，静态文件 10 秒完成 67,857 次，均计数守恒且零错误；本轮未跑 sanitizer、原生 C++ modules 或后端性能对比。
- Swagger UI 资源调整通过 docs、embedded、transports、configure_matrix、install_consumer 五项回归，无 `assets` 的独立源码目录可构建运行，搬迁安装消费者六项通过；HTTP、HTTPS、h2c、h2 七项上游资源 SHA256 一致。Chromium 141 桌面及手机的 HTTP、HTTPS、h2 页面和 GET/POST 调试通过，无外部请求、控制台错误或 UI 文件访问；h2c 仅计客户端验收。mcpp API 离线配置检查通过，未执行 Bazel 构建。
- 2026-10-09 Linux / GCC14 / C++23 / Release / `-Werror` 的 io_uring 配置全目标构建通过，包含启用的库、C API、测试、示例与 benchmark；最终 CTest 654 项：616 通过、33 项外部集成门控跳过、5 项禁用、0 失败。原生 C++ modules 模式未启用；未做后端或性能对比。
- SEND_ZC、共享定时器、超时 sequence 接收三项新增底层回归通过 ASan/UBSan/泄漏检查；HTTP/2 TLS 多路复用、分段写入及主动 reset 压测三轮通过，35 秒轮次 echo 137,846/137,846、typed API 139,611/139,611，零错误。静态文件 64 KiB × 1,000 请求三轮及 1 MiB × 128 请求均零错误、零 fallback；TCP 三轮计数一致且零丢失，UDP 保留实际丢包报告。
- 私有双节点 etcd 夹具验证 4,000 次 KV 操作与 2,000 次并发 RPC 调用均零错误；外部数据库门控测试结果单独记录，不计入默认 CTest 通过数。207 个 benchmark 目标的执行覆盖无遗漏、最新记录无失败，统计合并此前全量执行与修复后的相关重跑，未在最终修改后重新执行全部 benchmark；API transport 与大 PUT 夹具修复各连续 10 次通过。
- 本次完成通知优化在 Linux x86_64 / GCC14 / C++23 / epoll / Release / `-Werror` 下通过 kernel 19/19、Redis topology 1/1；ASan/UBSan/LSan 5/5，TSan 在以 `setarch x86_64 -R` 避免启动地址映射冲突后 4/4，无 suppressions。扩展 T198 覆盖完成先于等待、无效与重复等待、堆结果、八个共享等待者、结果可见性及引用释放，保留双 IO scheduler 共十万任务压力；14 个模块 prelude 检查及 LLVM22/libc++ kernel 模块与 import 消费者编译通过，未完成模块链接运行或其他平台/后端运行验证。本地探针中已注册等待者的完成耗时约下降 75%，无等待者约下降 3%，完整任务生命周期基本不变，不据此宣称应用吞吐改善。
- GCC14 / C++23 头文件接口 / Linux epoll / Release 共享库全模块、C ABI、测试、示例及可生成 benchmark 构建通过，C/C++ 使用 `-Werror`。四传输初版曾完成 clean 构建3928/3928步及最终增量302/302步；2026-10-08 原生 Builder 与 kernel 修复后的全目标增量构建809/809步通过，不声称本轮 clean 重建。
- 四传输初版完整串行 CTest 645项：604通过、36原有跳过、5原有禁用、0失败，sanitizer覆盖30项。原生 Builder 和 kernel 修复后扩大回归至346项：338通过、3原有跳过、5原有禁用、0失败；ASan/UBSan/LSan 21/21。修复后的 SSL/HTTP2 四组合各14/14 API测试通过，迁移安装消费者6/6通过，并实际验证 API/serde 均关闭的 plain HTTP 消费者及已删除头不再安装。
- kernel 完成压力回归修复前真实超时，修复后 Release 连续100次通过，共一千万任务；ASan/UBSan/LSan 连续10次通过，共一百万任务；SSL=OFF、HTTP2=ON 的启动回归连续1000次通过。保留 GDB 完成态与等待线程栈证据，不以重跑掩盖丢唤醒。
- 四传输真实 loopback 覆盖成功、绑定/JSON失败、业务错误、404、文档和资源；H2/h2c各验证24并发stream、reset、流控阻塞和连接关闭，TLS验证CA/hostname及ALPN。最终源码及安装版 OpenAPI 验证器各通过11个operation、128个实际请求响应观察（每传输32，含无文档模式）和45个schema边界。
- 源码及迁移安装消费者的 Chromium141桌面/移动端离线UI与HTTP/HTTPS/H2实际GET200/POST201 Try it out通过，H2由CDP确认真实协议；无外部请求或UI文件访问。h2c仅按真实prior knowledge客户端验收，不将浏览器HTTP/1 fallback算作支持。
- Clang22.1.8 / mcpp 的 `full`、`api` Release构建通过，kernel修复重新编译，full import和task result storage实际运行通过；API示例离线导出与两操作文档验证通过，14个模块prelude一致性检查通过。两次构建包含缓存命中，`mcpp.lock`及serde submodule保持不变。
- 未验证Bazel、macOS/kqueue、当前改动的io_uring后端运行、生产CA或全仓sanitizer，也未对任务完成热路径做修复前后吞吐对比；本机无Boost头文件的对照benchmark未生成。跳过/禁用项及任意业务handler的非抢占边界仍明确保留。

## [v6.2.0] - 2026-10-07

### Changed

- Galay 自有函数统一迁移为 `snake_case`，覆盖公开/私有成员、静态/模板方法、自由函数、内部 helper 与命名回调；同步 C/C++ 桥接、C++23 模块消费、测试、示例、benchmark 和当前使用文档。包括 `get_next_io_scheduler`、`block_on_io`、`io_scheduler_count`、`add_handler`、`is_running`、`handle_non_block` 和 `base64_encode`。
- 删除旧函数拼写，不保留别名、包装或 fallback；类型名称、C API 模块前缀、标准/外部契约、协议字段和稳定日志/错误字符串不变。`Deadline::deadline_time` 与 `BlackListConfig::set_client_key_mode` / `set_exclude_ips` 避免与既有类型别名或字段重名。
- 复核两份旧重构文档：IO 配置模板和公共调度逻辑已实现，Timer 已支持 tick 配置与启动前替换；保留 `std::expected`，不增加第二套错误传播协议、Timer 模板层或未被生产使用的并行配置入口。撤销没有真实负载成对测量支持的 5-15% / 3-8% 性能预期。
- `ApiErrorCode` 的全部 16 个枚举项统一改为 `k` 前缀加 `PascalCase`，例如 `kBusinessError`、`kBadRequest`；同步 API 实现、示例、测试和安装消费者，不保留旧名别名。枚举值、HTTP 状态以及 JSON/日志中的 snake_case 错误码字符串保持不变。
- CMake、Bazel 和 mcpp 版本元数据统一为 `6.2.0`。按用户指定的小/中版本范围选择中版本；这不是源码兼容或 C++ ABI 兼容承诺，消费者必须更新调用并重新编译。

### Fixed

- 命名迁移同步源码边界测试的函数签名与调用标记，不削弱正向/负向断言；API 安装消费者测试改用符合既有 `tNN_<scenario>.cc` 规则的文件名，修复全量回归发现的既有 style audit 阻断。
- 修复 API policy 回归的既有 procfs 资源基线竞态：只在下一场景启动前等待前一 Runtime 的线程退出，再捕获单线程基线；启动/安装后的 fd 与线程数仍立即严格比较，不以重试掩盖资源副作用。迁移前 sanitizer 程序可复现，修复后开启泄漏检查连续 30 次通过。

### Docs

- 新增 `docs/cpp/modules/kernel/21-重构评估.md`，记录优化完成状态、取舍依据、命名对照及验证边界；修正调度器配置注释中的无依据性能保证。根目录两份原已忽略的中间文档仅在本地更新，历史 release 和原始 benchmark 证据不改写。
- 在 `AGENTS.md` 明确 C++ 错误码枚举项的 `k` 前缀命名规则，保留类型 `PascalCase`、函数 `snake_case` 和 C API 模块前缀加 `UPPER_SNAKE_CASE` 的约定；更新 API 快速开始、参考、使用指南和示例中的错误码名称。

### Validation

- 新增 `t197_api_naming.cc`，覆盖新名可用、旧名不存在、Base64 与实际 Runtime 执行；确认标量 IO expected 平凡析构且 `IOError(kDisconnectError, 0)` 仍是失败，补充 blacklist 配置 setter 链式调用回归。
- 自上次 tag 以来的错误码提交已验证全部 16 个稳定名称与 JSON 编码、默认 Bad Request 和未知枚举值诊断；该提交的 API 12/12（含配置和安装消费）及提交前九项单测通过。
- GCC 14 / C++23 / Linux epoll / Release 共享库全量构建通过，启用所有模块、可选 API、C ABI、示例、benchmark 与 RPC etcd 接入；最终串行 CTest 共 642 项：601 通过、36 跳过、5 禁用、0 失败。前一轮并行测试曾出现 RPC PID 派生端口的 `EADDRINUSE`，该用例连续 20 次通过后再完整串行验证，保留端口碰撞风险记录。
- io_uring 定向回归 6/6、ASan/UBSan/泄漏检查 16/16、移动安装前缀的 API 消费者 3/3 通过；mcpp / LLVM 22.1.8 `full` Release 原生模块构建通过，21 个程序中 19 通过、2 个后端条件跳过；14 个模块 prelude 校验通过。
- Bazel、原生 macOS/BSD kqueue、Windows、可选 API 原生模块和所有后端/链接方式组合未实跑，外部数据库/集群门控项保持跳过；本轮未运行性能对比，不宣称吞吐或延迟改善。

## [v6.1.0] - 2026-10-07

### Added

- 新增可选 `galay-api` 模块及 `galay::api` CMake target，`GALAY_BUILD_API` 默认关闭；启用时显式要求 HTTP 和 serde，不扩大底层 HTTP 用户的依赖。
- 提供显式 Input/Output 的类型化 HTTP/1 REST 注册：成员指针绑定 path/query，JSON body 仅解码剩余字段；DTO 外部名称、约束和枚举编码统一复用 serde 公共契约，不使用注释扫描、RTTI 或另一套 DTO 反射。
- 提供确定性的 OpenAPI 3.1 和 JSON Schema 导出，区分输入/输出 required 与 optional null，保留 int64/uint64 精度，准确映射 bool 底层枚举、合法枚举集合、固定 array 长度及容器限制。
- 新增 `ApiServer<Policy = NoSwagger>` 和 `ApiDocsPolicy` concept，使用组合及静态策略而非新增虚函数；`HttpSwagger` 安装文档，自定义策略可只提供 JSON 或显式加载文件资源。
- `HttpSwagger` 默认内嵌固定官方 `swagger-ui-dist@5.17.14` 的 JS、CSS、图标、许可证、来源和校验信息；构建期验证七项上游 SHA256，部署无需额外 UI 文件、源码路径或固定工作目录，不使用 CDN 或资源缺失 fallback。
- 新增 Users GET/POST 示例及 `--export` 离线导出；导出不创建 Runtime、不监听、不读取 UI 文件。补齐 serde v0.4.0 字段契约消费测试和 JSON/TOML 示例。

### Changed

- 父仓库 serde gitlink 固定到已独立发布的 v0.4.0 提交 `e93269257f04166db056da4ef9ee893d8cc096bf`，同步依赖声明与安装消费；没有重发 serde 或改动其既有 tag。
- CMake、Bazel 和 mcpp 项目版本统一为 `6.1.0`；接入 API 构建、安装导出、示例与测试。Bazel/mcpp 接线不代表已完成运行验收，mcpp 资源生成仍需显式预生成步骤。
- 在 `AGENTS.md` 冻结 Galay 自有函数 `snake_case`、类型 `PascalCase` 的规则；新增 API 使用 `is_running` 等约定，不保留旧名包装，也不在本次执行全仓历史命名迁移。

### Fixed

- HTTP/1 未匹配路由实际返回 404，不再以 200 状态发送 `404 Not Found`。
- API 注册显式拒绝非法路径、同形/歧义路径冲突、重复 operationId、重复参数来源与非法元数据；build 后冻结，handler、请求借用、文档及资源的生命周期不依赖 builder 存活。
- 检查协程调度、业务错误、编码、发送和失败清理结果；框架错误与声明的业务错误文档保持一致，HEAD、NoContent、204/205 不发送 JSON body 或虚报 JSON Content-Type。
- 文档安装完整预检所有路径、路由与资源，失败不留下部分注册；显式文件策略缺失资源直接报错，不偷偷切换为内嵌文件或 CDN。

### Docs

- 新增 API 快速开始、公开接口、使用指南、示例和实际验证记录，明确文档只覆盖 typed endpoint；修正 serde 尚未发布及父仓库 gitlink 尚待提交的过时说明。
- 首版范围限定为 HTTP/1 明文 typed API；HTTP/2、HTTPS typed 路由和 WS/AsyncAPI 不实施。Bazel、mcpp/native modules、Clang、io_uring、静态库与其他平台组合未实际验收，不宣称全量回归通过或性能收益。

### Validation

- 发布前复跑 API 12/12、HTTP/serde 定向回归 21/21、ASan/UBSan/泄漏检查 9/9，以及安装消费 3/3 和 serde 安装消费；覆盖真实 HTTP GET/POST/错误请求、配置缺失和删除资源元数据后移动安装包。
- OpenAPI 3.1 成熟校验器及 45 个 JSON Schema 边界通过，服务文档与离线导出逐字节一致；桌面/移动 Chromium UI 无外部请求或资源错误，九资源字节一致，七项上游 SHA256 校验正确。strace 确认服务无 UI 文件访问，导出无 Runtime/网络创建。

## [v6.0.0] - 2026-10-06

### Added

- 新增异步操作完成协议，提供单次 accept 的 typed completion、唯一恢复权和未消费连接的 RAII 回收，补齐完成竞争、frame/controller 解绑、CQE 重排和停止压力回归。
- 新增独立 Env 以及 CPU/NUMA/Memory 控制、资源查询与原生策略恢复接口，以显式结果保留系统失败原因；补齐稀疏 CPU ID、策略保存/恢复及错误传播回归。
- 接入 serde submodule 与 JSON/TOML 结构体序列化，提供 CMake、Bazel、mcpp 构建入口、示例、测试和编码解码基准。
- 新增调度配置示例、静态分派和稳定地址所有权回归；扩展成对性能测量工具，保留预热、校准、冻结迭代数、A/A 和置信区间检查。
- 补齐全模块导入、原生安装消费者、C reactor、低 fd 上限并发 sleep、提前唤醒和 scheduler 销毁回归。

### Changed

- 调度器采用 CRTP 静态分派，各配置共享对应 IO 后端实现；拆出 IOReadyQueue，内联 TaskRef，实现 IOController 自包含。Runtime 仅拥有内置调度器，删除自定义调度器注入接口。
- RPC 缓存/取消域和 MCP v2 HTTP 状态明确由单 owner 串行管理，收敛借用生命周期、通知接纳和关闭契约。
- 按 system/buffer/thread/common/resilience 等职责重组 utils 公开目录并迁移调用方，不保留旧路径转发头。
- C sleep 共用 scheduler deadline，移除每次 sleep 的 timerfd；C++ benchmark 支持 CPU/NUMA 启动环境控制和实际生效回读。
- 保留七项局部性能采用对应的源码和长期回归，未将 LTO/PGO 设为默认优化；局部采用不代表综合性能门禁或生产 Runtime drain 完成。

### Fixed

- 修复非默认 IO 配置分派、AsyncFile/SSL 移动的稳定地址所有权、epoll 并发握手超时、pending 注册批次错误传播以及 MPMC pump CAS 交接活锁。
- 修复 epoll/io_uring 单次 accept 的结果冻结、晚到 CQE、fd 回收和恢复后 UAF 边界；明确单次 accept 与持久 multishot 的独立生命周期。
- 实现 C kqueue reactor，修复 scheduler 退出时等待/ready task 引用泄漏及 controller 注册清理，保留资源错误原因。
- 修复 T95/T168/T191 旧移动断言、Rediss 初始化 awaitable、Mongo 导出、模块 prelude 漂移和测试运行目录依赖。
- 修复 postgres/rpc 原生模块安装的后端宏传播、serde 静态模块库与 BMI 元数据，以及关闭模块接口安装后的导出泄漏；原生模块消费者要求 CMake >= 3.31，经典头文件消费者支持 CMake 3.28。

### Chore

- CMake、Bazel 和 mcpp 项目版本统一为 `6.0.0`，整理主版本发布说明并重新创建同版本注解 tag。
- 重写近期提交与关联开发分支，移除中间计划、交接、临时审查/验证报告及原始 benchmark 证据，清掉仅承载中间文档的提交；既有版本 tag 保持不变。
- 正式模块文档、基准源码及旧版本压测资料继续保留；机器配置迁移到 `docs/performance/machine_config.md` 并同步引用，中间文档和新生成的原始结果加入忽略规则，本地资料单独保留。
- 原发布验证记录：CMake 全模块、C API、示例和 benchmark 构建通过，628 项 CTest 中 587 通过、36 跳过、5 禁用、0 失败；mcpp/LLVM 22.1.8 `full` Release 构建通过，21 个程序中 19 通过、2 跳过，另完成 C sanitizer、Linux libkqueue、安装消费者和隔离数据库/协议矩阵。
- 本次历史清理核对三处版本、逐提交检查过滤路径并比较源码/测试/基准/构建配置；未重新运行全量构建或性能测量，保留原生平台和历史性能验证边界。

## [v5.1.0] - 2026-09-08

### Changed

- **调整默认构建选项**：默认开启 CTest、示例和 benchmark 构建，便于默认配置直接进行完整编译验证。
- **增强 TCP socket 共享所有权**：`AsyncTcpSocket` 支持通过 `clone()` 共享底层控制器，并由最后一个持有者负责关闭 socket；补充未等待关闭请求的资源兜底处理。
- **扩展 socket 共享所有权到 UDP**：`AsyncUdpSocket` 支持通过 `clone()` 共享底层控制器，统一移动、析构和异步 `close()` 的最后持有者关闭语义。
- **提升 IO 回归测试稳定性**：`t17_iov` 默认使用服务端绑定端口 `0` 后读取内核分配端口，避免临时探测端口与实际绑定之间的竞态；恢复对应 CTest 资源锁。
- **缩短并发回归测试耗时**：收敛 AsyncMutex、AsyncWaiter 和 MPMC 唤醒测试的重复次数及内部等待期限，保留竞态覆盖并减少并行 CTest 调度下的超时风险。
- **拒绝已持有资源的重复打开**：新增 `IOErrorCode::kAlreadyOpen`；`AsyncAio`/`AsyncFile`/`FileDescriptor` 的 `open()` 在已持有 fd 时返回 `IOError(kAlreadyOpen, 0)` 并保留现有 fd，不再主动关闭后重开，打开失败路径同样不改动旧 fd；补充 t125/t131 回归覆盖。
- **统一 C++ 示例模块目录**：将 14 个 `examples/cpp/<module>/import/` 目录重命名为 `mcpp/`，同步各模块 CMake glob、README、API 文档、使用指南和示例审计脚本；保留 `include/` direct-include 示例。
- **移除旧的 mcpp consumer 脚手架**：删除 `test/mcpp/` 目录及其 manifest、consumer 和脚本，本轮不新增测试。
- **收敛 C++ 源码 include 路径**：保留并提交各模块已完成的相对 include 调整，避免源码构建依赖生成的绝对 include 链接。

### Fixed

- **统一关闭已失效 TCP socket 的错误语义**：`AsyncTcpSocket::close()` 对 moved-from、空 controller 和 invalid fd 返回 `IOError(kClosed, 0)`，并显式处理析构关闭路径的返回值。
- **完善失效 socket 操作检查**：TCP/UDP moved-from 或 invalid socket 的同步操作和异步 `close()` 返回 `IOError(kClosed, 0)`，避免空 controller 解引用和错误码被调度器状态覆盖。
- **修复 reactor 关闭路径错误传播**：`EpollReactor::addClose` 不再忽略 `::close` 失败，返回对应 errno；`KqueueReactor::addClose` 仅在关闭成功后才将 handle 置为 invalid。
- **统一文件 IO 失效状态错误语义**：AsyncAio/AsyncFile 的 `size()` 和 `sync()` 在 invalid 或 moved-from 状态下返回 `IOError(kClosed, 0)`。
- **消除 shared_ptr 原子 API 弃用警告**：RPC、MCP 和 HTTP/2 static-file cache 改用 `std::atomic<std::shared_ptr<T>>` 的成员操作，保持原有内存序、快照发布和无锁读取语义。

## [v5.0.3] - 2026-09-01

### Fixed

- **修复 etcd C++23 模块导出边界**：将 etcd 异步、集群和同步客户端的类外成员定义放回
  `galay::etcd` 命名空间作用域，避免 Clang 22 在模块接口中将全限定成员定义误判为
  非命名空间作用域并导致 feature 构建失败。

### Changed

- **统一 `shared_ptr` 原子访问方式**：MCP、RPC 和 HTTP/2 static-file 缓存改用普通
  `std::shared_ptr` 配合标准原子自由函数（load/store/CAS/exchange），移除
  `std::atomic<std::shared_ptr<T>>` 实例，同时保持快照发布与无锁读取语义不变。
- **补充 static-file 缓存语义说明**：明确小文件 body 只发布一次、不会自动感知磁盘
  文件更新，以及发送队列持有 `shared_ptr` 快照的生命周期保证。
- **同步三套构建版本元数据**：CMake `project()`、Bazel `module()` 与 mcpp
  `[package]` 版本统一更新至 `5.0.3`，与本次修订版本 tag 对齐。

## [v5.0.2] - 2026-08-30

### Fixed

- **修复 Clang 22 的 AIO 模块导出边界**：将 `AioCommitAwaitable::await_suspend`
  类外模板定义放回 `galay::async` 命名空间作用域，避免它在
  `export extern "C++"` 包含边界中被 Clang 误判为非 namespace scope，保留成员访问、
  模板调用方式和 Linux `USE_EPOLL` 行为不变。
- **补充模块命名空间回归检查**：扩展 kernel 源码边界测试，锁定模板定义不能再次退回
  为全局限定成员定义。

### Changed

- **同步三套构建版本元数据**：CMake `project()`、Bazel `module()` 与 mcpp
  `[package]` 版本统一更新至 `5.0.2`，与本次修订版本 tag 对齐。

## [v5.0.1] - 2026-08-30

### Fixed

- **收紧模块 prelude 的 intrinsic 头文件边界**：`intrin.h` 仅在 MSVC
  ABI 下预包含，`emmintrin.h` 仅在 x86 架构下预包含，避免 Clang/GCC
  非目标平台的转发头或 TU-local 定义进入 C++23 模块导出范围。
- **补充模块 prelude 回归测试**：新增生成器与已生成 prelude 的平台守卫检查，
  防止后续生成结果重新引入无条件 intrinsic 头文件。

### Changed

- **同步三套构建版本元数据**：CMake `project()`、Bazel `module()` 与 mcpp
  `[package]` 版本统一更新至 `5.0.1`，与本次小版本 tag 对齐。

## [v5.0.0] - 2026-08-29

### Changed

- **统一 Redis 异步客户端入口**：将普通 Redis 与 Rediss/TLS 客户端合并到
  `async/client.h` / `async/client.cc`，保留原有 C++ API，并通过
  `GALAY_SSL_FEATURE_ENABLED` 控制 TLS 实现编译。
- **调整 Redis feature 构建边界**：`redis` 负责全部普通 Redis 源码，`redis + ssl`
  自动同时构建普通 Redis 和 Rediss；移除独立的 `redis-tls` feature/target，Redis-only
  构建不再引入 OpenSSL。
- **同步三套构建版本元数据**：CMake `project()`、Bazel `module()` 与 mcpp
  `[package]` 版本统一更新至 `5.0.0`，与本次主版本 tag 对齐。

### Fixed

- **修正 mcpp Linux 链接方式**：将 Galay mcpp 目标改为静态归档并移除
  `mcpp/libaio.map` 版本脚本，避免最终消费者无法解析 libaio 默认 `@@LIBAIO_*`
  符号。

### Removed

- **移除拆分的 Redis 客户端文件**：删除 `async/redis_client.h`、
  `async/redis_client.cc` 和 `async/client_tls.cc`，统一使用 `async/client.h` 与
  `async/client.cc`。

## [v4.10.0] - 2026-08-29

### Added

- **内置 GCC 16 兼容的 simdjson**：纳入 simdjson v4.6.9 单头文件与静态实现，
  通过 `simdjson::simdjson` 项目自有目标构建，并以 `galay::simdjson` 导出，
  消除 galay-mcp/galay-etcd 对宿主 simdjson 版本的依赖。
- **模块 prelude 生成器**：新增 `scripts/gen_module_prelude.py`，从模块接口的
  include 依赖自动生成或校验全局模块片段，减少模块接口与 prelude 漂移。

### Changed

- **统一 C++23 模块接口边界**：各模块接口使用显式 `export extern "C++"`，并
  将标准库、系统头、第三方头和跨模块头在全局片段中展开；安装时同步提供全部
  `.cppm` 与 `module_prelude.hpp`。
- **收敛第三方安装布局**：simdjson 与 concurrentqueue 均安装到
  `galay/thirdparty`，模块和普通头文件消费路径保持一致。

### Fixed

- **修复 GCC 16 模块 CMI 序列化**：将 simdjson formatter 使用的匿名命名空间
  helper 调整为 `simdjson::internal` 下的 inline linkage，解决 `galay.mcp`
  模块无法写出 CMI 的问题；解析、格式化算法和公开 API 保持不变。
- **修复模块导出与普通库 ABI 不一致**：将跨模块公共常量改为 `inline constexpr`，
  补齐 HTTP/2 客户端 awaitable 的自包含声明，并修正 tracing 基础 logger 命名
  冲突。

## [v4.9.5] - 2026-08-29

### Added

- **内置 concurrentqueue 依赖**：将 moodycamel concurrentqueue 头文件、许可证与说明纳入源码包，并通过统一的 `galay/thirdparty/concurrentqueue` 安装布局提供给 CMake 与 Bazel 消费者。

### Changed

- **统一第三方头文件引用**：Galay C++ 源码、模块 prelude、tracing benchmark 与安装布局测试统一使用仓库内置的 `galay/thirdparty/concurrentqueue` 路径，构建不再依赖主机上的 concurrentqueue 包。
- **同步构建版本元数据**：CMake `project()` 与 Bazel `module()` 版本均更新至 `4.9.5`。

### Fixed

- **修复 GCC 模块预包含边界**：模块 prelude 预包含 `mm_malloc.h`，避免 x86 intrinsic 辅助定义落入导出模块作用域导致编译问题。

## [v4.9.4] - 2026-08-28

### Added

 - **新增结构化并行 DAG**：提供 `ParallelGraph` / `parallel(...)`，支持依赖边、拓扑环检测、同步 work item、失败排空与全部节点进入 terminal 后再恢复父协程；新增 `t181_parallel_dag` 边界测试和 `b35_parallel_work_item` 协程开销对照基准。
 - **补充并行停机竞态回归覆盖**：新增 `t182_parallel_shutdown_races` 与 `b36_parallel_scheduler_shutdown_admission`，验证停机并发提交不丢已接纳工作，以及父任务恢复失败能够通过完成态观察。

### Changed

 - **统一并行调度器命名与归属**：`ComputeScheduler` 迁移至 `galay-kernel/parallel/parallel_scheduler.{h,cc}` 并重命名为 `ParallelScheduler`，Runtime、C/C++ 配置字段、Builder、亲和性字段、模块入口、示例、测试、benchmark 和文档同步改为 `parallel` 命名；旧头文件、旧类型和旧配置字段不再保留。
 - **补充非协程计算工作队列**：`ParallelScheduler` 新增 `ParallelWorkItem` 入队路径，普通同步 `noexcept` work 不再为每个节点创建 `Task<void>` coroutine frame。
 - **收敛 C++23 模块构建与安装分流**：默认关闭原生模块扫描并开启 `.cppm` 接口安装；仅 kernel、postgres、rpc 使用原生模块文件集，其余模块固定安装接口；RPC 在不安装接口时通过独立 OBJECT 目标保持模块依赖可见，并补齐 etcd 模块宏应用。
 - **同步发布版本元数据并统一 C++23 模块开关**：CMake 与 Bazel 版本更新至 `4.9.4`，移除重复的 `ENABLE_CPP23_MODULES` 别名及相关旧文档引用，统一使用 `GALAY_ENABLE_CPP23_MODULES`。

### Fixed

 - **修正 TaskPromise 协程分配失败回调**：统一 `TaskPromise<T>` 与 `TaskPromise<void>` 的标准回调名称和静态接口，失败时返回对应的无效 `Task`，并补充公开任务 API 的编译期契约检查。
 - **优化 C++ 协程帧生命周期与分配**：为 `TaskPromise<T>` / `TaskPromise<void>` 补齐普通、sized、aligned 和 sized+aligned 分配释放入口，引入按 128/256/512/1024/2048 字节分桶的线程局部有界 recycler；未提交 frame、跨线程释放、超大帧和超对齐请求均走明确的生命周期或全局 fallback 路径，并新增边界测试与压力 benchmark。
 - **继续收敛 C++ 协程热路径**：完成态 TaskState 使用 teardown fast path，普通对齐 frame 使用 provenance header 回收，promise 内部改用 raw TaskState view，TaskState/frame TLS cache 上限降为每桶 256；保留仅用于边界验证的 detail 测试 hook，并新增可参数化的 `b35` 百万/千万级压力 benchmark。
 - **修复并行调度停机与图错误传播**：普通任务和 `ParallelWorkItem` 使用提交接纳协议排空停机竞态；owner scheduler 无法恢复 parent 时将 `kResumeFailed` 写入任务完成态并映射到 `RuntimeError`；图节点和依赖存储改为无抛增长并通过 `kAllocationFailed` 显式返回。
 - **收敛并行恢复失败错误传播**：移除不可由正常协程生命周期到达的 `ParallelErrorCode::kResumeFailed` awaiter 防御分支，保留任务完成态与 `RuntimeError` 中真正可观察的恢复失败错误。
 - **修复协程帧释放的尺寸来源问题**：释放时使用分配头记录的真实 bucket，避免错误 sized-delete 参数将 frame 放入过大的缓存桶；恢复 frame/TaskState 分配失败和缓存容量的边界观测覆盖。

### Docs

 - **统一并行调度相关注释语言**：将本次并行调度、协程帧分配、停机竞态及边界测试和 benchmark 中的自然语言注释统一为中文，保留 API、类型和必要技术术语。

## [v4.9.3] - 2026-08-26

### Removed

- **清理源码包中的非必要资产**：移除不应提交的本地 benchmark/test 汇总、未被仓内构建或测试引用的 HTTP/2 与 WebSocket 静态 fixture、副本测试文件，以及未被构建脚本引用的 `libwebsockets` 压缩源码包；保留 HTTP 路由和代理示例实际使用的 canonical static fixture。

### Chore

- **补充临时报告忽略规则**：将 `benchmark_run_results.txt` 与 `test_failure_summary.md` 加入根目录 `.gitignore`，避免本地验证输出再次进入提交。

## [v4.9.2] - 2026-08-26

### Fixed

- **收敛 HTTP 路由错误处理**：移除基于错误消息文本的断开连接猜测，改为仅依赖明确错误码；同时将响应发送失败和连接关闭失败提升为错误级别日志。CMake 与 Bazel 构建版本同步更新至 `4.9.2`。

## [v4.9.1] - 2026-08-26

### Added

- **统一 HTTP 静态文件异步读取器**：新增 `StaticFileReader` / `StaticFileSession`，统一 metadata、内存读取、分块读取和 range 读取接口；io_uring 使用 `AsyncFile`，其他后端将阻塞文件操作转移到 blocking executor。新增 `t90_static_file_reader` 覆盖 metadata、完整读取、范围读取、session 复用、sendfile descriptor 和错误边界。
- **HTTP 静态文件路径迁移覆盖**：静态文件的 MEMORY、CHUNK、单 range 与多 range 发送路径统一复用 reader，避免在 I/O scheduler 线程直接执行同步 open/read/lseek。
- **TimeoutTimer 调度线程本地对象池**：新增 `TimeoutTimerPool`，通过 `TimeoutTimer::create()` 从线程本地 free-list 获取或新建定时器，`resetForReuse()` 在复用前清零全部状态；跨线程最后释放直接析构，避免把对象发布到错误的池。新增 `t177_timeout_timer_pool` 验证池复用、跨线程析构与容量上限。
- **内核可调参数集中定义头**：新增 `kernel_config.h`，统一存放 `GALAY_KERNEL_TIMER_WHEEL_TICK_NS`、`GALAY_KERNEL_IO_POLL_IDLE_TIMEOUT_MS`、`GALAY_SCHEDULER_MAX_EVENTS` 等全部运行时宏，移除 epoll/kqueue/io_uring scheduler 中的重复 `#ifndef` 定义。
- **TCP 公平对标读路径接入 10ms 接收超时**：galay `b31` 三处 `readExact` 改用 `.timeout(10ms)` 并按超时计数重试；Boost.Asio TCP baseline 新增 `parallel_group`+`steady_timer` 竞速版 `readExactWithTimeout`，两侧策略严格对称。meta 输出新增 `recv_timeout_ms` 与 `recv_timeouts` 字段以暴露超时触发率。
- **Awaitable Timeout 压测后优化计划 Task D**：计划文档新增 D1（削减挂起路径 per-op 定时器注册成本，目标 @100ms 形态损耗 ≤8%）与 D2（定位饱和负载下 >10ms 事件分派停顿，目标触发率 ≤1%），并明确重试型超时压测结论在 D2 收敛前不得归档为正式证据。

- **惰性 TimeoutTimer 与 ready 路径零分配**：`WithTimeout` 改为在 `await_suspend` 中惰性创建 `TimeoutTimer`，`await_ready()` 为真的路径完全不分配定时器；ready 快路径吞吐约 24M ops/s，是 eager timer 创建路径的 4 倍。
- **显式 TimeoutPolicy 模板策略**：新增 `TimeoutSupport<Derived, TimeoutPolicy>` 与 `WithTimeout<Awaitable, TimeoutPolicy>` 双模板参数，新 awaitable 可通过 `Policy::inject()` 与 `ownsIoRegistration()` 自定义超时注入行为，编译期内联无虚函数开销。
- **SequenceAwaitableBase 完成去重与超时仲裁**：新增 `m_completed` 去重标志，`onCompleted()` 在发布唤醒前先 `cancelBoundTimeoutTimer()`，避免恢复排队延迟让已成功的 I/O 被滞后的 `TimeoutTimer` 误判为超时。新增 `t179_sequence_completion_once` 验证重复调用安全。
- **ForwardingAwaitable CRTP/owning 双形式**：统一 facade 的 `await_ready`/`await_suspend`/`await_resume`/`markTimeout` 转发，已收口 RPC、MySQL、PostgreSQL、Redis 全部协议 facade，消除复制粘贴样板。
- **自定义 awaitable 超时策略示例与测试**：新增 `e12_policy.cc` 示例、`t148_custom_awaitable.cc` 与 `t149_timeout_policy_surface.cc` 定向测试，验证显式策略编译期契约与 `ownsIoRegistration` 定制点。
- **TimeoutReadyPath 基准测试**：新增 `b33_timeout_ready_path.cc`，对比 ready 快路径与 eager timer 创建的固定开销。

### Changed

- **运行时阻塞任务收尾顺序**：`BlockingExecutor` 新增显式 `stop()`，Runtime 在停止 compute/IO scheduler 前先排空阻塞任务，确保异步 completion 的唤醒不会丢失；`AsyncFile::adopt()` 用于接管 blocking executor 打开的文件描述符。
- **poll 超时计算统一收归 IOScheduler**：epoll/kqueue/io_uring 三个后端的 poll 超时由 `schedulerPollTimeoutNanoseconds()`、`schedulerPollTimeoutMilliseconds()`、`schedulerPollTimeoutIoUringNanoseconds()` 统一计算，空轮使用 idle 上限，非空轮对齐下一个 tick 边界（`nsToNextTickBoundary()`），消除散落在各后端的 `halfTickPoll*` 辅助函数。新增 `t178_scheduler_poll_timeout` 验证空轮/非空轮/上限三路径。
- **TimeoutSupport 重命名为 TimeoutMethods**：所有继承 `TimeoutSupport` 的 awaitable 统一迁移至 `TimeoutMethods`，`SequenceAwaitableBase` 新增 `TimeoutTimerBinding` 支持超时绑定转发；HTTP2/SSL/WS facade 的 `await_suspend()` 补齐 `cancelBoundTimeoutTimer()` 与 `forwardBoundTimeoutTimer()` 调用。
- **io_uring reactor 完成路径统一超时仲裁**：所有 IO 类型的 `wakeUp()` 调用前统一通过 `completeAndWake()` 先 `cancelBoundTimeoutTimer()`，防止超时与正常完成的竞争；sequence 的 `onCompleted()` 在 `wakeUp()` 前调用。
- **epoll reactor 完成路径统一超时仲裁**：one-shot 与 FILEWATCH 事件在 `wakeUp()` 前先 `cancelBoundTimeoutTimer()`。
- **C io_scheduler ready queue 重写为无锁 MPSC**：生产者改为原子 CAS 堆叠的 LIFO 节点，消费者通过 `refill_pending()` 批量翻转为 FIFO 列表；新增 `reactor_inflight` 原子计数器，`unregister()` 等待当前 reactor 批次（含所有 slot 交换与任务唤醒）完成后才允许释放 controller。
- **C++ WS client socket 所有权提前移交**：`galay_ws_client_connect()` 在首次异步操作前就把 socket 移入 connection 对象，避免 stack socket 在 reactor 注册后被移动导致 epoll 指向已过期的 coroutine-stack controller。
- **UDP 公平对标收发超时统一为 10ms**：galay `b6` 客户端/服务端接收超时由 50ms/100ms 收敛为 10ms；Boost.Asio UDP baseline 服务端 `kServerReceiveTimeout` 与客户端硬编码超时同步收敛，消除双侧口径不一致。

- **TimeoutTimer 完成状态机收窄为唯一 Completion 原子操作**：`timeouted()` 改为直接读取 `m_completion == kTimeoutWon`，移除冗余 `m_flag | kTimeout` 写入；所有 `seq_cst` 内存序收窄为 `acq_rel`/`acquire`。
- **awaitableStillOwnsIORegistration 增加显式定制点**：优先检测 `ownsIoRegistration()` 方法，fallback 到 `m_controller` 指针比较，新 awaitable 可精确声明 IO 注册归属。
- **Channel/Sequence awaitable 超时注入统一为 `markTimeout()`**：默认 timeout policy 通过 `TimeoutMarkable` concept 检测 public `markTimeout()` 方法，无需 friend 访问。
- **统一各模块宏定义到集中头文件**：将 C/C++ 模块中分散的平台检测、编译器检测、架构检测、分支预测等宏定义提取到 `macro.h` / `macro.hpp` 文件；C 模块统一包含 `macro.h`，C++ 模块统一包含 `macro.hpp`；内核配置宏（后端选择、io_uring 能力、membarrier 检测等）集中到 `kernel_config.h`；新增 `galay_apply_cpp_module_macros` CMake 函数统一管理编译定义。
- **保留并收束 v4.9.0 之后的 owner-only 调度优化**：关闭 work-stealing 时就绪环入队使用 release store，移除无竞争路径上的 CAS 与冗余栅栏。

### Chore

- **.gitignore 新增 `.tmp*/` 临时目录排除**。
- **CTest 默认超时收紧**：`tracing_options_surface` 测试新增 300 秒超时上限。
- **benchmark 测量合同扩展**：新增 Galay/Asio TCP benchmark 不保留临时环境变量与诊断计数器的断言，并验证接收超时值保持 10ms。
- **Redis 连接池 awaitable 声明位置检查改为类定义匹配**：`hasClassDefinition()` 增加前向声明（`class X;`）过滤，避免误判。
- **io_scheduler C 模块注释与字段对齐**：ready queue 字段重命名（`tail` → `pending`），注释统一为英文。

### Fixed

- **修复 C 协程超时唤醒与移动注册回归**：超时清除等待槽位后保持任务引用直到写入最终唤醒结果；补齐 epoll pending 注册移动后的取消与关闭覆盖。
- **修复 io_uring sequence 的 onCompleted 缺失**：sequence 完成或 addSequence 失败时不再直接调用 `wakeUp()`，改走 `onCompleted()` → `cancelBoundTimeoutTimer()` → `wakeUp()` 路径，确保超时定时器在唤醒前被正确仲裁。
- **修正 timeout 竞争路径的冗余状态写入**：`completeTimeout()` 不再在 `kTimeoutWon` 时额外写入 `m_flag`，避免跨缓存行伪共享。

- **AsyncTcpSocket 新增 `readExact` / `writeAll` 组合流操作**：在一个 awaitable 状态机内完成多次部分读写，避免用户协程手动循环挂起和子 Task 分配；内部偏移量随状态机推进，零额外协程开销。同步新增 `t178_tcp_exact` 回归测试，验证部分读写、EOF 提前关闭与完整帧语义；TCP 公平吞吐 benchmark 迁移至新 API 并增加 drain 阶段 `shutdown()` 唤醒。
- **按执行语义拆分 Runtime 根任务入口**：新增 `blockOnIO()`、`blockOnCpu()`、`spawnIO()`、`spawnCpu()` 及 `RuntimeHandle` 对应入口，分别绑定 IO scheduler 或 compute scheduler；新增边界测试与提交吞吐基准。
- **新增 Boost.Asio C++ 协程 TCP/UDP 公平基线**：加入同语言 `co_spawn`/`awaitable` echo harness，与 Galay 使用相同的 100 客户端、4 worker、256 字节 payload、单请求在途 workload，并注册为 kernel 正式外部对标目标。
- **新增正式对标证据与策略门禁**：新增 TCP/UDP 三轮交替 CSV、逐轮 raw 输出及竞品策略检查，验证固定 CPU、warmup/measurement/drain、settled counter、丢包和错误字段完整性。

### Removed

- **移除含糊的默认任务提交入口**：删除 `Runtime::blockOn()`、`Runtime::spawn()` 与 `RuntimeHandle::spawn()`，避免 runtime 猜测任务类别；不可协程化同步 callable 继续使用独立的 `spawnBlocking()` 阻塞执行器。

### Changed

- **统一 readExact/writeAll 构造风格**：移除 `detail::makeExactReadAwaitable` / `detail::makeExactWriteAwaitable` 辅助函数，改为 `AsyncTcpSocket` 内直接构造 `StateMachineAwaitable`，与 `recv`/`send` 等方法保持一致；新增 public 类型别名 `ExactReadAwaitable` / `ExactWriteAwaitable` 简化返回类型。
- **迁移仓内任务提交调用点**：网络、timer 与协议任务统一使用 IO 入口，纯计算任务使用 CPU 入口，消除 ComputeScheduler 优先的默认放置语义。
- **强化 Runtime 执行器吞吐基准**：计时前启动并预热 runtime，分别采样 IO / CPU 根任务的中位数吞吐；使用完成闩锁验证 detached 根任务完成，避免逐个 `join()` 掩盖调度路径成本。
- **统一正式外部对标口径**：Boost.Asio C++ 协程是唯一竞品基线；Crossbeam、libuv、h2load、etcdctl、libpq、libmysqlclient、hiredis 和 gRPC 等入口改为历史/内部资料或 `not_applicable`，不再进入正式排名。
- **收紧网络压测测量合同**：TCP/UDP runner 采用双方严格交替的三轮采样、同一 CPU 亲和性、1 秒预热、5 秒测量、250 毫秒排空，并以 settled loss、运行时错误和关闭错误作为通过门禁；同步更新构建、性能文档和跨模块说明。
- **提高 Release 验证稳定性**：为 CTest 增加默认超时、资源锁、外部 fixture 明确开关和断言启用回归；修正 loopback 测试端口/协程等待及 sendfile、iov 边界和压力测试的确定性收敛。

### Fixed

- **修正正式压测证据归档**：TCP/UDP CSV 改为引用已提交的逐轮 raw 输出，策略测试明确拒绝被忽略的本地结果目录，并移除六份未引用且与正式样本不一致的 UDP 中间输出。

## [v4.9.0] - 2026-08-17

### Added

- **C TCP socket 补齐 `SO_REUSEPORT` 配置接口**：新增 `galay_c_tcp_socket_set_reuse_port` 及双 listener 同端口回归测试；C TCP 多线程压测服务端改为每个 I/O scheduler 独立 listener/accept 协程，使内核可在监听线程间分发连接。

### Changed

- **对齐构建安装版本**：将 CMake 项目版本与 Bazel module 版本统一更新为 `4.9.0`，使安装包元数据与当前 Git 发布版本一致。
- **C kernel ready queue 节点缓存池真正复用**：`push` 侧消费 `pop` 回收的节点（原缓存池只写不读），消除每次唤醒一次 `calloc`/`free`。
- **C kernel reactor 对齐 ET 持久注册**：注册事件统一 `EPOLLET`，掩码未变化时跳过 `epoll_ctl`，配合唤醒后乐观重试。
- **C++ 调度器本地环 owner-only 快速路径**：关闭 work-stealing 后 `pop_back` 不再发 seq_cst 仲裁栅栏、`steal_front` 直接拒绝，`setStealingEnabled` 同步传播到 ring；ready entry 唤醒延迟约降 6%。
- **精简 FILEREAD/FILEWATCH 的 Waker 拷贝**：这两个 awaitable 仅服务于 C++ 协程，`wakeUp` 不会内联销毁 controller，直接唤醒省去一次引用拷贝。

### Fixed

- **修复 epoll 合并事件的双向分发缺口**：同一 fd 的 `EPOLLIN|EPOLLOUT` 被 epoll 合并进一个事件时，one-shot 与 sequence 任一侧完成后提前返回都会丢弃另一侧就绪位；现在读写完成后均在复查 controller 有效性后继续分发另一方向，并为 send 增加持久 `EPOLLOUT` 注册（`armPersistentWrite`），配合注册前乐观写兜底。修复后 t21 双向并发 500MB 压测连续通过，`epoll_ctl` 由每事件一次 MOD 震荡（10317 次/30s）降为 6 次/全程，并新增普通 WRITE 与只读 sequence 共存回归。
- **修复 C kernel 跨线程入队唤醒缺失**：ready queue push 后事件循环仍阻塞在 `epoll_wait` 最多一个 poll 周期（10ms）；新增 eventfd 唤醒通道，跨线程入队立即唤醒 reactor，`async_waiter` 压力测试耗时从 3m33s 降至 42s。
- **修复 C++ 侧测试依赖过期与端口冲突**：t126 源码锁定改指新的纯 C `async_waiter.c` 竞态安全模式；t3/t4 默认端口由 8080 改为 28080，避让本机端口占用。

## [v4.8.1] - 2026-08-16

### Added

- **原生 C11 kernel runtime 与 bounded channel family**：C API 直接提供 runtime、stackful coroutine、reactor、TCP/UDP、文件 I/O、watcher、mutex/waiter 以及 MPMC/MPSC/SPSC bounded channel；核心 data path 不再经 `galay-c-bridge` 转发。
- **补齐多调度器 TCP 压测对照入口**：C++ TCP 客户端支持通过 `--io-schedulers` 启动多个 I/O scheduler 并按连接轮询分配；libuv TCP baseline 支持多个线程独立 event loop 与 `SO_REUSEPORT`，可在相同线程数下进行对照。

### Changed

- **HTTP/2 C API 改用仓库内置 HPACK 协议模块**：移除 nghttp2 依赖，复用 `galay::http2::HpackEncoder` / `HpackDecoder`，并让 CMake 在启用 HTTP/2 C API 时明确依赖 C++ HTTP/2 模块。
- **收敛 C ABI 文件、标识符与构建边界**：公开头和实现移除 `_c` 文件名后缀，kernel 统一采用 `galay_c_*` 标识符；CMake 改为构建原生 C11 kernel/common target，并同步迁移 HTTP、HTTP2、WS、Redis、MySQL、PostgreSQL、Mongo、etcd、MCP、RPC、SSL、tracing 和 utils 的 C API 调用点。
- **同步更新 C API 交付与性能证据**：示例、测试、benchmark、安装布局校验、使用指南和模块 README 对齐新 ABI；kernel 性能文档新增 Release 下 channel、协程、文件、timeout、UDP loopback 与 UDP 双进程压力基线，并明确双进程 TCP 和混合 timeout 的失败门禁。
- **扩展 benchmark 测量合同**：新增多调度器 TCP 客户端分配和 libuv 多 loop 实现的源码约束检查，并同步更新 C TCP 双进程 echo 的复现命令与无错误基线。
- HTTP/2 kernel 文件重命名：`frame_disp.{h,cc}` 更名为 `frame_dispacher.{h,cc}`、`out_sched.{h,cc}` 更名为 `out_scheduler.{h,cc}`；`galay-kernel/common/safetimer_mgr.hpp` 更名为 `timer_manager_mt.hpp`，同步更新 `h2_core.h`、`timer_scheduler.h`、测试、压测与文档中的 include 与路径引用。

### Removed

- **移除旧 C bridge 与无界 wrapper ABI**：删除 `galay-c-bridge`、旧 `_c` 源/头、unbounded C channel wrapper、token API 以及依赖它们的过时测试和 benchmark，避免保留兼容层。

### Fixed

- **修复 C API 协议边界与输入校验**：补齐 HPACK 静态索引、Huffman、动态表、长字段及整数溢出处理；收紧 HTTP/HTTP2/MCP header、路径、JSON、URL 和认证字段校验；WebSocket 改用随机握手 nonce 和 frame mask；修复 HTTP/2 WINDOW_UPDATE 失败回滚与 timeout benchmark accepted fd 初始化。
- **修复 C TCP accepted socket 的 scheduler 亲和交接**：`accept` 不再把新连接错误固定到 listener scheduler，改由 session coroutine 的首次 `recv/send` 绑定；新增双 I/O scheduler C coroutine 回归覆盖，避免跨 scheduler 首次 I/O 返回 `C_IOResultInvalid`。

## [v4.8.0] - 2026-08-14

### Added

- 新增 MCP `2026-07-28` 无状态 v2 协议实现，提供 `galay::mcp::v2` 的 stdio/Streamable HTTP client/server、`server/discover`、结果缓存字段、HTTP 标准 header 校验及 `x-mcp-header` 参数镜像能力。
- 新增显式 `galay::mcp::v1` 旧协议入口，并补充 v2 协议、stdio、HTTP 边界测试和吞吐 benchmark。
- **新增 MCP v2 `subscriptions/listen` 长生命周期 SSE 订阅流**：HTTP server 端通过 `notifyToolsListChanged` / `notifyResourcesListChanged` / `notifyPromptsListChanged` / `notifyResourceUpdated` 按订阅快照向显式 opt-in 的订阅连接广播通知，事件经有界通道投递；客户端新增 `listen()` 使用独立 SSE 连接接收事件并支持回调取消；协议层新增 `SubscriptionFilter`、SSE event 编解码与订阅确认/结束消息；HTTP 层新增只读响应头与增量 chunk 读取接口支撑流式消费。
- **新增订阅流回归与压测覆盖**：新增 `t18_v2_http_client_listen`（订阅生命周期与独立请求并发）、`t19_v2_stdio_client_concurrency`（stdio 客户端并发请求保护）与 `b8_v2_subscription_broadcast_pressure`（真实 SSE 订阅广播压测），并扩展 `t15_v2_protocol` / `t17_v2_http_server` 的订阅过滤、取消与 URI 精确匹配覆盖。

### Changed

- **保留原根命名空间 MCP `2024-11-05` API 行为**：更新 CMake、C++ module 导出及 MCP 文档以同时支持 v1/v2。
- **MCP 目录按协议版本归类**：将仅 v1 使用的 `client/`、`server/` 实现移入 `v1/client/`、`v1/server/`，删除 v1 散列的 `client.h`、`http_server.h`、`protocol.h`、`stdio_server.h` reexport 头；v2 参考 v1 结构拆分为 `v2/client/`、`v2/server/`，`protocol.h`、`http_headers.h` 归入 `v2/common/`；同步更新 CMake 源文件收集、C++ module 导出、测试、压测、示例与文档引用。
- **C coroutine bridge 全面无锁化**：7 个 `coro-c` bridge 移除 `std::mutex` 保护，user data 槽位改用原子 `exchange`，避免阻塞协程调度线程；`t22_coro_source_boundaries` 增加无阻塞锁源码约束，`b9_async_mutex_contended` 支持自定义迭代次数参数，并在工程准则中新增"协程与并发阻塞操作"约定。
- **C 协程直连桥接层收敛为共享 CRTP 完成状态机**：新增 `c_coro_operation_base.h`，将 tcp/udp/async-file/file-watcher 四个 bridge 各自复制的完成状态机收敛为一份 `CoroOperationBase` CRTP 基类——phase 与 finished 合并进单个原子字节，完成路径从多次 RMW 降为一次 CAS，`buildResult`/`commit`/`rollback` 改走 CRTP 静态分发消除虚调用，并新增非持有型 C 恢复 token `ResumeToken::fromNonOwningCCoroutine` 与 `perform_registered_io`/`perform_coro_close` 公共注册-等待-清理入口；桥接代码净删约 2000 行。
- **调度器 ready entry 投递去 RTTI**：`scheduleReadyEntry` 上移为 `Scheduler` 虚接口，删去 `scheduler.cc` 中按后端 `dynamic_cast` 分发；epoll/kqueue/io_uring 三后端改为 `override` 实现。
- **C 协程任务与等待请求全面无锁化**：`coro_task_c.cc` 移除 `std::mutex`/`condition_variable`，join/cancel 改用原子状态自旋等待，新增 `Cancelling` 中间态与 scheduler 线程上的立即恢复路径 `resumeTaskFromWaitImmediately`；`coro_wait_c.cc` 等待请求状态机改为原子推进，event token 内嵌进 request（不再逐次堆分配），completion 失败时回滚恢复可重试，并支持 `complete_fast_wait` 的立即恢复。
- **修复 epoll reactor 内联恢复后的悬垂访问**：`complete_one_shot` 返回是否已内联恢复，C 协程可能在 wakeUp 中就地恢复并销毁 controller，分发路径据此提前返回不再解引用旧指针；`async_tcp_c` 的立即 I/O 探测改为复用新导出的 `galay_core_coro_tcp_can_try_immediate_io`。

### Docs

- **边界约束与回归扩展**：`t22_coro_source_boundaries` 在源码扫描中加入 `std::mutex`/`condition_variable` 等阻塞同步 token 禁令并指向共享基类；`t23_coro_task` 新增 ready 态任务 cancel 场景覆盖。

## [v4.7.0] - 2026-08-12

### Changed

- **统一 C 测试文件命名规范**：将 `test/c` 下未遵循 `tN_` 前缀的测试文件按模块编号重命名，并同步调整 CMake 场景识别与测试注册。

### Added

- **补齐 PostgreSQL 与 C 模块边界回归**：新增 PostgreSQL 协议、连接池、客户端 surface 及 C ABI 边界覆盖，同时扩展 utils、WebSocket、SSL 的非法参数、截断、溢出和生命周期测试。

### Fixed

- **修复 C Base64 边界处理**：拒绝非法 padding 和非零 pad bits，并避免编码长度计算的 `size_t` 溢出。

## [v4.7.0-beta] - 2026-08-12

### Added

- **新增 PostgreSQL C 查询压测与复用查询接口**：新增真实 PostgreSQL simple query 压测入口 `benchmark_c_postgres_query_pressure`，支持 clients、queries、warmup、IO schedulers、timeout 和 SQL 配置，并输出 QPS 与 p50/p95/p99；C ABI 新增可复用 result-set 创建/重置和 `galay_postgres_client_query_into_async`，降低循环查询场景的重复分配。

### Changed

- **强化 PostgreSQL C client 协程 I/O 与生命周期契约**：复用客户端收发缓冲和 wait request，补齐 per-client 串行操作保护、错误后协议状态清理、result view 失效语义、pool lease 借用约束及公开头注释；同步补充 C/C++ PostgreSQL 性能文档和 C surface/loopback 覆盖。

### Docs

- **补充 PostgreSQL C 性能与 API 说明**：新增 C benchmark 构建入口、性能复现文档及 `postgres.h` 公开接口注释。

## [v4.6.0] - 2026-08-11

### Added

- **新增 PostgreSQL 客户端模块**：加入自研 wire protocol v3 的 C++ 同步/异步客户端，覆盖 SCRAM-SHA-256、MD5/明文认证、simple/extended query、prepared statement、事务、pipeline、连接池和显式错误传播；同时提供 C ABI、C++23 module facade、示例、测试、性能基准与 CMake/Bazel 安装入口。

- **新增 PostgreSQL 真实实例验证与高并发基准**：覆盖同步/异步查询、prepared、事务、pipeline、连接池、lease、错误后复用和 C ABI 协议边界，并提供 Galay/libpq 公平口径对照及 DataRow 解析基准。

### Changed

- **扩展构建与安装矩阵**：在 CMake presets、CMake 安装导出、Bazel、模块布局校验和 consumer smoke 中注册 PostgreSQL C++/C targets。
- **新增 TCP_NODELAY C API**：为 C TCP socket 提供显式开关，并在 PostgreSQL 异步连接路径中启用低延迟选项。
- **构建版本号升级至 4.6.0**：同步更新 CMake 包版本与 Bazel module 版本。

### Fixed

- **强化 PostgreSQL 协议错误边界与连接复用**：修复 extended query 编码错误掩盖、异步协议错误关闭、并发 connect/close 状态污染、ErrorResponse drain 和缺少 RowDescription 等问题。

### Docs

- **补齐 PostgreSQL 模块文档与构建说明**：新增 C/C++ 快速开始、架构、API、使用、示例、性能、高级主题和常见问题文档，并在模块列表、构建开关与布局校验脚本中注册 PostgreSQL。

## [v4.5.1] - 2026-08-08

### Added

- **扩展 `HttpWriter` 参数类别与所有权接口**：为 HTTP 请求和响应新增右值发送重载，TCP 路径在启动发送前将 body 转移到 writer 自有存储；响应头和请求头同时支持左值与右值调用，并在返回异步操作前保存序列化结果。
- **补齐 writer 边界回归与布局压测**：新增参数类别、`std::expected<bool, HttpError>` 返回类型、左值响应 body 保留、右值请求 body 转移和 header 序列化覆盖；HTTPS 用例扩展右值请求与左值 header 编译检查，HTTP writer 压测增加左值/右值布局场景。

### Changed

- **明确 HTTP 异步读写结果与生命周期契约**：公开 Doxygen 统一说明 `co_await` 结果为 `std::expected<bool, HttpError>`；左值响应发送保留调用方 body，右值调用显式转移所有权。
- **构建版本号升级至 4.5.1**：同步更新 `CMakeLists.txt` 与 `MODULE.bazel`，对齐 CMake 包版本与 Bazel 模块版本。

### Docs

- **精简并统一工程准则**：同步收敛 `AGENTS.md` 与 `CLAUDE.md`，明确最小端到端交付、模块边界、依赖复用、长期架构决策及不保留向后兼容的要求，同时保留 TDD、显式错误传播和返回值处理约束。

## [v4.5.0] - 2026-08-07

### Chore

- **清理本地性能产物的版本跟踪**：移除 `docs/optimization/` 与跨平台网络基准报告的 Git 跟踪，保留本地文件；忽略根目录任务报告、临时部署脚本及 Python 缓存，避免它们再次进入提交。
- **清理本地任务与部署产物**：删除根目录旧工作流计划、任务日志、状态监控及部署脚本，避免一次性操作材料继续作为项目交付物保留。
- **停止跟踪本机性能结果目录**：将 `benchmark-results/` 及其全部历史结果移出 Git 跟踪并加入忽略规则，保留本地文件供复跑和分析使用。

### Changed

- **构建版本号升级至 4.5.0**：同步更新 `CMakeLists.txt` 与 `MODULE.bazel`，对齐 CMake 包版本与 Bazel 模块版本。
- **重构 C Channel ABI 与构建入口**：C API 默认启用；公开头按 `mpmc` / `mpsc` / `spsc` 与 `bounded` / `unbounded` 组织，统一 `C_ChannelMessage`、结果码和错误字符串；无界 MPMC/MPSC 增加线程专属 producer token，MPMC 同时提供 consumer token，以避免稳态路径查询共享库 TLS 缓存。
- **优化并发队列热路径与退役块扫描**：`spsc::BoundedChannel` 在 Linux 支持 process-wide membarrier 时，以首次 waiter 注册的冷路径重屏障换取 `kReady` / `kEmpty` 的 release 发布，并在不支持的平台保留原 `seq_cst` 路径；`mpmc::UnboundedChannel` 改为逆序检查退役 block，从忙碌尾部更早结束扫描，降低回收拒绝路径的尾延迟。
- **优化 MPSC producer 独占数据面**：无界通道移除逐 slot `ready` 原子，改由 producer 通过累计 `published` tail 原子发布单条或整批消息，consumer 缓存已观察位置并按固定配额轮询 stream；bounded 通道新增固定 producer 数构造、独占 `ProducerToken` 和分片 SPSC ring，直接发送在该模式下显式返回 `kNotReady`；paired benchmark 与回归测试统一验证每 producer FIFO、checksum、关闭排空和固定容量口径。
- **扩展 MPSC paired 基准的消费模式**：C++ 与 Rust 对照程序统一支持 `single` / `batch` 消费模式，runner 增加消费模式参数、结果字段和批量上限校验，便于区分单条轮询与批量排空的吞吐口径。
- **补齐 bounded MPSC 无分配批量排空接口**：`BoundedChannel<T>` 新增 `drainTo()`，复用调用方 vector 的 spare capacity，整批推进 head 并统一探测发送 waiter；同步补充 FIFO、容量边界、并发 close 和 waiter 唤醒回归测试。
- **修复 MPMC 无界通道 token 换块瞬时失败**：token 缓存块失效时同时校验 tail position 与 tail block anchor，避免消费者回收旧块导致的短暂竞态被误报为发送失败。
- **校正并发通道基准口径与对照标识**：MPSC 吞吐、prefetch 和 C++/Rust paired runner 统一从 2P1C 起测，移除会退化为 SPSC 的 1P1C 默认场景；精简旧 MPSC 综合基准，只保留多生产者吞吐、正确性与压力覆盖，并在 MPMC Rust 输出中记录固定的 Crossbeam 实现版本。
- **模板化 RingBuffer 容量并重命名 typed SPSC 实现**：`RingBuffer` 增加编译期容量参数，固定容量默认值为 4096，动态容量必须显式使用 `std::dynamic_extent`；新增容量 concept 和 Mmap 固定容量校验。typed SPSC 实现重命名为 `type_ring_buffer.hpp`，并移除冗余容量状态。
- **优化 bounded SPSC 批处理数据面**：`Ring::split()` producer/consumer 独占本地 cursor，缓存对端 cursor，并将索引发布与回收收敛为每批一次；trivial 类型的环绕批处理使用两段 `memcpy`，减少逐元素原子访问和复制开销。
- **统一底层 Ring 读写接口**：byte `RingBuffer`、`TypeRingBuffer<T>` 及 split endpoint 统一采用 `tryWrite` / `tryRead` 与 `tryWriteBatch` / `tryReadBatch` 命名，移除旧 `write` / `read`、`trySend` / `tryRecv` 接口；Channel 层继续保留 `send` / `recv` 语义。

### Removed

- **回退未成熟的 MPSC 统一工厂 API**：删除 `channel_factory.h` 及其示例和专项测试，避免把存在已知吞吐策略线程局部 producer 生命周期问题的包装层作为稳定公开入口；调用方继续直接选择已有的具体通道类型。
- **移除旧 C Channel 平面 API**：删除 `bounded_channel_c`、`mpsc_channel_c`、`unsafe_channel_c` 与 `channel_c` 的旧头、源、测试、示例和基准，避免拓扑语义不清的兼容入口继续被安装。

### Added

- **补齐并发队列优化回归覆盖**：新增 Linux 非对称内存屏障能力、SPSC close-during-publish 与 MPMC 单次发布唤醒测试；`spsc-paired` 增加 `BoundedChannel` 内部回归 case，`b25` 增加退役 block 正序/逆序扫描尾延迟对照。
- **新增 bounded MPSC per-producer ring 模式**：`BoundedChannel(capacity, producerCount)` 将总容量静态分配到 producer 独占的 SPSC ring，通过 move-only `ProducerToken` 和 token 版 `trySend()` 消除发送热路径的共享 tail CAS；唯一 consumer 按固定配额公平轮询各 ring，旧单参数共享 ring 构造和 API 保持兼容，并补齐无效 topology、容量边界、关闭排空、异步发送拒绝与并发 FIFO 回归覆盖。
- **新增全量验证回归覆盖**：补充 io_uring `connect(EISCONN)`、benchmark 测量合同与 `CompletionLatch` 生命周期测试，并扩展 Mongo replica set 单 seed 发现、读偏好、部分 seed 故障和 setName 不匹配集成场景。
- **新增 SPSC 专用数据面与异步通道**：`galay-utils` 提供运行时容量 `SpscRingBuffer<T>` 与成员内持槽位的 `StaticSpscRingBuffer<T, N>`；`galay-kernel` 在两个公开头中提供 `Ring` / `StaticRing`、约 4 KiB 分块复用的 `UnboundedQueue`，以及支持 move-only、批量收发、调用方缓冲区与 timeout 的 `BoundedChannel<T, N>` / `UnboundedChannel<T>`。`BoundedChannel` 另提供 close/drain；动态 ring 与无界分块的构造或扩容失败通过显式错误或布尔结果返回。
- **补齐 SPSC 正确性与跨语言性能验证**：新增 ring 核心、无界跨块复用、窄游标回绕、异步 timeout 竞争、非法容量/OOM、安装消费和最终 drain 回归测试；新增严格 1P1C paired runner，以相同 `uint64_t` 序列、容量、yield 退避、FIFO/数量/checksum 门禁和 ABBA 配对样本对照 Rust Crossbeam，并输出 bootstrap 95% 置信区间、CV、原始样本与二进制哈希。
- **扩展 SPSC paired 批处理对照**：C++ 与 Rust 同步新增 `batch_unbounded` 参考 case，schema 升级到 v4，并统一输出 QPS p50/p99、CV、bootstrap 95% CI、retry ratio 及正确性、稳定性和公平性门禁；默认 CV 阈值调整为 25%。
- **新增高性能有界 MPMC 异步通道**：`galay::mpmc::BoundedChannel<T>` 基于固定容量 Vyukov ring 提供线程安全的 `trySend()` / `tryRecv()`、协程 `send()` / `recv()` / `recvBatch()`、超时、关闭唤醒和 move-only 元素支持；关闭位与 reservation cursor 共用同一 `tail` 原子，保证 close 前已取得的 reservation 完成发布并排空后才返回 `kClosed`。Apple AArch64 竞争退避使用 `isb` CPU hint，CAS miss 在当前调用内保持用户态重试。
- **新增 MPMC 无界异步通道**：`galay::mpmc::UnboundedChannel<T>` 提供显式 producer/consumer token、默认线程本地 producer 缓存、单条与批量收发、异步接收、超时及 close/drain；producer 通过 0/1 SC active publication 与 close 建立全序，接收方仅在全部 producer 静止且二次 dequeue 仍为空时返回 `kClosed`。
- **补齐 MPMC 正确性与跨语言性能验证**：新增容量边界、关闭排空、异步唤醒、timeout 竞争、move-only、producer publication 线性化及无界队列两波跨 block 复用测试；新增独立进程 paired runner，严格统一 2P2C / 4P4C、8 字节单调 payload、yield backoff、完整 checksum/drain，每组至少采集 15 对交替样本并输出 bootstrap 95% CI，在 macOS 仅接受 `perf-class-only` 线程放置。Rust 对照仅保留 Crossbeam `ArrayQueue` 与 `crossbeam-channel`，旧的单消费者结果不再参与 MPMC 结论。
- **归档并发通道原始性能证据**：新增 per-producer MPMC 本机与腾讯 Linux 的 2P2C/4P4C 对照样本，以及 SPSC v4 baseline、endpoint split、批量无界参考和最终矩阵的 CSV/JSON 结果，保留通过与未通过门禁的原始记录供后续复核。
- **新增完整 Channel family C ABI**：为 SPSC、MPSC、MPMC 分别提供有界/无界通道，支持创建/销毁、同步单条与批量收发、C coroutine 超时等待、关闭和容量状态查询；补齐 family 边界测试、安装头验证和 1P1C/4P1C/4P4C 基准。Linux 24 字节消息的 MPMC 4P4C token 路径中位吞吐为约 53.43M msg/s，较默认路径约 9.88M msg/s 提升约 5.2 倍。
- **新增 MPSC 专用有界与无界通道**：`galay::mpsc::BoundedChannel<T>` 使用多生产者 tail CAS 与单消费者 head；`galay::mpsc::UnboundedChannel<T>` 使用每 producer 独占的分块 SPSC 流、token/TLS 流缓存和高水位复用，单消费者稳态路径不做 cursor CAS/RMW；配套 close/drain、timeout、move-only、批量收发与边界/竞态测试。
- **新增 MPSC C++/Rust 成对性能验证入口**：提供同 workload 的 bounded/unbounded 1P1C–8P1C C++ 与 Crossbeam 程序、校准/交替采样 runner、FIFO/checksum/计数门禁、bootstrap 95% 置信区间与原始证据输出。

### Changed

- **统一 SPSC API 注释与跨语言性能结论口径**：`spsc` 有界/无界通道的公开函数注释对齐 `galay/kernel/async` 的 Doxygen 风格，补齐参数、返回值、并发与生命周期约束；paired benchmark 明确区分 raw/batch bounded 与非等价 unbounded 对照，保存 Linux 1P1C 原始样本、CV、bootstrap 95% CI 和门禁结果，不再以单一场景宣称全面超过 Rust。
- **优化 SPSC 无界通道轮询热路径**：缓存 producer/consumer 单调游标，polling 路径使用 release store，首次启用 waiter 后切换为 RMW 发布握手，并放宽仅由单消费者/生产者拥有的指针与 owner 清理操作的内存序。
- **校正 kernel benchmark 的生产测量口径**：scheduler 场景改为验证 Runtime 对 IO scheduler 的 round-robin 分发与双 scheduler 扩展性，明确 reactor owner-affinity 下不启用 work stealing；UDP 改为固定时长持续压流并分离 measurement window 与 settled loss；RingBuffer 增加编译器可观测 checksum/barrier，区分 mmap 逻辑环绕与 vector 物理环绕，并明确仅代表单线程热缓存内存微基准。
- **完善跨平台全量执行矩阵**：Linux/aarch64 对依赖未实现 stackful context 的 C tests/examples/benchmarks 按源码能力过滤，修正 libuv、自包含 Redis/RPC benchmark、长运行 MPSC benchmark、etcd/Redis 集成脚本和 HTTP/HTTP2 example 资源定位。
- **收敛 SPSC 热路径、存储与公开文件边界**：纯 polling ring 使用单调游标、对端游标缓存和缓存行隔离，成功稳态无 CAS/原子 RMW；无界队列移除逐消息 consumed 原子写并把跨块分配下沉为冷路径。异步 waiter/timeout 控制面与极限吞吐数据面分离，内核实现收敛为 bounded/unbounded 两个公开头，ring 基础设施统一复用 `galay-utils/cache/spsc_ring_buffer.hpp`；编译期容量 specialization 不分配槽位内存。
- **统一异步 I/O 文件与公开类型命名**：C++ 头文件和实现统一改为 `async_aio`、`async_tcp`、`async_udp`、`async_file_watcher`，公开类型改为 `AsyncAio`、`AsyncTcpSocket`、`AsyncUdpSocket`、`AsyncFileWatcher`；C wrapper 同步采用带 `_c` 后缀的新文件名，保留现有 C ABI 函数与句柄名称。
- **异步同步原语归入 async 模块**：`async_mutex` 与 `async_waiter` 从 C++ `concurrency` 和 C `concurrency-c` 目录迁入对应 `async` / `async-c` 目录，并同步更新模块入口、安装边界、源码、文档、测试、示例与 benchmark 引用。
- **收敛 `BoundedChannel` 生产实现与维护文档**：删除 `GALAY_BQ_DIAG_*` 临时编译分支，保留唯一的关闭检查、waiter-aware 和 ring 退避路径；补全公开 API、协程 awaitable、ring 与 waiter helper 的参数、返回值、错误、并发和生命周期注释。
- **优化 `BoundedChannel` C 热路径与压测口径**：成功发送不再重复读取关闭状态，批量和协程路径复用已校验的内部收发函数；吞吐 benchmark 改为完整消息计数、Release 预热/中位数采样和线程局部统计，消除共享原子与 cache-line 伪共享造成的测量偏差。
- **优化 MPMC 数据面与基准隔离能力**：无界队列改为 4096 槽可回收分段结构，使用单调 reservation cursor、块级复用和 token 局部块缓存，发送完成后的 waiter pump 外提为 unlikely 冷函数，避免同步轮询热路径内联完整控制面。B25 与独立 paired runner 可拆分当前分段队列 raw 数据面、token/waiter 通知成本和 moodycamel 默认基线；2P2C 可超过 Crossbeam，但 4P4C 仍落后，因此不保留全面胜出结论。
- **收紧 MPMC 元素异常契约**：Bounded 元素必须不可抛移动构造，Unbounded 元素必须不可抛默认构造、移动构造和移动赋值，复制发送仅对不可抛复制构造类型开放；避免元素操作异常使无界 producer 永久保持 active，或穿过 `noexcept` 完成路径终止进程。
- **Waker 恢复改用 owner scheduler 无分配入口**：`TaskState` 内嵌 resume 链接，compute/epoll/kqueue/io_uring scheduler 统一通过专用 MPSC admission 回到 owner 线程；普通注入与 resume 批次公平轮转，`stop()` 先关闭接纳再由 owner 排空，成功恢复热路径不经历堆分配。
- **统一并发通道命名空间与消费边界**：移除旧 `mpsc_channel.h` / `unsafe_channel.h` / 顶层 `bounded_channel.h`；C ABI 同步迁入 `galay::{mpmc,mpsc,spsc}` 的 topology 专属目录，HTTP/2、RPC、module facade、示例、测试、benchmark 和文档同步迁移。

### Fixed

- **消除 GCC 14 原子 shared_ptr 与 HMAC 静态诊断，并稳定网络回归测试**：HTTP/2 静态文件缓存、RPC endpoint 快照和取消回调链迁移到 `std::atomic<std::shared_ptr<T>>` 成员 API；HMAC-SHA256 改为分段哈希，避免按输入长度拼接临时缓冲区触发 `stringop-overflow`；C TCP connect timeout 固定使用 RFC 5737 文档地址，sequence duplex split 测试改为批量 drain peer buffer，避免低效逐字节读取导致的间歇超时。
- **修正 C socket 创建错误与受限环境测试语义**：TCP C API 将底层 socket 创建失败映射为 `C_TcpSocketIOFailed`；6 个依赖本地 socket 的 CTest 仅在独立探测到 `EPERM` / `EACCES` 时跳过，其他异常仍保留失败信号。

- **修复跨后端与协议正确性问题**：io_uring connect 将 `EISCONN` 视为已连接，benchmark `CompletionLatch` 在报告完成前等待最后 arrival 退出同步对象，C UDP bridge 收敛 timeout/cancel 与 IO completion 竞争；同步 Mongo 支持 replica set 发现和读偏好选择，异步 Mongo 对未支持拓扑显式报错；MySQL `caching_sha2_password` 改用协议要求的 RSA OAEP-SHA1，MurmurHash3 改用 `memcpy` 消除未对齐读取 UB。
- **修复全量测试中的返回值、并发与资源边界**：UDP benchmark、RingBuffer/readv 测试、timer 并发测试和 channel namespace 测试显式处理关键调度、socket option、计时器与 token 结果；测试 stdout 写入串行化，避免并行日志数据竞争。
- **修复 SPSC 跨块与异步完成竞态**：修复无界队列跨块越界和回收链 double-free、有界 timeout 最终检查竞态、过期 timer 立即通知误唤醒，以及 benchmark 在 producer 完成后单次空读便退出造成的潜在伪失败；consumer 现在按预期数量完成最终 drain。
- **修复全量构建中的 RPC etcd 注册变量重定义**：区分服务注册与 endpoint 注册的局部结果变量，消除两个测试/压力基准目标在同一作用域内重复声明导致的编译失败。
- **修复 channel timeout 完成竞争与提前恢复风险**：新增延迟唤醒门和事务式完成状态机，使 timeout 与破坏性 enqueue/dequeue 只产生一个完成者；完成事件在 `await_suspend` 发布结束前只记录 pending，避免协程提前恢复并销毁仍在访问的 awaiter/channel。
- **修复 HTTP/2 间歇 coredump**：epoll/kqueue reactor 改为持有稳定 registration entry，`IOController` 移动时通过反向 owner 槽原位重绑，避免晚到事件访问 moved-from `SslSocket` 中已释放的 controller；事件分发热路径不新增锁、原子、查表或分配。
- **修复 MPSC waiter/close 与发送失败处理**：vector batch waiter 在 arming 窗口改用无分配发布检查，避免分配失败遗留 arming phase；HTTP/2 出站队列、benchmark 与示例完整检查 `send` / `sendBatch` / scheduler 返回值，失败时显式关闭连接或标记压测失败。
- **修复 C++23 module 与并行测试契约**：补齐 kernel module prelude 和 `extern "C++"` 声明归属，安装导出支持 kernel BMI，include/import 示例在 GCC 14 Debug module 配置下可编译运行；CTest 对共享 TCP/UDP 测试端口加资源锁，避免 `-j2` 内部争用。

## [v4.4.2] - 2026-07-29

### Added

- **`App::version()` 支持注册版本短选项**：新增可选 `shortName` 参数，内部复用普通 `flag()` 选项注册与查找流程；调用 `version("1.2.3", 'v')` 后同时支持 `-v` / `--version`，未指定短名时继续仅注册 `--version`。
- **新增 CLI 分派压力基准**：覆盖无参数 Usage 输出与版本短选项分派，两条路径各执行 10 万次并校验返回状态。

### Changed

- **空参数调用直接显示帮助**：顶层 `App::run()` 在没有命令行实参时输出 Usage 并返回成功，不再静默执行空回调或先触发必选参数错误。
- **构建版本号升级至 4.4.2**：同步更新 `CMakeLists.txt` 与 `MODULE.bazel`。

### Fixed

- **对齐 RingBuffer 测试与显式错误契约**：零容量测试改为检查 `RingBuffer::create(0)` 返回的 `RingBufferError::kInvalidCapacity`，移除过期异常断言；默认 mmap 后端测试兼容资源创建失败后降级 vector 的一段或两段 iovec 公开语义。

## [v4.4.1] - 2026-07-28

### Changed

- **收敛 `App` 命令行执行入口**：删除仅解析参数的公开 `parseArgs()` 接口，`App` 统一通过 `run()` 负责参数解析、帮助/版本处理、错误输出与命令回调执行；该变更对直接调用 `parseArgs()` 的源码不兼容。
- **构建版本号升级至 4.4.1**：同步更新 `CMakeLists.txt` 与 `MODULE.bazel`。

### Docs

- 同步更新 utils API 参考与使用指南，移除 `parseArgs()` 及手动处理 `CliError` 的示例；相关边界测试与 module import smoke 改为验证唯一 `run()` 入口。

## [v4.4.0] - 2026-07-28

### Added

- **新增类型安全 CLI 声明与解析接口**：`App` / `Cmd` 提供 `opt<T>()`、`flag()`、`pos<T>()`、`sub()` 与 `on()`，支持默认值、必选参数、外部变量绑定、重复参数、候选集合、命名位置参数和多级子命令；数值转换与解析错误统一通过 `std::expected` 显式传播，不再依赖异常。
- **补齐现代命令行语义**：支持 `--opt=value`、`-o value`、`-ovalue`、短选项合并、`--no-flag`、`--` 终止符、帮助/版本正常终止与可重复解析；父子命令必选校验、位置参数和帮助输出顺序均由新增边界测试覆盖。

### Changed

- **拆分 CLI 公开头文件边界**：将原集中在 `app/app.hpp` 的实现拆分为 `error.hpp`、`value.hpp`、`arg.hpp`、`positional.hpp`、`cmd.hpp` 与聚合入口 `app.hpp`，并同步 module prelude 所需标准库头。
- **替换旧 CLI 公开接口**：移除 `ArgType`、`ArgValue`、`Arg`、`addArg()`、`getAs()` 等旧接口，统一迁移到编译期类型确定的 `Opt<T>` / `Positional<T>` API；该变化对直接使用旧接口的调用方不兼容。
- **构建版本号升级至 4.4.0**：同步更新 `CMakeLists.txt` 与 `MODULE.bazel`。

### Docs

- 更新 utils API 参考与使用指南，补充类型安全 CLI、手动处理 `CliError`、变量绑定和子命令解析示例。

## [v4.3.0] - 2026-07-20

### Changed

- **协程客户端 awaitable/池实现下沉 details**：galay-etcd / galay-mysql / galay-redis 三个异步客户端把 awaitable 与池 awaitable 的实现从主 `client.{h,cc}` / `conn_pool.{h,cc}` 迁入新增的 `details/awaitable.{h,inl}` 与 `details/pool_awaitable.{h,inl}`，公开头/源大幅瘦身（mysql `client.cc` 净减约 2000 行），主头文件只保留接口与类型声明。
- **HTTP/2 与 RPC 客户端 awaitable 边界统一**：将 `CaptureSchedulerAwaitable`、`H2cUpgradeAwaitable`、`RecvRpcResponseChainAwaitable` 及 RPC 响应读取状态迁入各模块 `details/*_awaitable.{h,inl}`；公开 client 头仅保留前置声明、接口与 details include，并保留任意 `Strategy` / `SocketType` 模板实例化能力。
- **EtcdClusterClient 重构为无锁 EtcdClient 池**：移除原 cluster wrapper 的 `put/get/del/grantLease/keepAliveOnce/pipeline` 等逐请求方法与内置重试/健康探测循环，改为为每个 endpoint 预建固定数量 `EtcdClient`、通过 `tryAcquire()` 返回 move-only RAII 租约 `EtcdClientLease` 的无锁空闲队列模型，并提供 `acquireConnected()` / `withClient()` 高阶入口；租约析构或 `release()` 归还连接，池空返回新增 `EtcdErrorType::PoolExhausted`。
- **galay-mcp 命名空间统一为 C++17 形式**：15 个 mcp 头/源由旧式嵌套 `namespace galay { namespace mcp {` 改为 `namespace galay::mcp {`，不改任何符号名。
- **池 state 缓存行对齐**：etcd cluster 池状态字段与 redis 连接池 `IdleShard` 按 `alignas(64)` 对齐，降低多线程取还路径的伪共享。

### Added

- **cluster 连接复用配置与池便捷 API**：`EtcdProductionConfig` 新增 `connections_per_endpoint` 字段，`EtcdClusterClientBuilder` 新增 `connectionsPerEndpoint()`；mysql / redis 连接池补齐 `LeaseAwaitable` 等高阶便捷 awaitable。
- **新增 cluster 连接复用 benchmark / 测试 / 示例**：`b6_cluster_connection_reuse`、`t18_cluster_connection_reuse`、`t19_pool_convenience` 与 `e3_client_pool`（import + include 两种形式）覆盖无锁池取还吞吐、池空返回 `PoolExhausted`、租约析构归还、多线程并发安全与池 move 后仍可用等契约。

### Fixed

- **修复 h2c 客户端测试的 listener 启动竞态与错误漏检**：`H2cServer` 新增无锁 `isReady()`，仅在 listener 完成 bind/listen 后报告就绪；`http2.h2ccl` 改为有界等待可观测 ready 状态，并完整处理 connect/shutdown 的 Task 外层与业务内层 `std::expected` 错误。

### Docs

- **更新 etcd 模块文档**：同步架构设计、API 参考、使用指南、示例代码、性能测试与常见问题；新增 `docs/cpp/modules/etcd/refactor-plan.md` 重构执行文档。

## [v4.2.1] - 2026-07-15

### Added

- **新增 Debug 构建开关**：`cmake/option.cmake` 增加 `GALAY_BUILD_DEBUG`，默认关闭；单配置生成器在未显式选择其他非 Debug 构建类型时默认使用 `Release`，开启后切换为 `Debug`。多配置生成器同步设置默认构建配置，并保留通过 `--config` 显式选择配置的标准行为。

### Changed

- **对齐 preset 与配置测试**：`developer-full`、`consumer-minimal` 和 `linux-perf` 通过 `GALAY_BUILD_DEBUG=ON` 保持开发期 Debug 语义，`linux-perf-release` 显式关闭该开关并继续保留 `RelWithDebInfo` 与 frame pointer 配置；新增 `config.build_type_option`，覆盖默认 Release、显式 Debug 与显式 `RelWithDebInfo` 三条配置路径，tracing 配置测试同步改用新开关。

## [v4.2.0] - 2026-07-14

### Added

- **新增 kqueue READ 常驻与注册 batch 边界测试**：增加 `kernel.kqueue_persistent_read` 与 `kernel.kqueue_registration_batch_source`，覆盖 recv/readv 完成后保留 READ 兴趣、send/writev 完成后解除 WRITE 兴趣，以及简单 awaitable 变更进入 pending batch 的源码约束。
- **新增同 wire 的 libuv TCP/UDP echo 基线**：增加可选 `benchmark_c_kernel_libuv_echo_server`，通过 pkg-config 探测 libuv，并以单事件循环、相同 Galay client/wire workload 输出连接、吞吐与错误计数，支持在 kqueue / epoll 上进行可审计的同后端探针。
- **归档 2026-07-12 跨协议 fresh benchmark 证据**：新增 kernel、HTTP、HTTP2、WS、SSL、MCP 与 RPC 的 CSV/TXT 原始记录，明确编译器、后端、协议形态、正确性门禁、blocked 原因及“仅基线/不参与排名”等状态。
- **新增 RPC 服务器错误边界测试与注册压力 benchmark**：覆盖无 `shared_ptr` 注册表面、重复/容量耗尽错误、bind 失败同步返回及 stopped 状态；压力基准对 unary/stream 注册执行 128 万次验证，成功路径保持零堆分配。
- **io_uring 支持 UDP multishot recvmsg**：`IOUringReactor` 新增基于 `IORING_OP_RECVMSG_MULTISHOT` + provided buffer ring 的 UDP 数据报接收路径，运行时探测内核（≥6.0）与 liburing 能力，能力不足时回退兼容 one-shot recvmsg；新增独立 UDP buffer group（`kRecvFromBufferGroup=1`，单缓冲覆盖最大 UDP payload 与 recvmsg 元数据），并通过 `m_recvmsg_multishot_confirmed` 区分真正的能力缺失与运行期 `EINVAL`。
- **epoll 支持持久 READ 兴趣**：`EpollReactor` 为 recv/readv 引入 `armPersistentRead`，跨 awaitable 持久保留 `EPOLLIN`，配合注册前非阻塞乐观读消除重复 `epoll_ctl`；WS 固定口径下 `epoll_ctl` 由 7,022 降至 36，吞吐提升 3.86%。
- **新增 UDP multishot 与 epoll 持久读回归测试**：`kernel.iouudp_multishot(_src)` 覆盖能力门控、recvmsg 元数据解析、one-shot 回退、截断丢余量与多源端口回填；`kernel.epoll_persistent_read(_source)` 覆盖 recv/readv 完成后保留 READ 兴趣与解除语义。
- **新增跨协议竞品基准对照目标与脚本**：benchmark 通过 pkg-config 探测并构建 `libmysqlclient` / `hiredis` 对照压测目标；新增 etcd/etcdctl、MySQL/libmysqlclient+mysqlslap、Redis/hiredis+官方 redis-benchmark+连接池自对照、以及 UDP/WS 传输（libuv / libwebsockets）固定口径对比脚本。

### Changed

- **优化 kqueue 稳态注册与多 fd 批量提交**：`IOController` 新增简单槽位 armed mask，recv/readv 的 `EVFILT_READ` 完成后常驻，send/writev 的 `EVFILT_WRITE` 仍按需 arm/disarm；简单 awaitable 的 kevent 变更进入 `m_pending_changes`，在 poll 边界或 32 项阈值统一提交，并与 sequence 兴趣位取并集避免误删。macOS 32 连接 / 1024B / 5s 中位吞吐由 `156,267 QPS` 提升至 `172,594 QPS`，约提升 `10.45%`。
- **收敛 benchmark 公平性与可复现参数**：MCP benchmark 支持请求数参数并改用单调时钟；kernel TCP client 移除事件循环线程上的阻塞起跑门，UDP server 支持端口参数；SSL 吞吐与 steady-state 场景固定 TLS 1.3 AES-128-GCM ciphersuite并处理配置失败。
- **明确 HTTP2/RPC 竞品对照边界**：h2load 脚本按工具能力启用 histogram，缺失时显式标记 percentile unavailable，并将 nghttpd echo 降级为互操作参考而非排名对象；RPC 脚本支持外部 build/result 目录，区分 network 与 in-process 场景，仅允许相同自定义 wire 的 fixture 参与排名，gRPC 仅作为不同协议 sidecar 状态记录。
- **Redis 异步客户端吞吐计时改用双精度毫秒**：`b1_async_client_throughput` 的压测时长由整型毫秒截断改为 `duration<double, std::milli>`，避免短样本 QPS 的量化误差。

### Fixed

- **修复 Apple libc++ 的 atomic shared_ptr 构建兼容与 kqueue 清理错误可观测性**：RPC cancellation 回调链、endpoint 快照与 HTTP/2 静态文件 body cache 由 `std::atomic<std::shared_ptr<T>>` 改为普通 `shared_ptr` + shared_ptr 原子自由函数，保留并发读取期间的引用计数生命周期；kqueue 路径同步处理 `kevent` / `close` 结果，并在 remove/close 时丢弃尚未提交的变更。
- **RPC 服务器注册与启动改为显式错误传播**：`RpcServer` / `RpcStreamServer` 使用借用的 `RpcService&` 和固定 64 槽开放寻址表，移除注册所需的 `shared_ptr` 控制块与容器分配；注册返回 `std::expected<void, RpcError>`，显式报告空名称、重复、启动后注册和容量耗尽。
- **RPC 启动成功语义对齐监听就绪**：`start()` 改为 `std::expected<void, RpcError>`，依次检查 runtime、socket、选项、bind、listen 与 accept-loop 调度，只有监听完成后才设置 running；同步更新 unary/stream 测试、benchmark、include/import 示例及 API 文档以处理所有返回值。

### Docs

- **补齐跨平台与全模块竞品性能文档**：新增 `docs/cpp/cross_platform_network_benchmark_2026-07-13.md` 跨平台 C/C++ 网络竞品对比，更新 etcd/http2/kernel/mongo/mysql/redis/rpc/ssl/tracing/ws 各模块性能测试文档，归档 UDP multishot 优化、epoll 持久读与各竞品对照的原始 CSV、图表与 raw 数据；`docs/machine_config.md` 追加 2026-07-13 全模块对比执行快照。
- **记录 WS 竞品依赖**：跨平台 WebSocket 明文 echo 竞品基准使用 libwebsockets 4.5.8；源码包不再随仓库分发，复现时请从官方源码获取并校验 SHA-256 `b6ade658f4af3a823d0dc806ae5ef0623f0f4f5e2aeb895a0f77c4783840c30e`。

## [v4.1.0] - 2026-07-10

### Changed

- **Linux 性能构建与同机压测口径落地**：新增 `linux-perf-release` CMake preset，使用 `RelWithDebInfo`、`-O2` 与 frame pointer 构建全模块 benchmark；在 Tencent 4C4G Linux 上补跑 clean `HEAD` baseline 与当前快照 5 轮同 workload 压测，记录 HTTP static、HTTP2 static、route match、writer layout、sendfile、utils、Redis pool 与 RPC cancel notify 的可比结果，并确认 current 构建 warning 为 0。
- **HTTP/1 与 HTTP/2 静态文件链路异步化**：HTTP MEMORY 静态文件读取改为 blocking executor + `AsyncWaiter` 挂起等待，HTTP server root task 显式绑定 runtime；HTTP/2 静态文件 cache 提升为 server 级共享缓存，cache miss 通过 blocking worker 读取并回投 frame，避免事件循环同步读文件。
- **Redis pool 与 RPC 取消通知热路径优化**：Redis async pool 收敛 acquire/release 并发状态、等待队列与计数器更新，减少跨线程竞争；RPC pending cancel 从每 call watcher/扫描改为 cancellation token callback 直接通知 pending waiter，降低取消路径资源放大。
- **HTTP route / writer 与 utils 热路径分配优化**：HTTP 路由匹配改用 `string_view` 段扫描和小型连续 route params，兼容 `routeParams()` 懒加载 map；HTTP writer TCP layout 复用固定 iovec cursor，SSL 合并路径复用成员 buffer；LRU 热 key 访问改为惰性刷新过期节点，ConsistentHash 原子快照读写改用更弱但足够的 acquire/release/relaxed 内存序。
- **SSL 引擎 BIO 接口改为 std::expected 显式错误传播**：`SslEngine::feedEncryptedInput` / `extractEncryptedOutput` 由返回 `int`（-1 表示错误）改为 `std::expected<size_t, SslError>`，新增 `SslErrorCode::kBufferTooLarge` 表达缓冲区超过 `INT_MAX` 的失败原因，并经 `SslError::fromOpenSSL` 保留 OpenSSL 错误链；C 包装 `ssl.cc` 与 C++ awaitable 同步消费新的 expected 返回，移除原先的哨兵 `int` 错误判断（遵循错误必须经返回值显式传播的约定）。
- **SSL 状态机错误映射收敛为 `mapSslError` 约定并加编译期约束**：`SslStateMachineAwaitable` 新增 `ssl_error_expected` / `ssl_error_mappable_expected` 类型 trait 与 `HasSslErrorMapper` concept，通过 `static_assert` 强制 `result_type` 必须是可直接承载 `SslError`、或经 `mapSslError` 映射的 `std::expected`；新增 `makeUnexpected()` 集中错误构造，移除原先命中不可表达错误时的 `std::abort()` 兜底，统一返回 `kUnknown`。HTTP / HTTP2 / Redis / WS 各 SSL 状态机补齐 `mapSslError(SslError)` 映射入口。
- **RESP double 解析改 `strtod` 去异常**：`redis_protocol.cc` 的 double 帧解析由 `std::stod`（throw）改为 `std::strtod` + errno / 长度 / 溢出校验（限制文本长度上限），超范围或格式非法时显式返回 `ParseError::InvalidFormat`，移除协议解析路径上的异常控制流。
- **mvcc / Transaction 禁用拷贝与移动**：`VersionedValue` 显式 default move、delete copy；`Mvcc` / `Transaction` 因持有 `shared_mutex` / 引用而禁用拷贝与移动，消除隐式误拷贝风险，延续对象所有权契约收敛。
- **C++ 对象所有权契约收敛为 move-only + 显式 clone**：覆盖 kernel / utils / HTTP / HTTP2 / WS / RPC / Redis / MySQL / Mongo / Etcd / MCP / SSL / tracing 等模块，非平凡状态对象禁用隐式拷贝，保留显式移动，并通过 `clone()` 暴露可审计的深拷贝入口；借用 payload / buffer 视图在 clone 时物化为独立自有存储，避免隐藏浅拷贝和生命周期悬空。
- **RingBuffer 模板化支持后端策略选择**：`RingBuffer` 新增 `RingBufferBackendStrategy::{Mmap, Vector, Auto}` 模板参数，默认使用 `Mmap` 后端以提供跨环绕边界的单段连续 span/iovec 视图；`Vector` 保留原有双段环绕行为，`Auto` 按容量选择后端。
- **协议客户端传播 RingBuffer 后端策略**：Redis / MySQL / RPC / HTTP2 / HTTP / WS / Mongo 等持有 RingBuffer 的连接、客户端、awaitable 与测试/示例/benchmark 类型补齐模板参数，默认保持 `RingBufferBackendStrategy::Mmap`，并保留显式 `Vector` 实例化覆盖。
- **全模块结构体字段重排以优化内存布局**：对 kernel / http / http2 / ws / rpc / mcp / redis / mysql / mongo / etcd / ssl / tracing / utils 及全部 C ABI 模块（`src/c/galay-*-c`）中的 struct / class 成员按访问热点与尺寸重排，把分散的小尺寸标量、指针与 bool 收敛到更紧凑的位置以减少 padding、提升缓存命中率；同步更新聚合初始化 `{...}` 顺序与构造初始化列表顺序以匹配新声明顺序（消除 `-Wreorder`）。
- **TCP 完成状态位压缩为位域**：`c_coro_tcp_bridge.cc` 的 `CoroTcpOperationBase` 用单个 `uint64_t m_flags` 位标记替代 `m_finished` / `m_complete_accepted` 两个独立 bool，并提供 `finished()` / `completeAccepted()` / `setFinished()` / `setCompleteAccepted()` 访问器，进一步压缩对象尺寸。
- kernel IO 上下文中部分 bool / 枚举状态字段统一改为 `uint64_t` 承载：`ReadvIOContext` / `WritevIOContext` 的 `m_immediate_result`、`FileWatchIOContext` 的 `m_events`、`SequenceAwaitableBase` 的 `m_registered`。

### Added

- **C ABI 补齐 `*_get_error` 错误字符串入口**：为 `galay_etcd` / `galay_rpc` / `galay_coro_ioresult` 错误码新增 `*_get_error()` 约定函数（语义与既有 `*_error_string` 完全一致，覆盖全部枚举值），满足「每个公开 C 错误码枚举都需配套错误字符串获取函数」要求；补齐 `test/c/{etcd,kernel,rpc}` 下 `t6_error_get_error.c` / `t28_coro_ioresult_get_error.c` / `t4_error_get_error.c` 白盒测试。
- **RingBuffer 新增 expected 工厂 `create()`**：`RingBuffer::create(capacity)` 以 `std::expected<RingBuffer, RingBufferError>` 表达容量非法（`kInvalidCapacity`）等可恢复失败，避免在工厂路径用异常表达容量校验失败。
- **新增 SSL 引擎 BIO 边界测试与 benchmark**：`test/cpp/ssl/t15_engine_bio_boundaries.cc` 与 `benchmark/cpp/ssl/b5_engine_bio_boundaries.cc` 覆盖 expected 化后的 BIO 读写边界与空 `wbio` / `rbio` 失败路径、超大缓冲区 `kBufferTooLarge` 分支。
- **benchmark 补 RESP double 解析场景**：`b7_resp_parser_throughput` 新增 double 帧解析吞吐场景与 payload 校验。
- **新增 ownership surface 测试与 clone/move 压力基准**：在 `test/cpp/{etcd,http,http2,kernel,mcp,mongo,mysql,redis,rpc,ssl,tracing,utils,ws}` 下新增 move-only / clone 契约测试，覆盖类型 trait、深拷贝独立性、移动后视图重绑定与注册项所有权；在对应 `benchmark/cpp/*` 模块新增 clone/move ownership pressure 基准，锁定迁移后的复制成本和移动路径行为。
- **utils 新增跨平台进程优先级接口**：`Process` 新增 `priority()` / `setPriority()` 静态方法，POSIX 平台基于 `getpriority` / `setpriority`（nice 值 `[-20,19]`），Windows 平台映射到 priority class；新增 `ProcessPriorityError` 错误枚举与配套的 `processPriorityErrorString()` 错误描述函数，错误经 `std::expected<T, ProcessPriorityError>` 显式传播，errno / `GetLastError` 立即转换为具体错误码（遵循错误显式传播与每个错误码配套错误字符串的约定）。`module_prelude.hpp` 补齐 `<cerrno>` / `<sys/resource.h>` 头，并新增 `test/cpp/utils/t11_platform_process_system.cc` 白盒测试。
- **utils Process 新增 CPU 核心亲和性接口**：`Process` 新增 `cpuAffinity()` / `setCpuAffinity()` 静态方法，Linux 基于 `sched_getaffinity` / `sched_setaffinity`，Windows 基于 process affinity mask，其他平台显式返回 `ProcessAffinityError::Unsupported`；新增 `processAffinityErrorString()`，并补齐边界测试、roundtrip benchmark 与 API/使用文档。

### Fixed

- **修复 Linux io_uring 与 sendfile 进度回归**：Linux io_uring 构建下 `sigpipe_policy` / `sendfile_one_shot_progress` 测试按真实 CQE 入口校验；`SendFileIOContext` 短发送后推进 offset/count 并累计结果，当前 one-shot 8MiB x 8 压测 5 轮均完成，clean `HEAD` baseline 在同 workload 下稳定停在 `65536/8388608`。
- **修复 epoll AIO 与 file watcher 事件处理边界**：AIO completion 收割改为非阻塞处理，file watcher 读取路径循环解析缓冲区内全部 `inotify_event` 并 drain 至 `EAGAIN`，补齐 burst 文件事件和非阻塞源码边界测试。
- **消除 Linux GCC 14 构建 warning**：`RpcEndpointCache` 改用 `std::atomic<std::shared_ptr<...>>` 成员 `load/store`，替换 deprecated shared_ptr atomic free function；MCP HTTP 示例移除 coroutine frame 中无 linkage 本地 lambda 捕获，current 完整增量构建 warning grep 为 0。
- **修复 etcd HTTP 头 token 解析误命中**：`parseHttpHeaders` 的 `transfer-encoding: chunked` 与 `connection: close` 判定由裸子串匹配改为按逗号分词的 `containsAsciiTokenIgnoreCase`，避免 `keep-alive` 等相邻 token 或噪声子串导致的误判；async / sync 两条解析路径同步对齐。
- 修复 move-only 契约迁移后的 C API wrapper、示例与 benchmark 编译边界：Mongo C wrapper 对嵌套 document / array / reply 改为显式 `clone()`，tracing C wrapper 改用 `LogRecord` 构造函数，HTTP / RPC / WS / tracing 示例和吞吐 benchmark 改为移动取值或引用绑定，避免隐式拷贝 move-only 类型。
- 修复 RingBuffer 模板化重构后的回归测试期望：HTTP recv window 与 MySQL multi-result source 测试对齐默认 `Mmap` 单段视图和模板化类型名；C coroutine ResumeToken 测试移除违反 no-exception 契约的抛异常入口用例。
- 恢复 Linux examples/benchmarks 执行矩阵的稳定入口：新增 `scripts/verify_linux_exec_matrix.py` 兼容 shim，转发并重导出 `scripts/common/105_verify_linux_exec_matrix.py`，保持现有脚本测试可 import 旧路径。

## [v4.0.2] - 2026-07-06

### Docs

- 补全 C ABI 模块文档：在 `docs/c/modules/` 下新增 `bridge` / `common` / `utils` 共享层 README，给出源码位置、CMake target / alias、依赖与主要职责，与既有各协议模块文档对齐。
- 更新 `README.md`：模块化构建说明拆分为 C++ 模块（`src/cpp/galay-*`）与 C ABI 模块（`src/c/galay-*-c`），目录树同步区分 `docs/cpp/modules/` 与 `docs/c/modules/`，并补上 C ABI 文档入口指引。

### Removed

- 删除过期文档 `docs/benchmark_plan.md`：其内容已被 v4.0.1 各模块 `05-性能测试.md` 与归档基准数据取代。

## [v4.0.1] - 2026-07-05

### Added

- 新增 galay-framework 开发 skill（`agent/skill/galay-usage/`），作为在 galay 上开发服务端 / 客户端 / 中间件与 C/FFI 的统一入口：`SKILL.md` 给出 Runtime / `Task<T>` / `std::expected` 错误传播心智模型、include 前缀与命名空间、CMake 链接 target、构建开关与平台后端（io_uring / epoll / kqueue）速查及 13 个 C++ 模块 + C ABI 模块地图；`references/cpp-api.md` 汇总 13 个 C++ 模块公开类型与方法签名；`references/c-api.md` 覆盖 C ABI 错误约定、runtime / coro 驱动模型、每模块 handle 与完整 C 示例。
- **全模块新增 TCP_NODELAY 可配置化**：为 etcd / http / http2 / mcp / mysql / redis / rpc / ws 各模块的客户端与服务端配置新增 `tcp_no_delay` 字段（默认开启）与对应 `tcpNoDelay()` builder 方法；连接建立或 accept 后按配置对 socket 启用 `TCP_NODELAY`，选项失败按各模块语义显式传播错误（客户端连接路径回滚并返回失败，服务端 accept 路径记录 WARN 后继续）。新增各模块 `t*_nodelay_config` 白盒测试，通过 `getsockopt` 验证 socket 选项随配置在默认开启与显式关闭两种情况下均正确生效。
- **WS benchmark 支持 TCP_NODELAY 开关与目标 URL 参数**：新增 `benchmark/cpp/ws/ws_benchmark_args.h` 集中解析命令行参数；`b5_ws_server_throughput` 第 3 个、`b7_wss_server_throughput` 第 5 个业务参数控制 server 端 `TCP_NODELAY`（默认开启，传 `off`/`false`/`0` 关闭）；`b6_ws_client_throughput` 第 4 个业务参数指定目标 URL，默认仍为 `ws://127.0.0.1:8080/ws`，便于在 8080 被占用时改用其他端口。
- 新增 `scripts/common/500_install_skill.sh`：把指定 skill 目录以同名方式安装到目标目录，供本地或代理环境复用 galay skill。
- **新增 socket 局部 SIGPIPE 抑制选项**：`HandleOption::handleNoSigPipe()` 在 macOS/BSD 等支持平台上启用 `SO_NOSIGPIPE`，并在 `TcpSocket::openHandle`、`handleAccept` 创建或接收 socket 时默认启用，使写入断连连接返回 `EPIPE` 而非投递 SIGPIPE；不支持该选项的平台为空操作。
- 新增 `test/cpp/kernel/t139_sigpipe_policy.cc`：验证 `Runtime` 构造不修改全局 SIGPIPE 处置、Linux `handleSend` / `handleWritev` 写路径走 `MSG_NOSIGNAL`、支持平台 `TcpSocket::create` 默认启用 `SO_NOSIGPIPE`。
- **全模块性能测试文档与基准数据落地**：为 `kernel` / `http` / `http2` / `ws` / `rpc` / `ssl` / `tracing` / `utils` / `redis` / `mysql` / `mongo` / `etcd` 各模块补全或新建 `05-性能测试.md`，记录可复现的 benchmark target、运行命令与同环境性能对比快照；并在各模块下新增 `benchmark_data/`、`configs/` 归档压测结果（CSV / TXT / SVG / log）与复现配置。
- 新增 `docs/benchmark_plan.md`（全模块性能压测计划：控制变量、指标、环境与分模块场景）与 `docs/machine_config.md`（测试机器硬件与系统配置记录）。
- `scripts/http2/300_http2_h2load_compare.sh` 新增 `--post-echo-best` / `--post-echo-matrix` best-of 矩阵模式：遍历 server 线程数、最大流数与 h2load 线程 / 客户端 / 流数组合，输出 galay 与 nghttpd 的最佳吞吐与配置对比，默认要求 Release 构建并支持 `build-release` 路径回退。
- 新增 `test/scripts/t2_http2_h2load_compare.py`，并在 `test/scripts/CMakeLists.txt` 注册 `scripts.http2_h2load_compare` CTest 用例。
- 新增 `benchmark/cpp/http/b17_static_server_throughput.cc`：HTTP/1.1 静态文件 echo 压测程序，每请求执行 stat+open+read+close 真实磁盘读取，镜像 Apache httpd 静态服务工作量，作为 galay-static vs httpd-static 的公平对比基线（区别于 b1 的内存固定响应）。

### Changed

- **统一 CMake 安装包为单一 `galay` 包**：移除顶层 `CMakeLists.txt` 中按模块生成 `galay-kernel` / `galay-utils` / `galay-http` 等独立 package config 的 foreach，并删除模板 `cmake/galay-module-config.cmake.in`；安装后只在 `lib/cmake/galay` 下导出 `galayConfig.cmake` / `galayConfigVersion.cmake` / `galayTargets.cmake`，外部项目统一通过 `find_package(galay CONFIG REQUIRED)` 后按需链接 `galay::<module>`。同步收紧 install 布局校验（`test/cpp/config/install_include_layout.cmake`、`test/cpp/mysql/package/CMakeLists.txt.in` 与 `package_consumer_smoke.cmake`、`scripts/common/103_verify_module_layout_install_bazel.sh`）强制断言不再安装按模块的 package 目录，`test/cpp/kernel/t94_alignsrc.cc` 改为校验旧模板已移除；并刷新全模块快速开始 / API 参考 / 常见问题文档与 `agent/skill/galay-usage/SKILL.md` 的引入方式（含 CMake target 与 Bazel label 映射表）。
- **重组 `scripts/` 目录**：将原本散落在 `scripts/` 根下的验证与基准脚本按模块迁入 `common/`、`etcd/`、`http2/`、`mongo/`、`mysql/`、`redis/`、`rpc/` 子目录，并统一加 `1xx`/`2xx`/`3xx`/`4xx`/`5xx` 数字前缀，以稳定执行顺序并按域归类。
- **重组 `agent/skill/` 目录**：将顶层 `SKILL.md` 与 `references/` 迁入 `agent/skill/galay-usage/` 子目录，使 skill 以命名目录形式承载，便于安装与复用。
- **构建开关默认收敛**：`cmake/option.cmake` 将 `BUILD_TESTING`、`GALAY_BUILD_EXAMPLES`、`GALAY_BUILD_BENCHMARKS` 默认值由 `ON` 改为 `OFF`，使测试 / 示例 / 基准目标改为按需开启，避免默认全量构建。
- **kernel 写路径改用局部 SIGPIPE 抑制**：`handleWritev` 由 `writev()` 改为 `sendmsg()` 并携带 `MSG_NOSIGNAL`，与 `handleSend` / `handleSendTo` 对齐；框架不再依赖全局 SIGPIPE 处置，向断连 socket 写入时返回 `EPIPE` 而非投递 SIGPIPE。
- **socket 选项失败的清理路径不再静默 `close`**：`TcpSocket::openHandle` 与 `handleAccept` 在 `handleNoSigPipe` / IPv6-only 等选项失败时检查 `close()` 返回值，失败时显式上报 `kDisconnectError`，避免错误被吞掉。
- 构建版本号对齐 git tag：`CMakeLists.txt` 的 `project(galay VERSION ...)` 与 `MODULE.bazel` 的 `module(... version = ...)` 自 `4.0.0` 升至 `4.0.1`。

### Fixed

- 修复 HTTP server 路由参数丢失：`HttpServer` 在通过 `m_router->findHandler(method, uri)` 匹配路由后，未将解析出的路径参数回填到 `request`，导致业务 handler 始终拿不到 `/users/:id` 这类路径参数；现已在路由命中后立即 `request.setRouteParams(std::move(params))`，使 handler 能正确读取路由参数。

### Removed

- 清理被新 skill 取代的过期文档：`docs/c-abi-encapsulation-optimization.md`、`docs/cpp-modules-optimization.md`、`docs/naming-and-cmake-optimization.md`、`docs/rust-ffi-zero-overhead-guide.md`、`docs/文档审查报告.md`、`docs/README.md`，以及仅停留在 v3.0.0 的旧 `docs/release_note.md`（自本次起按发版节重建）。

### Docs

- 刷新 `docs/cpp/modules/ws/05-性能测试.md`：补做 WS echo 同类竞品实测对比（`gorilla/websocket v1.5.3`，1000 连接 / 30s / 1KB payload），归档原始日志（`benchmark_data/raw/`）、竞品 fixture（`gorilla_echo_server_2026_07_04/`）与汇总 CSV，并补充 server `TCP_NODELAY` 开关与 client 目标 URL 参数用法。
- 同步更新 `CHANGELOG.md` 历史版本节、`benchmark/cpp/rpc/README.md`、`docs/cpp/modules/http2/05-性能测试.md`、`docs/cpp/modules/rpc/performance-comparison.md` 与 `test/cpp/mysql/t12_auth_plugins.cc` 中引用的脚本路径，指向重组后的新位置。
- 刷新 HTTP / HTTP2 性能测试报告与基准数据：更新 `docs/cpp/modules/http/05-性能测试.md`、`docs/cpp/modules/http2/05-性能测试.md` 及对应 `benchmark_data/`（http11 同语言对比、h2load post-echo 对比 CSV/TXT、post-echo 吞吐与延迟 SVG 图表）。

## [v4.0.0] - 2026-07-02

### Added

- 新增 C ABI 封装约定落地：`C_IOResultCode` 诊断字符串和 `galay_status_t` 映射 helper，补齐 EOF/Timeout/Cancelled 通用状态码，并新增 `galay_iovec_t` 作为 public C ABI scatter/gather buffer 类型。
- 新增 Linux examples/benchmarks 全量执行矩阵脚本 `scripts/common/105_verify_linux_exec_matrix.py`，支持按 build root 扫描可执行文件、区分 PASS/SKIP/LONG_RUNNING/EXTERNAL_DEP/NEEDS_PEER/FAIL/MISSING，并对已知 C/S 架构测试按先启动 server、再运行 client、最后清理 server 的顺序验证。
- 新增 `consistent_hash.hpp` 无阻塞锁源码边界测试与 lookup benchmark，锁定一致性哈希实现不再引入 `std::mutex` / `std::shared_mutex` 等会阻塞协程调度线程的同步原语。
- 新增 Redis C standalone direct coroutine async client 最小闭环：`galay_redis_client_connect`、`galay_redis_client_command_async` 与 `galay_redis_client_close`，通过本地 mock Redis loopback 覆盖 PING/PONG，并补齐对应 C test、example 与 smoke benchmark。
- 新增 Redis C async `AUTH`、`SELECT` 与 pipeline API：支持 pipeline 命令缓存、批量 reply 保留和统一释放，并补齐本地 mock loopback test、example 与 smoke benchmark。
- 新增 MySQL C direct coroutine async client 最小闭环：`galay_mysql_client_connect_async`、`galay_mysql_client_query_async` 与 `galay_mysql_client_close_async`，通过本地 mock MySQL packet loopback 覆盖 handshake、COM_QUERY 和 result packet，并补齐对应 C test、example 与 smoke benchmark。
- 新增非 kernel C module target Phase 1 基线：按 `src/c/galay-<module>-c` 目录组织补齐 `galay-c-common`、`galay-c-utils`、`galay-c-ssl`、`galay-c-http`、`galay-c-ws`、`galay-c-http2`、`galay-c-redis`、`galay-c-rpc`、`galay-c-mysql`、`galay-c-mongo`、`galay-c-etcd`、`galay-c-mcp`、`galay-c-tracing` 的 CMake target、纯 C public header、最小 wrapper implementation 与 CTest surface 注册。
- 新增 `galay-c-bridge` 内部 C/C++ bridge 模块，将 C coroutine 旁路 bridge 从 C++ kernel core 拆到 `src/c/galay-bridge-c/coro-c`，并由 `galay-c-kernel` 显式依赖。
- 新增 HTTP/2 production hardening 覆盖：补齐 SETTINGS 校验、h2c HTTP2-Settings 解码、peer/local settings 应用、HEADERS/CONTINUATION 与 DATA outbound limit 测试，覆盖 `MAX_FRAME_SIZE`、`MAX_HEADER_LIST_SIZE`、ACK payload、非 0 stream SETTINGS 和 decoder header-list limit。
- 新增 C async API 补齐计划文档 `docs/c/modules/async_api_completion_plan.md`，明确当前非 kernel C target/async ABI 缺口，并按 HTTP/WS/HTTP2、Redis/MySQL/Mongo、Etcd/MCP/RPC、SSL/tracing 分阶段实现。
- 新增 CMake 守卫 `config.kernel_internal_includes_relative`：递归扫描 `src/cpp/galay-kernel` 全部 `.cc/.h/.hpp/.inl` 源码，禁止内部实现通过 `galay/cpp/galay-kernel/` 公共 include 前缀引用自身头文件，强制改用相对路径。
- 新增 C Kernel TCP/UDP/AsyncFile/FileWatcher timeout C ABI：补齐 connect/accept/accept_loop/recv/recv_loop/send/send_loop/close、recvfrom/sendto loop、AsyncFile read/write/close 与 FileWatcher watch 的毫秒级 timeout API，并新增对应 C 回归测试、timeout 示例、timeout smoke 和混合 API pressure benchmark。
- 新增 HTTP/1.1 route-mode 生产策略与边界测试，覆盖请求头/URI/body 限制、Content-Length/Transfer-Encoding 冲突校验、keep-alive 生命周期、请求/响应超时和 sendfile 写超时路径。
- 新增 C Kernel UDP 双进程 client/server 互压 benchmark：`benchmark_c_kernel_udp_socket_server_throughput` 与 `benchmark_c_kernel_udp_socket_client_throughput` 对齐 C++ UDP server/client 压测口径，支持独立 server/client 进程、显式端口、并发 client、消息数、payload、duration 与 IO scheduler 参数。
- 新增 C Kernel async/concurrency C ABI wrapper：补齐 UDP socket、AsyncFile、AioFile、FileWatcher、AsyncMutex、AsyncWaiter、MpscChannel、UnsafeChannel 的 `.h/.cc`、回归测试、示例与 benchmark smoke，并接入 `galay-c-kernel` 构建和 C Kernel 文档。
- 新增 C Kernel direct coroutine async C ABI 覆盖：UDP、AsyncFile、FileWatcher、AsyncMutex、AsyncWaiter、MpscChannel、UnsafeChannel 通过旁路 C coroutine bridge 复刻 C++ async 能力，并新增 TCP iov/sendfile benchmark 覆盖。
- 新增 C Kernel `TcpSocket` callback API，补齐 `connect` / `accept` / `recv` / `send` / `close`，并新增 `accept_loop` / `recv_loop` / `send_loop`，loop callback 可通过返回值控制是否继续。
- 新增 C Kernel `TcpSocket` 回归、示例与 benchmark：覆盖 async callback、close 集成、loop callback、echo 示例、生命周期压测，以及双进程 TCP echo QPS/吞吐压测。
- 新增 C++ 模块审计修复的边界测试与源码守卫，覆盖 kernel task/timeout/iov/resource、HTTP/WS/HTTP2 协议边界、Redis/MySQL/Mongo/etcd 客户端边界、MCP/SSL/tracing 安全生命周期，以及 utils umbrella/resource 错误边界。
- 新增对应压力/性能基准，覆盖 kernel task timeout/resource error、HTTP/WS 协议边界、Mongo expected 错误传播、utils resource error，以及 RPC payload scaling 等场景。
- 新增 C API no-exception 源码边界守卫，覆盖 MySQL/Mongo/tracing/HTTP2/Redis/etcd C 包装层与 Base64 工具，防止异常控制流重新进入这些边界文件。
- 新增 Redis 连接池 waiter 状态仲裁测试、黑盒等待者测试、Rediss acquire 连接态回归测试与压力基准，覆盖 release/timeout/cancel 竞争和等待者统计泄漏。
- 新增 C ABI TCP accept callback 边界测试、示例与 smoke 基准，覆盖持续 accept loop 通过回调交付 accepted socket 与 peer 信息。
- 新增 `galay-kernel-c` 分层 C ABI：`core-c/runtime_c.*` 暴露 runtime 生命周期接口，`common-c/host.h` 定义 `C_Host` 值类型，`async-c/tcp_socket_c.*` 暴露 TCP socket 句柄、bind 和 accept callback 相关声明。
- 新增 MCP 命名边界测试，递归扫描 `src/cpp/galay-mcp` 中的 C++ 源码符号，防止 MCP 自有函数/方法重新出现大写开头驼峰命名。
- 新增 kernel sequence 错误边界、MySQL packet 边界、RPC core/etcd adapter 表面、tracing shutdown timeout 等回归测试与压力基准。
- **C ABI 符号可见性与版本接口**：`src/c/CMakeLists.txt` 新增 `galay_configure_c_api_target`，为 14 个 `galay-c-*` 共享库 target 统一配置 `GALAY_C_SHARED` / `GALAY_C_BUILDING` 宏、hidden visibility 与 `VERSION` / `SOVERSION` 属性；`galay_c_defs.h` 新增 GCC/Clang 下 `visibility("default")` 导出属性；`galay_c_error.h/cc` 新增 `galay_c_version_{major,minor,patch}()` 与 `GALAY_BUFFER_TOO_SMALL` 状态码，并新增 `test/c/common/abi_version_smoke.c` 锁定编译期宏与运行期函数一致。

### Changed

- C coroutine bridge 入口从裸 `void*` 收敛为 `GalayCore*` 具名 opaque C 类型，TCP readv/writev public ABI 改用 `galay_iovec_t` 并在实现内部转换为平台 `struct iovec`。
- 完成 `docs/cpp-modules-optimization.md` 中一轮 C++ 模块低风险优化落地：覆盖 utils Base64、SSL/WS/HTTP/HTTP2 hot path、Redis/MySQL/Mongo/etcd/MCP 协议解析、tracing traceparent/sampler、kernel timer drain 与 RPC pool endpoint key，并补齐对应 CTest 与 benchmark 覆盖；跨行为连接池真复用、Mongo TLS URI、etcd HTTPS 等高风险项保留为单独设计任务。
- `ConsistentHash` 从 `std::shared_mutex` 读写锁改为 copy-on-write 原子快照发布与 reader-count retired snapshot 回收，读路径只做原子快照加载和原子节点状态更新，避免 coroutine 调度线程被阻塞锁卡住。
- Linux examples/benchmarks smoke 验证统一以短 workload 运行重型 benchmark，并将 C stackful coroutine 边界 CTest 配置为串行运行，降低 4 核 Linux 主机上并发 CTest 对短 join/cancel 窗口的干扰。
- 优化 HTTP/2 HPACK 动态表查找热路径，按 ring 顺序直接扫描动态表以减少重复边界检查和取模；HTTP client 与 header parser benchmark 补充 P50/P90/P95/P99 等尾延迟观测输出；`TimingWheelTimerManager` 级联复用同一次 tick 的时间戳并修正默认 tick 注释。
- HTTP/2 server/client/h2c 路径移除异常兜底，错误通过返回值、GOAWAY/RST_STREAM 或日志可观测路径传播；HTTP close 清理路径改为 inline 处理 close 返回值，避免 coroutine close helper 过度拆分。
- C Kernel TCP async C ABI 破坏式迁移为 direct C coroutine 形态：`tcp_socket_c` 直接提供 `C_IOResult` 返回的 accept/connect/recv/send/close 接口，移除 runtime callback/spawn 桥接路径，并同步更新 TCP C 测试、示例和 benchmark。
- HTTP/1.1 route-mode 接入 `HttpServerPolicy`，将 reader/writer timeout、request limits、keep-alive idle timeout 和 response write timeout 统一由 server/router 策略驱动。
- C Kernel async/concurrency C ABI 统一迁移到 direct coroutine 形态：测试、示例和 benchmark 不再依赖 callback/spawn wrapper，改为在 C coroutine 内直接调用 C async API 并显式处理返回值。
- C 栈式协程 context 支持矩阵改为显式诊断：Linux/aarch64 当前不声明支持，CMake 会输出不支持原因，并让 direct C coroutine 测试、示例和 benchmark 带 skip reason 跳过。
- galay-kernel 内部源码 include 由公共前缀 `<galay/cpp/galay-kernel/...>` 统一改为相对路径（同目录直引、跨目录用 `../core/`、`../common/`），覆盖 async/core/common 下的 reactor、scheduler、socket、file、logger 等实现文件，避免内部实现依赖安装态公共 include 前缀。
- C++ 模块文档目录从 `docs/modules` 收敛到 `docs/cpp/modules`，顶层 README、`.gitignore` 与模块文档导航同步改向新的 cpp 文档路径。
- C/C++ 示例、测试和 benchmark 的 CMake 注册方式批量改为 `file(GLOB ... CONFIGURE_DEPENDS)`，减少新增源文件时的手工 target 维护。
- RPC C++23 module file set 改为直接注册到 `galay-rpc` / `galay::rpc`，保持模块入口文件与 CMake source list 规则一致。
- C ABI 非 kernel 模块公开头与实现文件统一从 `<module>.h` / `<module>.cc` 重命名为 `<module>_c.h` / `<module>_c.cc`，kernel C ABI 新增 `kernel_c.h` 伞形公开头，并同步更新测试、示例、benchmark 与文档 include 路径。
- 调整 C Kernel `TcpSocket` accept/recv/send 结果结构：accepted socket 直接随 `galay_kernel_tcp_accept_result_t` 返回，移除 `has_socket` 与 `take_socket`；recv/send 结果补充原始 buffer 与 length，便于 callback 链式处理。
- C Kernel TCP/Host C enum 成员统一改为带前缀命名：`C_TcpSocket*` 与 `C_IPType*`，移除旧的无前缀 `Success` / `ParameterInvalid` / `IPV4` / `IPV6` 等枚举名，并同步更新测试、示例与 benchmark。
- C Kernel 测试、示例和 benchmark CMake 改为 `file(GLOB ... CONFIGURE_DEPENDS)` 自动收集源文件，避免新增用例时逐个登记。
- Mongo BSON/ObjectId/OP_MSG 编码边界改为 `std::expected` 显式传播错误；非法 ObjectId、BSON key 与 OP_MSG 编码失败不再通过异常逃逸，客户端边界统一转换为 `MongoError`。
- C++23 `.cppm` 安装策略改为保守模式：普通 header install 不再安装未验证 module facade，后续只允许具体 `CXX_MODULES FILE_SET` module target 安装自己的模块接口文件。
- 多模块协议与资源路径补齐显式边界处理，包括 HTTP/WS/HTTP2/RPC framing、Redis pool wait/RESP limit、MySQL packet length、MCP transport limit、SSL init/hostname/OAEP 与 tracing shutdown/escaping。
- Base64 解码改为显式可解码检查入口，C API、Mongo 与 etcd 调用侧先判定输入合法性，再用返回值表达错误，避免依赖异常作为错误通道。
- MCP 自有 JSON 文档、写入器、解析辅助函数及相关调用点统一改为小写开头驼峰命名，保留类型名、构造函数、协议字段和 JSON-RPC 方法字符串不变。
- RPC 的 etcd adapter 改为由 `GALAY_RPC_ENABLE_ETCD` 控制并编译进 `galay::rpc`，不再导出单独的 `galay::rpc-etcd` 目标。
- C++23 module 示例、测试与文档统一改为链接 `galay::<module>` canonical target，module file set 直接挂载在 `galay-<module>` 上，不再使用独立 `galay-<module>-modules` facade target。
- **统一 utils C ABI 状态码到 `galay_status_t`**：`galay_utils_status_t` 改为 `galay_status_t` 别名，`GALAY_UTILS_*` 宏映射到 `GALAY_*`；utils 全部导出函数签名统一返回 `galay_status_t` 并标注 `GALAY_C_API`，`utils.h` 改用 `GALAY_C_BEGIN_DECLS`；`test/c/utils/header_smoke.c` 增加 `_Static_assert` 锁定新签名，`galay-c-utils` 显式链接 `galay::c-common`。
- kernel C API 实现按 runtime、TCP socket 拆分到 `core-c` 与 `async-c`，并将 runtime / TCP socket C 句柄调整为 FFI 可见的 `void*` 载荷结构。
- kernel common 负载均衡头文件从 `async_strategy.hpp` 更名为 `balancer.hpp`，同步更新 RPC discovery include，避免旧文件名残留。

### Removed

- 移除独立的 `tcp_socket_coro_c.{h,cc}` direct coroutine TCP C API 文件，相关能力并入 `tcp_socket_c.{h,cc}`。
- 移除旧 `docs/modules` 文档树，当前 C++ 模块文档统一从 `docs/cpp/modules` 进入。
- 移除旧 C 跨模块 smoke 示例与 benchmark 目录，只保留当前已落地的 C Kernel TcpSocket 文档、测试、示例和压测资产。
- 移除 C ABI TCP accept 单次 awaitable handle 接口 `galay_kernel_tcp_accept_{start,wait,join,cancel,destroy}`，改用 `galay_kernel_tcp_socket_accept` 启动 socket 绑定的 callback accept loop。
- 移除旧 `src/c/galay-{c,utils,http,ws,http2,redis,rpc,mysql,mongo,etcd,mcp,ssl,tracing}` 包装层源码，当前 C API 构建入口仅保留 `galay-kernel-c`。

### Fixed

- 修复 C coroutine C ABI 源码边界遗漏异常控制流门禁的问题：`coro_task_c` 和 `coro_wait_c` 不再使用 `try/catch` 兜底，wait request/timer 分配改为显式失败返回，并让 `t22_coro_source_boundaries` 覆盖 `coro-c` 异常 token 与 `std::make_shared`。
- 修复 C coroutine `AsyncWaiter` bridge 在 spawn/notify/destroy 竞态下的偶发 SIGSEGV：`await_suspend(false)` 路径补齐 `await_resume()` 清理语义，并避免 completion 恢复协程后继续访问已销毁的栈上 operation 回调。
- 修复 Linux epoll/io_uring 全量 examples/benchmarks 验证中的误报和真实失败：HTTP proxy/manual HTTP2 示例支持 build-root 与 Tencent `source` 布局下的静态文件/证书解析，SSL echo 与 TCP/SSL throughput 按 C/S 配对执行，etcd/MySQL/Redis/Mongo/RPC service-discovery 外部依赖被归类为 `EXTERNAL_DEP` 而不是未知失败。
- 修复 C kernel `coro_tcp` 在并发 CTest 下 close-while-waiting 子场景可能在 server 尚未进入可关闭阶段时启动 closer 的竞态，并为失败路径输出内部诊断码，避免远端日志只显示空输出。
- 修复 `benchmark_c_kernel_async_waiter_signal` 和 `benchmark_c_kernel_coro_tcp_iov_sendfile` 在 Linux smoke sweep 中 workload 过重导致崩溃/超时的问题，前者新增可校验的正整数迭代参数，矩阵脚本对二者传入短 workload。
- 修复 C async API reviewer 发现的 MySQL/SSL parity 缺口：MySQL C auth loopback 覆盖并实现 `caching_sha2_password` fast auth 与 RSA full auth exchange；SSL C API 补齐 ALPN offer/select、协商结果读取和 session cache/ticket/timeout context controls，并新增 loopback 覆盖。
- 修复 C Kernel AsyncMutex direct coroutine bridge 的 wake state 生命周期问题：`ResumeToken` 不再引用栈上 operation，改为引用计数堆状态，避免 waiter/waker 延迟释放时触发偶发 Bus error，并新增 512 轮 C handoff 压力回归覆盖。
- 修复 RPC managed client 清理路径静默丢弃返回值的问题：`release()` 与 `client.close()` 失败现在会通过 `RpcError` 显式传播，并新增源码边界测试防止回退到 `(void)` 忽略返回值。
- 修复 kernel timeout/C coroutine 边界：`WithTimeout` 处理 timer 注册失败返回值并立即传播错误，C TCP bridge 在 timeout 服务不可用时清理 awaitable/user_data 后返回错误，`AsyncWaiter`/`AsyncMutex` await_suspend 路径满足最终挂起状态发布约束。
- 修复 etcd t13/t14 cluster integration CTest 注册遗漏，未启用 `GALAY_IT_ENABLE` 时按 `SKIP_RETURN_CODE` 统计为 skipped 而不是失败。
- 修复 direct C coroutine TCP bridge 在 timeout timer 注册失败路径中未撤销 reactor registration 的生命周期问题，避免返回错误后后端仍持有栈上 awaitable 或悬空 controller；新增 C++ 回归测试覆盖 kqueue/epoll 清理与 socket 复用。
- 修复 HTTP writer timeout 错误码映射为 `kSendTimeOut`，并加固 HTTP 静态文件与代理路径的返回值处理，避免 close/文件系统错误被静默丢弃。
- 修复 C coroutine bridge 清理路径未完整传播返回值的问题，并加固 UDP bridge `user_data` 完成读取竞态，确保清理失败可合并为可观测错误而不是被静默丢弃。
- 加固 C/C++ no-exception 与函数返回值必须处理规则：移除 C async 测试、示例、benchmark 和 bridge 中的裸调用/void-cast 忽略返回值路径，保持错误通过返回结构或错误码传播。
- 修复 C Kernel timeout 示例合并冲突后的 cleanup 返回值处理，避免 direct coroutine 示例重复销毁任务句柄并保留清理失败错误码。
- 修复 epoll reactor 在 one-shot connect 完成后可能保留未注册删除 pending 的问题，避免 socket 析构后残留悬空 `IOController*` 导致后续 HTTPS/WSS closed-port connect 无法注册并卡住 `http.error_propagation`。
- 修复 kernel coroutine/resource 错误边界：`TaskAwaiter` 先绑定 continuation 再调度子任务，timeout 与 IO 完成做仲裁，`spawnBlocking()` 捕获 callable 异常并映射到 task error，非法 borrowed `readv/writev` count 返回 `IOError(kParamInvalid)` 而不是 abort。
- 修复 socket/file RAII、ObjectPool late lease、Base64 malformed input、`Bytes::c_str()` NUL 结尾等资源生命周期和可恢复错误问题。
- 修复 HTTP/WS/HTTP2/RPC/Redis/MySQL/Mongo/etcd/MCP/SSL/tracing 审计中发现的一批协议正确性、安全边界、错误传播和生命周期问题，并补齐对应 CTest 覆盖。
- 修复 sequence overflow abort、HTTP session oversized response、HTTP/2 send-window 下溢、MySQL 超大 packet 部分发送，以及 tracing batch processor shutdown 超时后的继续 drain/析构终止问题。
- 修复 C API MySQL/Mongo/tracing/HTTP2/Redis/etcd 包装层中残留的异常边界路径，统一改为显式返回码、空指针检查和 no-fail 分配检查。
- 修复 Redis/Rediss 连接池等待者 release、timeout、shutdown 之间的竞态，等待者完成状态只允许一次性转移，并修正 active/waiting 统计泄漏。
- 修复 C ABI TCP accept 在 pending 状态下无法可靠取消的问题，通过共享监听状态和本地 cancel 连接唤醒 accept，避免 destroy/join 卡住。
- 修复 C Kernel TCP socket C ABI 错误语义：`galay_kernel_tcp_socket_destroy(NULL)` 返回 `C_TcpSocketParameterInvalid`，async submit API 在 runtime 停止时统一返回 `C_TcpSocketRuntimeNotRunning` 而不是继续提交任务。
- 加固 C ABI kernel 生命周期边界：`test/c/kernel/t5_socket_lifetime_boundary.c` 覆盖 runtime、tcp/udp socket 与 accept loop 的空指针、重复销毁和停止请求边界。
- 加固 C++ `Host` 字符串构造与 TCP/UDP bind 边界：非法 IP 或协议类型会被标记为 invalid，bind 在系统调用前返回 `IOError(kParamInvalid)`，C ABI bind 将其映射为 `ParameterInvalid`。

### Docs
- 补齐 C public ABI 头文件 Doxygen 注释，覆盖 common/utils/kernel/bridge、HTTP/WS/HTTP2、Redis/MySQL/Mongo、Etcd/MCP/RPC、SSL/tracing 等模块的 ownership/lifetime、buffer 借用、错误码、coroutine 挂起、timeout/cancel/close 与线程/协程安全契约；本次仅更新头文件注释，不删除 public C ABI。
- 补齐 C async API 模块 README 与 public header 对齐说明，覆盖 HTTP request/response parser/builder、header helper、route/session ownership、WS/HTTP2/Redis/Mongo/MCP/RPC/kernel/tracing helper family，以及 MySQL/SSL 新增认证与 ALPN/session 语义。
- 新增 `docs/文档审查报告.md`，记录 docs 目录 354 个 Markdown 文件的结构、链接、命名和完整性审查结果及修复优先级。
- 更新 C Kernel 性能文档，按 C++ 性能文档结构记录 2026-06-25 Release fresh TCP/UDP 双进程 C/S 压测数据、timeout API pressure/smoke 输出、复现命令、target 清单和网络吞吐指标解释。
- 新增 `docs/c/modules/kernel` 文档导航与性能页，记录 C `TcpSocket` Release 构建、回归命令、同参数 C/C++ loopback benchmark 数据和当前复现口径。
- 按文档审查报告整改 docs 体系：统一全部模块 README 的 H1 标题（由「文档导航/索引/总览/首页」等多种写法改为「<模块> 文档」）；修复 http2/ws README 指向不存在文件的死链，仅保留实际可用文档入口。
- 修正 mongo 模块交叉引用编号错乱（`06-示例代码` → `04`、`07-高级主题` → `06`）；移除 redis/ssl/http 快速开始中硬编码的开发者私有路径，统一用 `<galay-install-prefix>` 占位。
- 校正 redis/http 快速开始中的示例源码路径与 target 名称，使其与当前 monorepo `examples/cpp/...` 目录结构和 target 命名一致。
- 新增 mongo 模块 README 与 `docs/README.md` 顶层文档索引入口；更新 `docs/文档审查报告.md`（2026-06-29），跟踪前序问题修复状态并补充硬编码路径、示例不可运行等新发现。
- 同步 `docs/release_note.md` 中的模块文档路径（`docs/modules/` → `docs/cpp/modules/` 与 `docs/c/modules/`）。

### Chore

- `.gitignore` 新增 `.workbuddy/` 工作区记忆目录忽略规则，避免本地工作日志进入提交范围。
- 恢复 `src/c/CMakeLists.txt` 最小入口，`GALAY_BUILD_C_API=ON` 时只注册当前保留的 `galay-kernel-c` target。
- 隐藏 C Kernel TCP socket C wrapper 内部 helper 与 coroutine task helper 的外部链接符号，减少 `libgalay-c-kernel` 符号污染。

## [v3.0.0] - 2026-06-22

### Added

- **新增 kernel TCP accept C ABI 异步接口**：`galay_kernel_tcp_accept_{start,wait,join,destroy}` 通过 runtime 调度的 `JoinHandle<AcceptResult>` 暴露异步 accept，`galay_kernel_tcp_socket_{bind,listen,local_endpoint}` 补齐服务端建链步骤，并经 peer/local host config 返回 IPv4/IPv6 地址与端口。
- **新增 C ABI TCP accept 用例**：`test/c/kernel/t4_tcp_accept_api.c`（参数校验 + 完整建链到 accept 流程）、`examples/c/kernel/e2_tcp_accept.c`（含 POSIX 阻塞客户端的端到端示例）、`benchmark/c/kernel/b2_tcp_accept_smoke.c`（accept smoke 基准），并在对应 `CMakeLists.txt` 注册 CTest 入口。
- **新增 IPv6 dual-stack socket 选项**：`HandleOption::handleIPv6Only(bool)` 显式设置 `IPV6_V6ONLY`；`TcpSocket::openHandle` / `UdpSocket::openHandle` 在 IPv6 场景默认调用 `handleIPv6Only(false)` 启用 dual-stack，并新增 `test/cpp/kernel/t127_ipv6only.cc` 锁定源码与运行时行为。
- **补齐 galay-rpc 生产级能力**：新增调用级 metadata/options、错误码扩展、连接级 `RpcChannel`、并发 unary、deadline/cancel、heartbeat、reconnect、连接池、托管客户端、重试/治理/背压、配置/endpoint cache、etcd registry contract、stream 契约加固、server interceptor/TLS hook、metrics/tracing helper 等公共能力，并同步导出到 module facade。
- **新增 RPC 边界测试与压测矩阵**：补齐 malformed/truncated/oversized 协议帧、borrowed payload、metadata wire round-trip、并发 unary、deadline/cancel、heartbeat/reconnect、连接池、托管客户端、治理/背压、stream、auth、TLS、metrics/tracing、综合边界矩阵等 CTest 覆盖；新增 unary latency、stream pressure、concurrent unary、pool pressure、managed client、payload scaling 等 benchmark。
- **新增 RPC release benchmark 与开源对比脚本**：新增 `scripts/rpc/301_rpc_release_benchmark.sh`、`scripts/rpc/302_rpc_compare_open_source.sh`、`benchmark/cpp/rpc/README.md` 与 `docs/modules/rpc/performance-comparison.md`，记录 release 模式 QPS/latency、错误数和本地缺少开源 C++ RPC 基线工具链时的明确阻塞信息。
- **新增 C ABI 包装层 `src/c/`**：覆盖 utils/kernel/ssl/http/ws/http2/redis/rpc/mysql/mongo/etcd/mcp/tracing 共 13 个模块，以及通用 `galay-c` 包（含错误码与 ABI 宏），共 44 个文件；通过新增的 `GALAY_BUILD_C_API=ON` 构建选项启用，与既有 C++ 构建互不干扰。
- **新增 C ABI 用例目录**：`benchmark/c/`、`examples/c/`、`test/c/`（共 99 个文件）提供各模块 C ABI 的 codec/builder/lifecycle smoke 基准、示例与回归测试入口。
- **测试集成配置头**：新增 `test/cpp/{etcd,redis}/integration_config.h`，作为对应模块集成测试的统一配置入口。
- **tracing HTTP header / OTLP galay http transport 集成测试与基准**：新增 `test/cpp/tracing/t14_http_header_integration.cc`（验证 tracing adapter 与 galay-http header 互转，需 `galay::http`）、`t15_otlp_galay_http_transport_integration.cc`（验证基于 galay http 的 OTLP transport 行为，需 `GALAY_TRACING_ENABLE_GALAY_HTTP_OTLP_TRANSPORT`）以及对应吞吐基准 `benchmark/cpp/tracing/b9_http_header_integration.cc`；同步把原 `t9_otlp_http_exporter.cc` 中与 galay-http-transport 强绑定的用例迁入 t15，让 t9 回归纯 OTLP HTTP exporter 单元测试。
- **真实 etcd 服务发现集成**：`EtcdServiceRegistry` 在构建启用 `galay-etcd` 时走真实 etcd v3 KV 作为注册中心（`GALAY_RPC_HAS_ETCD`），覆盖 register/deregister/discover/heartbeat/integrationAvailable，支持 `{prefix}/{service}/{instance}` key 模板与脏值跳过；新增真实链路集成测试 `test/cpp/rpc/t64_etcd_real_chain.cc` 与压测基准 `benchmark/cpp/rpc/b12_etcd_managed_client_pressure.cc`，并按 `GALAY_IT_ENABLE` + `GALAY_ETCD_ENDPOINT` 门控。
- **RPC C ABI 错误码扩展**：`galay_rpc_error_code_t` 新增 CANCELLED / DEADLINE_EXCEEDED / RESOURCE_EXHAUSTED / RATE_LIMITED / CIRCUIT_OPEN / UNAUTHENTICATED / PERMISSION_DENIED / UNAVAILABLE 八个错误码，并对齐 `galay_rpc_error_to_status` 映射。
- **新增 await_suspend 竞态 / discovery selector / stream control body 回归测试**：`test/cpp/kernel/t126_await_suspend_race_source.cc`（源码边界，锁定 AsyncWaiter/Mutex/MpscChannel 的 await_suspend 只消费提前唤醒、不触碰 awaiter frame）、`test/cpp/rpc/t63_discovery_selector.cc`（round-robin 位置跨调用保持与 weighted selector 构造）、以及 `t70_stream_contract.cc` / `t1_protocol.cc` / `t1_envelope_codec.c` / `t100_boundary_matrix.cc` / `t41_managed_client.cc` 的相应扩充。
- 新增 MCP 客户端（`McpClient`，含 stdio / http 两种配置）及对应客户端表面与模式测试（`t8_client_surface`、`t9_client_mode`），补齐 mcp 模块的客户端能力。
- 新增 `tracing` 链路追踪模块（span、sampler、exporter、OTLP、日志关联等）。
- 新增 Bazel 构建支持：顶层 `BUILD.bazel`、`MODULE.bazel` 以及各模块内的 `BUILD` 文件。
- 新增 `cmake/option.cmake`、`cmake/dependencies.cmake`、`cmake/galayConfig.cmake.in`。
- 新增 `examples/` 示例目录与 `scripts/` 辅助脚本目录。
- 新增完整的 `docs/modules/` 模块文档体系。
- 新增 `io_uring` 支持。
- 新增 `UnsafeChannel`（仅支持同一 `CoSchedulerHandle` 内调用）。
- 新增单向 `LimitWaiter` 与协程清理功能。
- 新增 mpsc 异步队列及对应的压力测试用例。
- 新增 HTTP/2 HEADERS-only 静态空响应 fast path，GET/HEAD exact path 命中时可绕过 active handler 和完整 stream 生命周期，并复用预编码响应头。
- 新增 HTTP/2 小 body 静态响应 bytes fast path，GET 命中时批量发送预编码 HEADERS 与 DATA bytes，HEAD 只返回响应头。
- 新增 HTTP/2 静态文件 metadata/cache 组件，支持 path 规范化防逃逸、404、小文件 body 缓存、MIME、ETag 与 If-None-Match 304。
- 新增 HTTP/2 静态空响应 h2load benchmark server 与 `scripts/http2/300_http2_h2load_compare.sh --galay-static-empty` 模式，记录 req/s、p95、p99、CPU、RSS 与失败率。
- 新增 `scripts/http2/300_http2_h2load_compare.sh --galay-static-small`，记录 1KB 静态响应 fast path 的 h2load 指标。
- 新增 HTTP/2 `H2StaticResponse`/`H2StaticRoute` 静态响应配置类型，以及 h2c/h2 server builder 的 `staticResponse()` 配置入口。
- 新增 `scripts/http2/300_http2_h2load_compare.sh`，记录 galay h2c POST echo 与 `nghttpd --echo-upload` 的同参数外部 h2load 对比基线。
- 新增 HTTP/2 kernel 层 `flow_control` 发送窗口控制器，覆盖连接/stream 窗口消耗、WINDOW_UPDATE、SETTINGS_INITIAL_WINDOW_SIZE delta 与窗口溢出错误。
- 新增 HTTP/2 dispatcher/outbound scheduler 压力回归测试 `t85_h2pressure`，覆盖 1000 streams 公平调度、大 body 分片、频繁 WINDOW_UPDATE 与 GOAWAY 后新流拒绝。
- 新增 HTTP/2 kernel 压力基准 `benchmark_http2_h2_kernel_pressure`，分阶段输出 scheduler/bytes scheduler/flow control/dispatcher QPS 与瓶颈阶段。
- 新增 `Http2ConnectionCore::flushOutboundBytes()` 生产出站入口与 `Http2OutboundScheduler::pickSendableBytes(H2OutboundBudget, H2OutboundQueues&, ...)` 重载，control/headers 复用现有 frame 对象序列化、DATA 走 bytes 热路径，并补充 `t33_h2core` bytes flush 用例与 `b14_h2_kernel_pressure` core frame/bytes 压测场景。
- 新增 `galay-kernel/common/file_descriptor.h`，将 POSIX 文件描述符 RAII 封装迁移到 kernel 模块，并补充 kernel 边界测试覆盖打开失败、移动所有权与 release 语义。
- 新增 MCP 生产运行策略值类型 `mcp_policy.h`（传输资源限制、超时、HTTP 会话与认证策略，默认构造保持兼容），并补齐 `Timeout`/`Cancelled`/`Overload`/`Unauthorized`/`PayloadTooLarge` 错误码及 JSON-RPC 映射。
- 新增 MySQL RAII 连接租约 `MysqlPoolLease` 与 `acquireLease()` awaitable，借出连接在析构时自动归还，支持 `dismiss()` 转交所有权。
- 新增 Tracing span events/links 序列化支持，`file_span_exporter` 与 `otlp_http_exporter` 输出事件与链接，模块导出 `SpanEvent`/`SpanLink`。
- 新增 MongoDB replica set 拓扑、连接池、重试策略配置结构，以及 `mongodb://` URI 解析器 `parseMongoUri`，并扩展 `MongoConfig` 的 `seeds` seed list 字段。
- 新增对应测试：MCP 协议与策略默认值校验（t10）、Mongo URI 单测（t12）与 replica set 发现集成（t11）、MySQL 集成开关（t15）与 RAII 租约集成（t16）、Tracing span events/links（t12）与 tracer provider（t13）。
- 新增基准：MCP 策略默认值 smoke（b4）、MySQL 异步连接池租约压力（b4）。
- Redis、Mongo、MySQL 集成测试统一在 CTest 注册带标签测试名，便于按标签过滤运行。
- 新增 MySQL 真实服务端认证插件矩阵集成测试，覆盖 `mysql_native_password`、`caching_sha2_password` 成功路径与 `sha256_password` 不支持路径，并补充本机/CI 用户准备脚本和验证文档。
- 新增 MySQL 真实服务端连接恢复测试，覆盖错误端口连接失败后的恢复，以及服务端 `KILL CONNECTION` 后的新连接恢复。
- 新增 MySQL 异步连接池协程来源检查、等待者唤醒集成测试与连接池压力基准，覆盖连接池无阻塞等待路径。
- 新增 etcd、Mongo、Redis 真实服务端验证脚本，并补齐 Redis ACL 认证兼容测试。
- 新增 Redis 拓扑客户端读路由、重试、刷新配置与统计快照接口，并覆盖普通 Redis 与 Rediss 主从/集群构建路径。
- 新增 tracing 进程级 `SpanProcessor` 配置入口与 `SpanProcessorScope`，SpanGuard 结束采样 span 时可提交给当前处理器。

### Changed

- **TcpSocket / UdpSocket 新增 `create(IPType)` 静态工厂**：返回 `std::expected<..., IOError>` 显式报告错误；原构造函数降级为兼容重载，失败时句柄保持 invalid；私有助手 `create` 更名为 `openHandle`，并在 IPv6 场景默认调用 `handleIPv6Only(false)` 启用 dual-stack。
- **Scheduler / Runtime 启动边界改为 `std::expected`**：`Scheduler::start()` 与 `ComputeScheduler::start()` 返回 `std::expected<void, IOError>`；`Runtime::start` / `ensureStarted` / `acquireDefaultScheduler` 返回 `std::expected<..., RuntimeError>`，新增 `RuntimeErrorCode::kSchedulerStartFailed`，启动失败自动 `stop()` 已启动的 scheduler。
- **Reactor 抽象改为 `ReactorType` concept**：移除虚基类 `BackendReactor`，改为基于 `notify()` + `getHandle()` 的编译期约束，epoll/kqueue/io_uring 三后端通过 `static_assert` 锁定；`wakeReadFdForTest()` 更名为 `getHandle()`，新增 `std::expected<void, IOError> start()` 显式初始化。
- **RPC 请求协议支持可选 metadata 扩展**：在请求体前增加向后兼容的 metadata marker 编码，旧格式请求仍按原 service/method/payload 解码；客户端真实 writev 发送路径和 direct serialization 保持一致，server interceptor 可读取真实跨网络 metadata。
- **RPC 通道生命周期加固**：reader/writer/cancel watcher 统一纳入后台任务计数，`close()` 等待所有后台任务退出后返回；pending 计数改为原子快照，避免诊断读取与分发表更新竞争。
- **RPC C++23 module file set 显式门禁**：`rpc.t92.module.smoke` 仅在 `galay-rpc` / `galay::rpc` 目标真实注册 C++ module file set 时生成，当前 AppleClang 路径明确跳过。
- **优化 RPC 热路径**：为 pending response/heartbeat dispatch 表按 `max_in_flight` 预留容量，并减少连接池重复 endpoint lookup，降低高并发 unary 和 pool pressure 场景中的分配与 hash 成本。
- **源码目录归入 `src/cpp/`**：将 `src/` 下各模块（`galay-utils`/`kernel`/`ssl`/`http`/`ws`/`http2`/`redis`/`rpc`/`mysql`/`mongo`/`etcd`/`mcp`/`tracing`）统一迁入 `src/cpp/` 子目录，共 421 个文件纯移动，为后续多语言绑定预留 `galay/cpp/` 命名空间。
- **头文件 include 路径统一**：所有 benchmark 与 test 源文件的 `#include "galay-xxx/..."` 改为 `#include <galay/cpp/galay-xxx/...>`，顶层 `CMakeLists.txt` 的 `add_subdirectory` 同步指向 `src/cpp/galay-*`，并在构建目录通过符号链接 `${CMAKE_BINARY_DIR}/include/galay/cpp -> src/cpp` 提供统一 include 根；头文件安装目录改为 `${CMAKE_INSTALL_INCLUDEDIR}/galay/cpp`。
- **测试/基准 include 根调整**：各 benchmark/test 的 CMakeLists 将私有 include 目录由 `${PROJECT_SOURCE_DIR}/src` 改为 `${CMAKE_BINARY_DIR}/include`，对齐新的符号链接布局。
- **benchmark/examples/test 按语言分层**：三者的各模块子目录整体迁入 `cpp/` 子目录（如 `benchmark/kernel/` → `benchmark/cpp/kernel/`，examples/test 同），共 637 个文件纯移动；对应 `CMakeLists.txt` 由 `add_subdirectory(<module>)` 改为 `add_subdirectory(cpp/<module>)`，并在 `GALAY_BUILD_C_API=ON` 时额外 `add_subdirectory(c)`。
- **顶层 `CMakeLists.txt` 启用 C 语言**：项目 `LANGUAGES` 改为 `C CXX`；`GALAY_BUILD_C_API=ON` 时新建 `${CMAKE_BINARY_DIR}/include/galay/c -> src/c` 符号链接、`add_subdirectory(src/c)`、安装 C 头文件到 `${CMAKE_INSTALL_INCLUDEDIR}/galay/c`，并生成 13 个 `galay-c-*` CMake config-package。
- **新增 `GALAY_BUILD_C_API` 选项**：`cmake/option.cmake` 增加 ABI 构建开关（默认 OFF），不影响现有 C++ 默认构建行为。
- **测试用例统一重编号**：etcd/http/http2/kernel/mcp/mysql/redis/rpc/ssl/ws 共 10 个测试目录的 `t{n}_*.cc` 改为从 `t1` 起连续编号；同步更新 etcd/kernel/mcp/mysql/redis/ssl 各自 `CMakeLists.txt` 中硬编码的集成测试/TLS 测试/场景名清单；修复 kernel 目录 `t116_sqestatesrc.cc` 与 `t116_connfan.cc` 的序号冲突（冲突项起整体后移一位至 t125）。
- **测试 CMake 改用 GLOB 自动发现**：mcp/mongo/tracing/utils 四个目录不再逐个 `add_executable`/`add_test`，统一改为 `file(GLOB ... CONFIGURE_DEPENDS)` + 循环派发；保留各模块原有的集成/单元分类、链接库差异、tracing 的 `T1-package_surface` 目标命名与 `t6_spdlog_sink` 条件编译等特例。
- **具体 IOScheduler 关闭 sibling work-stealing**：epoll/kqueue reactor 的事件注册与删除必须保持 owner 线程亲和，被窃取的 IO 协程会在错误线程触碰 reactor；`EpollScheduler` / `KqueueScheduler` 构造时显式 `m_worker.setStealingEnabled(false)`，`t99_iosteal.cc` 由"验证会偷"改写为"验证不偷"，`t104_iouoffsrc.cc` 同步锁定 kqueue/epoll 源码边界。
- **ServiceDiscoveryClient selector 状态跨调用保持**：selector 改为 `std::optional<Selector>` 并缓存对应 endpoint 快照，仅当 endpoint 列表真正变化时才重建；同时通过 `if constexpr` 探测 selector 是否接受 `(endpoints, weights)` 构造，兼容加权选择器。
- **模块命名空间化**：将 `src/` 下各模块目录统一改为 `galay-` 前缀命名空间（`src/utils` → `src/galay-utils`、`src/kernel` → `src/galay-kernel` 等 13 个模块），消除模块名与公共短名冲突，便于安装布局与包依赖区分。
- **内部目录归整**：`kernel/kernel/` 改名为 `galay-kernel/core/`，全仓库 include 路径（`kernel/kernel/runtime.h` → `galay-kernel/core/runtime.h`）与测试、示例、基准同步适配。
- **默认构建策略调整**：`cmake/option.cmake` 中所有模块开关（`GALAY_BUILD_SSL`、`GALAY_BUILD_HTTP` 等）及 `BUILD_TESTING`、`GALAY_BUILD_EXAMPLES`、`GALAY_BUILD_BENCHMARKS` 默认改为 `ON`，开箱即构建完整套件。
- **大版本重构**：将原有单体 `galay/` 目录重构为按模块划分的 `src/` 多模块结构，共 14 个模块：`etcd`、`http`、`http2`、`kernel`、`mcp`、`mongo`、`mysql`、`redis`、`rpc`、`ssl`、`tracing`、`utils`、`ws`。
- 重写顶层 `CMakeLists.txt`，项目版本升至 `6.0.0`，改为通过选项按需 `add_subdirectory` 各子模块，并增加统一的安装目标与 CMake 包配置导出。
- 解耦 `EventEngine` 与 `EventScheduler` 架构，移除 `TaskRunner`，将 `Holder` 重命名为 `CoSchedulerHandle` 并将其 `resume` 方法改为 `spawn`。
- 全面使用 `CoSchedulerHandle` 替换 `Runtime*` 参数，重构 `TcpServer`、`TcpSslServer`、`stress_tcp_client` 等组件。
- `co_yield` 支持重新调度并移除 `suspend_choice`；`UnsafeChannel` 支持 `size` 接口。
- 协程状态转化优化，增加协程锁实现互斥与同步，`co_yield` 支持暂停/不暂停两种状态。
- 优化网络与文件 IO 事件的对象成员变量，减少每次调用接口的内存分配。
- ringbuffer 改造，mpsc 队列支持模板与批处理以提升性能。
- `AsyncChannel` 出队使用移动语义；`AsyncResult` 每个类拥有各自的等待体。
- 大幅扩充 `.gitignore`，并将本地规划文档 `docs/plans/` 排除出版本控制。
- **测试构建改造**：统一各测试模块 CTest 命名为 `<module>.<scenario>` 场景名（剥离 `tNN_` 前缀），替代原目标名/文件名，并新增 `cmake/RunTestBinary.cmake` 测试二进制运行辅助脚本。
- **测试路径解析**：kernel 测试引入 `GALAY_PROJECT_ROOT` / `GALAY_SOURCE_ROOT` 编译宏，源码对齐类测试改用编译期宏解析工程路径，替代基于 `__FILE__` 的运行时路径推算，并同步适配 `kernel/kernel/` → `galay-kernel/core/` 等模块结构调整后的路径。
- mcp 测试改用显式源文件列表替代 `file(GLOB)`，移除过时的 stdio/http 集成测试（`t1_stdio`、`t2_stdio`、`t3_http`、`t4_http`）；移除 `t94` 中已失效的 iocp / concurrentqueue / Bazel alias 断言。
- HTTP/2 静态文件普通 200 GET/HEAD fast path 改为使用 `lookupFast200()` 轻量查询，直接复用预编码 200 响应头与共享 body，避免构造完整 lookup 和扫描 `content-length`。
- HTTP/2 静态文件 GET fast path 改为优先使用轻量 HPACK request target 解析，并携带 If-None-Match/Range 目标头，命中静态文件时避免全量 header vector 解码。
- HTTP/2 静态文件 GET fast path 复用预编码响应头、连接私有静态文件 cache 与共享 DATA payload，减少静态文件路径中的 HPACK 编码、文件路径规范化和 body 拷贝成本。
- HTTP/2 h2c accept 后的连接处理改为轮询分发到 IO scheduler，避免 macOS loopback/SO_REUSEPORT 哈希倾斜时压测连接集中到单个 worker。
- HTTP/2 `frame_disp` 升级为 typed result/action 模型，补齐 frame stream id 约束、CONTINUATION 序列、WINDOW_UPDATE 0 增量、最小 stream lifecycle 与 GOAWAY 后新流拒绝策略。
- HTTP/2 `out_sched` 改为 pending chunk queue + Deficit Round Robin 调度，避免 `std::sort(streams)` 改变调用方顺序和 `std::string::erase(0, chunk)` 搬移大 body，并新增 DATA bytes 调度路径提升热路径吞吐。
- HTTP/2 `h2_core` 增加事件驱动入口、出站队列 flush、显式 Draining/Closing 状态和 typed core error 边界，减少常规发送对固定 tick 的依赖。
- 统一 HTTP/HTTP2 内部头文件命名：`reader_cfg.h`/`writer_cfg.h` 改为 `reader_settings.h`/`writer_settings.h`，`static_cfg.h` 改为 `file_settings.h`，`stream_mgr.h` 改为 `stream_manager.h`，并同步更新源码、示例、测试与文档引用。
- MySQL 同步与异步客户端认证流程改为按当前认证插件状态循环处理，支持服务端 `AuthSwitchRequest` 后重算认证响应，并保留 `caching_sha2_password` fast/full auth 流程。
- MySQL 异步连接池改用无锁队列与协程 waker 管理空闲连接和等待者，避免在协程获取连接路径中使用阻塞同步。
- etcd 与 Redis 集成测试中的轮询等待改为协程等待/睡眠，减少 IO 调度线程上的阻塞等待。
- 移除旧协程任务别名与相关命名，统一改用 `Task<void>` 表达异步任务接口。
- 继续整理剩余命名、注释与示例表述，统一任务与句柄相关术语，并同步修正文档。
- 调整 HTTP、Mongo、Redis 集成测试构建规则，按可选模块和集成测试二进制需求决定目标注册与构建。

### Removed

- 移除旧的单体目录 `galay/`（含 `algorithm`、`common`、`kernel`、`utils` 及其全部子目录）。
- 移除旧的 `test/`、`benchmark/`、`doc/` 目录与旧的 `README.md`、`README_CN.md`、`LICENSE`、`GalayConfig.cmake.in`。
- 移除旧访问器类。
- 移除 http2 相关旧函数。
- 移除 `galay-http/server/file_descriptor.h`，HTTP 静态文件发送路径改为直接使用 kernel 层 `FileDescriptor`。

### Fixed

- **C ABI tcp/udp socket create 移除 try/catch**：`galay_kernel_tcp_socket_create` / `galay_kernel_udp_socket_create` 不再依赖异常映射，改为直接调用新 `create()` 工厂并按返回的 `IOError` 映射错误码，`galay_kernel_runtime_{create,start,stop,destroy}` 同步去掉 try/catch 并消费 `Runtime::start` 的 expected 返回。
- 修复 RPC metadata 只存在于 `RpcCallOptions` 容器、未随请求跨网络传输的问题；同时限制 metadata value 最大长度，避免 wire 编码中的 `uint16_t` 长度字段静默截断。
- 修复 RPC 请求 parser 对未知 reserved bit 缺少明确拒绝的问题；metadata 扩展位现在作为已知 reserved bit 处理，其它未知扩展位返回 `INVALID_REQUEST`。
- 修复 RPC etcd discovery 示例把 `RpcError::message()` 误当字段访问导致全量构建失败的问题。
- 修复 etcd benchmark CMake glob 把 `bench_support.cc` 注册成独立可执行目标导致缺少 `main` 链接失败的问题。
- 修复 kernel IO scheduler 的 work-stealing ring 槽位复用竞态，避免跨线程注入压力下 ready task 被覆盖丢失，并同步修正 kqueue/epoll/io_uring 注入失败返回；同时修正 TCP benchmark source-case 测试的 `benchmark/cpp/kernel` 路径。
- 修复 `AsyncWaiter` / `AsyncMutex` / `MpscChannel` 在 await_suspend 与 notify/wakeUp 之间的双恢复与丢失唤醒竞态：`AsyncWaiter` 改为 `kEmpty/kWaiting/kReady` 状态机 + 独立 `m_notified` 标志，`AsyncMutex` 发布 waiter 后只使用栈上本地副本并经 `wakeNextWaiterIfUnlocked` 转交锁，`MpscChannel` 注册 waiter 后只消费提前唤醒、不再同步收数据并写 awaiter frame。
- 修复 `WaitRegistration` 在唤醒先于 waiter 注册到达时丢失唤醒的问题：新增 `m_pending_wake` 标志与 `consumePendingWake` / `clearPendingWake` 接口，`arm()` 未拿到 waiter 时记一次 pending，`publishWaiter` / `tryRecv` / `tryRecvBatch` 在对应路径消费或清理。
- 修复 `RpcClient::call` / `RpcManagedClient::call` 在挂起协程中持有栈上 borrowed payload 的 use-after-free：payload 与 service/method 统一拷贝进 owned 存储 (`copyPayload` / `callWithModeOwned` / `callOwned`) 再进入重试与调度路径。
- 修复 RPC stream 控制帧 (`STREAM_END` / `STREAM_CANCEL`) 携带 body 时未被拒绝、并污染后续帧解析的问题：新增 `DiscardInvalidControlBody` 状态，body 不完整时缓存已消费 header、就绪后整体丢弃并返回 `INVALID_REQUEST`。
- 修复 `RpcHeader::deserialize` 未校验协议版本，以及 C ABI `galay_rpc_decode_request` 未跳过 metadata 扩展、未拒绝未知 reserved bit 的问题。
- 修复 `coroutine.wait` 协程状态问题。
- 修复 mpsc 队列 batch 操作无法唤醒的 bug。
- 修复 `AsyncResult` 框架中的关键 bug。
- 修复 SSL 上下文管理与错误处理，每个 SSL 实例支持独立 ssl_ctx。
- 修复 io_uring 宏与 linux aio 事件的编译报错。
- 修复头文件依赖告警。
- 修复协程状态竞态问题。
- 修复 HTTP/2 静态文件 cache 共享可变状态在多 IO worker 下需要加锁的问题，改为每连接克隆 cache；同时归一化 query path cache key，避免长连接通过 query variant 放大缓存条目。
- 修复 CMake OpenSSL 探测在 Homebrew 升级后复用失效 Cellar cache，导致 `openssl/err.h` 找不到的问题。
- 修复 WSS `echoLoopConsume()` 状态机移动后仍持有旧对象 `message`/`opcode` 指针的问题，避免 WSS benchmark 服务端在回显循环进入下一轮读取时段错误。
- 修复 MySQL 8 默认 `caching_sha2_password` 握手遇到 `mysql_native_password` 账号时返回 auth switch 导致连接失败的问题。
- 补齐 MySQL 认证插件分发、AuthSwitchRequest 边界解析与 RSA full auth 负例测试；修复 Redis 协议测试在新编译器下缺少 `<cstring>` 的编译问题。
- 修复 `MurmurHash3Util` 字符串字面量重载误匹配裸指针长度接口导致的越界读取。
- 修复 kernel work-stealing、kqueue IO 完成/超时清理中的生命周期问题，避免 stale IO 注册与任务状态悬空访问。
- 稳定 `kernel.stealstats` 与 `kernel.connbld` 测试同步条件，消除 sanitizer 和高并发建连场景下的时序误失败。
- 修复 epoll IO 事件完成后 awaitable/注册入口清理不完整导致的晚到事件、复用 fd 与序列 IO 生命周期风险。
- 修复跨线程注入任务 stealing 在 owner 首次搬运前抢占任务的问题，并在定时器调度器停止后清空遗留定时器。
- 加固 etcd/Redis 服务端验证脚本，跳过未构建示例、等待 Redis 集群达到预期规模，并为集成测试显式启用运行开关。

### Docs

- kernel 模块常见问题文档中的测试日志头路径更新为 `test/cpp/common/stdout_log.h`，与新分层目录对齐。
- 新增项目 `README.md`，介绍 galay 特性、13 个 `galay-*` 模块、环境要求、CMake 快速开始与目录结构。
- 补充 HTTP/2 静态文件 Release 对比校正文档，明确非 Release 构建不能与 Homebrew `nghttpd` 发布版作公平性能结论，并记录 0B/1KB 静态文件同参数 h2load 对照。
- 新增 HTTP/2 性能测试文档，记录 kernel 压测环境、复现命令、QPS/MiB/s 指标、真实瓶颈和后续优化方向。
- 新增 HTTP/2 dispatcher/scheduler 生产级优化计划并按任务勾选执行进度。
- 新增 MySQL 认证插件真实服务端验证说明，记录本机测试用户创建、集成测试运行和清理流程。
- 新增 `CLAUDE.md` 与 `AGENTS.md`，定义 LLM 代理在本仓库内的行为准则（编码前先思考、简洁优先、外科手术式修改、目标驱动执行），降低常见编码错误。

### Chore

- **拆分 benchmark/examples 与 test**：将原本散落在 `test/cpp/` 下的基准与示例源码迁出到 `benchmark/cpp/*/b*.cc`（etcd/redis/ssl）与 `examples/cpp/*/include/manual/*.cc`（http/http2/redis/rpc/ws），让回归测试目录只保留真正的 `t{n}_*.cc` 用例。
- 新增 `scripts/mysql/202_mysql_auth_matrix_setup.sh`，按模块目录管理 MySQL auth 矩阵测试用户准备脚本。
- 扩充 `.gitignore`，新增 `.claude/`、`.codex/` 条目，避免代理本地配置目录进入版本控制。
- 扩充 `.gitignore`，新增 `docs/modules/*/plans`，避免按模块拆分的本地规划文档进入版本控制。
- 移除 examples/tests/benchmarks/scripts style 审计中的 `stale-include-root` 阻断规则，保留其他结构与命名检查。
