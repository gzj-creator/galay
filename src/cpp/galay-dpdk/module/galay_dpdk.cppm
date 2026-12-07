module;

#include "module_prelude.hpp"
#include "../core/app.h"
#include "../core/eal.h"
#include "../stack/udp_receiver.h"
#include "../tcp/endpoint.h"
#if (defined(USE_IOURING) || defined(USE_EPOLL) || defined(USE_KQUEUE)) && \
    __has_include("../../galay-kernel/async/async_byte_stream.h")
#define GALAY_DPDK_MODULE_HAS_ASYNC_STREAM 1
#include "../tcp/async_stream.h"
#endif

export module galay.dpdk;

export import galay.net;
export import galay.tcp;
export import galay.udp;
export import galay.arp;

export namespace galay::dpdk {
using ::galay::dpdk::AppConfig;
using ::galay::dpdk::ChecksumStatus;
using ::galay::dpdk::DpdkError;
using ::galay::dpdk::DpdkErrorCode;
using ::galay::dpdk::Eal;
using ::galay::dpdk::EalConfig;
using ::galay::dpdk::Mbuf;
using ::galay::dpdk::Mempool;
using ::galay::dpdk::MempoolConfig;
using ::galay::dpdk::PacketHandler;
using ::galay::dpdk::PollIteration;
using ::galay::dpdk::PollLoop;
using ::galay::dpdk::PollThread;
using ::galay::dpdk::Port;
using ::galay::dpdk::PortConfig;
using ::galay::dpdk::PortHardwareStats;
using ::galay::dpdk::PortLinkStatus;
using ::galay::dpdk::QueueContext;
using ::galay::dpdk::RssHashMode;
using ::galay::dpdk::Stats;
using ::galay::dpdk::TxBurst;
using ::galay::dpdk::kMaxBurst;
using ::galay::dpdk::run_app;
}

export namespace galay::dpdk::stack {
using ::galay::dpdk::stack::ArpFanout;
using ::galay::dpdk::stack::ArpResolver;
using ::galay::dpdk::stack::ArpUpdate;
using ::galay::dpdk::stack::Ipv4Ingress;
using ::galay::dpdk::stack::Ipv4RouteConfig;
using ::galay::dpdk::stack::Ipv4Router;
using ::galay::dpdk::stack::Ipv4RouterStats;
using ::galay::dpdk::stack::TcpPacketHandler;
using ::galay::dpdk::stack::UdpDatagram;
using ::galay::dpdk::stack::UdpEndpoint;
using ::galay::dpdk::stack::UdpHandler;
using ::galay::dpdk::stack::UdpMulticastMode;
using ::galay::dpdk::stack::UdpReceiveHandler;
using ::galay::dpdk::stack::UdpReceiver;
using ::galay::dpdk::stack::UdpReceiverConfig;
using ::galay::dpdk::stack::UdpSubscription;
using ::galay::dpdk::stack::reply_udp;
using ::galay::dpdk::stack::send_udp;
}

export namespace galay::dpdk::tcp {
#if defined(GALAY_DPDK_MODULE_HAS_ASYNC_STREAM)
using ::galay::dpdk::tcp::DpdkAsyncByteStream;
using ::galay::dpdk::tcp::DpdkStreamHub;
using ::galay::dpdk::tcp::DpdkStreamHubStats;
#endif
using ::galay::dpdk::tcp::EphemeralPorts;
using ::galay::dpdk::tcp::SourcePortPool;
using ::galay::dpdk::tcp::TcpApplication;
using ::galay::dpdk::tcp::TcpConnectError;
using ::galay::dpdk::tcp::TcpEndpoint;
using ::galay::dpdk::tcp::TcpEndpointStats;
using ::galay::dpdk::tcp::rss_queue;
using ::galay::dpdk::tcp::select_source_port;
}
