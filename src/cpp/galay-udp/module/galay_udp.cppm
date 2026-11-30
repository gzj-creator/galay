module;

#include "module_prelude.hpp"
#include "../protocol/udp.h"

export module galay.udp;

export import galay.net;

export namespace galay::udp {
using ::galay::udp::UdpSpec;
using ::galay::udp::UdpView;
using ::galay::udp::parse_udp;
using ::galay::udp::write_udp;
}
