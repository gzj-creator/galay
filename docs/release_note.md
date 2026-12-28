# Release Note

## v4.8.0 - 2026-08-14

- **版本级别**：次版本（minor）
- **Git 提交消息**：`refactor: 收敛 C 协程桥接层为共享完成状态机并全面无锁化`
- **Git tag**：`v4.8.0`

### 变更摘要

本次为 `v4.7.0` 之后的次版本发版，自 v4.7.0 以来累计 4 个提交，主线为 C 协程直连桥接层的共享状态机收敛与全面无锁化，并累计纳入 MCP v2 协议与订阅流能力。

- **C 协程直连桥接层收敛为共享 CRTP 完成状态机**：新增 `c_coro_operation_base.h`，将 tcp/udp/async-file/file-watcher 四个 bridge 各自复制的完成状态机收敛为一份 `CoroOperationBase` CRTP 基类——phase 与 finished 合并进单个原子字节，完成路径从多次 RMW 降为一次 CAS，`buildResult`/`commit`/`rollback` 改走 CRTP 静态分发消除虚调用，并新增非持有型 C 恢复 token `ResumeToken::fromNonOwningCCoroutine` 与 `perform_registered_io`/`perform_coro_close` 公共注册-等待-清理入口；桥接代码净删约 2000 行。
- **C 协程任务与等待请求全面无锁化**：`coro_task_c.cc` 移除 `std::mutex`/`condition_variable`，join/cancel 改用原子状态自旋等待，新增 `Cancelling` 中间态与 scheduler 线程上的立即恢复路径 `resumeTaskFromWaitImmediately`；`coro_wait_c.cc` 等待请求状态机改为原子推进，event token 内嵌进 request（不再逐次堆分配），completion 失败时回滚恢复可重试，并支持 `complete_fast_wait` 的立即恢复。
- **调度器 ready entry 投递去 RTTI**：`scheduleReadyEntry` 上移为 `Scheduler` 虚接口，删去 `scheduler.cc` 中按后端 `dynamic_cast` 分发；epoll/kqueue/io_uring 三后端改为 `override` 实现。
- **修复 epoll reactor 内联恢复后的悬垂访问**：`complete_one_shot` 返回是否已内联恢复，C 协程可能在 wakeUp 中就地恢复并销毁 controller，分发路径据此提前返回不再解引用旧指针；`async_tcp_c` 的立即 I/O 探测改为复用新导出的 `galay_core_coro_tcp_can_try_immediate_io`。
- **回归覆盖扩展**：`t22_coro_source_boundaries` 在源码扫描中加入 `std::mutex`/`condition_variable` 等阻塞同步 token 禁令并指向共享基类；`t23_coro_task` 新增 ready 态任务 cancel 场景覆盖。
- **累计：MCP v2 协议与订阅流**：新增 MCP `2026-07-28` 无状态 v2 协议实现与显式 `galay::mcp::v1` 入口，MCP 目录按协议版本归类；新增 v2 `subscriptions/listen` 长生命周期 SSE 订阅流（server 端按订阅快照广播 `notify*ListChanged`/`notifyResourceUpdated`，客户端 `listen()` 独立 SSE 连接接收并支持回调取消），并补充订阅过滤、取消、URI 精确匹配回归与真实 SSE 广播压测；同时保留原根命名空间 `2024-11-05` API 行为。

## v4.7.0 - 2026-08-12

- **版本级别**：修订版本（patch）
- **Git 提交消息**：`test: 统一 C 测试命名并补齐边界覆盖`
- **Git tag**：`v4.7.0`

### 变更摘要

- **统一 C 测试文件命名规范**：将 `test/c` 下全部测试文件统一为 `tN_` 前缀，并同步调整 CMake 场景注册。
- **补齐边界回归覆盖**：扩展 PostgreSQL 协议、客户端、连接池和 C ABI 边界测试，补充 utils、WebSocket、SSL 的非法参数、截断、溢出和生命周期覆盖。
- **修复 Base64 边界处理**：拒绝非法 padding 和非零 pad bits，并避免编码长度计算溢出。


## v4.0.1 - 2026-07-05

- **版本级别**：修订版本（patch）
- **Git 提交消息**：`chore: 发版 v4.0.1（移动 tag 至最新提交，补齐累计变更说明）`
- **Git tag**：`v4.0.1`（force-move 至本次发布提交）

### 变更摘要

本次为 `v4.0.0` 之后的修订版本发版，并把 `v4.0.1` tag 从初始发布提交移动到最新发布提交，使其覆盖 `v4.0.0 → HEAD` 的全部累计变更。主干内容如下。

- **新增 galay-framework 开发 skill**（`agent/skill/galay-usage/`）：作为在 galay 上开发服务端 / 客户端 / 中间件与 C/FFI 的统一入口；`SKILL.md` 与 `references/{cpp-api,c-api}.md` 覆盖 Runtime / `Task<T>` / `std::expected` 心智模型、include 前缀与命名空间、CMake 链接 target、构建开关、平台后端速查与 13 个 C++ 模块 + C ABI 模块地图。顶层 `SKILL.md` 与 `references/` 已迁入 `agent/skill/galay-usage/` 命名目录，便于安装与复用。
- **统一 CMake 安装包为单一 `galay` 包**：移除顶层 `CMakeLists.txt` 按模块生成独立 package config 的 foreach，删除模板 `cmake/galay-module-config.cmake.in`；安装后只在 `lib/cmake/galay` 下导出 `galayConfig.cmake` / `galayConfigVersion.cmake` / `galayTargets.cmake`，外部项目统一通过 `find_package(galay CONFIG REQUIRED)` 后按需链接 `galay::<module>`，并由 install 布局校验断言不再安装按模块的 package 目录。
- **全模块新增 TCP_NODELAY 可配置化**：etcd / http / http2 / mcp / mysql / redis / rpc / ws 各模块客户端与服务端配置新增 `tcp_no_delay` 字段与 `tcpNoDelay()` builder，连接建立或 accept 后按配置启用 `TCP_NODELAY`，选项失败按各模块语义显式传播。
- **kernel 写路径改用局部 SIGPIPE 抑制**：`handleWritev` 改为 `sendmsg()` + `MSG_NOSIGNAL`，与 `handleSend` / `handleSendTo` 对齐；支持平台默认启用 `SO_NOSIGPIPE`，框架不再依赖全局 SIGPIPE 处置，向断连 socket 写入返回 `EPIPE`。
- **修复 HTTP server 路由参数丢失**：路由命中后立即把解析出的路径参数回填到 `request`，业务 handler 现在能正确读取 `/users/:id` 这类路径参数。
- **全模块性能测试文档与基准数据落地**：为 kernel / http / http2 / ws / rpc / ssl / tracing / utils / redis / mysql / mongo / etcd 各模块补全 `05-性能测试.md`，并归档 `benchmark_data/`、`configs/` 压测结果与复现配置；新增 `docs/benchmark_plan.md` 与 `docs/machine_config.md`。
- **构建与脚本整理**：`BUILD_TESTING` / `GALAY_BUILD_EXAMPLES` / `GALAY_BUILD_BENCHMARKS` 默认改为 `OFF`（按需开启）；`scripts/` 按模块归类并加数字前缀；构建版本号（`CMakeLists.txt` 与 `MODULE.bazel`）对齐 `4.0.1`。
- **清理过期文档**：删除被新 skill 取代的旧优化建议、陈旧 `docs/release_note.md`（仅停留在 v3.0.0）与 `docs/README.md` 等。

## v4.0.2 - 2026-07-06

- **版本级别**：小版本（patch）
- **Git 提交消息**：`docs: 补全 C ABI 模块文档并对齐 README 目录结构`
- **Git tag**：`v4.0.2`

### 变更摘要

本次为 `v4.0.1` 之后的小版本发版，主线为文档：补全 C ABI 模块文档、对齐 README 目录结构说明并清理过期压测计划文档，无代码改动。

- **补全 C ABI 模块文档**：在 `docs/c/modules/` 下新增 `bridge` / `common` / `utils` 共享层 README，给出源码位置、CMake target / alias、依赖与主要职责，与既有各协议模块（kernel / http / http2 / ws / rpc / ssl / tracing / redis / mysql / mongo / etcd / mcp）文档对齐。
- **对齐 README 目录结构**：把“模块化构建”说明拆分为 C++ 模块（`src/cpp/galay-*`）与 C ABI 模块（`src/c/galay-*-c`），仓库目录树同步区分 `docs/cpp/modules/` 与 `docs/c/modules/`，并补上 C ABI 文档入口指引。
- **清理过期文档**：删除 `docs/benchmark_plan.md`，其内容已被 v4.0.1 各模块 `05-性能测试.md` 与归档基准数据取代。

## v4.1.0 - 2026-07-10

- **版本级别**：次版本（minor）
- **Git 提交消息**：`chore: 发版 v4.1.0 并对齐构建版本号`
- **Git tag**：`v4.1.0`

### 变更摘要

本次为 `v4.0.2` 之后的次版本发版，自 v4.0.2 以来累计 5 个提交，主线为新增能力与全模块性能 / 错误边界治理。构建版本号（`CMakeLists.txt` 与 `MODULE.bazel`）同步对齐至 `4.1.0`。

- **utils Process 新增跨平台进程控制接口**：新增 `priority()` / `setPriority()` 进程优先级接口（POSIX nice 值 `[-20,19]`、Windows priority class）与 `cpuAffinity()` / `setCpuAffinity()` CPU 核心亲和性接口（Linux `sched_*affinity`、Windows affinity mask，其他平台显式返回 `Unsupported`）；配套 `ProcessPriorityError` / `ProcessAffinityError` 错误枚举与错误字符串函数，错误经 `std::expected` 显式传播。
- **RingBuffer 模板化支持后端策略选择**：`RingBuffer` 新增 `RingBufferBackendStrategy::{Mmap, Vector, Auto}` 模板参数，默认 `Mmap` 后端提供跨环绕边界单段连续 span / iovec 视图；新增 `RingBuffer::create()` expected 工厂表达容量非法等可恢复失败；Redis / MySQL / RPC / HTTP2 / HTTP / WS / Mongo 等协议客户端同步传播该模板参数。
- **全模块结构体字段重排优化内存布局**：kernel / http / http2 / ws / rpc / mcp / redis / mysql / mongo / etcd / ssl / tracing / utils 及全部 C ABI 模块按访问热点与尺寸重排成员，收敛分散标量 / 指针 / bool 以减少 padding、提升缓存命中率；TCP 完成状态位与部分 kernel IO 上下文状态字段压缩为位域 / `uint64_t`。
- **C++ 对象所有权契约收敛为 move-only + 显式 clone**：覆盖 kernel / utils / HTTP / HTTP2 / WS / RPC / Redis / MySQL / Mongo / Etcd / MCP / SSL / tracing 等模块，非平凡状态对象禁用隐式拷贝、保留显式移动，通过 `clone()` 暴露可审计的深拷贝入口，借用 payload / buffer 视图在 clone 时物化为独立自有存储。
- **错误传播改为 std::expected 显式化并去异常**：SSL 引擎 BIO 接口、SSL 状态机错误映射（`mapSslError` + 编译期 concept 约束，移除 `std::abort()` 兜底）、RESP double 解析（`strtod` 替代会 throw 的 `std::stod`）、RingBuffer 工厂等路径统一改为返回值显式传播错误，移除异常控制流。
- **热路径性能治理**：HTTP/1 与 HTTP/2 静态文件链路异步化（blocking executor + `AsyncWaiter` + server 级共享 cache）；Redis pool 与 RPC 取消通知热路径降低跨线程竞争与取消路径资源放大；HTTP route / writer 与 utils 路由 / 分配优化、LRU 惰性刷新、ConsistentHash 弱内存序；新增 `linux-perf-release` CMake preset 与同机压测口径。
- **修复与覆盖**：修复 Linux io_uring / sendfile 进度回归、epoll AIO 与 file watcher 事件处理边界、etcd HTTP 头 token 误命中与 Linux GCC 14 warning 等问题；补齐 C ABI `*_get_error` 错误字符串入口、ownership surface 测试、SSL BIO 边界测试与 RESP 解析 benchmark 等覆盖。

