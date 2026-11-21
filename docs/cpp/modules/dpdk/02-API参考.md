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

`write_ethernet` 只写 14 字节的链路层头，空间不足返回 `0`。`write_ipv4`、`write_udp`、`write_tcp` 的输出 span 必须恰好覆盖该层报文，载荷由调用者预先写在头部之后。IPv4 写入长度固定为 20 字节的头；TCP 的 `TcpSpec::options` 最多 40 字节，且需填充至 4 字节对齐。构造从传输层向链路层进行，成功返回长度。

软件模式 `skip_checksum=false` 直接写完整校验和。卸载模式写 IPv4 零校验和以及 TCP/UDP 的非取反伪首部和；调用方还须设置设备支持的 TX 卸载标志及头长。

## EAL、端口和队列

| API | 约束与返回值 |
|---|---|
| `Eal::init(EalConfig)` | EAL 参数不含程序名。返回进程级所有者；关闭后不能重新初始化。 |
| `Mempool::create(MempoolConfig)` | 构建报文池；`close()` 在有 mbuf 未归还时失败。 |
| `Port::start(PortConfig, pool)` | 校验端口、描述符、队列、显式请求的卸载；多队列必须成功读回对称 RSS key 和 RETA。 |
| `QueueContext::create(port, queue_id, tx_burst)` | 调用者保证每对队列仅一个线程操作；`tx_burst` 取 `1..256`。 |
| `Mempool::allocate(headroom, length)` / `QueueContext::allocate` | 返回拥有指定数据长度和至少所需 headroom 的 `Mbuf`，失败保留 errno 语义。 |
| `Mbuf::prepend_span` / `adjust_head` / `trim` | 分别增加首部、移除首部、裁减尾部，越界返回错误。`release` / `adopt` 用于原始指针的所有权移交。 |
| `QueueContext::send` / `flush` | `send` 成功接管 mbuf；队列满时拒绝但不移动对象，增加 `tx_rejected`。`flush` 归还 PMD 未接收的 mbuf，返回并累计 `tx_dropped`。 |
| `PollThread::bind(cpu)` / `close()` | `core/poll_thread.h` 或 `import galay.dpdk;`。EAL 启动后将当前线程绑到指定 Linux CPU，`-1` 选择当前亲和性掩码中的首个 CPU。按需注册非 EAL 线程，受 DPDK 的单进程限制；在原线程关闭时恢复亲和性，只注销自己注册的 lcore。 |
| `PollLoop::poll_once` / `run` | 单轮返回 RX 个数及 TX 结果，不绑核。`run` 用 `PollThread` 绑核并在当前线程忙轮询直到 `request_stop`，不创建线程。Handler 持久存活，`on_packets` 必需，`on_idle` 和 `on_tick` 可选。 |

资源错误使用 `DpdkError::code()` 与 `rte_errno_value()` 区分模块阶段和系统原因。需要检查收尾状态时显式调用 `close()`。

生效的 `PollThread` 句柄必须在绑定线程退出或 EAL 关闭前由原线程清理，且不支持并发访问。异线程调用 `close()` 返回 `kParamInvalid`，不会更改亲和性或 lcore 注册。`run()` 已管理整个绑定周期，自行绑定用于 `poll_once()` 或直接操作队列。

## ARP、ICMP、UDP 分发

- `stack::parse_arp`、`parse_icmp_echo` 及相应写入器不依赖 DPDK。
- `stack::ArpResolver::transmit` 接收已构造、待填目标 MAC 的连续 Ethernet 帧。邻居失效后发送 ARP 请求，成功入待解析队列也会接管 mbuf；错误保留所有权。
- `stack::UdpEndpoint<Handler>::bind` 在该队列上绑定单播 UDP 端口；回调 `on_udp(QueueContext&, Mbuf&, const UdpDatagram&)` 可读视图或移走缓冲区。`reply_udp` 对原帧构造应答，使用端口协商的 checksum 卸载（如有）。
- `stack::Ipv4Router<Handler>` 直接传给 `PollLoop`，通过 `stats()` 查询非法报文、校验和错误、分片与分发计数。示例目标为 `example_dpdk_udp_server`。

## TCP 核心与端点

不依赖 DPDK 的入口是 `tcp/stack.h`，轮询端点在 `tcp/endpoint.h`。对外接口位于 `galay::dpdk::tcp`，也可通过 `import galay.dpdk;` 使用。

| API | 约束与返回值 |
|---|---|
| `TcpStack::create(config, now_ms)` | 设置本地 IPv4、MTU、收发窗口、容量和定时器；`isn_secret` 必须从系统随机源取得。时间轮默认 1000 槽、1 ms 精度。 |
| `listen({.port = port, .backlog = backlog})` / `unlisten(port)` | 在本队列注册监听端口；backlog 限制尚未完成握手的连接。端口不存在或仍有半开连接时 `unlisten` 返回 `false`。 |
| `TcpStack::connect(remote, remote_port, local_port)` | 启动主动连接，返回带代次的 `ConnectionId`；待 `kConnected` 才可发送。直接调用核心时须自行选定源端口。 |
| `TcpEndpoint::connect(port, queue_id, remote, remote_port, entropy, range)` | 在临时端口范围内选择当前队列可用且符合 RSS 分流的端口；`entropy` 用于选择扫描起点。失败以 `TcpConnectError` 区分 TCP 和 DPDK 原因。 |
| `send(id, bytes)` | 返回实际接受的字节数；有所有权的 `TcpPayload` 保留引用，借用的 span 会复制。缓冲区已满返回 `kWouldBlock`；`kWritable` 表示 ACK 已释放部分发送空间。 |
| `consume(id, length)` | 归还已经交付的接收窗口额度，超出未消费字节数返回 `kInvalidCount`；不会替应用释放 `TcpPayload`。 |
| `shutdown_write(id)` / `reset(id)` | 前者发送缓冲数据后发 FIN，仍允许收数据；后者立即丢弃该连接并交付错误事件。 |
| `connection_info(id)` / `connection_count()` | 查询连接状态、窗口、缓存量和重传超时；表中包含握手及 TIME_WAIT 状态，过期句柄查询返回空。 |

直接使用核心时，按单调时钟调用 `advance(now_ms)`，并通过实现 `EventSink` 的 `on_segment` / `on_event` 消费 `drain` 输出。使用 DPDK 端点时，由 `Ipv4Router` 调用 `TcpEndpoint`，应用实现 `on_tcp_event(TcpStack&, TcpEvent)`，不需手工推进时间轮。事件覆盖 `kConnected`、`kData`、`kWritable`、`kPeerClosed`、`kClosed` 和 `kError`；端点的临时发送失败另见 `TcpEndpointStats`，PMD 提交丢包以 `QueueContext::stats()` 为准。

连接和应用回调只能在所属队列线程操作。若要在回调后保留数据，须移动或复制 `event.data`，不能只保存 `bytes()` 的 span。消费字节后同时归还窗口额度和释放载荷引用；不要让 RX 引用比 mempool 活得更久。端点、应用、栈、队列必须比关联的 `PollLoop` 活得更久。
