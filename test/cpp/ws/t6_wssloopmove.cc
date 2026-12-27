#include <iostream>
// ws_conn.h pulls in standard headers; include sstream before redefining private.
#include <sstream>
#include <utility>

#define private public
#include <galay/cpp/galay-ws/kernel/ws_conn.h>
#undef private
#ifdef GALAY_SSL_FEATURE_ENABLED
#include <galay/cpp/galay-ssl/async/ssl_socket.h>
#endif

namespace {

bool check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "[T68] " << message << "\n";
        return false;
    }
    return true;
}

using TcpLoopMachine = galay::websocket::detail::WsEchoLoopMachine<galay::async::AsyncTcpSocket>;

#ifdef GALAY_SSL_FEATURE_ENABLED
using LoopMachine = galay::websocket::detail::WsSslEchoLoopMachine<galay::ssl::SslSocket>;
#endif

} // namespace

int main() {
    {
        galay::async::AsyncTcpSocket tcp_sock;
        galay::websocket::WsConn tcp_conn(std::move(tcp_sock), true);
        TcpLoopMachine source(
            &tcp_conn,
            galay::websocket::WsReaderSetting(),
            galay::websocket::WsWriterSetting::by_server());
        TcpLoopMachine moved(std::move(source));
        if (!check(source.m_conn == nullptr,
                   "moved-from TCP loop machine must null out m_conn")) {
            return 1;
        }
        if (!check(moved.m_read_state.m_message == &moved.m_message &&
                   moved.m_read_state.m_opcode == &moved.m_opcode,
                   "moved TCP loop machine must own and rebind internal message/opcode storage")) {
            return 1;
        }
        (void)moved.advance();
        if (!check(tcp_conn.m_echo_counters.composite_advance_calls == 1,
                   "TCP loop machine advance must increment composite_advance_calls")) {
            return 1;
        }
    }

#ifndef GALAY_SSL_FEATURE_ENABLED
    std::cout << "T68-WssLoopMove PASS (TCP)\n";
    return 0;
#else
    galay::ssl::SslSocket socket(nullptr);
    galay::websocket::WssConn conn(std::move(socket), true);

    LoopMachine source(
        &conn,
        galay::websocket::WsReaderSetting(),
        galay::websocket::WsWriterSetting::by_server());
    LoopMachine machine(std::move(source));

    if (!check(source.m_conn == nullptr,
               "moved-from SSL loop machine must null out m_conn")) {
        return 1;
    }
    if (!check(machine.m_read_state.m_message == &machine.m_message,
               "moved loop machine should rebind reader message storage")) {
        return 1;
    }
    if (!check(machine.m_read_state.m_opcode == &machine.m_opcode,
               "moved loop machine should rebind reader opcode storage")) {
        return 1;
    }
    (void)machine.advance();
    if (!check(conn.m_echo_counters.composite_advance_calls == 1,
               "SSL loop machine advance must increment composite_advance_calls")) {
        return 1;
    }

    // R1-76: Single-shot WsSslEchoMachine direct-send kTimeout maps to kWsTimeout via WsError(SslError)
    static_assert(std::is_same_v<
        galay::websocket::detail::WsSslEchoMachine<galay::ssl::SslSocket>,
        galay::websocket::detail::WsEchoCore<galay::ssl::SslSocket>>);
    {
        galay::ssl::SslSocket ssl_sock(nullptr);
        galay::websocket::WsRingBuffer ring(1024);
        galay::websocket::WsFrame frame(galay::websocket::WsOpcode::Text, "ssl-direct-timeout", true);
        std::string encoded;
        galay::websocket::WsFrameParser::encode_into(encoded, frame, true);
        if (!check(ring.try_write_batch(encoded.data(), encoded.size()) == encoded.size(),
                   "seed SSL direct-send ring failed")) {
            return 1;
        }
        galay::websocket::WssConn ssl_conn(std::move(ssl_sock), std::move(ring), true);
        std::string out_msg;
        galay::websocket::WsOpcode out_op = galay::websocket::WsOpcode::Close;
        galay::websocket::detail::WsSslEchoMachine<galay::ssl::SslSocket> single_machine(
            &ssl_conn,
            galay::websocket::WsReaderSetting(),
            galay::websocket::WsWriterSetting::by_server(),
            out_msg,
            out_op,
            false);
        const auto send_act = single_machine.advance();
        if (!check(send_act.signal == galay::ssl::SslMachineSignal::kSend &&
                   ssl_conn.m_echo_counters.zero_copy_hits == 1,
                   "SSL consume echo should enter zero-copy kSend")) {
            return 1;
        }
        single_machine.on_send(std::unexpected(
            galay::ssl::SslError(galay::ssl::SslErrorCode::kTimeout)));
        const auto done_act = single_machine.advance();
        if (!check(done_act.signal == galay::ssl::SslMachineSignal::kComplete &&
                   done_act.result.has_value() && !done_act.result->has_value() &&
                   done_act.result->error().code() == galay::websocket::kWsTimeout,
                   "SSL direct-send kTimeout must map to kWsTimeout")) {
            return 1;
        }
    }

    std::cout << "T68-WssLoopMove PASS\n";
    return 0;
#endif
}