## v4.2.0 - 2026-07-14

- **版本级别**：次版本（minor）
- **Git 提交消息**：`feat: io_uring 支持 UDP multishot recvmsg 与 epoll 持久读，补齐跨协议竞品基准`
- **Git tag**：`v4.2.0`

### 变更摘要

本次为 `v4.1.0` 之后的次版本发版，自 v4.1.0 以来累计 3 个提交（`a8a6e18`、`add1629`、`4ff9db1`），主线为内核 IO reactor 新能力（io_uring UDP multishot recvmsg、epoll 持久读）与跨协议竞品基准体系，并含 kqueue 稳态优化、RPC 错误边界强化与 Apple libc++ 兼容修复。构建版本号（`CMakeLists.txt` 与 `MODULE.bazel`）同步对齐至 `4.2.0`。

- **io_uring 支持 UDP multishot recvmsg**：`IOUringReactor` 新增基于 `IORING_OP_RECVMSG_MULTISHOT` + provided buffer ring 的 UDP 数据报接收路径，运行时探测内核（≥6.0）与 liburing 能力并回退兼容 one-shot recvmsg；独立 UDP buffer group 与完整数据报 ready 队列按整包交付 payload 与源地址，缓冲不足时丢弃余量保持 UDP 数据报边界。Linux 6.8 绑核 30s 三轮中位 `151,630 pkt/s`，相对 one-shot +5.04%；与 libuv 1.48.0 同口径基本持平（-1.05%，小于自身 CV）。
- **epoll 支持持久 READ 兴趣**：`EpollReactor` 为 recv/readv 引入 `armPersistentRead`，跨 awaitable 持久保留 `EPOLLIN` 并配合注册前非阻塞乐观读消除重复 `epoll_ctl`；WS 固定口径 `epoll_ctl` 由 7,022 降至 36，吞吐 +3.86%。
- **kqueue 稳态注册与多 fd 批量提交优化**：recv/readv 的 `EVFILT_READ` 完成后常驻、send/writev 的 `EVFILT_WRITE` 按需 arm/disarm，简单 awaitable kevent 变更进入 pending batch 统一提交；macOS 32 连接 / 1024B / 5s 中位吞吐 +10.45%。
- **跨协议竞品基准体系**：benchmark 通过 pkg-config 探测并构建 libmysqlclient / hiredis 对照目标；新增 etcd/etcdctl、MySQL/libmysqlclient+mysqlslap、Redis/hiredis+官方 redis-benchmark+连接池自对照、UDP/WS 传输（libuv / libwebsockets）固定口径竞品脚本；新增跨平台 C/C++ 网络竞品对比文档，各模块性能测试文档与原始 CSV/图表/raw 数据归档。
- **RPC 错误边界强化**：RPC 服务器注册与启动改为 `std::expected` 显式错误传播，移除注册所需的 `shared_ptr` 控制块与容器分配；`start()` 语义对齐监听就绪，新增注册表面 / 重复 / 容量耗尽 / bind 失败边界测试与注册压力 benchmark。
- **Apple libc++ 兼容与 kqueue 清理可观测性**：`std::atomic<std::shared_ptr<T>>` 改为普通 `shared_ptr` + 原子自由函数修复 libc++ 构建兼容；kqueue 路径同步处理 `kevent` / `close` 结果并在 remove/close 时丢弃未提交变更。
- **记录 WS 竞品依赖**：跨平台 WebSocket 明文 echo 竞品基准使用 libwebsockets 4.5.8；源码包不再随仓库分发，复现时请从官方源码获取并校验 SHA-256 `b6ade658f4af3a823d0dc806ae5ef0623f0f4f5e2aeb895a0f77c4783840c30e`。

## v4.2.1 - 2026-07-15

- **版本级别**：小版本（trivial）
- **Git 提交消息**：`feat: 新增 Debug 构建开关并发布 v4.2.1`
- **Git tag**：`v4.2.1`

### 变更摘要

本次为 `v4.2.0` 之后的小版本发版，新增统一的 Debug 构建开关，并将 fresh 单配置构建的默认类型收敛为 Release。构建版本号（`CMakeLists.txt` 与 `MODULE.bazel`）同步对齐至 `4.2.1`。

- **新增 `GALAY_BUILD_DEBUG`**：开关默认关闭；fresh 单配置构建默认使用 `Release`，开启后强制使用 `Debug`。多配置生成器设置对应默认配置，同时保留 `--config` 的标准显式选择能力。
- **保留非 Debug 显式构建类型**：`RelWithDebInfo`、`MinSizeRel` 等显式配置不被默认 Release 覆盖，现有 Linux 性能 preset 继续使用 `RelWithDebInfo`、`-O2` 与 frame pointer。
- **对齐 CMake presets**：开发类 presets 改用 `GALAY_BUILD_DEBUG=ON`，`linux-perf-release` 显式关闭该开关，避免 Debug 默认值覆盖性能构建配置。
- **补齐配置回归测试**：新增 `config.build_type_option`，覆盖默认 Release、Debug 开关与 `RelWithDebInfo` 保留路径；tracing 配置测试同步使用新开关。全部 7 个 `config.*` CTest 通过。

## v4.3.0 - 2026-07-20

- **版本级别**：次版本（minor）
- **Git 提交消息**：`chore: 发版 v4.3.0 并对齐构建版本号`
- **Git tag**：`v4.3.0`

### 变更摘要

本次为 `v4.2.1` 之后的次版本发版，自 v4.2.1 以来累计 2 个提交（`e8bd857`、`c35cec0`），主线为协程客户端模块的整体重构：awaitable / 池实现下沉 `details/`、`EtcdClusterClient` 重构为无锁 EtcdClient 池租约模型、galay-mcp 命名空间统一为 C++17 形式、HTTP/2 与 RPC 客户端 awaitable 边界统一，并补齐 cluster 连接复用能力与缓存行对齐，附带 h2c 测试就绪竞态修复与 etcd 模块文档更新。构建版本号（`CMakeLists.txt` 与 `MODULE.bazel`）同步对齐至 `4.3.0`。

- **协程客户端 awaitable/池实现下沉 details**：galay-etcd / galay-mysql / galay-redis 三个异步客户端把 awaitable 与池 awaitable 实现迁入 `details/awaitable.{h,inl}` 与 `details/pool_awaitable.{h,inl}`，公开头/源大幅瘦身（mysql `client.cc` 净减约 2000 行），主头只保留接口与类型声明。
- **HTTP/2 与 RPC 客户端 awaitable 边界统一**：`CaptureSchedulerAwaitable`、`H2cUpgradeAwaitable`、`RecvRpcResponseChainAwaitable` 及 RPC 响应读取状态迁入各模块 `details/*_awaitable.{h,inl}`；公开 client 头仅保留前置声明、接口与 details include，并保留任意 `Strategy` / `SocketType` 模板实例化能力。
- **EtcdClusterClient 重构为无锁池**：移除原 cluster wrapper 的 `put/get/del/grantLease/keepAliveOnce/pipeline` 等逐请求方法与内置重试/健康探测循环，改为按 endpoint 预建固定数量 `EtcdClient`、通过 `tryAcquire()` 返回 move-only RAII 租约 `EtcdClientLease` 的无锁空闲队列模型，新增 `acquireConnected()` / `withClient()` 高阶入口；新增 `EtcdErrorType::kPoolExhausted`、`EtcdProductionConfig::connections_per_endpoint` 与 `EtcdClusterClientBuilder::connectionsPerEndpoint()`；租约析构或 `release()` 归还连接，错误路径自动归还。
- **galay-mcp 命名空间统一为 C++17 形式**：15 个 mcp 头/源由旧式嵌套 `namespace galay { namespace mcp {` 改为 `namespace galay::mcp {`，不改符号名。
- **池 state 缓存行对齐**：etcd cluster 池状态字段与 redis 连接池 `IdleShard` 按 `alignas(64)` 对齐，降低多线程取还路径的伪共享。
- **cluster 连接复用配置与池便捷 API**：mysql / redis 连接池补齐 `LeaseAwaitable` 等高阶便捷 awaitable。
- **新增 cluster 连接复用 benchmark / 测试 / 示例**：`b6_cluster_connection_reuse`、`t18_cluster_connection_reuse`、`t19_pool_convenience` 与 `e3_client_pool`（import + include 两种形式）覆盖无锁池取还吞吐、池空返回 `PoolExhausted`、租约析构归还、多线程并发安全与池 move 后可用契约。
- **修复 h2c 客户端测试的 listener 启动竞态与错误漏检**：`H2cServer` 新增无锁 `isReady()`，仅在 listener 完成 bind/listen 后报告就绪；`http2.h2ccl` 改为有界等待可观测 ready 状态，并完整处理 connect/shutdown 的 `std::expected` 错误。
- **更新 etcd 模块文档**：同步架构设计 / API 参考 / 使用指南 / 示例 / 性能测试 / 常见问题，新增 `docs/cpp/modules/etcd/refactor-plan.md` 重构执行文档。

## v4.4.0 - 2026-07-28

- **版本级别**：次版本（minor）
- **Git 提交消息**：`feat: 重构类型安全 CLI 解析接口并发布 v4.4.0`
- **Git tag**：`v4.4.0`

### 变更摘要

本次为 `v4.3.0` 之后的次版本发版，主线为重构 galay-utils 命令行解析能力：以编译期类型安全的 `Opt<T>` / `Positional<T>` 替换旧 `Arg` / `ArgValue` 接口，新增完整的选项、位置参数、变量绑定、多级子命令和帮助输出语义，并将错误统一为 `std::expected<void, CliError>` 显式传播。该公开 API 替换对直接使用旧 CLI 接口的调用方不兼容；由于未获得升级主版本的明确授权，本次按新增功能保守发布为 `v4.4.0`。构建版本号（`CMakeLists.txt` 与 `MODULE.bazel`）同步对齐至 `4.4.0`。

- **类型安全 CLI API**：新增 `opt<T>()`、`flag()`、`pos<T>()`、`sub()` 与 `on()` 声明入口，支持默认值、必选参数、外部变量绑定、重复参数、候选集合、命名位置参数和多级子命令；解析结果可直接通过 `value()` / `values()` 获取。
- **无异常错误传播**：数值转换使用 `std::from_chars` 或无异常浮点回退，解析失败通过 `CliErrorCode` / `CliError` 与 `std::expected` 返回；帮助和版本请求作为正常终止状态处理。
- **现代命令行语义**：支持 `--opt=value`、`-o value`、`-ovalue`、短选项合并、`--no-flag`、`--` 终止符、重复解析状态重置，以及父子命令必选校验和帮助优先级。
- **公开头边界重组**：将 CLI 实现拆分为 `app/{error,value,arg,positional,cmd,app}.hpp`，聚合入口与 C++ module prelude 同步更新；旧 `ArgType`、`ArgValue`、`Arg`、`addArg()`、`getAs()` 等接口不再保留。
- **测试与文档同步**：扩展 `utils.app_cli_config` 覆盖成功路径、无效值、必选参数、候选集合、位置参数、子命令、帮助/版本和重复解析边界；更新 utils API 参考与使用指南。全新 Release 构建下 `utils` 标签 19/19 通过。

## v4.4.1 - 2026-07-28

- **版本级别**：小版本（trivial）
- **Git 提交消息**：`refactor: 收敛 App 命令行执行入口并发布 v4.4.1`
- **Git tag**：`v4.4.1`

### 变更摘要

