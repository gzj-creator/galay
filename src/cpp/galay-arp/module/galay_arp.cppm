module;

#include "module_prelude.hpp"
#include "../protocol/arp.h"

export module galay.arp;

export import galay.net;

export namespace galay::arp {
using ::galay::arp::ArpLookupResult;
using ::galay::arp::ArpMessage;
using ::galay::arp::ArpOperation;
using ::galay::arp::ArpTable;
using ::galay::arp::parse_arp;
using ::galay::arp::write_arp;
}
