#include <galay/cpp/galay-utils/common/string.hpp>
#include <galay/cpp/galay-utils/system/time.hpp>
#include <galay/cpp/galay-utils/algorithm/random.hpp>
#include <galay/cpp/galay-utils/common/type_name.hpp>
#include <galay/cpp/galay-utils/encoding/base64.hpp>

#include "test_common.hpp"

#include <limits>

void test_string() {
    std::cout << "=== Testing String ===" << std::endl;

    // Split
    auto parts = StringUtils::split("a,b,c", ',');
    assert(parts.size() == 3);
    assert(parts[0] == "a" && parts[1] == "b" && parts[2] == "c");

    // Join
    assert(StringUtils::join(parts, "-") == "a-b-c");

    // Trim
    assert(StringUtils::trim("  hello  ") == "hello");
    assert(StringUtils::trim_left("  hello") == "hello");
    assert(StringUtils::trim_right("hello  ") == "hello");

    // Case conversion
    assert(StringUtils::to_lower("HELLO") == "hello");
    assert(StringUtils::to_upper("hello") == "HELLO");

    // StartsWith/EndsWith
    assert(StringUtils::starts_with("hello world", "hello"));
    assert(StringUtils::ends_with("hello world", "world"));
    assert(StringUtils::contains("hello world", "lo wo"));

    // Replace
    assert(StringUtils::replace("aaa", "a", "b") == "bbb");
    assert(StringUtils::replace_first("aaa", "a", "b") == "baa");

    // Count
    assert(StringUtils::count("hello", 'l') == 2);
    assert(StringUtils::count("ababa", "ab") == 2);

    // Hex conversion
    uint8_t data[] = {0xDE, 0xAD, 0xBE, 0xEF};
    assert(StringUtils::to_hex(data, 4, true) == "DEADBEEF");
    auto bytes = StringUtils::from_hex("DEADBEEF");
    assert(bytes.size() == 4 && bytes[0] == 0xDE);

    // Validation
    assert(StringUtils::is_integer("123"));
    assert(StringUtils::is_integer("-456"));
    assert(!StringUtils::is_integer("12.3"));
    assert(StringUtils::is_float("3.14"));
    assert(StringUtils::is_float("1e10"));
    assert(StringUtils::is_blank("   "));
    assert(!StringUtils::is_blank("  a  "));

    // Format
    assert(StringUtils::format("Hello %s, %d", "World", 42) == "Hello World, 42");

    // Parse
    assert(StringUtils::parse<int>("42") == 42);
    assert(StringUtils::parse<double>("3.14") == 3.14);

    // Edge cases for split
    auto emptySplit = StringUtils::split("", ',');
    assert(emptySplit.empty());

    auto singleChar = StringUtils::split("a", ',');
    assert(singleChar.size() == 1 && singleChar[0] == "a");

    auto onlyDelimiter = StringUtils::split(",", ',');
    assert(onlyDelimiter.size() == 2 && onlyDelimiter[0].empty() && onlyDelimiter[1].empty());

    auto endsWithDelimiter = StringUtils::split("a,", ',');
    assert(endsWithDelimiter.size() == 2 && endsWithDelimiter[0] == "a" && endsWithDelimiter[1].empty());

    auto startsWithDelimiter = StringUtils::split(",a", ',');
    assert(startsWithDelimiter.size() == 2 && startsWithDelimiter[0].empty() && startsWithDelimiter[1] == "a");

    auto multipleDelimiters = StringUtils::split("a,,b", ',');
    assert(multipleDelimiters.size() == 3 && multipleDelimiters[0] == "a" && multipleDelimiters[1].empty() && multipleDelimiters[2] == "b");

    auto emptyStringDelimiter = StringUtils::split("abc", "");
    assert(emptyStringDelimiter.size() == 1 && emptyStringDelimiter[0] == "abc");

    auto repeatedStringDelimiter = StringUtils::split("aaaa", "aa");
    assert(repeatedStringDelimiter.size() == 3);
    assert(repeatedStringDelimiter[0].empty() && repeatedStringDelimiter[1].empty() && repeatedStringDelimiter[2].empty());

    auto quoted = StringUtils::split_respect_quotes("a,\"b,c\",d", ',');
    assert(quoted.size() == 3 && quoted[0] == "a" && quoted[1] == "\"b,c\"" && quoted[2] == "d");

    auto mismatchedQuote = StringUtils::split_respect_quotes("a,\"b,c", ',');
    assert(mismatchedQuote.size() == 2 && mismatchedQuote[0] == "a" && mismatchedQuote[1] == "\"b,c");

    // Edge cases for string operations
    assert(StringUtils::trim("").empty());
    assert(StringUtils::to_lower("").empty());
    assert(StringUtils::to_upper("").empty());
    assert(StringUtils::replace("", "a", "b").empty());
    assert(StringUtils::replace_first("", "a", "b").empty());
    assert(StringUtils::count("", 'a') == 0);

    // Edge cases for hex conversion
    assert(StringUtils::to_hex(nullptr, 0).empty());
    assert(StringUtils::to_hex(nullptr, 1).empty());
    assert(StringUtils::to_visible_hex(nullptr, 1).empty());
    assert(StringUtils::from_hex("").empty());
    assert(StringUtils::from_hex("invalid").empty());
    assert(StringUtils::from_hex("0").empty());
    assert(StringUtils::from_hex("DEADZEEF").empty());
    auto mixedCaseHex = StringUtils::from_hex("deAd");
    assert(mixedCaseHex.size() == 2 && mixedCaseHex[0] == 0xDE && mixedCaseHex[1] == 0xAD);

    // Edge cases for validation
    assert(!StringUtils::is_integer(""));
    assert(StringUtils::is_integer("+123"));
    assert(!StringUtils::is_integer("+"));
    assert(!StringUtils::is_integer("1e3"));
    assert(!StringUtils::is_float(""));
    assert(StringUtils::is_float(".5"));
    assert(StringUtils::is_float("1."));
    assert(!StringUtils::is_float("."));
    assert(!StringUtils::is_float("1e"));
    assert(!StringUtils::is_float("1e+"));
    assert(StringUtils::is_blank(""));
    assert(StringUtils::is_blank("   "));
    assert(StringUtils::is_blank("\t\n"));

    // Edge cases for formatting and parsing
    assert(StringUtils::format(nullptr).empty());
    assert(StringUtils::parse<int>("42abc", -1) == -1);
    assert(StringUtils::parse<int>(" 42 ", -1) == 42);
    assert(StringUtils::parse<int>("999999999999999999999", -7) == -7);
    assert(StringUtils::parse<double>("nan", -1.0) != -1.0);
    assert(StringUtils::parse<double>("1.5x", -1.0) == -1.0);
    assert(StringUtils::parse<float>("1.25", -1.0f) == 1.25f);
    assert(StringUtils::parse<float>("1e100", -1.0f) == -1.0f);
    assert(StringUtils::parse<float>("-1e100", -1.0f) == -1.0f);
    assert(StringUtils::parse<double>("2.5", -1.0) == 2.5);
    assert(StringUtils::parse<double>("1e400", -1.0) == -1.0);
    assert(StringUtils::parse<double>("-1e400", -1.0) == -1.0);
    assert(StringUtils::parse<long double>("3.5", -1.0L) == 3.5L);

    std::cout << "String tests passed!" << std::endl;
}