本次为 `v4.4.0` 之后的小版本发版，主线为收敛 galay-utils 的 `App` 公开执行入口：删除缺少实际使用场景的 `parseArgs()` 仅解析接口，统一由 `run()` 完成参数解析、帮助/版本处理、错误输出和命令回调执行。解析失败仍在内部通过 `std::expected<void, CliError>` 显式传播，再由 `run()` 转换为进程退出码。该公开 API 删除对直接调用 `parseArgs()` 的源码不兼容；版本级别按用户明确要求保持为小版本。构建版本号（`CMakeLists.txt` 与 `MODULE.bazel`）同步对齐至 `4.4.1`。

- **收敛 `App` 公开 API**：删除 `App::parseArgs()` 及其公开文档，保留 `run()` 作为唯一命令行生命周期入口。
- **测试与文档对齐**：移除 parse-only 专用测试，module import smoke 改为调用 `run()`；utils API 参考与使用指南不再展示已删除入口。
- **验证结果**：重新配置并构建 utils 测试，`utils` 标签 19/19 通过，`git diff --check` 通过。

## v4.4.2 - 2026-07-29

- **版本级别**：小版本（trivial，用户指定）
- **Git 提交消息**：`feat: 扩展 App 版本短选项与空参数帮助并发布 v4.4.2`
- **Git tag**：`v4.4.2`

### 变更摘要

本次为 `v4.4.1` 之后的小版本发版，主线为补齐 galay-utils `App` 的版本短选项与空参数帮助语义。`version()` 现在复用普通 flag 注册路径，可显式声明 `-v` 等短名；无命令行实参时 `run()` 直接输出 Usage。配套补齐 CLI 压力基准，并修正 RingBuffer 测试中已经落后于 `std::expected` 错误契约和 mmap 降级语义的断言。构建版本号（`CMakeLists.txt` 与 `MODULE.bazel`）同步对齐至 `4.4.2`。

- **版本短选项复用普通 option 注册**：`App::version(text, shortName)` 内部通过 `flag("version", shortName, ...)` 注册真实选项，短名、长名、帮助展示和查找统一走 `Cmd` 既有流程；`version("1.2.3", 'v')` 同时支持 `-v` / `--version`，默认 `shortName='\0'` 保持既有仅长选项行为。
- **空参数直接输出 Usage**：顶层 `App::run()` 在 `argc <= 1` 时打印帮助并返回 0，避免命令无参数时静默结束或先报告必选参数缺失。
- **CLI 边界测试与压力覆盖**：`utils.app_cli_config` 新增版本短名、帮助标签和空参数 Usage 断言；新增 `benchmark_utils_app_cli_dispatch_pressure`，10 万次压力下空参数帮助约 57 万次/秒、版本短选项约 187 万次/秒。
- **RingBuffer 测试对齐显式错误传播**：零容量边界改为检查 `RingBuffer::create(0)` 返回 `RingBufferError::kInvalidCapacity`，移除旧 `try/catch`；默认后端 iovec 断言允许 mmap 创建失败后合法降级为 vector，并校验全部片段总长度。
- **验证结果**：`utils.app_cli_config` 通过，`utils.buffer_queue_ring` 连续运行 10 次通过，CLI 压力基准通过，`git diff --check` 通过。当前受限 macOS 环境的 utils 全量测试仍有 3 项既有环境/专项假设失败：进程优先级设置权限，以及两个 mmap 专项用例在 mmap 创建失败并降级 vector 后仍要求单 iovec；均不由本次改动引入。

## v4.5.0 - 2026-08-07

- **版本级别**：次版本（minor，用户指定保持 v4）
- **Git 提交消息**：`feat: 重构 C API 并补齐 Channel family`
- **Git tag**：`v4.5.0`

### 变更摘要

本次为 `v4.4.1` 之后的次版本发布，自 v4.4.1 以来累计 28 个提交，主线是重构 galay-kernel 高性能并发通道体系，新增并优化 MPMC、MPSC 与 SPSC 有界/无界通道，并补齐 C ABI、协程超时、关闭排空和跨语言性能验证。仓库此前已记录 `v4.4.2` 版本元数据与发布说明，但未创建对应远端 tag；本次 `v4.5.0` 覆盖 `v4.4.1..HEAD` 的全部累计变更。构建版本号（`CMakeLists.txt` 与 `MODULE.bazel`）同步对齐至 `4.5.0`。

- **MPMC 通道体系**：新增基于固定容量 Vyukov ring 的有界通道和可回收分段结构的无界通道，提供同步、协程、批量、超时与 close/drain 语义；退役 block 逆序扫描、token 局部缓存和 waiter 冷路径进一步降低稳态开销。
- **MPSC 专用通道**：新增有界/无界 MPSC 实现，支持 producer token、无分配批量排空和每 producer 独占 SPSC ring 模式；修复换块、waiter/close 与失败发送边界，回退尚未成熟的统一工厂 API。
- **SPSC 数据面**：新增运行时与编译期容量 ring、分块复用无界队列及有界/无界异步通道；通过 endpoint split、本地 cursor、对端 cursor 缓存与 Linux 非对称内存屏障优化批处理和稳态轮询热路径。
- **C Channel family ABI 与公开边界**：C API 默认启用，移除旧平面 `bounded` / `mpsc` / `unsafe` channel 入口；按 `mpmc` / `mpsc` / `spsc` 拓扑和有界/无界类型提供完整 ABI，统一错误码、单条/批量收发、C coroutine 超时、关闭、容量状态与安装头验证。无界 MPMC/MPSC 提供线程专属 producer token，MPMC 另提供 consumer token；Linux 24 字节消息 MPMC 4P4C token 路径中位吞吐约 53.43M msg/s，较默认路径约 9.88M msg/s 提升约 5.2 倍。
- **异步 I/O 与调度边界**：C/C++ 异步 I/O 文件和公开类型统一为 `async_*` / `Async*`，异步同步原语归入 async 模块；waker 恢复改用 owner scheduler 无分配入口，并修复 HTTP/2 晚到事件导致的生命周期问题。
- **测试与性能证据**：补齐 MPMC/MPSC/SPSC 对照 Rust Crossbeam 的 paired runner、bootstrap 95% 置信区间、FIFO/checksum/drain 门禁和原始样本；新增部署与腾讯 Linux/NUMA/性能分析脚本，并停止跟踪本机性能产物。
- **累计修复**：修复 io_uring connect、HTTP/2 registration 稳定性、channel timeout 完成竞争、SPSC 跨块回收、MPSC waiter/close、Mongo topology、MySQL RSA OAEP 与 GCC 14 诊断等问题，并系统处理测试、benchmark 和清理路径中的非 `void` 返回值；TCP C API 的 socket 创建失败改为返回 I/O 错误，socket 权限受限时仅跳过依赖本地 socket 的 CTest。

## v4.5.1 - 2026-08-08

- **版本级别**：小版本（trivial，用户指定）
- **Git 提交消息**：`feat: 扩展 HttpWriter 移动发送与左值 Header 接口`
- **Git tag**：`v4.5.1`

### 变更摘要

本次为 `v4.5.0` 之后的小版本发布，累计收束工程准则文档与 `HttpWriter` 参数类别扩展。主线是让 TCP 请求/响应发送根据左值或右值显式选择保留或转移 body 所有权，并让请求头和响应头同时支持左值/右值调用；异步操作返回前已将待发数据保存到 writer，不持有传入对象引用。构建版本号（`CMakeLists.txt` 与 `MODULE.bazel`）同步对齐至 `4.5.1`。

- **显式的 body 所有权语义**：左值响应路径复制 body 到 writer 并保留原响应内容；新增的 TCP 右值请求/响应重载将 body 转移到 writer 自有存储，减少不必要拷贝并避免异步生命周期悬空。
- **左值/右值 header 调用对称**：`HttpResponseHeader` 与 `HttpRequestHeader` 新增左值入口，右值重载复用同一序列化路径；公开读写 API 注释统一明确 `co_await` 结果为 `std::expected<bool, HttpError>`。
- **测试与压测覆盖**：新增 writer overload 边界测试，覆盖编译期返回类型、左值 body 保留、右值 body 转移及 header 序列化；HTTPS 布局用例与 HTTP writer 压测同步扩展参数类别场景。
- **工程准则收敛**：同步精简 `AGENTS.md` 与 `CLAUDE.md`，强化最小端到端交付、模块边界、成熟依赖复用、显式错误传播与返回值处理约束。

## v4.6.0 - 2026-08-11

- **版本级别**：次版本（minor）
- **Git 提交消息**：`feat: 新增 PostgreSQL C++/C 客户端模块并完善测试压测体系`
- **Git tag**：`v4.6.0`

### 变更摘要

本次为 `v4.5.1` 之后的次版本发版，主线是新增 PostgreSQL wire protocol v3 C++/C 客户端模块，并完成真实 PostgreSQL 实例、安装消费、模块 facade、高并发对照和协议边界验证。构建版本号（`CMakeLists.txt` 与 `MODULE.bazel`）同步对齐至 `4.6.0`。

- **PostgreSQL C++ 客户端**：提供同步/异步连接、SCRAM-SHA-256、MD5/明文认证、simple/extended query、prepared statement、事务、pipeline、连接池和 move-only RAII lease；协议编码、解析、错误传播与连接复用均有边界覆盖。
- **PostgreSQL C ABI**：提供配置、连接、查询、prepared、事务、pipeline、结果集和连接池接口，明确 C ABI 协议边界、错误恢复与资源所有权；新增 TCP_NODELAY C API，并在 PostgreSQL 异步连接中生效。
- **工程交付入口**：新增 CMake/Bazel targets、安装导出、C++23 module facade、C/C++ 示例、CTest 与 benchmark，并补齐快速开始、架构、API、使用、性能、高级主题和常见问题文档。
- **真实实例与高并发验证**：使用 PostgreSQL 16 SCRAM 实例验证同步/异步 query、prepared、事务、pipeline、连接池、lease、错误后复用及 C ABI；Galay/libpq 采用相同 SQL、连接数、查询量和成功判定进行公平对照，96 clients 两端均 `9600/9600` 成功，性能明细见 `docs/cpp/modules/postgres/08-性能测试报告-2026-08-10.md`。
- **构建与环境验证**：全量 CMake 构建、PostgreSQL CTest、无 PostgreSQL skip 行为、安装 consumer smoke、GCC 14.2 module facade 编译、风格审计和 `git diff --check` 已通过；Bazel 与 CMake module file set 受当前环境未安装 Ninja/Bazel 影响，已明确记录。

## v4.7.0-beta - 2026-08-12

- **版本级别**：次版本预发布（minor beta）
- **Git 提交消息**：`feat: 发布 PostgreSQL C 客户端 v4.7.0-beta 预发布版`
- **Git tag**：`v4.7.0-beta`

### 变更摘要

本次为 `v4.6.0` 之后的 PostgreSQL C 客户端 beta 预发布，收束查询压测、结果集复用、协程 I/O 生命周期强化及 `postgres.h` 注释补全。构建版本号（`CMakeLists.txt` 与 `MODULE.bazel`）同步对齐至 `4.7.0`；预发布标识通过 Git tag `v4.7.0-beta` 表达。

- **查询压测入口**：新增真实 PostgreSQL simple query C benchmark，支持并发 client、查询量、预热、IO scheduler、timeout 和 SQL 配置，并报告成功率、QPS 与 p50/p95/p99 延迟。
- **结果集复用 API**：新增 result-set 创建/重置及 `galay_postgres_client_query_into_async`，保留字段、行和值容量，减少循环查询中的重复分配。
- **协程 I/O 与生命周期**：复用 PostgreSQL 客户端收发缓冲和 wait request，补齐 per-client 串行操作保护、错误后的协议状态清理、result view 失效和 pool lease 借用约束。
- **文档与验证**：补全 `postgres.h` 公开 API 注释，新增 C/C++ 性能文档，并通过 Release 构建、C surface/loopback、真实 PostgreSQL 集成测试和 C benchmark（`40000/40000`，约 `8072.88 QPS`）。

## v4.8.1 - 2026-08-16

- **版本级别**：修订版本（patch）
- **Git 提交消息**：`chore: 发布 v4.8.1 并收束 C API 与运行时变更`
- **Git tag**：`v4.8.1`

