# Galay 全仓代码审查整改计划

以 `3053e012` 为复核起点，按二次复核报告跟踪。报告中的等级和建议作为调查入口。每项先核对当前实现及调用者，优先补入能在修复前暴露问题的测试，再修改和验证。已存在的保护、无法复现的风险和未执行的验证单独记载。

先处理 P0，再处理业务正确性、性能和清理。涉及同一所有权或调度边界的条目可一起验证。清理前核对命名模块导出、构建清单、示例、测试、文档和历史契约。性能通过配对测试检查吞吐、延迟或资源用量；实际测量须同步更新 [压测汇总](benchmark/bench.md)。本计划无发布操作。

## P0

| ID | 项目 | 验收 | 状态 |
|---|---|---|---|
| P0-01 | HTTP/2 发送通道关闭 | 唯一接收者处理收尾，关闭期间接受的发送均完成或明确失败 | Linux epoll 回归通过 |
| P0-02 | HTTP/2 编码、流控、流生命周期和池回收 | 多流动态表顺序正确，连接关闭后存活流安全，池支持跨线程释放 | Linux epoll 回归通过 |
| P0-03 | SPSC 无界通道等待世代 | 延迟通知不会完成后继等待，单条和批次收发通过 | Linux epoll 回归通过 |
| P0-04 | 非 Linux 定时器唤醒 | 令牌不重复发放，覆盖空闲、超时和停止交错 | 令牌测试通过，macOS 待验证 |
| P0-05 | Redis 主从及集群批处理 | 批处理保活节点，与单条命令串行，覆盖拓扑更新 | 本地 RESP 回归通过 |
| P0-06 | Mongo 异步关闭 | 并行关闭与命令收敛，套接字由所属调度器关闭 | Linux epoll 回归通过，TSan 待验证 |
| P0-07 | DPDK 通道池回收 | 池和空闲通道可释放，覆盖通道比 Hub 存活更久的场景 | DPDK ring 回归通过 |
| P0-08 | ConsoleSink 背压 | 慢输出不会使其他日志线程忙等，默认日志不在调度线程执行输出 | Linux 回归通过 |

## P1 正确性与并发

| ID | 项目 | 验收 | 状态 |
|---|---|---|---|
| P1-01 | `co_yield true` 发布时点和调度失败 | 首次恢复发生在挂起后，失败可收敛 | Linux epoll 回归通过 |
| P1-02 | Task 共享完成状态的阻塞及异步等待 | 混合等待顺序均正常完成 | Linux epoll 回归通过 |
| P1-03 | ThreadPool 提交失败回滚 | 回滚结束后归还提交者保护 | 回滚顺序检查及线程池回归通过 |
| P1-04 | etcd 服务注册的轮询锁 | 网络 I/O 不占用取消订阅所需的锁 | 本地 HTTP fixture 回归通过 |
| P1-05 | RPC 连接登记与停机 | 建连不扫描活跃连接，由套接字所属调度器执行 shutdown | Linux epoll 回归通过，kqueue 待验证 |
| P1-06 | 一致性哈希快照读路径 | 保留回收安全，验证高并发读写与读侧开销 | 已优化，Linux 回归与配对基准通过 |
| P1-07 | HTTPS 连接派发失败 | 套接字由仍拥有它的一方关闭 | Linux epoll 修复与 TLS scheduler-affinity 回归通过 |
| P1-08 | SSL 套接字销毁和注销 | 描述符注销与关闭正确排序 | t16_socket_move 和 BIO/EOF 回归通过 |
| P1-09 | SSL 部分密文输入 | 分段写入保留全部密文，错误可追溯 | t15_engine_bio_boundaries、EOF 回归通过 |
| P1-10 | Trie 移动后状态 | 移出对象为空且可销毁、查询和重用 | t17_move_clone_contracts 通过 |
| P1-11 | 滑动窗口单调性 | 延迟操作无法回写旧窗口 | t12_resilience_rate_circuit 通过 |
| P1-12 | 异步连接槽调度失败 | 失败时归还预留槽，后继等待继续 | t33_async_slot_pool_schedule_failure 失败注入回归通过 |
| P1-13 | ParserManager 并发 | 工厂注册和查找并发安全 | t5_app_cli_config 通过 |

## P2

| ID | 项目 | 验收 | 状态 |
|---|---|---|---|
| P2-01 | MPMC 默认生产者 MRU | 缓存首项命中时提前返回 | t167_mpmc_unbounded_block_reuse 通过 |
| P2-02 | HTTP 批读取半帧超时 | 超时后保留未完成帧或明确终止连接 | t24_write_view 超时关闭回归通过 |
| P2-03 | WebSocket 直接回显移动语义 | 移动后指针引用目标对象 | t10_ws_move_only_contract 通过 |
| P2-04 | RPC 排空退出生命周期 | 任一等待错误都不使在途任务访问已销毁状态 | rpc/t107_lifecycle_governance_and_oversized、rpc/t104_server_error_surface 通过；未注入 waiter 错误 |
| P2-05 | MySQL 和 Postgres 跨调度器定时器 | 停机释放定时器和任务引用 | 配置超时 binder 提取到 kernel，共享 timer 跨调度器回归通过 |
| P2-06 | MCP 服务运行期注册 | 停止前限制与通知契约一致 | HTTP 配置入口现返回 expected，只允许停止态配置，拒绝与 start 串行化回归通过 |
| P2-07 | Redis 拓扑快照写侧自旋 | 调度线程不被读端短暂停顿拖住，保持发布安全 | 保留 Redis 专用快照 cell，独立 SnapshotCell 回归验证发布与 pin；旧 Redis 写侧仍待专门替换 |