// ==================== Random Tests ====================

void test_random() {
    std::cout << "=== Testing Random ===" << std::endl;

    auto& rng = Randomizer::instance();

    // Integer range
    for (int i = 0; i < 100; ++i) {
        int val = rng.random_int(10, 20);
        assert(val >= 10 && val <= 20);
    }

    // Double range
    for (int i = 0; i < 100; ++i) {
        double val = rng.random_double(0.0, 1.0);
        assert(val >= 0.0 && val < 1.0);
    }

    // Random string
    std::string str = rng.random_string(10);
    assert(str.length() == 10);

    // Random hex
    std::string hex = rng.random_hex(8);
    assert(hex.length() == 8);

    // UUID
    std::string uuid = rng.uuid();
    assert(uuid.length() == 36);
    assert(uuid[8] == '-' && uuid[13] == '-' && uuid[18] == '-' && uuid[23] == '-');
    assert(uuid[14] == '4'); // Version 4
    assert(uuid[19] == '8' || uuid[19] == '9' || uuid[19] == 'a' || uuid[19] == 'b');
    for (size_t i = 0; i < uuid.size(); ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            continue;
        }
        assert(std::isxdigit(static_cast<unsigned char>(uuid[i])));
    }

    // Random bytes
    uint8_t buffer[16];
    rng.random_bytes(buffer, 16);

    // Edge cases
    // Same min/max should return min
    assert(rng.random_int(5, 5) == 5);
    assert(rng.random_uint32(10, 10) == 10);
    assert(rng.random_uint64(20, 20) == 20);
    assert(rng.random_double(1.5, 1.5) == 1.5);
    assert(rng.random_float(2.5f, 2.5f) == 2.5f);

    // Empty/zero length strings
    assert(rng.random_string(0).empty());
    assert(rng.random_hex(0).empty());
    rng.random_bytes(nullptr, 0); // Should not crash
    rng.random_bytes(nullptr, 1); // Should not crash

    // Empty charset
    assert(rng.random_string(5, "").empty());

    // Invalid ranges and probability bounds
    assert(rng.random_int(8, 3) == 8);
    assert(rng.random_uint32(8, 3) == 8);
    assert(rng.random_uint64(8, 3) == 8);
    assert(rng.random_double(8.0, 3.0) == 8.0);
    assert(rng.random_float(8.0f, 3.0f) == 8.0f);
    assert(!rng.random_bool(-0.5));
    assert(rng.random_bool(1.5));

    // Deterministic global seeding
    rng.seed(12345);
    int firstInt = rng.random_int(1, 1000000);
    std::string firstHex = rng.random_hex(16);
    rng.seed(12345);
    assert(firstInt == rng.random_int(1, 1000000));
    assert(firstHex == rng.random_hex(16));

    // Multi-thread salted streams after explicit seed()
    rng.seed(99999);
    const uint64_t mainSample = rng.random_uint64(0, std::numeric_limits<uint64_t>::max());
    uint64_t threadSample1 = 0;
    uint64_t threadSample2 = 0;
    std::thread worker1([&]() {
        threadSample1 = rng.random_uint64(0, std::numeric_limits<uint64_t>::max());
    });
    worker1.join();
    std::thread worker2([&]() {
        threadSample2 = rng.random_uint64(0, std::numeric_limits<uint64_t>::max());
    });
    worker2.join();
    if (mainSample == threadSample1 || mainSample == threadSample2 || threadSample1 == threadSample2) {
        std::abort();
    }
    rng.reseed();

    // Local generator has no shared state and no internal mutex.
    RandomGenerator localA(20260606);
    RandomGenerator localB(20260606);
    assert(localA.random_uint64(1, std::numeric_limits<uint64_t>::max()) ==
           localB.random_uint64(1, std::numeric_limits<uint64_t>::max()));
    assert(localA.random_string(12, "ab").size() == 12);
    localA.random_bytes(nullptr, 4);

    std::cout << "Random tests passed!" << std::endl;
}