### 变更摘要

本次为 `v4.8.0` 之后的修订版本，累计收束 4 个提交，主线是原生 C11 C ABI/runtime 迁移、HTTP/2 内部命名整理、多调度器 benchmark 对照，以及 C API 协议边界修复。版本按修订级别递增至 `v4.8.1`，未改变主版本与次版本号。

- **原生 C ABI 与 runtime**：C API 运行时、协程、网络 I/O、文件 I/O、watcher 和 bounded channel 迁移到原生 C11 实现，移除旧 bridge 与无界 wrapper ABI，补齐构建、安装、示例、测试和 benchmark 接线。
- **HTTP/2 与定时器整理**：完成 HTTP/2 kernel dispatcher/scheduler 与 kernel timer manager 的文件和 include 重命名，保持跨模块引用、测试、示例和文档一致。
- **多调度器性能对照**：C++ TCP client 支持按连接轮询多个 I/O scheduler；libuv baseline 支持多线程 event loop 与 `SO_REUSEPORT`，并补充双进程 TCP/UDP 回环和 benchmark 测量合同。
- **C API 协议边界修复**：HTTP/2 C API 移除 nghttp2，改用仓库内置 HPACK 编解码器；补齐 HPACK 静态索引、Huffman、动态表、长字段和溢出处理，收紧 HTTP/HTTP2/MCP/WS 的输入校验、握手随机性、JSON/URL/header 边界及窗口更新失败回滚。
- **验证结果**：C 测试与 benchmark 已完成回归；PostgreSQL 真实实例测试和 benchmark 仅因当前环境缺少外部实例而跳过/阻塞。

## v4.9.0 - 2026-08-17

- **版本级别**：次版本（minor）
- **Git 提交消息**：`chore: 发布 v4.9.0 并收束调度与多线程监听优化`
- **Git tag**：`v4.9.0`

### 变更摘要

本次为 `v4.8.1` 之后的次版本发版，主线是降低 C/C++ kernel 调度与 epoll reactor 热路径开销，修复合并读写事件的双向分发缺口，并为 C TCP socket 增加 `SO_REUSEPORT` 能力和每 I/O scheduler 独立 listener 的多线程服务端模式。构建版本号（`CMakeLists.txt` 与 `MODULE.bazel`）同步对齐至 `4.9.0`。

- **C kernel 调度与 reactor 优化**：ready queue 恢复节点开始真正消费缓存池，避免每次唤醒的 `calloc`/`free`；epoll 改用 ET 持久注册并跳过未变化的 `epoll_ctl`，跨线程入队通过 eventfd 立即唤醒 reactor。
- **C++ epoll 与本地调度环优化**：关闭 work-stealing 时启用 owner-only 本地 ring 快速路径，精简 FILEREAD/FILEWATCH 的 Waker 拷贝；合并的 `EPOLLIN|EPOLLOUT` 事件会在 controller 有效时继续分发另一方向，覆盖普通 WRITE 与只读 sequence 共存场景。
- **C 多线程 TCP 监听**：新增 `galay_c_tcp_socket_set_reuse_port`，并将 C TCP 压测服务端改为每个 I/O scheduler 各自持有 `SO_REUSEPORT` listener 和 accept 协程，使连接由内核分发到监听线程。
- **测试与性能验证**：C++ kernel `178/178`、C kernel `23/23` 测试通过，Release/epoll 构建成功；四线程 TCP 对照中三端均完成 `128/128` 连接且 `errors=0`，中位 QPS 为 C `27,967`、C++ `29,959`、libuv `30,812`。

## v4.9.1 - 2026-08-26

- **版本级别**：小版本（trivial，用户指定）
- **Git 提交消息**：`feat: 统一 HTTP 静态文件异步读取路径并发布 v4.9.1`
- **Git tag**：`v4.9.1`

### 变更摘要

本次为 `v4.9.0` 之后的累计小版本发版，收束此前未打 tag 的 runtime、timeout、调度器、宏配置与性能基线变更，并新增 HTTP 静态文件统一异步读取路径。版本级别按用户明确要求保持为小版本；构建版本号（`CMakeLists.txt` 与 `MODULE.bazel`）已对齐至 `4.9.1`。

- **HTTP 静态文件异步读取器**：新增 `StaticFileReader` / `StaticFileSession`，统一 metadata、完整读取、分块读取、单/多 range 读取和 sendfile descriptor 打开；HTTP MEMORY、CHUNK、single-range 与 multi-range 路径不再在 I/O scheduler 上直接执行同步 open/read/lseek。io_uring 使用 `AsyncFile`，其他后端将阻塞文件操作交给 blocking executor。
- **文件生命周期与运行时收尾**：新增 `AsyncFile::adopt()` 接管已打开 descriptor；`BlockingExecutor::stop()` 与 Runtime 停止顺序先排空阻塞任务，保证 completion waker 在 scheduler 仍存活时完成；补充 `t90_static_file_reader` 与静态路径源码约束测试。
- **任务与 I/O 调度边界**：Runtime 根任务拆分为 IO/CPU 入口，AsyncTcpSocket 补齐 `readExact` / `writeAll`；惰性 timeout timer、显式 timeout policy、sequence 完成仲裁、poll 超时统一计算与 owner-only ready ring 优化同步落地。
- **内核与跨语言基线**：C ready queue 改为无锁 MPSC 并补齐 reactor inflight 生命周期，C++/C 调度宏集中到公共头；Boost.Asio C++ TCP/UDP 公平对照、10ms 接收超时、测量合同和归档门禁同步更新。
- **累计修复与验证**：修复 C 协程超时唤醒的任务引用竞争、epoll pending 注册移动后的取消路径及 io_uring sequence 完成超时竞争；相关 kernel、HTTP 静态 reader、源码约束与 scheduler 回归测试已通过，io_uring 目标完成编译验证。

## v4.9.2 - 2026-08-26

- **版本级别**：修订版本（patch）
- **Git 提交消息**：`fix: 收敛 HTTP 路由错误处理与失败日志级别`
- **Git tag**：`v4.9.2`

### 变更摘要

本次为 `v4.9.1` 之后的修订版本，收束 1 个 HTTP 路由错误处理修复提交。构建版本号（`CMakeLists.txt` 与 `MODULE.bazel`）已同步更新至 `4.9.2`。

- **收敛断开连接判断**：移除基于错误消息文本的断开连接猜测，HTTP 路由处理仅依据明确的 `kConnectionClose` 错误码识别连接关闭。
- **提升失败日志可观测性**：响应发送失败与路由连接关闭失败统一记录为 `ERROR` 日志，避免关键错误被低级别日志掩盖。
- **验证结果**：CMake 与 Bazel 版本元数据均为 `4.9.2`；HTTP 模块最小构建通过，`git diff --check` 通过。

## v4.9.3 - 2026-08-26

- **版本级别**：小版本（trivial）
- **Git 提交消息**：`chore: 清理源码包中的临时报告与重复资源`
- **Git tag**：`v4.9.3`

### 变更摘要

本次为 `v4.9.2` 之后的小版本清理，目标是缩小源码包并阻止本地测试汇总再次进入提交。保留 HTTP 路由测试与代理示例实际使用的 `test/cpp/http/static_files`，移除未被仓内构建或测试引用的重复 fixture 和历史竞品压缩源码包。构建版本号（`CMakeLists.txt` 与 `MODULE.bazel`）同步更新至 `4.9.3`。

- **移除本地验证输出**：删除 `benchmark_run_results.txt` 与 `test_failure_summary.md`，并在 `.gitignore` 增加精确规则。
- **移除重复测试资产**：删除 `test/cpp/http2`、`test/cpp/ws` 下未引用的 `static_files` 副本，以及三套协议目录下未引用的 `files/test_*.bin` 大文件 fixture；HTTP/2 静态文件测试继续在运行时创建临时 fixture。
- **移除未接入构建的竞品源码包**：删除 `thirdparty/libwebsockets-4.5.8.tar.gz`，历史 benchmark 记录改为要求从官方源码获取并校验 SHA-256。

## v4.9.4 - 2026-08-28

- **版本级别**：修订版本（patch，小版本）
- **Git 提交消息**：`fix: 对齐 v4.9.4 版本元数据与模块开关`
- **Git tag**：`v4.9.4`

### 变更摘要

本次为 `v4.9.3` 之后的修订版本，收束并行 DAG 与调度器重命名、协程帧分配回收优化、停机竞态错误传播、注释统一及 C++23 模块构建调整。版本按修复与构建配置优化升 patch 至 `v4.9.4`。

- **并行执行能力**：新增结构化 `ParallelGraph` DAG、依赖与拓扑校验、同步 `ParallelWorkItem` 队列，并将 `ComputeScheduler` 统一重命名为 `ParallelScheduler`；停机接纳协议和恢复失败状态传播补齐边界覆盖。
- **协程帧生命周期**：完善 TaskPromise 的分配失败回调、普通/sized/aligned delete 入口、分桶 recycler 与 teardown fast path，修正真实 bucket 回收并补充压力 benchmark。
- **C++23 模块交付**：默认关闭原生模块扫描并开启 `.cppm` 接口安装，仅保留 kernel、postgres、rpc 的原生模块文件集；RPC 在接口不安装时使用独立 OBJECT 目标维持模块依赖，etcd 模块宏应用路径同步修正。
- **版本元数据与开关统一**：CMake `project()` 与 Bazel `module()` 版本均对齐至 `4.9.4`；移除无独立功能的 `ENABLE_CPP23_MODULES` cache 别名及旧文档引用，统一使用 `GALAY_ENABLE_CPP23_MODULES`。
- **验证与文档**：并行调度、协程帧、模块安装布局及相关源码约束测试与 benchmark 接线同步更新，注释统一为中文并保留必要技术术语。

## v4.9.5 - 2026-08-29

- **版本级别**：修订版本（patch）
- **Git 提交消息**：`chore: 内置 concurrentqueue 并同步构建版本`
- **Git tag**：`v4.9.5`

### 变更摘要

本次为 `v4.9.4` 之后的修订版本，主线是将 moodycamel concurrentqueue 纳入 Galay 源码包并统一第三方头文件安装与引用路径，同时修复 GCC C++23 模块预包含边界。构建版本号（`CMakeLists.txt` 与 `MODULE.bazel`）同步对齐至 `4.9.5`。

- **内置 concurrentqueue 依赖**：随源码分发 concurrentqueue 头文件、许可证与说明，安装到 `include/galay/thirdparty/concurrentqueue`，构建和消费 Galay 不再依赖主机上的 concurrentqueue 包。
- **统一引用与安装验证**：C++ 源码、模块 prelude、tracing benchmark 及安装布局测试统一使用 `galay/thirdparty/concurrentqueue` 路径，并验证第三方头文件、许可证和实际队列操作可被安装后的 consumer 使用。
- **GCC 模块兼容修复**：模块 prelude 预包含 `mm_malloc.h`，避免 x86 intrinsic 辅助定义进入 `galay.kernel` 导出模块作用域。

## v4.10.0 - 2026-08-29

- **版本级别**：次版本（minor）
- **Git 提交消息**：`feat: 内置 simdjson 并修复 GCC16 模块导出边界`
- **Git tag**：`v4.10.0`

### 变更摘要

本次为 `v4.9.5` 之后的次版本发版，主线是将 simdjson 纳入 Galay 源码包并完善 C++23 模块接口交付，同时修复 GCC 16 CMI 序列化和模块 ABI 边界问题。构建版本号（`CMakeLists.txt` 与 `MODULE.bazel`）同步对齐至 `4.10.0`。

