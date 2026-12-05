#include <galay/cpp/galay-utils/buffer/bytes.hpp>
#include <galay/cpp/galay-utils/encoding/base64.hpp>
#include <galay/cpp/galay-utils/common/pool.hpp>

#include <cassert>
#include <cstdlib>
#include <limits>
#include <new>
#include <string>

namespace {

struct Resettable {
    int value = 7;
    void reset() { value = 0; }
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
    galay::utils::Bytes bytes(raw, sizeof(raw));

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
        bool rejected = false;
        try {
            const galay::utils::Bytes bytes(&byte, length);
            assert(bytes.empty());
        } catch (const std::bad_alloc&) {
            rejected = true;
        }
        assert(rejected);
    }
}

} // namespace

int main()
{
    test_object_pool_lease_can_outlive_pool();
    test_base64_short_malformed_reports_decode_error();
    test_base64_crlf_whitespace_decode();
    test_bytes_owned_c_str_is_nul_terminated();
    test_bytes_terminator_allocation_overflow();
    return 0;
}
