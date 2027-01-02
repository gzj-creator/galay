#include <galay/cpp/galay-http/plugin/common/conn_info_storage.hpp>

#include <atomic>
#include <concepts>
#include <cstdlib>
#include <functional>
#include <iostream>
#include <new>
#include <optional>
#include <type_traits>
#include <utility>

using galay::http::plugin::ConnInfo;
using galay::http::plugin::ConnInfoStorage;
using galay::kernel::Host;
using galay::kernel::IPType;

namespace {
std::atomic<int> g_fail_alloc_countdown{0};
} // namespace

void* operator new(std::size_t size)
{
    int expected = g_fail_alloc_countdown.load(std::memory_order_relaxed);
    while (expected > 0) {
        if (g_fail_alloc_countdown.compare_exchange_weak(
                expected, expected - 1, std::memory_order_acq_rel)) {
            if (expected == 1) {
                throw std::bad_alloc();
            }
            break;
        }
    }
    if (size == 0) {
        size = 1;
    }
    if (void* ptr = std::malloc(size)) {
        return ptr;
    }
    throw std::bad_alloc();
}

void operator delete(void* ptr) noexcept
{
    std::free(ptr);
}

void operator delete(void* ptr, std::size_t) noexcept
{
    std::free(ptr);
}

namespace {

template <typename Storage>
using MutableGetRefResult = decltype(std::declval<Storage&>().get_conn_info_ref(
    std::declval<const Host&>()));

template <typename Storage>
using ConstGetResult = decltype(std::declval<const Storage&>().get_conn_info(
    std::declval<const Host&>()));

template <typename Storage>
using GetOrCreateResult = decltype(std::declval<Storage&>().get_or_create_conn_info(
    std::declval<const Host&>()));

template <typename Storage>
concept HasConstGetConnInfoRef = requires(const Storage& storage, const Host& host) {
    storage.get_conn_info_ref(host);
};

template <typename Storage>
concept HasFindConnInfo = requires(Storage& storage, const Host& host) {
    storage.findConnInfo(host);
};

template <typename Storage>
concept HasGetOrCreateConnInfo = requires(Storage& storage, const Host& host) {
    storage.get_or_create_conn_info(host);
};

static_assert(std::same_as<MutableGetRefResult<ConnInfoStorage>,
                           std::optional<std::reference_wrapper<ConnInfo>>>);
static_assert(std::same_as<ConstGetResult<ConnInfoStorage>,
                           std::optional<ConnInfo>>);
static_assert(std::same_as<GetOrCreateResult<ConnInfoStorage>, ConnInfo&>);
static_assert(!HasConstGetConnInfoRef<ConnInfoStorage>);
static_assert(!HasFindConnInfo<ConnInfoStorage>);
static_assert(HasGetOrCreateConnInfo<ConnInfoStorage>);

[[noreturn]] void fail(const char* message)
{
    std::cerr << "[T82] " << message << "\n";
    std::abort();
}

void expect(bool condition, const char* message)
{
    if (!condition) {
        fail(message);
    }
}

} // namespace

