#include <algorithm>
#include <cstring>
#include <iostream>
#include <pthread.h>
#include <string>

#include <sstream>

#define private public
#include <galay/cpp/galay-ws/kernel/ws_conn.h>
#undef private

using galay::async::AsyncTcpSocket;
using galay::kernel::MachineSignal;
using galay::utils::RingBuffer;
using namespace galay::websocket;

namespace {

bool check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "[T62] " << message << "\n";
        return false;
    }
    return true;
}

std::string encode_masked_frame(WsOpcode opcode, std::string payload, bool fin = true) {
    WsFrame frame(opcode, std::move(payload), fin);
    std::string encoded;
    WsFrameParser::encode_into(encoded, frame, true);
    return encoded;
}

bool write_all(const struct iovec* iovecs, size_t count, std::string_view bytes) {
    size_t offset = 0;
    for (size_t index = 0; index < count && offset < bytes.size(); ++index) {
        const size_t take = std::min(iovecs[index].iov_len, bytes.size() - offset);
        if (take == 0) {
            continue;
        }
        std::memcpy(iovecs[index].iov_base, bytes.data() + offset, take);
        offset += take;
    }
    return offset == bytes.size();
}

std::string flatten_iovecs(const struct iovec* iovecs, size_t count) {
    std::string result;
    for (size_t index = 0; index < count; ++index) {
        result.append(static_cast<const char*>(iovecs[index].iov_base), iovecs[index].iov_len);
    }
    return result;
}

WsRingBuffer make_wrapped_frame_buffer(std::string_view encoded, size_t capacity = 64, size_t prefix = 40) {
    WsRingBuffer ring(capacity);
    const size_t real_capacity = ring.capacity();
    const size_t real_prefix = (prefix < real_capacity && real_capacity - prefix < encoded.size())
        ? prefix
        : (real_capacity > encoded.size() / 2 ? real_capacity - encoded.size() / 2 : real_capacity / 2);
    std::string head(real_prefix, 'x');
    if (ring.try_write_batch(head.data(), head.size()) != head.size()) {
        throw std::runtime_error("failed to seed ring prefix");
    }
    ring.consume(real_prefix - 10);
    if (ring.try_write_batch(encoded.data(), encoded.size()) != encoded.size()) {
        throw std::runtime_error("failed to wrap encoded frame into ring");
    }
    ring.consume(10);
    return ring;
}

} // namespace

