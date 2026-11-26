# galay-dpdk API 参考

## 报文视图

| API | 约束与返回值 |
|---|---|
| `parse_ethernet(frame)` | 只接受无 VLAN 的 IPv4 和 ARP Ethernet II 帧。 |
| `parse_ipv4(packet, skip_checksum)` | 验证版本、IHL、总长度与校验和；视图裁掉尾部链路层填充。调用者决定是否接收分片。 |
| `parse_udp(datagram, source, destination, skip_checksum)` | 要求长度与传入的 IPv4 载荷一致。IPv4 UDP 的零校验和表示未启用。 |
| `parse_tcp(segment, source, destination, skip_checksum)` | 验证数据偏移、选项长度与伪首部校验和；可迭代访问选项或取 MSS、窗口缩放、SACK、时间戳。 |

解析返回 `std::expected<View, ParseError>`。`ParseError::detail()` 提供异常字段值、报文长度或字段偏移。视图从不复制原始数据；保持底层缓冲区有效且不改写视图正在使用的字节。

## 构造报文

`write_ethernet` 只写 14 字节的链路层头，空间不足返回 `ParseErrorCode::kTruncated`。`write_ipv4`、`write_udp`、`write_tcp` 的输出 span 必须恰好覆盖该层报文，载荷由调用者预先写在头部之后。IPv4 写入长度固定为 20 字节的头；TCP 的 `TcpSpec::options` 最多 40 字节，且需填充至 4 字节对齐。构造从传输层向链路层进行，返回 `std::expected<size_t, ParseError>`。

软件模式 `skip_checksum=false` 直接写完整校验和。卸载模式写 IPv4 零校验和以及 TCP/UDP 的非取反伪首部和；调用方还须设置设备支持的 TX 卸载标志及头长。

## EAL、端口和队列

| API | 约束与返回值 |
|---|---|
| `Eal::init(EalConfig)` | EAL 参数不含程序名。返回进程级所有者；关闭后不能重新初始化。 |
| `Mempool::create(MempoolConfig)` | 默认每个 lcore 缓存 `min(256, capacity / 4)` 个 mbuf；显式设置 `cache_size = 0` 关闭。`close()` 在有 mbuf 未归还时失败。 |
| `Port::start(PortConfig, pool)` | 校验端口、MTU 与数据室容量、队列与显式卸载；`auto_offloads=true` 自动启用校验和/多段/TSO；多队列优先启用 `SYMMETRIC_TOEPLITZ_SORT` 并均匀写入 RETA；提供 `link_status()` 与 `hardware_stats()`。 |
| `QueueContext::create(port, queue_id, [tx_header_pool,] tx_burst)` | 调用者保证每对队列仅一个线程操作；支持传入独立 TX 头池隔离 RX 积压；`tx_free_slots()` 与 `reclaim_tx_done()` 支撑拉模式背压与空闲回收。 |
| `Mempool::allocate` / `allocate_bulk_from` / `free_bulk` | 支持单包、批量分配与批量回收；`native_handle()` 地址跨移动稳定。 |
| `Mbuf`（全内联） | 除 `prepend_span`/`adjust_head`/`trim` 外新增 `packet_length()`、`segment_count()`、`chain()`、`retain()` 与 `for_each_segment()` 支持多段零拷贝。 |
| `PollThread::bind(cpu)` / `bind_on_socket(socket_id, physical_only)` / `close()` | 与 `galay::utils::CPU` 共享进程级独占核位图；非 EAL 线程先注册 lcore 再绑核，支持按 `Port::socket_id()` 自动选取本地 NUMA 物理核，冲突返回 `kCpuBusy`。 |
| `PollLoop::poll_once` / `run` | 双级预取 RX、批次末尾 `free_bulk` 回收未移走 mbuf，空闲自动触发 `reclaim_tx_done()`。 |

资源错误使用 `DpdkError::code()` 与 `rte_errno_value()` 区分模块阶段和系统原因。需要检查收尾状态时显式调用 `close()`。

生效的 `PollThread` 句柄必须在绑定线程退出或 EAL 关闭前由原线程清理，且不支持并发访问。异线程调用 `close()` 返回 `kWrongThread`，不会更改亲和性或 lcore 注册。`run()` 已管理整个绑定周期，自行绑定用于 `poll_once()` 或直接操作队列。

## ARP、ICMP、UDP 分发

- `stack::parse_arp`、`parse_icmp_echo` 及相应写入器不依赖 DPDK。
- `stack::ArpResolver::transmit` 接收已构造、待填目标 MAC 的连续 Ethernet 帧。邻居失效后发送 ARP 请求，成功入待解析队列也会接管 mbuf；错误保留所有权。
- `stack::UdpEndpoint<Handler>::bind` 在该队列上绑定单播 UDP 端口；回调 `on_udp(QueueContext&, Mbuf&, const UdpDatagram&)` 可读视图或移走缓冲区。`reply_udp` 对原帧构造应答，使用端口协商的 checksum 卸载（如有）。
- `stack::Ipv4Router` 直接传给 `PollLoop`；UDP 可选，端口表只保存已绑定端口。`stats()` 提供分发计数。

