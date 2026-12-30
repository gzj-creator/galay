#include "check.h"
#include <galay/cpp/galay-arp/protocol/arp.h>

namespace net = galay::net;
namespace arp = galay::arp;

int main() {
    constexpr net::Ipv4Address gw_ip{192, 0, 2, 1};
    constexpr net::Ipv4Address host_a{192, 0, 2, 10};
    constexpr net::Ipv4Address host_b{192, 0, 2, 11};
    constexpr net::MacAddress gw_mac{2, 0, 0, 0, 0, 1};
    constexpr net::MacAddress mac_a{2, 0, 0, 0, 0, 10};
    constexpr net::MacAddress mac_b{2, 0, 0, 0, 0, 11};
    constexpr net::MacAddress gw_mac2{2, 0, 0, 0, 0, 99};

    // 1. 验证 LRU 淘汰保护活跃网关，淘汰最久未访问表项。
    arp::ArpTable table{60, 2};
    const uint64_t initial_epoch = table.epoch();
    CHECK(table.learn(gw_ip, gw_mac, 10));
    CHECK(table.learn(host_a, mac_a, 11));
    // 访问 gw_ip 使其成为 MRU，host_a 变为 LRU。
    CHECK(table.lookup(gw_ip, 15) == gw_mac);
    // 插入第 3 个表项应淘汰 LRU (host_a)，保留活跃的 gw_ip，且递增 epoch。
    CHECK(table.learn(host_b, mac_b, 16));
    CHECK(table.lookup(gw_ip, 16) == gw_mac);
    CHECK(!table.lookup(host_a, 16));
    CHECK(table.lookup(host_b, 16) == mac_b);
    CHECK(table.epoch() > initial_epoch);

    // 2. 验证 75% 生存期预刷新提示（60s 的 75% = 45s）与节流冷却。
    const auto early = table.lookup_status(gw_ip, 50); // age=40 < 45
    CHECK(early.mac == gw_mac && !early.should_refresh);
    const auto refresh = table.lookup_status(gw_ip, 55); // age=45 >= 45
    CHECK(refresh.mac == gw_mac && refresh.should_refresh);
    const auto throttled = table.lookup_status(gw_ip, 56); // 冷却期内不重复刷
    CHECK(throttled.mac == gw_mac && !throttled.should_refresh);

    // 3. 验证上层双向流量 confirm_reachable 无成本续期（不递增 epoch，跨越原 60s 硬过期）。
    const uint64_t epoch_before_confirm = table.epoch();
    CHECK(table.confirm_reachable(gw_ip, 65));
    CHECK(table.epoch() == epoch_before_confirm);
    CHECK(table.lookup(gw_ip, 100) == gw_mac); // 原 observed=10 本应在 t=70 过期，续期后仍有效！

    // 4. 验证 MAC 变更递增 epoch 以便连接级缓存即时失效。
    CHECK(table.learn(gw_ip, gw_mac2, 101));
    CHECK(table.epoch() > epoch_before_confirm);
    CHECK(table.lookup(gw_ip, 101) == gw_mac2);

    // 连续淘汰触发索引重建，过期节点应只移除一次。
    arp::ArpTable rebuilt{10, 2};
    constexpr net::Ipv4Address retained{192, 0, 2, 5};
    CHECK(rebuilt.learn(gw_ip, gw_mac, 0));
    CHECK(rebuilt.learn({192, 0, 2, 2}, gw_mac2, 1));
    CHECK(rebuilt.learn(retained, mac_b, 2));
    CHECK(rebuilt.learn(host_a, mac_a, 3));
    CHECK(rebuilt.confirm_reachable(retained, 4));
    CHECK(!rebuilt.lookup(host_a, 13));
    CHECK(!rebuilt.lookup(host_a, 13));
    CHECK(rebuilt.size() == 1 && rebuilt.lookup(retained, 13) == mac_b);
    return 0;
}