int main() {
    {
        AsyncTcpSocket socket;
        WsConn conn(std::move(socket), true);
        auto reader = conn.get_reader();
        auto writer = conn.get_writer(WsWriterSetting::by_server());

        std::string message;
        WsOpcode opcode = WsOpcode::Close;
        auto read_op = reader.get_message(message, opcode);
        (void) read_op;
        auto write_op = writer.send_text("split-path");
        (void) write_op;

        if (!check(reader.m_operation_counters.message_awaitables_started == 1,
                   "split path should start one message awaitable")) {
            return 1;
        }
        if (!check(writer.m_operation_counters.send_awaitables_started == 1,
                   "split path should start one send awaitable")) {
            return 1;
        }
        if (!check(reader.m_operation_counters.message_awaitables_started +
                       writer.m_operation_counters.send_awaitables_started == 2,
                   "split path should require two awaitable starts")) {
            return 1;
        }
    }

    {
        AsyncTcpSocket socket;
        WsConn conn(std::move(socket), true);
        std::string message;
        WsOpcode opcode = WsOpcode::Close;
        auto echo_op = conn.echo_once(message, opcode);
        (void) echo_op;

        if (!check(conn.m_echo_counters.composite_awaitables_started == 1,
                   "composite path should start one awaitable")) {
            return 1;
        }
    }

    {
        AsyncTcpSocket socket;
        WsConn conn(std::move(socket), true);
        std::string message;
        WsOpcode opcode = WsOpcode::Close;
        galay::websocket::detail::WsEchoMachine<AsyncTcpSocket> machine(
            &conn,
            WsReaderSetting(),
            WsWriterSetting::by_server(),
            message,
            opcode);

        const auto first = machine.advance();
        if (!check(first.signal == MachineSignal::kWaitReadv,
                   "composite text path should wait for readv first")) {
            return 1;
        }

        const std::string payload = "hello composite echo";
        const auto encoded = encode_masked_frame(WsOpcode::Text, payload);
        if (!check(write_all(first.iovecs, first.iov_count, encoded),
                   "failed to copy masked text frame into borrowed read iovecs")) {
            return 1;
        }

        machine.on_read(std::expected<size_t, galay::kernel::IOError>(encoded.size()));
        const auto second = machine.advance();
        if (!check(second.signal == MachineSignal::kWaitWritev,
                   "composite text path should go directly from read completion to writev")) {
            return 1;
        }

        const auto expected_text = WsFrameParser::to_bytes(WsFrameParser::create_text_frame(payload), false);
        if (!check(flatten_iovecs(second.iovecs, second.iov_count) == expected_text,
                   "composite text write layout mismatch")) {
            return 1;
        }
        if (!check(conn.m_echo_counters.composite_hits == 1,
                   "composite text path should count one hit")) {
            return 1;
        }
        if (!check(conn.m_echo_counters.zero_copy_hits == 0,
                   "preserve composite text path should not count zero-copy hit")) {
            return 1;
        }

        machine.on_write(std::expected<size_t, galay::kernel::IOError>(expected_text.size()));
        const auto third = machine.advance();
        if (!check(third.signal == MachineSignal::kComplete,
                   "composite text path should complete after write")) {
            return 1;
        }
        if (!check(third.result.has_value() && third.result->has_value() && third.result->value(),
                   "composite text path should complete successfully")) {
            return 1;
        }
        if (!check(message == payload,
                   "composite text path should preserve caller-visible message content")) {
            return 1;
        }
    }

    {
        AsyncTcpSocket socket;
        WsConn conn(std::move(socket), true);
        std::string message;
        WsOpcode opcode = WsOpcode::Close;
        auto echo_op = conn.echo_once_consume(message, opcode);
        (void) echo_op;
        if (!check(conn.m_echo_counters.composite_awaitables_started == 1,
                   "consume composite path should also start one awaitable")) {
            return 1;
        }
    }

    {
        AsyncTcpSocket socket;
        WsConn conn(std::move(socket), true);
        std::string message;
        WsOpcode opcode = WsOpcode::Close;
        galay::websocket::detail::WsEchoMachine<AsyncTcpSocket> machine(
            &conn,
            WsReaderSetting(),
            WsWriterSetting::by_server(),
            message,
            opcode,
            false);

        const auto first = machine.advance();
        if (!check(first.signal == MachineSignal::kWaitReadv,
                   "consume composite text path should wait for readv first")) {
            return 1;
        }

        const std::string payload = "consume composite echo";
        const auto encoded = encode_masked_frame(WsOpcode::Text, payload);
        if (!check(write_all(first.iovecs, first.iov_count, encoded),
                   "failed to copy masked text frame into consume machine read iovecs")) {
            return 1;
        }

        machine.on_read(std::expected<size_t, galay::kernel::IOError>(encoded.size()));
        const auto second = machine.advance();
        if (!check(second.signal == MachineSignal::kWaitWritev,
                   "consume composite text path should go directly to writev")) {
            return 1;
        }

        const auto expected_text = WsFrameParser::to_bytes(WsFrameParser::create_text_frame(payload), false);
        if (!check(flatten_iovecs(second.iovecs, second.iov_count) == expected_text,
                   "consume composite text write layout mismatch")) {
            return 1;
        }
        if (!check(conn.m_echo_counters.zero_copy_hits == 1,
                   "consume composite text path should count one zero-copy hit")) {
            return 1;
        }
    }

    {
        AsyncTcpSocket socket;
        const std::string payload = "wrapped-zero-copy-hit";
        auto ring = make_wrapped_frame_buffer(encode_masked_frame(WsOpcode::Text, payload));
        WsConn conn(std::move(socket), std::move(ring), true);
        std::string message;
        WsOpcode opcode = WsOpcode::Close;
        galay::websocket::detail::WsEchoMachine<AsyncTcpSocket> machine(
            &conn,
            WsReaderSetting(),
            WsWriterSetting::by_server(),
            message,
            opcode,
            false);

        const auto first = machine.advance();
        if (!check(first.signal == MachineSignal::kWaitWritev,
                   "wrapped consume path should still enter writev immediately")) {
            return 1;
        }

        const auto expected_text = WsFrameParser::to_bytes(WsFrameParser::create_text_frame(payload), false);
        if (!check(flatten_iovecs(first.iovecs, first.iov_count) == expected_text,
                   "wrapped consume text write layout mismatch")) {
            return 1;
        }
        if (!check(conn.m_echo_counters.zero_copy_hits == 1,
                   "wrapped consume text path should count one zero-copy hit")) {
            return 1;
        }
    }

    {
        AsyncTcpSocket socket;
        WsConn conn(std::move(socket), true);
        std::string message;
        WsOpcode opcode = WsOpcode::Close;
        auto machine = galay::websocket::detail::WsEchoMachine<AsyncTcpSocket>(
            &conn,
            WsReaderSetting(),
            WsWriterSetting::by_server(),
            message,
            opcode);
        auto moved = std::move(machine);

        const auto first = moved.advance();
        if (!check(first.signal == MachineSignal::kWaitReadv,
                   "moved composite machine should still wait for readv first")) {
            return 1;
        }

        const std::string payload = "moved machine";
        const auto encoded = encode_masked_frame(WsOpcode::Text, payload);
        if (!check(write_all(first.iovecs, first.iov_count, encoded),
                   "failed to copy masked frame into moved machine read iovecs")) {
            return 1;
        }

        moved.on_read(std::expected<size_t, galay::kernel::IOError>(encoded.size()));
        const auto second = moved.advance();
        if (!check(second.signal == MachineSignal::kWaitWritev,
                   "moved composite machine should still transition to writev")) {
            return 1;
        }

        const auto expected_text = WsFrameParser::to_bytes(WsFrameParser::create_text_frame(payload), false);
        moved.on_write(std::expected<size_t, galay::kernel::IOError>(expected_text.size()));
        const auto third = moved.advance();
        if (!check(third.signal == MachineSignal::kComplete &&
                       third.result.has_value() && third.result->has_value() && third.result->value(),
                   "moved composite machine should still complete successfully")) {
            return 1;
        }
    }

    {
        AsyncTcpSocket socket;
        WsConn conn(std::move(socket), true);
        std::string message;
        WsOpcode opcode = WsOpcode::Close;
        galay::websocket::detail::WsEchoMachine<AsyncTcpSocket> machine(
            &conn,
            WsReaderSetting(),
            WsWriterSetting::by_server(),
            message,
            opcode);

        const auto first = machine.advance();
        if (!check(first.signal == MachineSignal::kWaitReadv,
                   "composite ping path should wait for readv first")) {
            return 1;
        }

        const auto encoded = encode_masked_frame(WsOpcode::Ping, "ping");
        if (!check(write_all(first.iovecs, first.iov_count, encoded),
                   "failed to copy masked ping frame into borrowed read iovecs")) {
            return 1;
        }

        machine.on_read(std::expected<size_t, galay::kernel::IOError>(encoded.size()));
        const auto second = machine.advance();
        if (!check(second.signal == MachineSignal::kComplete,
                   "control frame should stay on fallback path and complete without writev")) {
            return 1;
        }
        if (!check(opcode == WsOpcode::Ping,
                   "control frame fallback should surface ping opcode")) {
            return 1;
        }
        if (!check(conn.m_echo_counters.composite_hits == 0,
                   "control frame should not count as composite hit")) {
            return 1;
        }
        if (!check(conn.m_echo_counters.composite_fallbacks == 1,
                   "control frame should count as composite fallback")) {
            return 1;
        }
    }

    // R1-33: WsEchoMachine must honor conn.m_write_mutex during Stage::kWrite and poison on partial write
    {
        AsyncTcpSocket socket;
        WsConn conn(std::move(socket), true);
        if (!check(conn.ensure_write_mutex()->try_lock(), "manual lock on conn write_mutex")) {
            return 1;
        }
        std::string message;
        WsOpcode opcode = WsOpcode::Close;
        galay::websocket::detail::WsEchoMachine<AsyncTcpSocket> contended_machine(
            &conn, WsReaderSetting(), WsWriterSetting::by_server(), message, opcode, false);
        const auto first = contended_machine.advance();
        const auto encoded = encode_masked_frame(WsOpcode::Text, "lock-check");
        if (!check(first.signal == MachineSignal::kWaitReadv &&
                   write_all(first.iovecs, first.iov_count, encoded),
                   "seed contended echo read failed")) {
            return 1;
        }
        contended_machine.on_read(std::expected<size_t, galay::kernel::IOError>(encoded.size()));
        const auto blocked = contended_machine.advance();
        conn.m_write_mutex->unlock();
        if (!check(blocked.signal == MachineSignal::kComplete &&
                   blocked.result.has_value() && !blocked.result->has_value() &&
                   blocked.result->error().code() == kWsSendError,
                   "WsEchoMachine must reject concurrent write when m_write_mutex is held")) {
            return 1;
        }

        // Partial write abort poisons conn for subsequent writers
        AsyncTcpSocket socket2;
        WsConn conn2(std::move(socket2), true);
        std::string msg2;
        WsOpcode op2 = WsOpcode::Close;
        galay::websocket::detail::WsEchoMachine<AsyncTcpSocket> partial_machine(
            &conn2, WsReaderSetting(), WsWriterSetting::by_server(), msg2, op2, false);
        const auto r1 = partial_machine.advance();
        const auto enc2 = encode_masked_frame(WsOpcode::Text, "partial-echo-payload");
        if (!check(r1.signal == MachineSignal::kWaitReadv &&
                   write_all(r1.iovecs, r1.iov_count, enc2),
                   "seed partial echo read failed")) {
            return 1;
        }
        partial_machine.on_read(std::expected<size_t, galay::kernel::IOError>(enc2.size()));
        const auto w1 = partial_machine.advance();
        if (!check(w1.signal == MachineSignal::kWaitWritev, "partial echo should enter writev")) {
            return 1;
        }
        partial_machine.on_write(std::expected<size_t, galay::kernel::IOError>(3)); // partial frame written!
        partial_machine.on_write(std::unexpected(galay::kernel::IOError(galay::kernel::kTimeout, 0)));
        const auto wfail = partial_machine.advance();
        auto follow_writer = conn2.get_writer(WsWriterSetting::by_server());
        auto follow_op = follow_writer.send_text("after-partial-echo");
        if (!check(wfail.signal == MachineSignal::kComplete &&
                   follow_writer.is_write_poisoned() &&
                   follow_op.m_immediate_error.has_value() &&
                   follow_op.m_immediate_error->code() == kWsSendError,
                   "partial echo timeout must poison connection write stream")) {
            return 1;
        }
    }

    // R1-76: Unified WsEchoCore TCP 0-byte write close handling on m_writer (preserve) path
    static_assert(std::is_same_v<
        galay::websocket::detail::WsEchoMachine<AsyncTcpSocket>,
        galay::websocket::detail::WsEchoCore<AsyncTcpSocket>>);
    static_assert(std::is_same_v<
        galay::websocket::detail::WsEchoLoopMachine<AsyncTcpSocket>,
        galay::websocket::detail::WsEchoLoopCore<AsyncTcpSocket>>);
    {
        // 1. 0-byte write before any bytes sent fails immediately with kWsSendError without poisoning
        AsyncTcpSocket sock_zero;
        WsConn conn_zero(std::move(sock_zero), true);
        std::string msg_zero;
        WsOpcode op_zero = WsOpcode::Close;
        galay::websocket::detail::WsEchoMachine<AsyncTcpSocket> zero_machine(
            &conn_zero, WsReaderSetting(), WsWriterSetting::by_server(), msg_zero, op_zero, true);
        const auto rz = zero_machine.advance();
        const auto enc_zero = encode_masked_frame(WsOpcode::Text, "zero-write-check");
        if (!check(rz.signal == MachineSignal::kWaitReadv &&
                   write_all(rz.iovecs, rz.iov_count, enc_zero),
                   "seed zero-write echo read failed")) {
            return 1;
        }
        zero_machine.on_read(std::expected<size_t, galay::kernel::IOError>(enc_zero.size()));
        const auto wz = zero_machine.advance();
        if (!check(wz.signal == MachineSignal::kWaitWritev, "preserve echo should enter writev")) {
            return 1;
        }
        zero_machine.on_write(std::expected<size_t, galay::kernel::IOError>(size_t{0}));
        const auto done_zero = zero_machine.advance();
        auto probe_writer = conn_zero.get_writer(WsWriterSetting::by_server());
        if (!check(done_zero.signal == MachineSignal::kComplete &&
                   done_zero.result.has_value() && !done_zero.result->has_value() &&
                   done_zero.result->error().code() == kWsSendError &&
                   !conn_zero.m_write_mutex->is_locked() &&
                   !probe_writer.is_write_poisoned(),
                   "0-byte TCP write on m_writer path must fail with kWsSendError without poisoning unstarted frame")) {
            return 1;
        }

        // 2. 0-byte write after partial frame bytes poisons the connection write stream
        AsyncTcpSocket sock_pzero;
        WsConn conn_pzero(std::move(sock_pzero), true);
        std::string msg_pzero;
        WsOpcode op_pzero = WsOpcode::Close;
        galay::websocket::detail::WsEchoMachine<AsyncTcpSocket> pzero_machine(
            &conn_pzero, WsReaderSetting(), WsWriterSetting::by_server(), msg_pzero, op_pzero, true);
        const auto rp = pzero_machine.advance();
        if (!check(rp.signal == MachineSignal::kWaitReadv &&
                   write_all(rp.iovecs, rp.iov_count, enc_zero),
                   "seed partial zero-write echo read failed")) {
            return 1;
        }
        pzero_machine.on_read(std::expected<size_t, galay::kernel::IOError>(enc_zero.size()));
        if (!check(pzero_machine.advance().signal == MachineSignal::kWaitWritev,
                   "partial zero-write echo should enter writev")) {
            return 1;
        }
        pzero_machine.on_write(std::expected<size_t, galay::kernel::IOError>(size_t{2}));
        pzero_machine.on_write(std::expected<size_t, galay::kernel::IOError>(size_t{0}));
        const auto done_pzero = pzero_machine.advance();
        auto poisoned_writer = conn_pzero.get_writer(WsWriterSetting::by_server());
        if (!check(done_pzero.signal == MachineSignal::kComplete &&
                   done_pzero.result.has_value() && !done_pzero.result->has_value() &&
                   done_pzero.result->error().code() == kWsSendError &&
                   !conn_pzero.m_write_mutex->is_locked() &&
                   poisoned_writer.is_write_poisoned(),
                   "0-byte TCP write after partial frame progress must poison write stream")) {
            return 1;
        }
    }

    // WS-BUG-04: Flat while-loop WsEchoCore must handle 8,000 consecutive Pong control frames
    // inside a single batch on a small (128 KiB) pthread stack without stack overflow.
    {
        struct StackTestResult {
            bool ok = false;
        } stack_result;

        auto thread_entry = [](void* arg) -> void* {
            auto* out = static_cast<StackTestResult*>(arg);
            constexpr size_t kPongCount = 8000;
            const std::string pong_frame = encode_masked_frame(WsOpcode::Pong, "");
            const std::string text_payload = "after-8000-pongs";
            const std::string text_frame = encode_masked_frame(WsOpcode::Text, text_payload);
            const std::string close_frame = encode_masked_frame(WsOpcode::Close, "");

            std::string batch;
            batch.reserve(kPongCount * pong_frame.size() + text_frame.size() + close_frame.size());
            for (size_t i = 0; i < kPongCount; ++i) {
                batch.append(pong_frame);
            }
            batch.append(text_frame);
            batch.append(close_frame);

            WsRingBuffer ring(batch.size() + 1024);
            if (ring.try_write_batch(batch.data(), batch.size()) != batch.size()) {
                return nullptr;
            }

            AsyncTcpSocket sock;
            WsConn conn(std::move(sock), std::move(ring), true);
            galay::websocket::detail::WsEchoLoopMachine<AsyncTcpSocket> loop(
                &conn, WsReaderSetting(), WsWriterSetting::by_server());

            const auto expected_text =
                WsFrameParser::to_bytes(WsFrameParser::create_text_frame(text_payload), false);
            const auto expected_close =
                WsFrameParser::to_bytes(WsFrameParser::create_close_frame(WsCloseCode::Normal), false);

            const auto act_text = loop.advance();
            if (act_text.signal != MachineSignal::kWaitWritev ||
                flatten_iovecs(act_text.iovecs, act_text.iov_count) != expected_text) {
                return nullptr;
            }
            loop.on_write(std::expected<size_t, galay::kernel::IOError>(expected_text.size()));

            const auto act_close = loop.advance();
            if (act_close.signal != MachineSignal::kWaitWritev ||
                flatten_iovecs(act_close.iovecs, act_close.iov_count) != expected_close) {
                return nullptr;
            }
            loop.on_write(std::expected<size_t, galay::kernel::IOError>(expected_close.size()));

            const auto act_done = loop.advance();
            if (act_done.signal != MachineSignal::kComplete ||
                !act_done.result.has_value() ||
                !act_done.result->has_value() ||
                !act_done.result->value()) {
                return nullptr;
            }
            if (conn.m_echo_counters.composite_advance_calls != 3 ||
                conn.m_echo_counters.zero_copy_hits != 1) {
                return nullptr;
            }

            out->ok = true;
            return nullptr;
        };

        pthread_attr_t attr;
        if (!check(::pthread_attr_init(&attr) == 0, "pthread_attr_init failed")) {
            return 1;
        }
        (void)::pthread_attr_setstacksize(&attr, 128 * 1024);
        pthread_t tid{};
        if (!check(::pthread_create(&tid, &attr, thread_entry, &stack_result) == 0,
                   "pthread_create failed for WS-BUG-04 stack test")) {
            ::pthread_attr_destroy(&attr);
            return 1;
        }
        ::pthread_join(tid, nullptr);
        ::pthread_attr_destroy(&attr);
        if (!check(stack_result.ok,
                   "WS-BUG-04: 8,000 consecutive Pong frames failed on 128KiB stack")) {
            return 1;
        }
    }

    std::cout << "T62-WsEchoFewerWakeups PASS\n";
    return 0;
}