## TCP 核心与端点

不依赖 DPDK 的入口是 `tcp/stack.h`，轮询端点在 `tcp/endpoint.h`。对外接口位于 `galay::dpdk::tcp`，也可通过 `import galay.dpdk;` 使用。`tcp_error_name` 将 `TcpErrorCode` 转换为静态诊断文本。

| API | 约束与返回值 |
|---|---|
| `TcpStack::create(config, now_ms)` | 设置本地 IPv4、MTU、收发窗口、容量和定时器；`isn_secret` 必须从系统随机源取得。时间轮默认 1000 槽、1 ms 精度。 |
| `listen({.port = port, .backlog = backlog})` / `unlisten(port)` | 在本队列注册监听端口；backlog 限制尚未完成握手的连接。端口不存在或仍有半开连接时 `unlisten` 返回 `false`。 |
| `TcpStack::connect(remote, remote_port, local_port)` | 启动主动连接，返回 8 字节紧凑 `ConnectionId{slot, generation}`；通过 `connection_flow(id)` 或 `TcpEvent::flow` 读取四元组。 |
| `TcpEndpoint::connect` / `connect_with_pool` / `SourcePortPool` | 支持传统扫描与预分桶 $O(1)$ 源端口池，自动匹配端口 `rss_mode()`。 |
| `drain_events` / `drain_segments(max_segments, sink)` | 拉模式出站契约：`on_segment` 返回 `false` 时不提交 `send_next` 与窗口状态，下轮无损重试，永不静默丢段。 |
| `begin_rx_burst` / `finish_rx_burst` | 批内合并累计 ACK 并通过回调刷新活跃邻居可达时间；极小载荷（`<= 256B`）自动紧凑拷贝释放外部 `rte_mbuf`。 |
| `send(id, bytes)` | 返回实际接受的字节数；有所有权的 `TcpPayload` 保留引用，借用的 span 会复制。缓冲区已满返回 `kWouldBlock`；`kWritable` 表示 ACK 已释放部分发送空间。 |
| `consume(id, length)` | 归还已经交付的接收窗口额度，超出未消费字节数返回 `kInvalidCount`；不会替应用释放 `TcpPayload`。 |
| `shutdown_write(id)` / `reset(id)` | 前者发送缓冲数据后发 FIN，仍允许收数据；后者立即丢弃该连接并交付错误事件。 |
| `connection_info(id)` / `connection_count()` | 查询连接状态、窗口、缓存量和重传超时；表中包含握手及 TIME_WAIT 状态，过期句柄查询返回空。 |

`TcpConfig::initial_rto_ms` 是无 RTT 样本时的重传超时，默认 1000 ms；`min_rto_ms` 是 RTT 估算的下限，默认 200 ms。配置须满足 `0 < min_rto_ms <= initial_rto_ms <= 60000`。超时后按拥塞窗口和对端通告窗口补发未确认的段；累计 ACK 推进后，退避的 RTO 恢复为估算值，无样本时恢复为初始值。

`max_connections` 限制活跃及握手中的连接。TIME_WAIT 使用等量的独立额度，默认保留 60 秒；满时移除最先到期的一项，仍保留的四元组不提前复用。被动半开握手受监听 backlog 限制，并在 `min(7 × initial_rto_ms, 7000 ms)` 到期释放；这不是 SYN cookie，持续 SYN 洪泛仍可能耗尽 backlog。

直接使用核心时，按单调时钟调用 `advance(now_ms)`，并通过实现 `EventSink` 的 `on_segment` / `on_event` 消费 `drain` 输出。使用 DPDK 端点时，由 `Ipv4Router` 调用 `TcpEndpoint`，应用实现 `on_tcp_event(TcpStack&, TcpEvent)`，不需手工推进时间轮。事件覆盖 `kConnected`、`kData`、`kWritable`、`kPeerClosed`、`kClosed` 和 `kError`。

报文池暂时耗尽、ARP 待发队列满或本地 TX 批次无空位时，端点最多保留 `kMaxBurst` 个尚未交接的 TCP 段，下轮按序重试。已经交给 ARP 或 TX 批次的报文不会由端点重复提交。永久性错误和超过重试容量的段计入 `TcpEndpointStats::tx_errors`；TCP 定时器和 ARP 超时照常运行。

连接和应用回调只能在所属队列线程操作。若要在回调后保留数据，须移动或复制 `event.data`，不能只保存 `bytes()` 的 span。消费字节后同时归还窗口额度和释放载荷引用；不要让 RX 引用比 mempool 活得更久。端点、应用、栈、队列必须比关联的 `PollLoop` 活得更久。
