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
