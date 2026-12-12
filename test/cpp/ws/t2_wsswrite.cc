#include <iostream>
#include <string>
#include <string_view>
#include <type_traits>

#ifdef GALAY_SSL_FEATURE_ENABLED
#include <sstream>

#define private public
#include <galay/cpp/galay-ws/kernel/ws_writer.h>
#undef private
#include <galay/cpp/galay-ws/protoc/ws_frame.h>
#include <galay/cpp/galay-ssl/async/ssl_socket.h>
#endif

int main() {
#ifdef GALAY_SSL_FEATURE_ENABLED
    using namespace galay::websocket;
    static_assert(std::is_constructible_v<WsError, const galay::ssl::SslError&>);

    galay::ssl::SslSocket socket(nullptr);
    WsWriterImpl<galay::ssl::SslSocket> writer(WsWriterSetting::by_server(), socket);

    constexpr std::string_view first_payload = "first-frame";
    {
        auto first_op = writer.send_text(std::string(first_payload));
        const auto first_expected =
            WsFrameParser::to_bytes(WsFrameParser::create_text_frame(std::string(first_payload)), false);
        galay::websocket::detail::WsSslSendMachine<galay::ssl::SslSocket> machine(&writer);
        auto first = machine.advance();
        if (writer.sent_bytes() != 0 || writer.get_remaining_bytes() != first_expected.size() ||
            std::string_view(writer.buffer_data(), writer.get_remaining_bytes()) != first_expected ||
            first.signal != galay::ssl::SslMachineSignal::kSend ||
            std::string_view(first.write_buffer, first.write_length) != first_expected) {
            std::cerr << "[T55] incorrect SSL text frame\n";
            return 1;
        }

        machine.on_send(std::expected<size_t, galay::ssl::SslError>(first.write_length - 2));
        auto resumed = machine.advance();
        if (writer.sent_bytes() != first_expected.size() - 2 || writer.get_remaining_bytes() != 2 ||
            resumed.signal != galay::ssl::SslMachineSignal::kSend ||
            std::string_view(resumed.write_buffer, resumed.write_length) != first_payload.substr(first_payload.size() - 2)) {
            std::cerr << "[T55] incorrect SSL text frame after partial send\n";
            return 1;
        }

        machine.on_send(std::expected<size_t, galay::ssl::SslError>(0));
        auto failed = machine.advance();
        if (failed.signal != galay::ssl::SslMachineSignal::kComplete ||
            !failed.result.has_value() ||
            failed.result->has_value()) {
            std::cerr << "[T55] zero-byte SSL send after partial progress should complete with send error\n";
            return 1;
        }

        if (failed.result->error().code() != kWsSendError) {
            std::cerr << "[T55] zero-byte SSL send should surface WsSendError\n";
            return 1;
        }

        if (writer.get_remaining_bytes() != 0 || writer.sent_bytes() != 0) {
            std::cerr << "[T55] failed SSL send should clear buffered steady-state before next frame\n";
            return 1;
        }
    }

    constexpr std::string_view second_payload = "second-frame";
    {
        auto second_op = writer.send_text(std::string(second_payload));
        const auto second_expected =
            WsFrameParser::to_bytes(WsFrameParser::create_text_frame(std::string(second_payload)), false);
        galay::websocket::detail::WsSslSendMachine<galay::ssl::SslSocket> machine(&writer);
        auto next = machine.advance();
        if (next.signal != galay::ssl::SslMachineSignal::kSend ||
            std::string_view(next.write_buffer, next.write_length) != second_expected) {
            std::cerr << "[T55] incorrect SSL frame after failed send\n";
            return 1;
        }
    }

    WsWriterImpl<galay::ssl::SslSocket> client_writer(WsWriterSetting::by_client(), socket);
    constexpr std::string_view masked_payload = "masked-client-frame";
    {
        auto masked_op = client_writer.send_text(std::string(masked_payload));
        galay::websocket::detail::WsSslSendMachine<galay::ssl::SslSocket> machine(&client_writer);
        auto masked = machine.advance();
        if (client_writer.sent_bytes() != 0 || masked.signal != galay::ssl::SslMachineSignal::kSend) return 1;
        iovec masked_iov{const_cast<char*>(masked.write_buffer), masked.write_length};
        WsFrame masked_frame;
        auto masked_result = WsFrameParser::from_io_vec(&masked_iov, 1, masked_frame, true);
        if (!masked_result.has_value()) {
            std::cerr << "[T55] masked ssl text send should remain decodable as a client frame\n";
            return 1;
        }
        if (masked_frame.header.opcode != WsOpcode::Text || masked_frame.payload != masked_payload) {
            std::cerr << "[T55] masked ssl text send payload/opcode mismatch\n";
            return 1;
        }
    }

    WsWriterImpl<galay::ssl::SslSocket> moved_writer(WsWriterSetting::by_server(), socket);
    std::string moved_payload(512, 'x');
    moved_payload.reserve(moved_payload.size() + 32);
    const char* moved_data = moved_payload.data();
    {
        auto moved_op = moved_writer.send_text(std::move(moved_payload));
        if (moved_writer.buffer_data() != moved_data || moved_writer.sent_bytes() != 0 ||
            moved_writer.get_remaining_bytes() != 516) {
            std::cerr << "[T55] ssl rvalue text send should reuse caller payload storage when capacity allows\n";
            return 1;
        }
    }
    {
        auto view_op = writer.send_text(first_payload);
        if (writer.sent_bytes() != 0 || writer.get_iovecs_count() != 2) return 1;
        writer.update_remaining_writev(3);
        if (writer.sent_bytes() != 3 || writer.get_remaining_bytes() != first_payload.size() - 1) return 1;
    }
#endif

    std::cout << "T55-WssWriterSteadyState PASS\n";
    return 0;
}