- **内置 simdjson 依赖**：随源码分发 simdjson v4.6.9 单头文件与静态实现，构建导出 `galay::simdjson`，安装到 `galay/thirdparty/simdjson`，不再依赖宿主 simdjson 或 pkg-config。
- **C++23 模块接口收敛**：新增模块 prelude 生成器，为各模块统一生成全局头片段和显式 `export extern "C++"` 边界，并同步安装 `.cppm` 与 `module_prelude.hpp`。
- **兼容性与 ABI 修复**：调整 simdjson formatter helper 的 linkage 以兼容 GCC 16 CMI，修复跨模块常量 ODR、HTTP/2 awaitable 自包含声明及 tracing logger 命名冲突。

## v5.0.0 - 2026-08-29

- **版本级别**：主版本（major，用户指定）
- **Git 提交消息**：`chore: 发布 v5.0.0 并同步 Bazel CMake mcpp 构建元数据`
- **Git tag**：`v5.0.0`

### 变更摘要

本次为 `v4.10.0` 之后的主版本发版，按用户指定将版本提升至 `v5.0.0`。本版本收束 Redis 异步客户端与 TLS 构建入口重构，并修正 mcpp Linux 静态链接方式；删除独立的 Redis TLS 构建目标属于构建接口边界变化。CMake、Bazel 与 mcpp 三套构建元数据统一对齐至 `5.0.0`。

- **统一 Redis 异步客户端与 TLS 构建入口**：普通 Redis 与 Rediss/TLS 实现合并到 `async/client.h` / `async/client.cc`，由 `GALAY_SSL_FEATURE_ENABLED` 控制 TLS 编译；`redis + ssl` 自动构建两种客户端，Redis-only 构建保持无 OpenSSL 依赖。
- **收敛构建目标与公共引用**：移除独立的 `redis-tls` feature/target 及拆分客户端文件，Bazel、CMake、mcpp manifest、C++23 模块前导、测试、benchmark、examples 和文档引用同步到统一入口。
- **修正 mcpp Linux 链接方式**：Galay mcpp 目标改为静态归档并移除 `mcpp/libaio.map` 版本脚本，使最终消费者能够解析 libaio 默认 `@@LIBAIO_*` 符号。

## v5.0.1 - 2026-08-30

- **版本级别**：修订版本（patch，小版本，用户指定）
- **Git 提交消息**：`fix: 修复模块前导 intrinsic 头文件的跨平台导出边界`
- **Git tag**：`v5.0.1`

### 变更摘要

本次为 `v5.0.0` 之后的修订版本发版，修复 C++23 模块 prelude 在非目标平台预包含 intrinsic 头文件导致的导出边界问题，并补充生成器与已生成文件的回归检查。CMake、Bazel 与 mcpp 三套构建元数据统一更新至 `5.0.1`。

- **收紧 intrinsic 头文件守卫**：`intrin.h` 仅在 MSVC ABI 下预包含，`emmintrin.h` 仅在 x86 架构且头文件可用时预包含，避免 Clang/GCC 非目标平台的转发头或 TU-local 定义进入模块导出范围。
- **补充回归验证**：新增 `scripts.module_prelude_intrin_guard` 测试，检查生成器和所有已生成 module prelude 均保持平台条件。
- **同步构建版本**：CMake `project()`、Bazel `module()` 与 mcpp `[package]` 版本均对齐至 `5.0.1`。

## v5.0.2 - 2026-08-30

- **版本级别**：修订版本（patch）
- **Git 提交消息**：`fix: 修复 Clang 22 模块导出中的 AIO await_suspend 命名空间边界`
- **Git tag**：`v5.0.2`

### 变更摘要

本次为 `v5.0.1` 之后的修订版本，修复 Clang 22 编译 `galay.kernel` 时对
`async_aio.h` 中类外模板成员定义位置的模块语义诊断。定义仍保持模板可见，
Linux `USE_EPOLL` AIO 后端、公开 API、ABI 和传统头文件包含方式均不变；CMake、
Bazel 与 mcpp 三套构建版本元数据同步更新至 `5.0.2`。

- **修正 AIO 模板命名空间作用域**：将 `AioCommitAwaitable::await_suspend` 的类外
  定义放回 `namespace galay::async` 块中，使其在 `export extern "C++"` 导出的头文件
  边界内仍是标准 namespace-scope 定义，Clang 22 不再将其当作错误的全局限定成员定义。
- **保留完整实现与成员绑定**：模板定义继续直接访问 `m_controller`、`m_waker`、
  `m_result` 等原对象成员，未关闭 `USE_EPOLL`、删除 AIO 源文件或改变调用签名。
- **回归验证**：新增 kernel 源码边界断言，并以 GCC 14.2、Clang 22.1.8 的 CMake
  原生模块目标和 mcpp 模块消费者验证 `galay.utils` / `galay.kernel` 导入；Epoll AIO
  eventfd rearm、ownership surface 与 intrinsic guard 测试继续通过。

## v5.0.3 - 2026-09-01

- **版本级别**：修订版本（patch，小版本，用户指定）
- **Git 提交消息**：`chore: 发布 v5.0.3 并同步构建版本元数据`
- **Git tag**：`v5.0.3`

### 变更摘要

本次为 `v5.0.2` 之后的修订版本发版，收束 1 个未打 tag 的修复提交，主线是修复
Clang 22 C++23 模块导出边界，并统一跨模块 `shared_ptr` 原子访问方式。CMake、Bazel
与 mcpp 三套构建版本元数据同步更新至 `5.0.3`。

- **修复 etcd 模块导出边界**：将异步、集群和同步 etcd 客户端的类外成员定义放回
  `galay::etcd` 命名空间作用域，避免 Clang 22 在模块接口中将全限定成员定义误判为
  非命名空间作用域并导致 feature 构建失败。
- **统一 `shared_ptr` 原子访问方式**：MCP、RPC 与 HTTP/2 static-file 缓存改用普通
  `std::shared_ptr` 配合标准原子自由函数，保留快照发布、无锁读取和异步发送队列的
  生命周期语义，移除 `std::atomic<std::shared_ptr<T>>` 实例。
- **明确 static-file 缓存语义**：补充小文件 body 只发布一次、不会自动感知磁盘文件
  更新，以及发送队列通过 `shared_ptr` 快照持有 body 生命周期的说明。

## v5.1.0 - 2026-09-08

- **版本级别**：次版本（minor）
- **Git 提交消息**：`feat: 扩展 TCP/UDP socket 共享生命周期与关闭语义`
- **Git tag**：`v5.1.0`

### 变更摘要

本次为 `v5.0.3` 之后的次版本发版，自 v5.0.3 以来累计 5 个提交，主线为扩展 TCP/UDP socket 共享所有权与统一资源关闭语义，并累计纳入目录重构、测试稳定性提升和 shared_ptr 原子 API 弃用警告消除。

- **扩展 TCP socket 共享所有权**：`AsyncTcpSocket` 支持通过 `clone()` 共享底层控制器，并由最后一个持有者负责关闭 socket；补充未等待关闭请求的资源兜底处理。
- **扩展 socket 共享所有权到 UDP**：`AsyncUdpSocket` 支持通过 `clone()` 共享底层控制器，统一移动、析构和异步 `close()` 的最后持有者关闭语义。
- **拒绝已持有资源的重复打开**：新增 `IOErrorCode::kAlreadyOpen`；`AsyncAio`/`AsyncFile`/`FileDescriptor` 的 `open()` 在已持有 fd 时返回 `IOError(kAlreadyOpen, 0)` 并保留现有 fd，不再主动关闭后重开。
- **统一关闭已失效 TCP socket 的错误语义**：`AsyncTcpSocket::close()` 对 moved-from、空 controller 和 invalid fd 返回 `IOError(kClosed, 0)`，并显式处理析构关闭路径的返回值。
- **完善失效 socket 操作检查**：TCP/UDP moved-from 或 invalid socket 的同步操作和异步 `close()` 返回 `IOError(kClosed, 0)`，避免空 controller 解引用和错误码被调度器状态覆盖。
- **修复 reactor 关闭路径错误传播**：`EpollReactor::addClose` 不再忽略 `::close` 失败，返回对应 errno；`KqueueReactor::addClose` 仅在关闭成功后才将 handle 置为 invalid。
- **统一文件 IO 失效状态错误语义**：AsyncAio/AsyncFile 的 `size()` 和 `sync()` 在 invalid 或 moved-from 状态下返回 `IOError(kClosed, 0)`。
- **统一 C++ 示例模块目录**：将 14 个 `examples/cpp/<module>/import/` 目录重命名为 `mcpp/`，同步各模块 CMake glob、README、API 文档、使用指南和示例审计脚本。
- **提升 IO 回归测试稳定性**：`t17_iov` 默认使用服务端绑定端口 `0` 后读取内核分配端口，避免临时探测端口与实际绑定之间的竞态。
- **缩短并发回归测试耗时**：收敛 AsyncMutex、AsyncWaiter 和 MPMC 唤醒测试的重复次数及内部等待期限。
- **消除 shared_ptr 原子 API 弃用警告**：RPC、MCP 和 HTTP/2 static-file cache 改用 `std::atomic<std::shared_ptr<T>>` 的成员操作，保持原有内存序、快照发布和无锁读取语义。

## v6.0.0 - 2026-10-06

- **版本级别**：主版本（major）
- **Git 提交消息**：`chore: 清理中间文档提交历史并重新发布 v6.0.0`
- **Git tag**：`v6.0.0`

### 变更摘要

本版本收束自 `v5.1.0` 以来的架构调整、功能扩展与全量构建修复。
调度器 CRTP 分派、Runtime 注入接口删除、IOController 稳定地址所有权、
RPC/MCP owner 契约与 utils 公开目录均发生破坏性变化，按主版本发布。
CMake、Bazel 与 mcpp 版本元数据统一为 `6.0.0`。

- **调度器与完成协议**：按 IO 后端共享 CRTP 实现，配置提供构造容量；
  Runtime 只拥有内置调度器。epoll/io_uring 单次 accept 接入 typed completion，
  补齐结果冻结、slot/timer/frame 借用解除、accepted fd 回收和停止压力回归。
- **明确 owner 与稳定地址契约**：RPC 缓存/取消域、MCP v2 HTTP 状态由单 owner
  串行管理；修复 SSL/AsyncFile 移动和 epoll 并发握手超时，控制器由稳定地址 owner 持有。
  修复 MPMC pump CAS 交接活锁、epoll 批量注册错误与异步操作恢复后的资源生命周期问题。
- **公开工具接口与 serde**：按 system/buffer/thread 等职责重组 utils，新增 Env、
  CPU/NUMA/Memory 控制、资源查询和策略恢复，保留系统失败原因；统一 serde submodule
  与 JSON/TOML 结构体序列化，MCP/etcd 统一使用显式结果 API。
- **C 资源优化与退出修复**：sleep 共用 scheduler deadline，移除每次 sleep 的 timerfd；
  实现 kqueue reactor，补齐唤醒与资源错误传播。期限和无限期 I/O 等待独立保活，
  scheduler 销毁取消并释放等待/ready task、清理 controller 注册状态，覆盖退出后 socket 关闭。
  64 个并发 sleep 在 fd 上限 32 下完成三轮，未据此宣称吞吐或延迟收益。
- **全量编译与模块安装**：修复旧 IOController 移动断言、Rediss 初始化 awaitable、
  Mongo 导出、十个 prelude 漂移和运行目录依赖；安装的 postgres/rpc 目标直接携带后端宏，
  serde 提供静态模块库与可重建 BMI 的源码/依赖元数据。原生 CMake 模块及安装消费者
  要求 CMake >= 3.31；修复关闭模块接口安装后的导出目标泄漏，根项目与 serde 的
  经典头文件消费者均使用 CMake 3.28 验证通过。
- **性能与回归**：保留七项局部采用对应的源码、生命周期与并发回归，以及成对测量工具；
  局部采用不代表历史综合性能门禁或生产 Runtime drain 完成。
- **历史与文档清理**：从近期提交及关联开发分支历史中移除中间计划、交接、
  临时审查/验证报告和原始 benchmark 证据，清掉仅承载这些文档的提交；
  保留正式模块使用/API/性能测试文档、基准源码及既有版本 tag。
  机器配置移至 `docs/performance/machine_config.md`，同步正式压测文档引用；
  中间文档和新生成的原始结果加入忽略规则，本地资料单独保留。