int main()
{
    ConnInfoStorage storage;

    Host ipv4_loopback(IPType::IPV4, "127.0.0.1", 8080);
    Host same_ipv4_loopback(IPType::IPV4, "127.0.0.1", 8080);
    Host ipv4_other_port(IPType::IPV4, "127.0.0.1", 8081);
    Host ipv6_loopback(IPType::IPV6, "::1", 8080);

    auto missing_ref = storage.get_conn_info_ref(ipv4_loopback);
    expect(!missing_ref.has_value(), "getConnInfoRef should not create a missing host entry");
    expect(storage.empty(), "missing getConnInfoRef should leave storage unchanged");

    ConnInfo& created_ref = storage.get_or_create_conn_info(ipv4_loopback);
    expect(storage.size() == 1, "getOrCreateConnInfo should create a missing host entry");

    ConnInfo& repeated_create_ref = storage.get_or_create_conn_info(same_ipv4_loopback);
    expect(&created_ref == &repeated_create_ref, "getOrCreateConnInfo should return the existing host entry");
    expect(storage.size() == 1, "getOrCreateConnInfo should not duplicate equivalent hosts");

    auto second_ref = storage.get_conn_info_ref(same_ipv4_loopback);
    expect(second_ref.has_value(), "getConnInfoRef should find an existing host entry");
    auto third_ref = storage.get_conn_info_ref(ipv4_loopback);
    expect(third_ref.has_value(), "getConnInfoRef should find the original host entry");
    expect(&third_ref->get() == &second_ref->get(), "equivalent hosts should resolve to the same ConnInfo");
    expect(storage.size() == 1, "getConnInfoRef should not duplicate equivalent hosts");

    expect(!storage.add_conn_info(ipv4_loopback, ConnInfo{}), "addConnInfo should reject an existing host");
    expect(storage.add_conn_info(ipv4_other_port, ConnInfo{}), "addConnInfo should insert a new host");
    expect(storage.add_conn_info(ipv6_loopback, ConnInfo{}), "addConnInfo should insert an IPv6 host");
    expect(storage.size() == 3, "distinct host keys should be tracked independently");

    expect(storage.contains_conn_info(ipv4_other_port), "containsConnInfo should find an existing host");
    expect(storage.get_conn_info_ref(ipv4_other_port).has_value(),
           "getConnInfoRef should return an existing host reference");
    expect(storage.get_conn_info(ipv4_other_port).has_value(), "getConnInfo should return an existing host value");

    const ConnInfoStorage& const_storage = storage;
    expect(const_storage.get_conn_info(ipv6_loopback).has_value(),
           "const getConnInfo should return an existing host value");

    Host absent(IPType::IPV4, "127.0.0.1", 9090);
    expect(!storage.update_conn_info(absent, ConnInfo{}), "updateConnInfo should reject a missing host");
    expect(storage.update_conn_info(ipv4_other_port, ConnInfo{}), "updateConnInfo should modify an existing host");
    expect(storage.size() == 3, "updateConnInfo should not create or remove entries");

    expect(storage.delete_conn_info(ipv4_other_port), "deleteConnInfo should remove an existing host");
    expect(!storage.delete_conn_info(ipv4_other_port), "deleteConnInfo should reject a missing host");
    expect(!storage.contains_conn_info(ipv4_other_port), "deleted host should not be found");
    expect(!storage.get_conn_info(ipv4_other_port).has_value(), "getConnInfo should reject a deleted host");
    expect(storage.size() == 2, "deleteConnInfo should remove exactly one entry");

    storage.clear_conn_info();
    expect(storage.empty(), "clearConnInfo should remove all entries");

    // HTTP-R2-001: OOM during m_conn_info.emplace() must roll back m_lru.push_front()
    {
        ConnInfoStorage bounded;
        bounded.set_max_entries(3);
        Host h1(IPType::IPV4, "192.0.2.1", 8101);
        Host h2(IPType::IPV4, "192.0.2.2", 8102);
        Host h3(IPType::IPV4, "192.0.2.3", 8103);
        Host h4(IPType::IPV4, "192.0.2.4", 8104);

        (void)bounded.get_or_create_conn_info(h1);
        expect(bounded.size() == 1, "OOM setup should have 1 entry");

        bool get_or_create_threw = false;
        g_fail_alloc_countdown.store(2, std::memory_order_release);
        try {
            (void)bounded.get_or_create_conn_info(h2);
        } catch (const std::bad_alloc&) {
            get_or_create_threw = true;
        }
        g_fail_alloc_countdown.store(0, std::memory_order_release);
        expect(get_or_create_threw, "get_or_create_conn_info should propagate std::bad_alloc on emplace OOM");
        expect(bounded.size() == 1, "failed get_or_create_conn_info must not change storage size");
        expect(!bounded.contains_conn_info(h2), "failed get_or_create_conn_info must not insert h2");
        expect(bounded.contains_conn_info(h1), "failed get_or_create_conn_info must retain h1");

        bool add_threw = false;
        g_fail_alloc_countdown.store(2, std::memory_order_release);
        try {
            (void)bounded.add_conn_info(h2, ConnInfo{});
        } catch (const std::bad_alloc&) {
            add_threw = true;
        }
        g_fail_alloc_countdown.store(0, std::memory_order_release);
        expect(add_threw, "add_conn_info should propagate std::bad_alloc on emplace OOM");
        expect(bounded.size() == 1, "failed add_conn_info must not change storage size");
        expect(!bounded.contains_conn_info(h2), "failed add_conn_info must not insert h2");

        expect(bounded.add_conn_info(h2, ConnInfo{}), "subsequent add_conn_info(h2) should succeed");
        (void)bounded.get_or_create_conn_info(h3);
        expect(bounded.size() == 3, "bounded storage should hold 3 entries");

        expect(bounded.add_conn_info(h4, ConnInfo{}), "inserting h4 should evict oldest entry h1");
        expect(bounded.size() == 3, "bounded storage size should stay 3 after eviction");
        expect(!bounded.contains_conn_info(h1), "oldest entry h1 should be evicted without orphan LRU entries");
        expect(bounded.contains_conn_info(h2) && bounded.contains_conn_info(h3) && bounded.contains_conn_info(h4),
               "h2, h3, h4 should remain after evicting h1");

        bounded.set_max_entries(1);
        expect(bounded.size() == 1, "shrinking max_entries to 1 should retain 1 entry");
        expect(bounded.contains_conn_info(h4), "most recent entry h4 should remain after shrink");
        expect(!bounded.contains_conn_info(h2) && !bounded.contains_conn_info(h3),
               "older entries h2 and h3 should be evicted cleanly on shrink");
    }

    return 0;
}