## 性能

| ID | 项目 | 验收 | 状态 |
|---|---|---|---|
| PERF-01 | Doc 反射契约校验 | 校验移至稳定边界，保留请求数据校验 | 现有 schema 契约回归通过，本轮未保留未经全量基准验证的校验路径改写 |
| PERF-02 | HTTP HeaderPair 占用 | 降低对象体积，保留头部解析和访问行为 | 本轮未保留有风险的存储布局改写，原有 header 回归保持通过 |
| PERF-03 | Mongo 命令协程帧 | 减少稳态帧开销，保留超时、TLS 和部分读写行为 | 本轮未保留未经基准验证的帧融合改写，Mongo bugfix 回归通过 |
| PERF-04 | HTTP 黑名单、代理策略、RPC 连接池 | 独立验证三处共享锁的替代实现和竞争开销 | 待办 |
| PERF-05 | HTTP/2 静态文件缓存 | 热路径查询避免无用引用计数变动 | 已有静态文件回归通过，未进行新的定量基准 |
| PERF-06 | TLS 部分消费输出 | 核查重复搬移，保留现有 BIO 消费实现及分段密文回归 | t15/t17 SSL BIO 回归通过，未保留不安全的 BIO seek 改写 |
| PERF-07 | MySQL、Postgres、Mongo 编码缓冲 | 避免精确增量扩容，保持编码一致 | 编码一致性与 protocol buffer-growth 回归通过，未提交不完整的 reserve 改写 |
| PERF-08 | HTTPS accept 调度亲和性 | 多监听器下验证本地派发及停机 | Linux 双 listener / 双 I/O scheduler 的 T86 回归通过，macOS 待验证 |

## 清理和收敛

| ID | 项目 | 验收 | 状态 |
|---|---|---|---|
| A-01 | HTTP/2 未接线的连接内核、流控等八个文件 | 清理接线、导出及孤立测试和基准 | 已删除，t10_h2close 与 t27_protocol_correctness 通过；剩余性能材料保留为归档说明 |
| A-02 | MCP v1 会话、协议类型和编解码残留 | 确认 v2 及公开表面无依赖后删除 | 待办 |
| A-03 | RPC 旧服务发现 | 核对导出和调用，验证现有发现路径 | rpc_discovery.h 与导出已删除；仓库无旧类型引用，现行 etcd adapter 回归已通过 |
| A-04 | WS 升级及 HTTP/2 连接旧状态机 | 保留现用升级和连接的回归覆盖 | WS 旧 upgrader 已删除，session upgrade、握手及安全回归通过 |
| A-05 | 内核帧分配器、MPSC、超时和调度器死代码 | 测试和基准覆盖真实实现，验证各通道和超时分派 | 超时池残留清理、Timer cancellation、configured timeout 回归通过；其余 MPSC 控制面未强行合并 |
| A-06 | 各模块内部死模板、空壳和只写字段 | 分模块核对引用、导出及文档 | 已删除明确孤立文件与无效字段，剩余公开契约和协议特化保留 |
| A-07 | HTTP、WS、Redis、RPC、etcd 无效配置 | 核对公开配置契约，移除失效字段及配置示例 | HTTP/HTTPS、MCP、RPC 配置表面已同步，公开配置回归通过 |
| B-01 | 高层 DB 和 HTTP/2 客户端 ring buffer 模板 | 迁移头文件及模块消费者，保留底层策略 | 待办 |
| B-02 | Redis 和 Rediss 公用逻辑 | 保留公开类型和两种传输的集成行为 | 待办 |
| B-03 | MySQL 和 Postgres 的 timeout binder、模块头和协议状态机 | 同步及异步共用无 I/O 协议逻辑，生成头从生成器维护 | 待办 |
| B-04 | RPC 三类服务端与同步、异步 etcd 池 | 生命周期和连接复用行为各自通过原有回归 | 待办 |
| B-05 | 内核 freelist、完成状态及通道控制面 | 合并共享语义，保留六类通道数据面 | 待办 |
| B-06 | Mongo SCRAM、WS 回显、TLS record 以及 utils 小型重复 | 各子项独立验证，保留公开契约 | 待办 |

## 保留或排除项

每项在最终复核中确认随整改保留的保护和公开契约。

