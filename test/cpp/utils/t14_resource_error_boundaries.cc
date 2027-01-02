#include <galay/cpp/galay-utils/buffer/bytes.hpp>
#include <galay/cpp/galay-utils/encoding/base64.hpp>
#include <galay/cpp/galay-utils/common/pool.hpp>
#include <galay/cpp/galay-utils/system/signal.hpp>

#include <atomic>
#include <cassert>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <limits>
#include <memory>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

struct Resettable {
    int value = 7;
    void reset() { value = 0; }
};

struct ThrowingResettable {
    bool throw_on_reset = false;
    void reset() {
        if (throw_on_reset) {
            throw std::runtime_error("reset failed");
        }
    }
};

void test_object_pool_lease_can_outlive_pool()
{
    galay::utils::ObjectPool<Resettable>::Ptr lease;
    {
        galay::utils::ObjectPool<Resettable> pool(0, 1);
        lease = pool.acquire();
        assert(lease != nullptr);
        lease->value = 42;
    }

    lease.reset();

    galay::utils::BlockingObjectPool<Resettable>::Ptr blocking_lease;
    {
        galay::utils::BlockingObjectPool<Resettable> bpool(1);
        blocking_lease = bpool.acquire();
        assert(blocking_lease != nullptr);
        blocking_lease->value = 77;
    }

    blocking_lease.reset();
}

void test_blocking_object_pool_noexcept_release_exceptions()
{
    // 1. Throwing reset() falls back to destroyer and does not re-pool or terminate.
    {
        int destroyed = 0;
        galay::utils::BlockingObjectPool<ThrowingResettable> pool(
            1,
            []() { return new ThrowingResettable(); },
            [&destroyed](ThrowingResettable* p) {
                ++destroyed;
                delete p;
            });
        auto lease = pool.acquire();
        assert(lease != nullptr);
        lease->throw_on_reset = true;
        lease.reset();
        assert(destroyed == 1);
        assert(pool.available() == 0);
    }

    // 2. Throwing reset() + throwing destroyer() must not terminate.
    {
        int destroyed = 0;
        galay::utils::BlockingObjectPool<ThrowingResettable> pool(
            1,
            []() { return new ThrowingResettable(); },
            [&destroyed](ThrowingResettable* p) {
                ++destroyed;
                delete p;
                throw std::runtime_error("destroyer failed");
            });
        auto lease = pool.acquire();
        assert(lease != nullptr);
        lease->throw_on_reset = true;
        lease.reset();
        assert(destroyed == 1);
        assert(pool.available() == 0);
    }

    // 3. Throwing destroyer() on lease release after pool destruction must not terminate.
    {
        int destroyed = 0;
        bool throw_on_destroy = false;
        galay::utils::BlockingObjectPool<ThrowingResettable>::Ptr lease;
        {
            galay::utils::BlockingObjectPool<ThrowingResettable> pool(
                1,
                []() { return new ThrowingResettable(); },
                [&destroyed, &throw_on_destroy](ThrowingResettable* p) {
                    ++destroyed;
                    delete p;
                    if (throw_on_destroy) {
                        throw std::runtime_error("post-shutdown destroyer failed");
                    }
                });
            lease = pool.acquire();
            assert(lease != nullptr);
        }
        throw_on_destroy = true;
        lease.reset();
        assert(destroyed == 1);
    }
}

void test_base64_encode_append_guards()
{
    std::string out = "prefix:";
    galay::utils::Base64Util::base64_encode_append(out, nullptr, 0);
    assert(out == "prefix:");
    galay::utils::Base64Util::base64_encode_append(out, nullptr, 16);
    assert(out == "prefix:");

    const unsigned char hello[] = {'H', 'e', 'l', 'l', 'o'};
    galay::utils::Base64Util::base64_encode_append(out, hello, 0);
    assert(out == "prefix:");

    galay::utils::Base64Util::base64_encode_append(out, hello, sizeof(hello));
    assert(out == "prefix:SGVsbG8=");

    const unsigned char special[] = {0xFB, 0xFF};
    std::string std_out = "s:";
    galay::utils::Base64Util::base64_encode_append(std_out, special, sizeof(special), false);
    assert(std_out == "s:+/8=");

    std::string url_out = "u:";
    galay::utils::Base64Util::base64_encode_append(url_out, special, sizeof(special), true);
    assert(url_out == "u:-_8=");
}

