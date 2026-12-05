module;

#include "module_prelude.hpp"
#include "../common/binary.h"
#include "../common/checksum.h"
#include "../protocol/ethernet.h"
#include "../protocol/icmp.h"
#include "../protocol/ipv4.h"

export module galay.net;

export namespace galay::net {
using ::galay::net::ChecksumAccumulator;
using ::galay::net::EthernetView;
using ::galay::net::IcmpDestUnreachable;
using ::galay::net::IcmpDestUnreachableCode;
using ::galay::net::IcmpEcho;
using ::galay::net::IcmpEchoType;
using ::galay::net::Ipv4Address;
using ::galay::net::Ipv4Spec;
using ::galay::net::Ipv4View;
using ::galay::net::MacAddress;
using ::galay::net::ParseError;
using ::galay::net::ParseErrorCode;
using ::galay::net::internet_checksum;
using ::galay::net::internet_checksum_finish;
using ::galay::net::internet_checksum_fold;
using ::galay::net::internet_checksum_replace;
using ::galay::net::internet_checksum_sum;
using ::galay::net::kEtherTypeArp;
using ::galay::net::kEtherTypeIpv4;
using ::galay::net::kIpProtocolIcmp;
using ::galay::net::kIpProtocolTcp;
using ::galay::net::kIpProtocolUdp;
using ::galay::net::parse_ethernet;
using ::galay::net::parse_icmp_dest_unreachable;
using ::galay::net::parse_icmp_echo;
using ::galay::net::parse_ipv4;
using ::galay::net::pseudo_header_sum;
using ::galay::net::read_be16;
using ::galay::net::read_be32;
using ::galay::net::read_octets;
using ::galay::net::read_u8;
using ::galay::net::tso_pseudo_header_sum;
using ::galay::net::write_be16;
using ::galay::net::write_be32;
using ::galay::net::write_ethernet;
using ::galay::net::write_icmp_dest_unreachable;
using ::galay::net::write_icmp_echo;
using ::galay::net::write_ipv4;
using ::galay::net::write_ipv4_header;
using ::galay::net::write_octets;
}