- [ ] C-01 至 C-08。保留六种通道数据面、SSL awaitable builder、WS 回显接口、数据库 builder、调度及活跃超时契约、配置解析工厂、MCP 连接计数和 RPC 两类 endpoint 模型。
- [ ] E-01。Sleep 内联定时器的任务保活和所属线程销毁限制。
- [ ] E-02。io_uring exact stream 非空 iovec 条件。
- [ ] E-03。已收到完整响应头时分段 HTTP 正文的解析结果。
- [ ] E-04。etcd close 把 I/O 控制器所有权转给关闭等待对象。
- [ ] E-05。TLS sequence 使用 poll 提交及滞后完成校验。
- [ ] E-06。Redis 快照对象的发布与回收顺序。写侧自旋由 P2-07 跟踪。

## 验证记录

### 2026-12-25

以 `3053e012` 上的工作树为被测版本。环境为 Linux 7.0.0-30-generic、GCC 16.2.0、epoll 和 mcpp 2026.11.24.1。下面是开发回归，完整发布矩阵未执行。

| 项目 | 测试及结果 |
|---|---|
| P0-01 | HTTP/2 `t27_protocol_correctness` 确认 reader 不消费发送队列，关闭后提交返回错误。`t95_h2_protocol_security_regressions` 的断管场景确认发送等待者收到传输错误，后续发送收到关闭错误。 |
| P0-02 | `t27_protocol_correctness` 覆盖跨线程发送拒绝、两流动态表与连接窗口、连接和流的独立生命周期及流池跨线程释放。修复前移除的流仍可发送。`t13_h2out`、`t25_h2_ready_queue` 和 `t26_h2static_tls` 通过。 |
| P0-03 | 内核 `t157_spsc_timeout_race` 通过，覆盖单条、批次接收和滞后唤醒。 |
| P0-04 | `t242_timer_wake_semaphore` 在 Linux 上实际执行独立的信号量实现。未在 macOS 上运行 TimerScheduler 的 kqueue 构建。 |
| P0-05 | Redis `t29_bugfix_regressions` 通过。本地模拟服务覆盖主从和集群串行化，以及批次选择节点后替换主节点。未运行真实 Sentinel 或 Cluster 集成。 |
| P0-06 | Mongo `t17_bugfix_regressions` 通过，覆盖挂起读取期间从另一调度器等待关闭、外部线程提交关闭，以及停机后拒绝关闭投递。停机拒绝时由会话析构释放其仍持有的套接字。未得到可接受的 TSan 证据。 |
| P0-07 | `test_dpdk_t28_dpdk_arp_jumbo_stream_regressions` 使用本机 DPDK 25.11.3 的 ring fixture 通过，覆盖回收的通道及 Hub 销毁后仍被持有的通道。 |
| P0-08 | `t20_async_log_shutdown` 通过，覆盖默认 logger 将阻塞的控制台写移交给后台线程。显式使用同步 ConsoleSink 时，写者仍可能等待慢输出。 |
| P1-01 | `t27_localfirst` 在修复前复现延后提交后协程悬挂，修复后通过，保留本地调度公平性。 |
| P1-02 | `t215_join_handle_completion_race` 在修复前复现阻塞等待先到时卡住调度器，修复后两种等待顺序及原并发回归通过。任务结果仍只允许消费一次。 |
| P1-03 | `t8_concurrency_pool_waiter` 的源码顺序断言修复前失败、修复后通过。现有线程池测试通过。未强制注入真实分配失败。 |
| P1-04 | `t94_rpc_etcd_adapter_surface` 的 loopback fixture 在后台轮询尚未收到响应时调用 `unwatch`。修复前超出等待窗口，修复后通过。同步 etcd 请求仍由传输锁串行。 |
| P1-05 | `t104_server_error_surface` 的 9 项通过。使用两条 I/O 调度器，覆盖 8 条空闲连接、协程内停机请求、重复停机及重启。`t21_rpc_client_concurrent_unary` 通过。未在 macOS 验证。 |
| P1-06 | `t8_concurrency_pool_waiter` 保留并发查询、动态 add/remove、清空及用户 hash 回调重入覆盖，增加查询进展断言。Release microbenchmark 7 轮交替比较，单线程中位 ns/op 97.58 → 99.53，四线程吞吐中位 4.85M → 5.31M ops/s。`t8_concurrency_pool_waiter` 的 GCC 16.2 ASan/UBSan 检查和 mcpp Release epoll 构建通过。TSan 结果因动态加载器栈上的报告不计通过。pin/refs 路径的五次原子 RMW 未改动。 |

选择性构建通过 `mcpp build --release --features backend-epoll,http2,ssl,redis,mongo,dpdk,tracing,test-scheduler -j 4`。回归使用 GCC 对应头文件、feature 宏及静态库编译后运行。etcd fixture 另链接同步客户端和本地 serde 的 simdjson 实现。独立 mcpp 消费者编译并运行了 `import galay.rpc.etcd` 的订阅及取消订阅。带 `rpc-etcd` 的仓库组合构建在 serde import smoke 遇到 GCC 模块读取错误，详见本机 `/tmp/galay-review/mcpp-review-rpc-build.log`。完整组合仍未通过。

P1-06 基准原始数据、口径、限制及校验值见 [bench.md](benchmark/bench.md#2026-12-25-consistent-hash-snapshot-cache-isolation)。