inline void require_true(bool cond)
{
    if (!cond) {
        std::abort();
    }
}

void test_base64_short_malformed_reports_decode_error()
{
    require_true(!galay::utils::Base64Util::base64_can_decode("A"));
    require_true(galay::utils::Base64Util::base64_decode("A").empty());

    const auto short_err = galay::utils::Base64Util::base64_decode_expected("A");
    require_true(!short_err.has_value());
    require_true(short_err.error() == galay::utils::Base64Error::kInvalidLength);

    const auto bad_char = galay::utils::Base64Util::base64_decode_expected("SGVs*A==");
    require_true(!bad_char.has_value());
    require_true(bad_char.error() == galay::utils::Base64Error::kInvalidCharacter);

    const auto ok = galay::utils::Base64Util::base64_decode_expected("SGVsbG8=");
    require_true(ok.has_value());
    require_true(*ok == "Hello");

    const auto mid_pad = galay::utils::Base64Util::base64_decode_expected("QQ==YWJj");
    require_true(!mid_pad.has_value());
    require_true(mid_pad.error() == galay::utils::Base64Error::kInvalidCharacter);
    require_true(!galay::utils::Base64Util::base64_can_decode("QQ==YWJj"));
    require_true(galay::utils::Base64Util::base64_decode("QQ==YWJj").empty());

    const auto mid_pad_ws = galay::utils::Base64Util::base64_decode_expected("QQ==\r\nYWJj", true);
    require_true(!mid_pad_ws.has_value());
    require_true(mid_pad_ws.error() == galay::utils::Base64Error::kInvalidCharacter);
    require_true(!galay::utils::Base64Util::base64_can_decode("QQ==\r\nYWJj", true));

    const auto pad_alpha = galay::utils::Base64Util::base64_decode_expected("QQ=A");
    require_true(!pad_alpha.has_value());
    require_true(pad_alpha.error() == galay::utils::Base64Error::kInvalidCharacter);
    require_true(!galay::utils::Base64Util::base64_can_decode("QQ=A"));

    const auto pad_bang = galay::utils::Base64Util::base64_decode_expected("QQ=!");
    require_true(!pad_bang.has_value());
    require_true(pad_bang.error() == galay::utils::Base64Error::kInvalidCharacter);
    require_true(!galay::utils::Base64Util::base64_can_decode("QQ=!"));

    const auto truncated_pad = galay::utils::Base64Util::base64_decode_expected("QQ=");
    require_true(!truncated_pad.has_value());
    require_true(!galay::utils::Base64Util::base64_can_decode("QQ="));
    require_true(galay::utils::Base64Util::base64_decode("QQ=").empty());

    const auto unpadded_two = galay::utils::Base64Util::base64_decode_expected("QQ");
    require_true(unpadded_two.has_value() && *unpadded_two == "A");
    const auto unpadded_three = galay::utils::Base64Util::base64_decode_expected("QUI");
    require_true(unpadded_three.has_value() && *unpadded_three == "AB");
}

void test_base64_crlf_whitespace_decode()
{
    require_true(galay::utils::Base64Util::base64_can_decode("SGVs\r\n bG8=\t", true));
    require_true(!galay::utils::Base64Util::base64_can_decode("SGVs\r\n bG8=\t", false));
    const std::string decoded = galay::utils::Base64Util::base64_decode("SGVs\r\n bG8=\t", true);
    require_true(decoded == "Hello");
    const auto ws_ok = galay::utils::Base64Util::base64_decode_expected("SGVs\r\n bG8=\t", true);
    require_true(ws_ok.has_value());
    require_true(*ws_ok == "Hello");
    const auto ws_reject = galay::utils::Base64Util::base64_decode_expected("SGVs\r\n bG8=\t", false);
    require_true(!ws_reject.has_value());
    require_true(ws_reject.error() == galay::utils::Base64Error::kInvalidCharacter);
    require_true(galay::utils::Base64Util::base64_can_decode("\r\n\t ", true));
    require_true(!galay::utils::Base64Util::base64_can_decode("\r\n\t ", false));
    require_true(galay::utils::Base64Util::base64_decode("\r\n\t ", true).empty());
}