// ==================== System Tests ====================

void test_time_utilities() {
    std::cout << "=== Testing Time Utilities ===" << std::endl;

    const int64_t ms = Time::current_time_ms();
    const int64_t us = Time::current_time_us();
    const int64_t ns = Time::current_time_ns();
    assert(ms > 0);
    assert(us >= ms * 1000);
    assert(ns >= us * 1000);

    std::string gmt = Time::current_gmt_time();
    assert(!gmt.empty());

    std::string local = Time::current_local_time();
    assert(!local.empty());
    assert(Time::format_time(0, "%Y", true) == "1970");
    assert(Time::format_time(0, "%Y-%m-%d %H:%M:%S", true) == "1970-01-01 00:00:00");
    assert(Time::format_time(0, "", true).empty());
    const std::string oversizedFormat(300, 'Y');
    assert(Time::format_time(0, oversizedFormat.c_str(), true).empty());
    assert(Time::format_time(0, nullptr, true).empty());
    assert(Time::current_gmt_time(nullptr).empty());
    assert(Time::current_local_time(nullptr).empty());
    std::cout << "  Current time: " << local << std::endl;

    ManualClock::reset();
    StopWatch<ManualClock> watch;
    ManualClock::advance(ManualClock::duration{25});
    assert(watch.elapsed() == ManualClock::duration{25});
    assert(watch.elapsed_ms() == 25.0);

    watch.reset();
    assert(watch.start_time() == ManualClock::now());
    ManualClock::advance(ManualClock::duration{7});
    assert(watch.elapsed() == ManualClock::duration{7});

    StopWatch<ManualClock> explicitWatch(ManualClock::time_point{ManualClock::duration{2}});
    ManualClock::current = ManualClock::time_point{ManualClock::duration{9}};
    assert(explicitWatch.elapsed() == ManualClock::duration{7});

    ManualClock::reset();
    auto deadline = Deadline<ManualClock>::from_now(ManualClock::duration{10});
    assert(deadline.deadline_time() == ManualClock::now() + ManualClock::duration{10});
    assert(!deadline.expired());
    assert(deadline.remaining() == ManualClock::duration{10});
    ManualClock::advance(ManualClock::duration{11});
    assert(deadline.expired());
    assert(deadline.remaining() == ManualClock::duration{0});

    auto zeroDeadline = Deadline<ManualClock>::from_now(ManualClock::duration{0});
    assert(zeroDeadline.expired());

    auto negativeDeadline = Deadline<ManualClock>::from_now(ManualClock::duration{-1});
    assert(negativeDeadline.expired());

    using namespace std::chrono_literals;

    auto fixed = Backoff::fixed(5ms);
    assert(fixed.strategy() == Backoff::Strategy::Fixed);
    assert(fixed.next() == 5ms);
    assert(fixed.next() == 5ms);
    assert(fixed.attempts() == 2);
    fixed.reset();
    assert(fixed.attempts() == 0);
    assert(fixed.next() == 5ms);

    auto linear = Backoff::linear(1ms, 2ms, 5ms);
    assert(linear.next() == 1ms);
    assert(linear.next() == 3ms);
    assert(linear.next() == 5ms);
    assert(linear.next() == 5ms);

    auto cappedInitial = Backoff::linear(10ms, 1ms, 3ms);
    assert(cappedInitial.next() == 3ms);

    auto negativeLinear = Backoff::linear(-1ms, -2ms, 5ms);
    assert(negativeLinear.next() == 0ms);
    assert(negativeLinear.next() == 0ms);

    auto exponential = Backoff::exponential(1ms, 2.0, 10ms);
    assert(exponential.strategy() == Backoff::Strategy::Exponential);
    assert(exponential.next() == 1ms);
    assert(exponential.next() == 2ms);
    assert(exponential.next() == 4ms);
    assert(exponential.next() == 8ms);
    assert(exponential.next() == 10ms);

    auto flatExponential = Backoff::exponential(2ms, 0.5, 10ms);
    assert(flatExponential.next() == 2ms);
    assert(flatExponential.next() == 2ms);

    auto zeroMax = Backoff::exponential(2ms, 2.0, 0ms);
    assert(zeroMax.next() == 0ms);

    auto zero = Backoff::fixed(-1ms);
    assert(zero.next() == 0ms);

    std::cout << "Time utility tests passed!" << std::endl;
}

