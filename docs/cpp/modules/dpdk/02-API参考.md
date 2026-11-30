# galay-dpdk API 参考

## 应用入口与 UDP 接收

| API | 契约 |
|---|---|
| `run_app<App>(AppConfig, stop_token, args...)` | 在指定 Linux CPU 上运行单端口单队列。成功初始化 EAL 后，同一进程完成一个启动周期。应用在绑定线程内构造、轮询和销毁。 |
| `App::on_packets(QueueContext&, std::span<Mbuf>)` | 接收非空 RX 批次。可移动报文获得所有权，批次数组视图仅在回调内有效。应用可实现 `on_start(Port&, QueueContext&)`、`on_idle` 和 `on_tick`。 |
| `stack::UdpReceiverConfig` | 提供单播本地 IPv4 地址、订阅和网卡组播接收模式。订阅按目的 IPv4、目的 UDP 端口和可选源 IPv4 匹配。 |
| `stack::UdpReceiver<Handler>` | 作为应用传给 `run_app`。调用 `Handler::on_udp(const UdpDatagram&)`，数据在该回调期间有效。 |
| `Port::set_multicast_macs(addresses)` | 替换网卡组播 MAC 列表。空列表清除配置，失败返回 PMD 错误。网络侧需要另行配置组播投递。 |

`run_app` 返回 `std::expected<void, DpdkError>`。停机后尝试提交仍排在软件队列中的发包，PMD 拒绝的剩余报文由队列回收，同时返回 `kTxPendingOnStop`。`flush().sent` 统计 PMD 已经接受的报文。

应用持有的 `Mbuf` 随应用销毁，传给外部的引用也应在退出前归还。若关闭端口或报文池失败，入口返回清理错误，并保留仍被使用的资源至进程结束。`rx_burst` 默认 32，使用要求固定向量长度的 PMD 时按 8 的倍数调节。

## 报文视图

| API | 约束与返回值 |
|---|---|
| `galay::net::parse_ethernet(frame)` | 只接受无 VLAN 的 IPv4 和 ARP Ethernet II 帧。 |
| `galay::net::parse_ipv4(packet, skip_checksum)` | 验证版本、IHL、总长度与校验和；视图裁掉尾部链路层填充。调用者决定是否接收分片。 |
| `galay::udp::parse_udp(datagram, source, destination, skip_checksum)` | 要求长度与传入的 IPv4 载荷一致。IPv4 UDP 的零校验和表示未启用。 |
| `galay::tcp::parse_tcp(segment, source, destination, skip_checksum)` | 验证数据偏移、选项长度与伪首部校验和；可迭代访问选项或取 MSS、窗口缩放、SACK、时间戳。 |

解析返回 `std::expected<View, net::ParseError>`。`ParseError::detail()` 提供异常字段值、报文长度或字段偏移。视图借用原始数据，使用期间须保持对应字节有效。

## 构造报文

`write_ethernet` 写入 14 字节的链路层头，空间不足返回 `ParseErrorCode::kTruncated`。`write_ipv4`、`write_udp`、`write_tcp` 的输出 span 必须恰好覆盖该层报文，载荷由调用者预先写在头部之后。IPv4 写入 20 字节的头。TCP 的 `TcpSpec::options` 最多 40 字节，且需填充至 4 字节对齐。构造从传输层向链路层进行，各函数通过 `std::expected` 返回长度或 `net::ParseError`。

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

- `galay::arp::parse_arp`、`galay::net::parse_icmp_echo` 及对应写入器属于独立协议模块。
- `stack::ArpResolver::transmit` 接收已构造、待填目标 MAC 的连续 Ethernet 帧。邻居失效后发送 ARP 请求，成功入待解析队列也会接管 mbuf；错误保留所有权。
- `stack::UdpEndpoint<Handler>::bind` 在该队列上绑定单播 UDP 端口；回调 `on_udp(QueueContext&, Mbuf&, const UdpDatagram&)` 可读视图或移走缓冲区。`reply_udp` 对原帧构造应答，使用端口协商的 checksum 卸载（如有）。
- `stack::Ipv4Router` 直接传给 `PollLoop`；UDP 可选，端口表只保存已绑定端口。`stats()` 提供分发计数。

## TCP 核心与端点

TCP 核心位于 `galay::tcp`，入口头文件为 `galay-tcp/stack/stack.h` 或 `import galay.tcp;`。轮询端点位于 `galay::dpdk::tcp`，通过 `TcpEndpoint<App>::create` 分配连接邻居缓存并关联队列。`tcp_error_name` 将 `TcpErrorCode` 转换为静态诊断文本。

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

`max_connections` 限制活跃及握手中的连接。TIME_WAIT 使用等量的独立额度，默认保留 60 秒；满时移除最先到期的一项，仍保留的四元组不提前复用。被动半开握手受监听 backlog 限制，并在 `min(7 × initial_rto_ms, 7000 ms)` 到期释放。达到 backlog 上限时，默认启用 `TcpConfig::syn_cookies` 并使用无状态 SYN cookie。

直接使用核心时，按单调时钟调用 `advance(now_ms)`，并通过实现 `EventSink` 的 `on_segment` / `on_event` 消费 `drain` 输出。使用 DPDK 端点时，由 `Ipv4Router` 调用 `TcpEndpoint`，应用实现 `on_tcp_event(TcpStack&, TcpEvent)`，不需手工推进时间轮。事件覆盖 `kConnected`、`kData`、`kWritable`、`kPeerClosed`、`kClosed` 和 `kError`。

报文池暂时耗尽、ARP 待发队列满或本地 TX 批次无空位时，端点暂停拉取，核心保留尚未提交的状态供下轮重试。永久性编码错误计入 `TcpEndpointStats::tx_errors`，TCP 定时器和 ARP 超时继续推进。

连接和应用回调只能在所属队列线程操作。若要在回调后保留数据，须移动或复制 `event.data`，不能只保存 `bytes()` 的 span。消费字节后同时归还窗口额度和释放载荷引用；不要让 RX 引用比 mempool 活得更久。端点、应用、栈、队列必须比关联的 `PollLoop` 活得更久。