void test_bytes_owned_c_str_is_nul_terminated()
{
    const char raw[] = {'a', 'b', 'c'};
    auto created = galay::utils::Bytes::create(raw, sizeof(raw));
    assert(created.has_value());
    const galay::utils::Bytes bytes = std::move(*created);

    const char* text = bytes.c_str();
    assert(text != nullptr);
    assert(text[0] == 'a');
    assert(text[1] == 'b');
    assert(text[2] == 'c');
    assert(text[3] == '\0');
}

void test_bytes_terminator_allocation_overflow()
{
    const char byte = 'x';
    for (const auto length : {std::numeric_limits<std::size_t>::max(),
                             static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max())}) {
        const auto res = galay::utils::Bytes::create(&byte, length);
        assert(!res.has_value());
        assert(res.error() == galay::utils::BytesError::kSizeOverflow);
    }
}

void test_signal_handler_concurrency_and_rollback()
{
    auto& sh = galay::utils::SignalHandler::instance();

#if !defined(_WIN32)
    // 1. Uncatchable signal (SIGKILL) must fail sigaction and roll back m_slots / m_registered.
    require_true(!sh.set_handler(SIGKILL, [](int) {}));
    require_true(!sh.has_handler(SIGKILL));
    require_true(!sh.remove_handler(SIGKILL));
    require_true(!sh.ignore_signal(SIGKILL));

    // 2. signal_callback must preserve thread-local errno across handler execution.
    std::atomic<int> usr1_hits{0};
    require_true(sh.set_handler(SIGUSR1, [&](int) {
        errno = ENOENT;
        usr1_hits.fetch_add(1, std::memory_order_acq_rel);
    }));
    require_true(sh.has_handler(SIGUSR1));
    errno = EAGAIN;
    require_true(::raise(SIGUSR1) == 0);
    require_true(errno == EAGAIN);
    require_true(usr1_hits.load(std::memory_order_acquire) == 1);
    require_true(sh.remove_handler(SIGUSR1));
    require_true(!sh.has_handler(SIGUSR1));

    // 3. Concurrent set_handler / remove_handler / ignore_signal / has_handler / raise stress.
    // SIGURG default disposition is SIG_IGN, so racing raise(SIGURG) with remove_handler(SIGURG)
    // is safe and never terminates the process.
    std::atomic<bool> stop{false};
    std::atomic<int> handled{0};
    auto shared_probe = std::make_shared<int>(99);

    std::vector<std::thread> workers;
    for (int t = 0; t < 2; ++t) {
        workers.emplace_back([&, t]() {
            for (int i = 0; i < 400; ++i) {
                auto token = shared_probe;
                if ((i + t) % 5 == 0) {
                    require_true(sh.remove_handler(SIGURG));
                } else if ((i + t) % 7 == 0) {
                    require_true(sh.ignore_signal(SIGURG));
                } else {
                    require_true(sh.set_handler(SIGURG, [token, &handled](int) {
                        if (*token == 99) {
                            handled.fetch_add(1, std::memory_order_relaxed);
                        }
                    }));
                }
            }
        });
    }

    std::atomic<size_t> inspect_true_count{0};
    std::thread inspector([&]() {
        while (!stop.load(std::memory_order_acquire)) {
            if (sh.has_handler(SIGURG)) {
                inspect_true_count.fetch_add(1, std::memory_order_relaxed);
            }
            std::this_thread::yield();
        }
    });

    std::thread raiser([&]() {
        while (!stop.load(std::memory_order_acquire)) {
            errno = EBUSY;
            require_true(::raise(SIGURG) == 0);
            require_true(errno == EBUSY);
            std::this_thread::yield();
        }
    });

    for (auto& w : workers) {
        w.join();
    }
    stop.store(true, std::memory_order_release);
    inspector.join();
    raiser.join();

    require_true(sh.remove_handler(SIGURG));
    require_true(!sh.has_handler(SIGURG));
    require_true(shared_probe.use_count() == 1);
#endif
}

} // namespace

int main()
{
    test_object_pool_lease_can_outlive_pool();
    test_blocking_object_pool_noexcept_release_exceptions();
    test_base64_encode_append_guards();
    test_base64_short_malformed_reports_decode_error();
    test_base64_crlf_whitespace_decode();
    test_bytes_owned_c_str_is_nul_terminated();
    test_bytes_terminator_allocation_overflow();
    test_signal_handler_concurrency_and_rollback();
    return 0;
}