- **原发布验证记录**：CMake 全模块、C API、示例与 benchmark 编译通过；628 项 CTest 中
  587 通过、36 跳过、5 禁用、0 失败。mcpp/LLVM 22.1.8 `full` Release 全量构建通过，
  21 个程序中 19 通过、2 个后端条件跳过。C sanitizer、Linux libkqueue、原生模块安装、
  经典 C/C++ 消费者与隔离 PostgreSQL/MySQL/Mongo/Redis/etcd/RPC 矩阵通过。
  上述结果来自原发布验证，本次历史清理未重新运行全量构建或性能测量；
  未在原生 macOS/FreeBSD/Windows 重新验证，跳过和禁用项不计作通过。
- **本次清理验证**：核对 CMake、Bazel、mcpp 版本均为 `6.0.0`，
  逐提交扫描发布分支和关联开发分支，确认清理路径不再进入近期历史；
  清理前后生产源码、测试、基准程序和构建配置一致。

## v6.1.0 - 2026-10-07

- **版本级别**：次版本（minor）
- **Git 提交消息**：`feat: 新增类型化 REST API 与内嵌 Swagger 文档并发布 v6.1.0`
- **Git tag**：`v6.1.0`

### 变更摘要

本次为 `v6.0.0` 之后的次版本发版，新增可选的类型化 HTTP/1 REST 与 API Docs 模块，收束 serde v0.4.0 集成、真实 HTTP/1 执行、OpenAPI 3.1、默认内嵌官方 Swagger UI、安装消费和离线浏览器验收。父仓库固定使用已独立发布的 serde v0.4.0，不重发 serde 或移动其既有 tag。

- **类型化 REST 与 OpenAPI**：新增 `galay-api` / `galay::api`，由 `ApiBuilder` 一次登记路由、Input/Output、成员指针参数来源、操作元数据和 handler；path/query 执行字段校验，JSON body 只解码剩余字段。Schema 与真实 serde codec 共用字段外部名、约束和枚举编码，输入/输出 required 与 nullable 分离，uint64 不经 double，bool 枚举保持 boolean，固定 array、容器限制和合法枚举集合准确映射。
- **静态文档策略**：新增 `ApiServer<Policy = NoSwagger>` 和 `ApiDocsPolicy` concept，采用按值策略与组合，不向底层 HTTP server 增加虚函数。`NoSwagger` 是空实现，`HttpSwagger` 默认安装 `/openapi.json`、`/docs` 及资源；应用可实现自定义策略，文件资源必须显式调用 `install_docs_from_directory`，缺失时不会 fallback 到内嵌资源或 CDN。
- **默认内嵌 Swagger UI**：固定官方 `swagger-ui-dist@5.17.14`，构建期验证七项上游 SHA256，并将 JS、CSS、favicon、LICENSE、NOTICE、README 和校验清单编译进可选 API 库。运行时不读取源码树、工作目录或 `share/galay/swagger-ui`；安装后移动前缀、删除元数据目录或在空部署目录运行，默认文档仍可用。
- **HTTP/1 错误与生命周期**：修复未匹配 HTTP 路由返回真实 404；显式处理 Task 调度错误、业务错误、编码、发送及失败清理，保持错误文档与实际响应一致。builder build 后冻结，路由、handler、文档和资源在 builder/PreparedApi 销毁后仍自持；HEAD、NoContent、204/205 不发送 body 或错误 Content-Type。
- **命名约束**：在 `AGENTS.md` 固定 Galay 自有函数 `snake_case`、类型 `PascalCase`；新增 `ApiServer::is_running` 同步测试、安装消费、示例和文档，不保留旧名包装，也不把规则落盘视为完成全仓历史迁移。
- **构建、示例和验证**：CMake、Bazel、mcpp 版本元数据统一为 `6.1.0`，API 默认关闭且开启时明确要求 HTTP 与 serde；新增 Users GET/POST 示例、`--export` 离线导出、安装后独立消费和 serde v0.4.0 字段契约示例/测试。实际验收范围为 GCC14、C++23 include、Linux epoll、共享库：API 12/12、HTTP/serde 定向回归 21/21、ASan/UBSan/泄漏检查 9/9、安装消费 3/3、OpenAPI 3.1 与 45 个 JSON Schema 边界、桌面/移动离线浏览器通过；九个服务资源逐字节一致，七项上游 SHA256 均正确。Bazel、mcpp/native modules、Clang、io_uring、静态库及其他平台组合未实际运行，本次未重新执行全仓回归或性能测量；HTTP/2、HTTPS typed 路由与 WS/AsyncAPI 不实施。

## v6.2.0 - 2026-10-07

- **版本级别**：次版本（minor，中版本）
- **Git 提交消息**：`refactor: 统一函数蛇形命名并复核优化取舍发布 v6.2.0`
- **Git tag**：`v6.2.0`

### 变更摘要

本版本收束自 `v6.1.0` 以来的 API 错误码命名提交与本次全仓函数命名迁移，
同步 CMake、Bazel、mcpp 版本为 `6.2.0`。按用户指定的小/中版本范围选择中版本，
**不代表源码或 C++ ABI 兼容**：旧函数名不再存在，消费者必须修改调用并重新编译，
不可混用旧 C++ 共享库。第三方依赖及 serde v0.4.0 的 gitlink 不变。

- **函数统一蛇形命名**：Galay 自有公开/私有成员、静态/模板方法、自由函数、内部
  helper 和命名回调统一为 `snake_case`；同步 C/C++ 桥接、模块消费、测试、示例、
  benchmark、当前文档及使用 skill。典型接口为 `get_next_io_scheduler`、`block_on_io`、
  `io_scheduler_count`、`add_handler`、`is_running`、`handle_non_block`、`base64_encode`。
  不保留别名、包装或 fallback；类型名称、C API 前缀、标准/外部契约、协议字段和
  稳定错误字符串保持不变。`Deadline::deadline_time` 与 blacklist 的两个 `set_*`
  接口避免既有别名/字段重名；新增正向及旧名不存在的回归。
- **累计 API 错误码迁移**：全部 16 个 `ApiErrorCode` 枚举项改为 `k` 前缀加
  `PascalCase`，同步实现、消费与命名准则；枚举值、HTTP 状态、JSON/日志错误码字符串
  不变。覆盖稳定名称、JSON 编码、默认 Bad Request 和未知枚举诊断。
- **优化评估而非性能承诺**：IO 配置模板、预设测试/示例与公共调度逻辑已完成，
  Timer 已可配置 tick 并在启动前替换管理器。保留 `std::expected`，不增加错误码/out
  传播协议、Timer 模板/插件层或没有生产消费点的并行配置入口。
  原计划 5-15% / 3-8% 数字没有真实负载成对测量依据，撤销这些预期；
  `IOError(kDisconnectError, 0).code()` 为零也不能用作成功哨兵。本轮没有性能对比，
  不宣称吞吐或延迟改善。正式依据见 `docs/cpp/modules/kernel/21-重构评估.md`，
  根目录两份已忽略的中间文档仅更新本地，历史 release 和原始性能证据不改写。
- **测试修复**：安装消费者文件改为既有 `tNN_<scenario>.cc` 规范。修复 API policy
  的 procfs 线程基线竞态，只在捕获下一场景基线前等待上一 Runtime 线程退出；
  启动/安装后的资源断言仍立即严格比较。迁移前 sanitizer 程序可复现，修复后
  开启泄漏检查连续 30 次通过，不改变生产 Runtime 生命周期。
- **构建与回归**：Linux x86_64 / GCC 14 / C++23 / epoll / Release 共享库启用全部
  模块、可选 API、C ABI、示例、benchmark 与 RPC etcd 接入，全量构建通过。
  最终串行 CTest 共 642 项：601 通过、36 跳过、5 禁用、0 失败；io_uring 定向 6/6、
  ASan/UBSan/泄漏检查 16/16、移动安装前缀的 API 消费者 3/3 通过。
  mcpp / LLVM 22.1.8 `full` Release 原生模块构建通过，21 个程序中 19 通过、
  2 个后端条件跳过；14 个模块 prelude 校验与语法树命名审计通过。
- **验证边界与剩余风险**：前一轮并行回归的 `rpc.t30.deadline.cancel` 因 PID 派生
  端口占用返回 `EADDRINUSE`，当轮 600 通过、36 跳过、5 禁用、1 失败；该用例连续
  20 次通过后完整串行验证得到上述最终计数，仍保留既有测试端口碰撞风险。
  Bazel、原生 macOS/BSD kqueue、Windows、可选 API 原生模块及全部后端/链接方式
  组合未实跑；外部数据库/集群门控项保持跳过，跳过、禁用和未运行项不计作通过。

## v7.0.0 - 2026-10-11

- **版本级别**：主版本（major）
- **Git 提交消息**：`chore: 发布 v7.0.0 并同步版本元数据`
- **Git tag**：`v7.0.0`

### 变更摘要

本版本收束自 `v6.2.0` 以来的 14 个提交。类型化 API 的公开构建入口和 MCP
编解码接口发生不兼容变更，消费者须迁移调用并重新编译。CMake、Bazel、mcpp
版本统一为 `7.0.0`；完整累计变更及逐轮验证范围见 `CHANGELOG.md`。

- **四种 HTTP 传输共用原生 Builder**：HTTP、HTTPS、h2c prior knowledge、H2
  统一提供 `add_api`、`add_handler`、`add_request_handler`，共用 DTO、绑定、校验及
  错误契约；删除公开 `ApiBuilder`、`ApiServer`、`PreparedApi` 和独立文档 policy，
  不保留兼容入口。可选文档模式提供 OpenAPI 3.1.0 与内嵌 Swagger UI 5.17.14，
  九项资源直接编译到源码，默认构建和运行无需外部资源目录。
- **MCP 使用 serde**：通用 JSON 解析、动态值、序列化与 Schema 构建交给 serde，
  删除自有 parser、DOM、writer 及 Schema 包装，协议入口统一为 `encode` / `decode`。
  依赖声明为 serde `0.5.0`，子模块固定于 `80421925f779a2eb4514f464f4485b1a8b8d2d66`
  （包含该版本之后的 macOS 兼容修复）；保留 JSON-RPC envelope 与业务错误边界。
- **协议与协程正确性**：修复 HTTP HEAD 响应和代理等待不存在响应体、HPACK 表索引、
  HTTP/2 流控窗口及连接停止生命周期；修复 io_uring SEND_ZC 通知前复用 buffer、
  超时 RECV 消耗后续数据、多个 Runtime 共用定时器及 RPC channel 关闭问题。
  任务完成通知收敛为单原子状态，补齐丢唤醒回归；timer wheel 按实际 deadline
  调度，避免空闲 tick 后提交任务提前触发。
- **平台与维护**：修复 macOS/kqueue 构建和 Runtime 关闭，macOS 浮点解析使用随源
  分发的 fast_float，其他平台不引入或安装该依赖；优化 HTTP chunk 与 header
  分配并补齐回归，完善函数参数、返回值及生命周期契约文档。

### 验证范围

累计已有记录包含 Linux epoll 全目标构建及 655 项 CTest（614 通过、36 跳过、
5 禁用），io_uring 全目标构建及 654 项 CTest（616 通过、33 跳过、5 禁用），
四传输 API、安装消费、离线浏览器、定向 sanitizer 与任务完成压力回归。
MCP/serde 迁移后的 C++ MCP 21/21、serde unit 13/13、安装消费 1/1、C MCP 5/5
及上游无异常模式 6/6、Clang modules 7/7 通过。

上述结果来自各次变更的验证，不代表最终提交重新完成全量回归；发版检查结果另行
记录于 CHANGELOG。Bazel、全部平台/后端组合及全仓 sanitizer 未完成统一验收，
外部集成的跳过/禁用项不计作通过，不据局部探针或 benchmark smoke 宣称应用性能改善。

