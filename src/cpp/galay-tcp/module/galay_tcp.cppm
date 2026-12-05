module;

#include "module_prelude.hpp"
#include "../protocol/tcp.h"
#include "../stack/stack.h"

export module galay.tcp;

export import galay.net;

export namespace galay::tcp {
using ::galay::tcp::CongestionAlgorithm;
using ::galay::tcp::ConnectionId;
using ::galay::tcp::ConnectionInfo;
using ::galay::tcp::EventSink;
using ::galay::tcp::TcpChecksumMode;
using ::galay::tcp::TcpConfig;
using ::galay::tcp::TcpErrorCode;
using ::galay::tcp::TcpEvent;
using ::galay::tcp::TcpEventSink;
using ::galay::tcp::TcpEventType;
using ::galay::tcp::TcpFlags;
using ::galay::tcp::TcpFlow;
using ::galay::tcp::TcpListener;
using ::galay::tcp::TcpOption;
using ::galay::tcp::TcpOptionIterator;
using ::galay::tcp::TcpOptionKind;
using ::galay::tcp::TcpOptionRange;
using ::galay::tcp::TcpPayload;
using ::galay::tcp::TcpSegment;
using ::galay::tcp::TcpSegmentSink;
using ::galay::tcp::TcpSpec;
using ::galay::tcp::TcpStack;
using ::galay::tcp::TcpState;
using ::galay::tcp::TcpView;
using ::galay::tcp::decode_segment;
using ::galay::tcp::encode_segment;
using ::galay::tcp::encode_segment_header;
using ::galay::tcp::parse_tcp;
using ::galay::tcp::segment_header_length;
using ::galay::tcp::tcp_error_name;
using ::galay::tcp::write_tcp;
using ::galay::tcp::write_tcp_header;
}