// ==================== ByteQueueView Tests ====================

void test_type_name() {
    std::cout << "=== Testing TypeName ===" << std::endl;

    std::string intName = get_type_name<int>();
    assert(intName == "int");
    assert(get_type_name(0) == intName);

    std::string strName = get_type_name<std::string>();
    assert(strName.find("string") != std::string::npos);

    std::vector<int> vec;
    std::string vecName = get_type_name(vec);
    assert(vecName.find("vector") != std::string::npos);
    assert(get_type_name<std::vector<int>>() == vecName);
    assert(demangle_symbol(nullptr).empty());

    std::cout << "  int type name: " << intName << std::endl;
    std::cout << "  string type name: " << strName << std::endl;

    std::cout << "TypeName tests passed!" << std::endl;
}

// ==================== Base64 Tests ====================

void test_base64() {
    std::cout << "=== Testing Base64 ===" << std::endl;

    // 1. Overflow & nullptr guards on base64_encode(bytes, in_len)
    const unsigned char probe = 0x41;
    assert(Base64Util::base64_encode(nullptr, 0).empty());
    assert(Base64Util::base64_encode(nullptr, 8).empty());
    assert(Base64Util::base64_encode(&probe, std::numeric_limits<size_t>::max()).empty());
    assert(Base64Util::base64_encode(&probe, std::numeric_limits<size_t>::max() - 1).empty());
    assert(Base64Util::base64_encode(&probe, (std::numeric_limits<size_t>::max() / 4) * 3 + 1).empty());

    // 2. Reject mixed "=. " / ".=" double padding while keeping "==" and ".." valid
    const auto eq_pad = Base64Util::base64_decode_expected("QQ==");
    assert(eq_pad.has_value() && *eq_pad == "A");
    assert(Base64Util::base64_can_decode("QQ=="));

    const auto dot_pad = Base64Util::base64_decode_expected("QQ..");
    assert(dot_pad.has_value() && *dot_pad == "A");
    assert(Base64Util::base64_can_decode("QQ.."));

    for (std::string_view mixed : {std::string_view("QQ=."), std::string_view("QQ.=")}) {
        const auto res_strict = Base64Util::base64_decode_expected(mixed, false);
        assert(!res_strict.has_value() && res_strict.error() == Base64Error::kInvalidCharacter);
        assert(!Base64Util::base64_can_decode_view(mixed, false));
        assert(Base64Util::base64_decode_view(mixed, false).empty());

        const auto res_ws = Base64Util::base64_decode_expected(mixed, true);
        assert(!res_ws.has_value() && res_ws.error() == Base64Error::kInvalidCharacter);
        assert(!Base64Util::base64_can_decode_view(mixed, true));
        assert(Base64Util::base64_decode_view(mixed, true).empty());
    }

    // 3. Locale-independent ASCII whitespace check (non-ASCII 0xA0 NBSP must not be skipped)
    const std::string ascii_ws_input = "SGVs\r\n\t\f\v bG8=";
    const auto ascii_ws_ok = Base64Util::base64_decode_expected(ascii_ws_input, true);
    assert(ascii_ws_ok.has_value() && *ascii_ws_ok == "Hello");
    assert(Base64Util::base64_can_decode(ascii_ws_input, true));

    std::string non_ascii_ws = "SGVs";
    non_ascii_ws.push_back(static_cast<char>(0xA0));
    non_ascii_ws.append("bG8=");
    const auto nbsp_rejected = Base64Util::base64_decode_expected(non_ascii_ws, true);
    assert(!nbsp_rejected.has_value() && nbsp_rejected.error() == Base64Error::kInvalidCharacter);
    assert(!Base64Util::base64_can_decode(non_ascii_ws, true));

    std::cout << "Base64 tests passed!" << std::endl;
}

int main() {
    std::cout << "\n=== string_time_random_test ===" << std::endl;
    try {
        test_string();
        test_random();
        test_time_utilities();
        test_type_name();
        test_base64();
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "Test failed with exception: " << e.what() << std::endl;
        return 1;
    }
}