## v7.0.1 - 2026-10-11

- **版本级别**：修订版本（patch，小版本）
- **Git 提交消息**：`fix: 固定 mcpp 包身份并同步 serde 发布 v7.0.1`
- **Git tag**：`v7.0.1`

### 变更摘要

本版本收束自 `v7.0.0` 以来的包身份修正和消费说明，CMake、Bazel、mcpp 版本
统一为 `7.0.1`。

- **固定包身份**：Galay 的 mcpp 清单显式声明 `namespace = "gzj-creator"`，源码引用及生成的描述符统一识别为 `gzj-creator.galay`；serde 同步固定为 `gzj-creator.serde`。
- **更新 serde**：Bazel 依赖声明为 `0.5.1`，子模块固定到发布提交 `d0327a15b7dd8fde17a149504d993ea713fb6069`，包含此前已有的 macOS fast_float 修复。
- **原生消费说明**：README 说明通过包名和版本复用共享存储、离线锁定构建及索引发布条件；消费者无需运行自定义打包脚本。发布 tag 不等于更新公共 mcpp 索引。

### 验证范围

- CMake 重新配置生成 `7.0.1` 包版本，配置测试 4/4 通过；Linux / LLVM 22.1.8 的 mcpp 原生模块 import smoke 构建和运行通过，依赖图识别两个包的固定身份和新版本。
- serde Linux 无异常构建及包含安装消费者的 7 项 CTest 通过，两个仓库 `git diff --check` 通过。
- 未重跑 Galay 全量测试、macOS 或 Bazel，未更新公共 mcpp 索引。

## v7.0.2 - 2026-10-13

- **版本级别**：修订版本（patch，小版本，按用户指定）
- **Git 提交消息**：`chore: 发布 v7.0.2 并明确 GTS 规则适用范围`
- **Git tag**：`v7.0.2`

### 变更摘要

本版本收束自 `v7.0.1` 以来的 3 个提交及本次发版调整，CMake、Bazel、mcpp
版本统一为 `7.0.2`。用户指定使用修订版本；utils 旧 `core/` 头文件路径已删除，
消费者仍须修改 include 并重新编译，没有旧路径转发头。

- **RDTSC 工具**：新增 `galay::utils::Rdtsc`，支持 GCC/Clang x86-64 TSC 和 AArch64 Generic Timer，显式初始化返回 `std::expected`；提供原始、有序起止读取和 Q32 纳秒换算，检查硬件、Linux 初始化线程权限、校准及数值范围。计数器没有 Unix 或 steady_clock 纪元，要求固定同一 CPU，不承诺跨 CPU、休眠恢复或虚拟机迁移后的有效性。
- **utils 目录与导出**：字符串和类型名工具从 `core/` 归入 `common/`，随机数归入 `algorithm/`，原有时间工具归入 `system/`；同步总头、原生模块、安装布局、Bazel 源码清单及消费说明，原工具 API 和时间语义保持原实现。
- **测量与证据**：新增九轮交替的时间源成本 benchmark，为 RPC 同步路由微基准增加 `--clock steady|rdtsc`，核验单 CPU affinity 并显式处理初始化、tick 回退和换算失败。已有结果仅证明测量开销降低；生产时间源尚未替换，不将微基准变化解释为生产吞吐提高。
- **工程规则范围**：保留 `.codex -> ../gts-ai/.codex` 共享入口，明确 `gts-docs-rag` 和 `gts-mcpp-dependencies` 仅适用于名称以 `gts-` 开头的目标仓库。Galay 不适用这两项规则；清理误用门禁新增的维护文档及 README 链接，修正 `AGENTS.md`。共享 skill 本体由独立的 `gts-ai` 仓库维护，不包含在 Galay tag 中。

### 验证范围

- 累计开发验证包含 GCC Release 的 292 项 CTest（289 通过、3 项 io_uring 条件跳过）、GCC Debug 的 28 个 utils 测试、安装消费及 LLVM 22.1.8 原生模块 import；固定 CPU 的时间源和 RPC 对照原始样本已归档。
- 本次发版重新配置并构建 Linux / GCC Release / epoll 的 `build/rdtsc-eval`（utils、kernel、RPC），292 项 CTest 中 289 通过、3 项 io_uring 条件跳过、0 失败；CMake、Bazel、mcpp 及生成的包版本一致，文档元数据与 68 个本地链接、共享 mcpp skill 结构校验及 diff 检查通过。本次未重跑 mcpp 原生模块构建或性能采样。
- 未验证原生 AArch64、macOS、Bazel 或全部模块/后端组合；未更新公共 mcpp 索引。工作区既有 `mcpp.lock` 内容哈希改动不纳入本版本。

## v7.1.0 - 2026-10-26

- **版本级别**：次版本（minor）
- **Git 提交消息**：`feat: 新增 mcpp kernel 构建特性并发布 v7.1.0`
- **Git tag**：`v7.1.0`

### 变更摘要

本版本收束自 `v7.0.2` 以来对 mcpp 包依赖边界的调整，CMake、Bazel、mcpp
版本统一为 `7.1.0`。Galay 源码层的依赖方向原本已是
`galay-kernel -> galay-utils`；本次消除的是 mcpp 包默认同时编译两者的构建耦合。

- **kernel feature 独立承载**：新增非默认 `kernel` feature，包含
  `galay-kernel` 实现与 `galay.kernel` 模块接口。HTTP、SSL、Redis、MySQL、
  PostgreSQL、MongoDB、RPC 和 tracing feature 显式传递启用它，其他上层协议
  通过已有 feature 关系继承。
- **默认 utils-only 构建**：mcpp 默认源集只保留 `galay-utils`，Linux libaio 改为
  kernel feature 专属依赖。仅导入 `galay.utils` 的消费者不再编译 kernel，
  也不再解析 libaio；kernel-only 测试与 benchmark 以
  `required_features = ["kernel"]` 隔离。
- **消费迁移**：现有 mcpp 消费者若直接 `import galay.kernel;`，须增加
  `features = ["kernel"]` 或启用相应上层 feature。utils-only 消费者无需改动；
  CMake 的 `galay::utils` 与 `galay::kernel` 边界不变。

### 验证范围

- `mcpp run test_utils_import --offline` 通过；默认构建图的 kernel 源文件与
  libaio 引用均为 0。独立 path 消费者仅导入 `galay.utils` 时构建运行成功。
- 启用 `features = ["kernel"]` 后，独立消费者同时导入 `galay.utils` 与
  `galay.kernel` 构建运行成功；`mcpp run test_kernel_taskresult_storage
  --features kernel --offline` 通过。
- 默认与 kernel 配置均通过 `mcpp build --configure-only --strict --offline`；
  CMake 7.1.0 utils-only 配置和构建、版本元数据及 `git diff --check` 通过。
- 未重跑完整 CTest、Bazel、macOS 或其他 mcpp feature 组合，未更新公共 mcpp
  索引。


## v7.1.1 - 2026-11-09

- **版本级别**：修订版本（patch）
- **Git 提交消息**：`chore: 发布 v7.1.1 并同步版本元数据`
- **Git tag**：`v7.1.1`

### 变更摘要

本版本收束自 `v7.1.0` 以来的 1 个开发提交与本次发版调整，CMake、Bazel、mcpp
包版本统一为 `7.1.1`。主线是 `Task` 热路径减重和一处跨线程唤醒竞争修复，
按修复与小范围优化定为修订版本。

- **协程帧回收桶**：frame recycler 增加 64 B 桶，不超过 64 字节的协程帧不再落到更大的尺寸分类；缓存桶的 TLS 清理单独注册，与 TaskState 缓存同一模式。
- **子调用减少引用操作**：子任务 awaiter 借用其已持有的 `TaskRef`，省去一次临时 retain/release；调度器入队仍取自己的引用，父 continuation 的拥有引用照常转移。
- **结果存储与引用释放快路径**：结果存储处于 `Empty` 时跳过 32 B 缓冲清零；`TaskRef` 释放最后一个独占引用时先以 acquire 读计数，只有一个拥有引用且无合法并发 retain 时直接销毁，省去一次原子读改写。共享引用仍走原有 acq_rel 减计数。
- **修复跨线程唤醒竞争**：`request_task_resume_state_detailed()` 不再在外部线程读取非原子的协程 handle，改为只检查稳定的 scheduler 指针和原子完成态，handle 由 owner 执行入口检查；未新增锁、原子 handle 或新的状态生命周期。
- **回归与基准**：新增最后引用并发释放测试、小帧桶 63/64/65 B 边界测试和唤醒重复验证，并新增 `Task` 子调用 benchmark。
- **验证报告**：新增 Task 局部减重验证文档，记录测量口径、噪声限制、io_uring 正确性补验与 sanitizer 结果。

### 验证范围

- epoll Release 完整 kernel 回归 209 项：206 通过、3 项因关闭 io_uring 跳过、0 失败；io_uring 配置下 209 项全部返回成功（其中 10 项为后端内部跳过、以 0 返回）。
- ASan + UBSan + LSan 在 epoll 下 8/8、io_uring 下 24/24 通过；TSan 同一组测试 8/8、24/24 通过；最后引用释放与 Waker 竞争测试各重复 30 次，共 60 次执行全部通过。
- 配对采样：子调用 0/4/16 层成本分别下降约 9.9% / 9.9% / 9.3%，有界 CPU spawn 下降约 4.3%；保留空 `Task<void>` 的 RSS 从 328.3 B/个 降到 264.3 B/个，约 19.5%。`Task<int>` 创建/销毁的 A/A 区间未通过 ±3% 噪声检查，不声明稳定加速。
- 保留缺陷：`kernel.timer_deadline_after_idle` 偶发提前触发在未修改的 `main` 上同样复现，本次未修复。未复验 kqueue、module/import 消费、macOS 与 Bazel，未更新公共 mcpp 索引。

## v8.0.0 - 2026-11-17

- **版本级别**：大版本（major）
- **Git 提交消息**：`refactor: 收敛内核热路径并发布 v8.0.0`
- **Git tag**：`v8.0.0`

### 变更摘要

本版本收束自 `v7.1.1` 以来的 21 个开发提交及本次发版调整，CMake、Bazel、mcpp
包版本统一为 `8.0.0`。核心接口删除了 `Task<void>::then()`、`Runtime::stats()`
及相关公开类型，文档生成模块也完成改名，消费者需要调整调用和 include 后重新编译，
因此按大版本发布。

- **Task 与协程热路径**：`Task<T>` 统一承载 `void` 与有返回值类型的等待、移动和生命周期骨架，promise 的帧分配、初始/最终挂起和状态清理收口到共享实现；`TaskState`、`TaskRef` 与就绪队列拆到轻量头文件，阻塞完成态改为原子结果发布与通知，`task.h` 不再依赖 `<mutex>`、`<condition_variable>` 或 `<thread>`。
- **公开接口收敛**：删除 `Task<void>::then()` 的链式 continuation，根任务串行组合改为在父协程中依次 `co_await`；删除 `Runtime::stats()`、`RuntimeStats`、IO 任务窃取、唤醒诊断计数器和仅供旧路径使用的内部包装。消费者若使用上述接口须先迁移并重新编译。
- **调度与并发实现合并**：epoll、kqueue、io_uring 的生命周期、停止排空和投递骨架收敛到共享适配层，本地就绪队列改为 owner 线程独占；时间轮容量、层级与 tick 几何计算合并为共享实现；MPMC、MPSC、SPSC 通道统一等待状态和退避策略；MySQL/Postgres 连接池共享 acquire/lease awaitable；readv/writev 与完成结果尾部处理去重，保留各后端和协议原有语义。
- **文档模块改名**：`galay-api` 统一更名为 `galay-doc`，同步 CMake/Bazel target、mcpp `doc` feature、公开 include 前缀、示例和测试；文档模式模板参数统一为 `EnableDocs`，不保留旧名入口。
- **稳定性修复与回归工具**：修复任务链稳定每节点回退，恢复结果消费标志、错误和存储字段的独立发布路径；为内核测试提供共享 PCH，并新增两个默认禁用的已知缺陷复现用例，避免把未修复缺陷混入绿色回归。
- **依赖与版本元数据**：CMake、Bazel、mcpp 版本统一为 `8.0.0`；README 的 mcpp 消费版本和 RDTSC 文档适用范围同步更新，`mcpp.lock` 补充 full feature 使用的 OpenSSL 解析记录。

