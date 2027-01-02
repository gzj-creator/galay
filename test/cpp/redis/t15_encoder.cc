#include <galay/cpp/galay-redis/protoc/redis_protocol.h>

#include <array>
#include <iostream>
#include <span>
#include <string_view>
#include <vector>

using namespace galay::redis::protocol;

namespace
{
    bool check_estimated_size(std::string_view command, std::span<const std::string_view> args)
    {
        RespEncoder encoder;
        std::string encoded;
        encoder.append(encoded, command, args);

        const size_t estimated = encoder.estimate_command_bytes(command, args);
        if (estimated != encoded.size()) {
            std::cerr << "estimate mismatch for command " << command
                      << ": estimated=" << estimated
                      << ", actual=" << encoded.size() << "\n";
            return false;
        }
        return true;
    }
}

int main()
{
    const std::array<std::string_view, 0> no_args{};
    const std::array<std::string_view, 1> get_args{"bench:key"};
    const std::array<std::string_view, 2> set_args{"bench:key", "bench:value"};
    const std::array<std::string_view, 3> hmset_args{"bench:key", "field", "value"};

    if (!check_estimated_size("PING", no_args)) {
        return 1;
    }
    if (!check_estimated_size("GET", get_args)) {
        return 1;
    }
    if (!check_estimated_size("SET", set_args)) {
        return 1;
    }
    if (!check_estimated_size("HMSET", hmset_args)) {
        return 1;
    }

    std::vector<std::string_view> dynamic_args{
        "bench:key",
        "42",
        "PX",
        "1500",
        "NX",
    };
    if (!check_estimated_size("SET", dynamic_args)) {
        return 1;
    }

    RespEncoder encoder;
    const std::string expected_set = "*3\r\n$3\r\nSET\r\n$3\r\nkey\r\n$5\r\nvalue\r\n";

    if (encoder.encode_array({}) != "*0\r\n") {
        std::cerr << "encode_array empty mismatch\n";
        return 1;
    }
    const std::vector<std::string> parts{"SET", "key", "value"};
    if (encoder.encode_array(parts) != expected_set) {
        std::cerr << "encode_array multi-element mismatch\n";
        return 1;
    }
    if (encoder.encode_command({"SET", "key", "value"}) != expected_set ||
        encoder.encode_command(parts) != expected_set ||
        encoder.encode_command(std::string("SET"), {"key", "value"}) != expected_set) {
        std::cerr << "encode_command overloads mismatch\n";
        return 1;
    }

    const std::vector<std::string> str_args{"key", "value"};
    const std::array<std::string_view, 2> sv_args{"key", "value"};
    std::string out_parts;
    encoder.append(out_parts, parts);
    std::string out_vec;
    encoder.append(out_vec, "SET", str_args);
    std::string out_span;
    encoder.append(out_span, "SET", std::span<const std::string_view>(sv_args));
    std::string out_init;
    encoder.append(out_init, "SET", {"key", "value"});
    if (out_parts != expected_set || out_vec != expected_set ||
        out_span != expected_set || out_init != expected_set) {
        std::cerr << "append overloads mismatch\n";
        return 1;
    }
    if (encoder.estimate_command_bytes("SET", str_args) != expected_set.size() ||
        encoder.estimate_command_bytes("SET", std::span<const std::string_view>(sv_args)) != expected_set.size() ||
        encoder.estimate_command_bytes("SET", {"key", "value"}) != expected_set.size()) {
        std::cerr << "estimate_command_bytes overload mismatch\n";
        return 1;
    }

    std::string out_empty_parts;
    encoder.append(out_empty_parts, std::vector<std::string>{});
    if (out_empty_parts != "*0\r\n") {
        std::cerr << "append empty parts mismatch\n";
        return 1;
    }

    std::cout << "T20-RespEncoderEstimate PASS\n";
    return 0;
}