### 验证范围

- 本次在 Linux x86_64 / LLVM 22.1.8 / mcpp 2026.10.11.1 上，以 `full` Release 分别完成 epoll 与 io_uring 全模块构建，各 217 个编译单元，34 个可执行目标全部生成。
- epoll 下运行 mcpp 清单声明的全部 21 个回归目标：19 个通过，2 个 io_uring 专属用例按设计跳过，0 失败。
- io_uring 下运行同一组 21 个目标：全部返回成功，其中 2 个 epoll 专属用例在程序内打印跳过，0 失败；io_uring accept 资源与类型化完成回归明确报告 `backend=io_uring`。
- io_uring 验证使用系统 liburing 2.5 头文件与运行时；mcpp 私有加载器的运行路径通过临时验证环境补齐，未改动发布源码。本次 mcpp 回归覆盖清单声明的全部回归目标，不等同于 CMake CTest 的全部 559 个测试源文件矩阵。
- 版本元数据更新后重新执行严格 configure、差异检查和文档链接检查；未验证 macOS/kqueue、Bazel、C ABI 构建或其他架构，未更新公共 mcpp 索引。

## v9.0.0 - 2026-11-18

- **版本级别**：主版本（major）
- **Git 提交消息**：`refactor: 移除 C ABI 并发布 v9.0.0`
- **Git tag**：`v9.0.0`

### 变更摘要

本次汇总 `v8.0.0` 以来的 C ABI 移除与 serde 升级。C 接口的移除是破坏性变更；依赖原 C ABI 的消费者需迁移至 C++23 接口后再升级。

- **移除 C ABI 与 C 协程运行时**：删除各模块的 C 封装及配套示例、测试、基准、文档和 Linux 执行矩阵规则。不再提供 `GALAY_BUILD_C_API`、`include/galay/c` 或 `galay::c-*` 安装目标。
- **收敛核心构建**：根 CMake 项目只声明 `CXX`，`consumer-minimal` 预设只启用 utils 和 kernel；配置与安装回归检查不启用 C 且不导出 C ABI。
- **升级 serde 至 `v0.6.0`**：子模块与 Bazel 依赖对齐已发布版本，保留 mcpp 路径依赖及锁文件。普通和嵌套结构体可免注册进行 JSON/TOML 双格式编解码；已有显式字段契约不变。双格式示例覆盖嵌套结构体及结构体数组。
- **同步版本元数据**：CMake、Bazel、mcpp 统一为 `9.0.0`，README 的消费示例与 RDTSC 文档适用版本一并更新。

### 验证范围

- Linux x86_64 / GCC 14：`consumer-minimal` 核心构建未启用 C，全部 7 个 `config.*` CTest 通过，包括安装布局和导出目标检查。
- LLVM 22.1.8 / mcpp 2026.10.11.1：`full` 特性的离线锁定严格配置通过；`serde` 特性的 Release 构建、双格式回归、模块导入回归和免注册双格式示例通过。
- 未运行全量测试矩阵或 Bazel 构建，未更新公共 mcpp 索引。

## v11.0.0-rc.1 - 2026-12-13

本次发布 Git 候选标签，基线为 `v10.1.0`。正式版仍需完成跨平台、集成、长稳和性能验收。mcpp 索引及二进制包未随标签发布。

### 从 v10 迁移

- **配置文件**　移除 `galay-utils/config/toml.hpp` 和 `TomlParser`。`ParserManager` 默认支持 `.conf`、`.ini` 和 `.env`。解析 TOML 时启用 `GALAY_BUILD_SERDE=ON`，链接 `galay::serde`，包含 `<serde/toml/toml.hpp>`，调用 `toml::deserialize<ServerConfig>(text)` 并检查返回值。参见[结构体示例](../examples/cpp/serde/e1_struct_formats.cc)。
- **RPC**　保留 `galay::rpc::load_rpc_config(path)` 调用，启用 serde 并链接 `galay::rpc`。检查重复键、未知表和越界的 `retry.max_attempts`。详见[本地配置](cpp/modules/rpc/02-API参考.md#本地配置)。
- **连接池**　Redis 和 Rediss 的连接池、主从及集群客户端改为类型别名。移除应用中的同名类前置声明，直接包含 `galay-redis/async/conn_pool.h` 或 `galay-redis/async/topology_client.h`。重新编译应用和依赖库，避免混用 v10 二进制文件。
- **异步 I/O**　TCP 批量写入支持 `write_all(std::span<const std::string_view>)`。调用方应持有视图数组和底层字节，直到 `co_await` 完成。更多接口和修复见[变更记录](../CHANGELOG.md)。

### 验证 DPDK 回显

按[软件回环复现步骤](cpp/modules/dpdk/05-性能测试.md#单核-dpdk-软件回环复现)构建 `benchmark_dpdk_echo_roundtrip`。吞吐和延迟分开测量，客户端核对完整回包。[独立发包端实验](benchmark/bench.md#独立发包端)在 VMware 内通过 veth 和 AF_PACKET 测量，记录的是此前开发提交的结果。原生 PMD 与物理链路的增益仍待验证。

## v11.0.0-rc.2 - 2026-12-19

本次发布 `v11.0.0-rc.2` 候选标签（基线为 `v10.1.0`，继 `v11.0.0-rc.1` 之后收敛构建系统并补齐 macOS kqueue 平台适配）。按工程准则稳定发版验收清单评估，本版本仍为候选状态，正式 `v11.0.0` 需在冻结候选提交上补齐 Linux 双后端及长稳等剩余必跑项后转正，逐项核查见 [v11.0.0-rc.2 验收记录](release-acceptance-v11.0.0-rc.2.md)。

### 从 v10 及 v11.0.0-rc.1 迁移

- **统一使用 mcpp 构建**　主仓已移除 `CMakeLists.txt`、`CMakePresets.json`、`MODULE.bazel`、`BUILD.bazel` 及安装导出脚本。外部工程统一在 `mcpp.toml` 中通过 `[dependencies]` 引用 `gzj-creator.galay` 并按需开启 `http`、`ssl`、`rpc`、`serde` 等 feature；详细用法见[构建与测试](build.md#外部工程)。
- **工具链基线**　Linux 默认工具链为 `gcc@16.2.0`（要求 GCC 16 及以上），macOS 默认工具链为 `llvm@23.1.3`。使用 C++23 命名模块（`import galay.<module>;`）时，调用方需使用一致的工具链、标准库和 feature 集合。
- **TOML 与序列化配置**　不再使用 `v11.0.0-rc.1` 说明中的 CMake `GALAY_BUILD_SERDE=ON` 或 `galay::serde` 目标；在 `mcpp.toml` 启用 `serde`（或隐式包含它的 `rpc`、`doc`、`etcd`、`mcp`、`full`）后，直接包含 `<serde/toml/toml.hpp>` 或导入 `serde` 模块调用 `toml::deserialize<T>(text)`。`thirdparty/serde` 保持锁定上游 `v1.0.0`（`eb869b6f`）。
- **macOS / kqueue 与 C++23 模块修复**　修复 `RpcServer`、`RpcStreamServer`、`RpcTlsServer` 在 macOS kqueue 下停止空闲监听套接字时的唤醒关闭路径；`ThreadPool` 任务队列改为无异常 32 B SBO move-only 包装以兼容 `libc++` 与 `libstdc++`；修复 Clang 23 C++23 命名模块在外部调用方实例化客户端与无界通道模板时的操作符可见性问题。

### 验证范围

- **macOS arm64（Darwin 27.2.0 / macOS 27.2.1，Apple M6，`llvm@23.1.3`，`mcpp 2026.12.13.2`，`USE_KQUEUE`）**：
  - `mcpp test --profile release --strict` 全量 572 个测试目标严格编译并串行运行：`572 passed, 0 failed, 0 not_run`（其中 19 项 Linux/`epoll`/`io_uring` 专属程序与 2 项未配置外部服务的实时分支在进程内按预期报告跳过）。
  - `mcpp build --release --strict --features full,examples,benchmarks,integration` 全部 916 个编译与链接单元（含全部头文件模式与 C++23 模块模式示例、压测及集成二进制）零错误通过。
  - `test_full_import`、`test_serde_import`、`test_rpc_t93_rpc_core_adapter_surface`、`104_verify_module_matrix.sh` 及独立目录外部消费者 `103_verify_mcpp_consumer.sh default backend-kqueue`（头文件与命名模块构建运行）全部通过。
- **待补齐门禁（阻塞正式版 `v11.0.0`）**：本次针对 macOS 与 Clang 23 模块新增源码修改后，尚未在同一最终候选 SHA 上重跑 Linux `backend-epoll` / `backend-io-uring` / `dpdk` 全量矩阵与隔离外部服务集成测试，亦未完成全仓 ASan/LSan/UBSan + TSan、12 小时持续负载及相对 `v10.1.0` 的同机 7 轮配对压测。

## v11.0.0 - 2026-12-28

本次发布 `v11.0.0` 正式稳定版（基线为 `v10.1.0`，继 `v11.0.0-rc.1` 与 `v11.0.0-rc.2` 之后完成 8 轮跨后端审查整改与 Linux GCC 16 C++23 命名模块闭环）。

### 核心变更与迁移要点

- **构建体系与工具链**：全面切换至 `mcpp` 构建，移除 CMake 与 Bazel 工程入口；Linux 默认工具链为 `gcc@16.2.0`（要求 GCC 16 及以上），macOS 默认工具链为 `llvm@23.1.3`；`thirdparty/serde` 固定为 `v1.0.0`（`eb869b6f`）。构建与外部工程接入方式见[构建与测试](build.md)。
- **协议与客户端接口收敛**：
  - 移除 `galay-utils/config/toml.hpp` 及 `TomlParser`，TOML 解析统一改用 `serde` `toml::deserialize<T>`。
  - Redis / Rediss 连接池与拓扑客户端统一为模板特化类型别名；`H2cClient` / `H2Client` 移除冗余 `RingBufferBackendStrategy` 模板参数；`Http2StreamManager::start_with_scheduler` 允许缺省空回调。
  - `McpHttpClient` 通过 Pimpl 封装底层 HTTP/HTTPS 传输，头文件不再直接暴露 `http_client.h`。
  - 清理 `galay-http`、`galay-http2`、`galay-mcp`、`galay-rpc`、`galay-kernel` 与 `galay-utils` 中的过时实现与无效配置项。
- **跨后端可靠性与并发修复**：
  - 覆盖 kqueue / epoll / io_uring / DPDK 四后端完成 8 轮审查与缺陷修复，重点收敛跨调度器关闭、协程与连接池生命周期、HTTP/2 流与发送通道关闭、Redis 主从/集群批处理、MongoDB 异步关闭、etcd 轮询与 RPC 停机排空、SSL/TLS 边界及异步日志背压。
  - 修复 Linux GCC 16.2.0 下数据库协议编解码缺少 `<algorithm>` 头文件以及 `galay.http` / `galay.http2` / `galay.rpc` / `galay.mcp` 命名模块在全模块导入（`test_full_import`）中的 BMI cluster 读取错误。

### 验证摘要

- Linux x86-64（`gcc@16.2.0`，`USE_EPOLL`，`mcpp` `--offline --locked --strict`）：`--features full` 全模块严格编译链接通过，`test_full_import` 与 `test_serde_import` 全部通过；20 个模块 `module_prelude.hpp` 与 `git diff --check` 校验通过。
