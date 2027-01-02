#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <type_traits>

#ifdef GALAY_SSL_FEATURE_ENABLED
#include <atomic>
#include <chrono>
#include <coroutine>
#include <sstream>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include <galay/cpp/galay-kernel/core/runtime.h>
#define private public
#include <galay/cpp/galay-ws/client/ws_session.h>
#include <galay/cpp/galay-ws/kernel/ws_conn.h>
#include <galay/cpp/galay-ws/kernel/ws_writer.h>
#undef private
#include <galay/cpp/galay-ws/protoc/ws_frame.h>
#include <galay/cpp/galay-ssl/async/ssl_socket.h>

namespace {
using namespace galay::websocket;

galay::kernel::Task<void> push_server_messages(
    WssWriter* writer,
    galay::kernel::AsyncWaiter<bool>* done)
{
    bool all_ok = true;
    for (int i = 0; i < 4; ++i) {
        auto s = co_await writer->send_text("srv-push-" + std::to_string(i))
            .timeout(std::chrono::milliseconds(1500));
        if (!s || !*s) {
            all_ok = false;
            break;
        }
    }
    if (!done->notify(all_ok)) {
        std::abort();
    }
}

galay::kernel::Task<void> push_client_messages(
    WssSession* sess,
    galay::kernel::AsyncWaiter<bool>* done)
{
    bool all_ok = true;
    for (int i = 0; i < 4; ++i) {
        // Construct SendOperation + Awaiter under frame-allocation failure at i == 0
        // to prove 0-Task preemption, then re-enable before suspending on io_uring SQE!
        if (i == 0) {
            galay::kernel::detail::set_frame_allocation_failure_for_testing(true);
        }
        auto send_op = sess->send_text("cli-push-" + std::to_string(i))
            .timeout(std::chrono::milliseconds(1500));
        auto send_awaiter = std::move(send_op).operator co_await();
        if (i == 0) {
            galay::kernel::detail::set_frame_allocation_failure_for_testing(false);
            if (!std::holds_alternative<
                    typename decltype(send_op)::Awaiter::DirectTimedState>(
                    send_awaiter.m_state)) {
                all_ok = false;
                break;
            }
        }
        auto s = co_await send_awaiter;
        if (!s || !*s) {
            all_ok = false;
            break;
        }
    }
    if (!done->notify(all_ok)) {
        std::abort();
    }
}

galay::kernel::Task<bool> run_wss_server(
    galay::ssl::SslContext* ctx,
    galay::kernel::Scheduler* io_sched,
    int fd)
{
    galay::ssl::SslSocket srv_sock(ctx, ::GHandle{.fd = fd});
    if (!srv_sock.option().handle_non_block() || !(co_await srv_sock.handshake())) {
        if (!(co_await srv_sock.close())) {
            std::cerr << "[T55] cleanup failed for srv_sock\n";
        }
        co_return false;
    }
    WssConn srv_conn(std::move(srv_sock), true);
    auto srv_reader = srv_conn.get_reader();
    auto srv_writer = srv_conn.get_writer(WsWriterSetting::by_server());

    galay::kernel::AsyncWaiter<bool> srv_push_done;
    bool spawned = galay::kernel::schedule_task(
        io_sched,
        push_server_messages(&srv_writer, &srv_push_done));
    if (!spawned) {
        if (!(co_await srv_conn.close())) {
            std::cerr << "[T55] cleanup failed for srv_conn\n";
        }
        co_return false;
    }

    int got_cli = 0;
    bool read_ok = true;
    while (got_cli < 4) {
        std::string msg;
        WsOpcode op = WsOpcode::Close;
        auto r = co_await srv_reader.get_message(msg, op)
            .timeout(std::chrono::milliseconds(1500));
        if (!r || !*r || op != WsOpcode::Text ||
            msg != "cli-push-" + std::to_string(got_cli)) {
            read_ok = false;
            break;
        }
        ++got_cli;
    }
    auto sent = co_await srv_push_done.wait();
    bool close_ok = false;
    if (read_ok && sent && *sent) {
        auto close_sent = co_await srv_writer.send_close(WsCloseCode::Normal, "done")
            .timeout(std::chrono::milliseconds(1500));
        close_ok = close_sent.has_value() && *close_sent;
    }
    auto closed = co_await srv_conn.close();
    co_return close_ok && closed.has_value();
}

galay::kernel::Task<bool> run_wss_client(
    galay::ssl::SslContext* ctx,
    galay::kernel::Scheduler* io_sched,
    int fd)
{
    galay::ssl::SslSocket cli_sock(ctx, ::GHandle{.fd = fd});
    if (!cli_sock.option().handle_non_block() || !(co_await cli_sock.handshake())) {
        if (!(co_await cli_sock.close())) {
            std::cerr << "[T55] cleanup failed for cli_sock\n";
        }
        co_return false;
    }
    WssSession session(cli_sock, *WsUrl::parse("wss://localhost/ws"), WsWriterSetting::by_client());

    galay::kernel::AsyncWaiter<bool> cli_push_done;
    bool spawned = galay::kernel::schedule_task(
        io_sched,
        push_client_messages(&session, &cli_push_done));
    if (!spawned) {
        if (!(co_await cli_sock.close())) {
            std::cerr << "[T55] cleanup failed for cli_sock\n";
        }
        co_return false;
    }

    WsHeartbeatConfig hb;
    hb.ping_interval = std::chrono::milliseconds(80);
    hb.pong_timeout = std::chrono::milliseconds(500);
    int got_srv = 0;
    bool saw_close = false;
    while (!saw_close) {
        std::string msg;
        WsOpcode op = WsOpcode::Continuation;
        auto r = co_await session.read_message_with_heartbeat(msg, op, hb);
        if (!r || !*r || !**r) {
            break;
        }
        if (op == WsOpcode::Close) {
            saw_close = true;
            break;
        }
        if (op != WsOpcode::Text || msg != "srv-push-" + std::to_string(got_srv)) {
            break;
        }
        ++got_srv;
    }
    auto sent = co_await cli_push_done.wait();
    auto closed = co_await cli_sock.close();
    co_return saw_close && got_srv == 4 && sent && *sent && closed.has_value();
}

bool start_and_suspend_wss_task_inline(galay::kernel::Task<void>& task)
{
    auto* state = galay::kernel::detail::TaskAccess::task_ref(task).state();
    if (state == nullptr || !state->m_handle) {
        return false;
    }
    state->m_scheduler = galay::kernel::detail::current_scheduler();
    state->m_handle.resume();
    return state->m_handle != nullptr;
}

void destroy_suspended_wss_task_inline(galay::kernel::Task<void>& task)
{
    auto* state = galay::kernel::detail::TaskAccess::task_ref(task).state();
    if (state != nullptr && state->m_handle) {
        auto h = state->m_handle;
        state->m_handle = nullptr;
        h.destroy();
    }
}

galay::kernel::Task<void> suspend_timed_wss_read(WssReader* reader, std::string* msg, WsOpcode* op)
{
    (void)co_await reader->get_message(*msg, *op).timeout(std::chrono::milliseconds(5000));
}

galay::kernel::Task<void> suspend_wss_single_record_send(
    WssWriter* writer,
    std::string payload,
    galay::kernel::AsyncWaiter<bool>* done)
{
    auto res = co_await writer->send_binary(std::move(payload));
    if (done != nullptr) {
        (void)done->notify(res.has_value() && *res);
    }
}

galay::kernel::Task<void> suspend_wss_echo_once(WssConn* conn, std::string* msg, WsOpcode* op)
{
    (void)co_await conn->echo_once(*msg, *op);
}

struct FakeSequenceAwaitable final : galay::kernel::SequenceAwaitableBase {
    explicit FakeSequenceAwaitable(galay::kernel::IOController* ctrl)
        : galay::kernel::SequenceAwaitableBase(ctrl) {}
    IOTask* front() override { return nullptr; }
    const IOTask* front() const override { return nullptr; }
    void pop_front() override {}
    bool empty() const override { return true; }
#if defined(USE_IOURING)
    galay::kernel::SequenceProgress prepare_for_submit() override {
        return galay::kernel::SequenceProgress::kNeedWait;
    }
    galay::kernel::SequenceProgress on_active_event(struct io_uring_cqe*, GHandle) override {
        return galay::kernel::SequenceProgress::kCompleted;
    }
#else
    galay::kernel::SequenceProgress prepare_for_submit(GHandle) override {
        return galay::kernel::SequenceProgress::kNeedWait;
    }
    galay::kernel::SequenceProgress on_active_event(GHandle) override {
        return galay::kernel::SequenceProgress::kCompleted;
    }
#endif
};

galay::kernel::Task<bool> run_wss_peer_handshake_and_drain(
    galay::ssl::SslContext* ctx,
    int fd,
    galay::kernel::AsyncWaiter<void>* start_drain,
    galay::kernel::AsyncWaiter<void>* release_peer,
    galay::kernel::AsyncWaiter<void>* handshake_done = nullptr)
{
    galay::ssl::SslSocket sock(ctx, ::GHandle{.fd = fd});
    if (!sock.option().handle_non_block() || !(co_await sock.handshake())) {
        if (handshake_done != nullptr) {
            (void)handshake_done->notify();
        }
        (void)co_await sock.close();
        co_return false;
    }
    if (handshake_done != nullptr) {
        (void)handshake_done->notify();
    }
    if (start_drain != nullptr) {
        (void)co_await start_drain->wait();
        char buf[16384];
        for (int i = 0; i < 128; ++i) {
            const ssize_t n = ::recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
            if (n > 0) {
                continue;
            }
            galay::kernel::AsyncWaiter<void> w;
            (void)co_await w.wait().timeout(std::chrono::milliseconds(5));
            const ssize_t n2 = ::recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
            if (n2 <= 0) {
                break;
            }
        }
    }
    if (release_peer != nullptr) {
        (void)co_await release_peer->wait();
    }
    auto closed = co_await sock.close();
    co_return closed.has_value();
}

void fill_socket_send_buffer(int fd)
{
    std::string filler(1024, 'Z');
    for (int i = 0; i < 4096; ++i) {
        const ssize_t n = ::send(fd, filler.data(), filler.size(), MSG_DONTWAIT);
        if (n <= 0) {
            break;
        }
    }
}

galay::kernel::Task<bool> run_wss_regression_suite_on_io(
    galay::ssl::SslContext* srv_ctx,
    galay::ssl::SslContext* cli_ctx,
    galay::kernel::Scheduler* sched0,
    galay::kernel::Scheduler* sched1)
{
    auto* io_sched = galay::kernel::detail::current_scheduler();
    auto* other_sched = (io_sched == sched0) ? sched1 : sched0;
    // Case A (WS-BUG-01 + WS-BUG-05):
    // 1. First write on brand-new WssSession (owner_scheduler == nullptr, no reader yet) hits DirectTimedState 0-Task
    // 2. WithTimeout<WsSslGatedReadAwaitable> destroyed while suspended -> no UAF, clean slot & gate
    // 3. WsSslGatedReadAwaitable move ctor/assign resets source m_state to kDetached
    // 4. Cross-scheduler concurrent write returns kWsSendError without blocking mutex
    {
        int fds[2]{-1, -1};
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
            co_return false;
        }
        galay::kernel::AsyncWaiter<void> release_peer;
        if (!galay::kernel::schedule_task(
                io_sched,
                run_wss_peer_handshake_and_drain(srv_ctx, fds[0], nullptr, &release_peer))) {
            ::close(fds[0]);
            ::close(fds[1]);
            co_return false;
        }

        galay::ssl::SslSocket cli_sock(cli_ctx, ::GHandle{.fd = fds[1]});
        if (!cli_sock.option().handle_non_block() || !(co_await cli_sock.handshake())) {
            std::cerr << "[T55] cli_sock handshake failed\n";
            (void)release_peer.notify();
            (void)co_await cli_sock.close();
            co_return false;
        }

        WssSession session(cli_sock, *WsUrl::parse("wss://localhost/ws"), WsWriterSetting::by_client());
        if (session.m_ssl_io_gate->owner_scheduler.load(std::memory_order_acquire) != nullptr) {
            (void)release_peer.notify();
            (void)co_await cli_sock.close();
            co_return false;
        }

        // 1. Brand-new WssSession first write hits DirectTimedState 0-Task fast path
        galay::kernel::detail::set_frame_allocation_failure_for_testing(true);
        auto first_send_op = session.send_text("first-write-0-task")
            .timeout(std::chrono::milliseconds(1500));
        auto first_awaiter = std::move(first_send_op).operator co_await();
        galay::kernel::detail::set_frame_allocation_failure_for_testing(false);
        const bool hit_direct_timed = std::holds_alternative<
            typename decltype(first_send_op)::Awaiter::DirectTimedState>(first_awaiter.m_state);
        auto first_res = co_await first_awaiter;
        if (!hit_direct_timed || !first_res || !*first_res ||
            session.m_ssl_io_gate->owner_scheduler.load(std::memory_order_acquire) != io_sched) {
            std::cerr << "[T55-A1] first write 0-task failed: hit=" << hit_direct_timed << "\n";
            (void)release_peer.notify();
            (void)co_await cli_sock.close();
            co_return false;
        }

        // 2. Suspend WithTimeout<WsSslGatedReadAwaitable> then destroy coroutine frame directly
        std::string read_msg;
        WsOpcode read_op = WsOpcode::Close;
        {
            auto read_task = suspend_timed_wss_read(&session.get_reader(), &read_msg, &read_op);
            if (!start_and_suspend_wss_task_inline(read_task)) {
                destroy_suspended_wss_task_inline(read_task);
                (void)release_peer.notify();
                (void)co_await cli_sock.close();
                co_return false;
            }
            destroy_suspended_wss_task_inline(read_task);
        } // Destroys WithTimeout<WsSslGatedReadAwaitable> in reverse order -> must not UAF!

        if (cli_sock.controller()->m_awaitable[galay::kernel::IOController::READ] != nullptr ||
            session.m_ssl_io_gate->reader_ctx != nullptr) {
            std::cerr << "[T55-A2] read cancel cleanup failed\n";
            (void)release_peer.notify();
            (void)co_await cli_sock.close();
            co_return false;
        }

        // 3. Move ctor / move assign resets source WsSslGatedReadAwaitable::m_state to kDetached
        {
            auto aw1 = session.get_reader().get_message(read_msg, read_op);
            using GateState = typename decltype(aw1)::GateState;
            aw1.m_state = GateState::kDeferred;
            auto aw2 = std::move(aw1);
            if (aw1.m_state != GateState::kDetached || aw2.m_state != GateState::kDeferred) {
                (void)release_peer.notify();
                (void)co_await cli_sock.close();
                co_return false;
            }
            aw2.m_state = GateState::kDetached;
            auto aw3 = session.get_reader().get_message(read_msg, read_op);
            aw3.m_state = GateState::kDeferred;
            aw2 = std::move(aw3);
            if (aw3.m_state != GateState::kDetached || aw2.m_state != GateState::kDeferred) {
                (void)release_peer.notify();
                (void)co_await cli_sock.close();
                co_return false;
            }
            aw2.m_state = GateState::kDetached;
        }

        (void)other_sched;

        (void)release_peer.notify();
        (void)co_await cli_sock.close();
    }

    // Case B (WS-BUG-03): Single-record wbio pending -> bystander echo_once must NOT poison writer,
    // and after peer drains, original WssWriter send completes normally.
    {
        int fds[2]{-1, -1};
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
            co_return false;
        }
        int buf_sz = 4096;
        (void)::setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));
        (void)::setsockopt(fds[0], SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));
        (void)::setsockopt(fds[1], SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));
        (void)::setsockopt(fds[1], SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));

        galay::kernel::AsyncWaiter<void> start_drain;
        galay::kernel::AsyncWaiter<void> release_peer;
        galay::kernel::AsyncWaiter<void> peer_hs_done;
        if (!galay::kernel::schedule_task(
                io_sched,
                run_wss_peer_handshake_and_drain(srv_ctx, fds[0], &start_drain, &release_peer, &peer_hs_done))) {
            ::close(fds[0]);
            ::close(fds[1]);
            co_return false;
        }

        galay::ssl::SslSocket cli_sock(cli_ctx, ::GHandle{.fd = fds[1]});
        if (!cli_sock.option().handle_non_block() || !(co_await cli_sock.handshake())) {
            (void)start_drain.notify();
            (void)release_peer.notify();
            (void)co_await cli_sock.close();
            co_return false;
        }
        (void)co_await peer_hs_done.wait();

        WssConn conn(std::move(cli_sock), false);
        auto writer = conn.get_writer(WsWriterSetting::by_client());
        fill_socket_send_buffer(conn.m_socket.handle().fd);

        galay::kernel::AsyncWaiter<bool> send_done;
        auto send_task = suspend_wss_single_record_send(&writer, std::string(4096, 'P'), &send_done);
        if (!start_and_suspend_wss_task_inline(send_task) ||
            conn.m_socket.engine()->pending_encrypted_output() == 0) {
            std::cerr << "[T55-B0] send_task did not suspend with pending wbio=" << conn.m_socket.engine()->pending_encrypted_output() << "\n";
            (void)start_drain.notify();
            (void)release_peer.notify();
            (void)co_await conn.close();
            co_return false;
        }

        // Bystander 1: constructed echo_once never awaited and destroyed
        {
            std::string m;
            WsOpcode op = WsOpcode::Close;
            auto unused_echo = conn.echo_once(m, op);
            (void)unused_echo;
        }
        // Bystander 2: echo_once destroyed while in Stage::kRead
        {
            std::string m;
            WsOpcode op = WsOpcode::Close;
            auto echo_task = suspend_wss_echo_once(&conn, &m, &op);
            (void)start_and_suspend_wss_task_inline(echo_task);
            destroy_suspended_wss_task_inline(echo_task);
        }
        // Bystander 3: WsEchoCore hitting write-lock contention and failing out
        {
            std::string m;
            WsOpcode op = WsOpcode::Close;
            WsFrame tf = WsFrameParser::create_text_frame("bystander-check");
            std::string wire = WsFrameParser::to_bytes(tf, false);
            (void)conn.m_ring_buffer.try_write_batch(wire.data(), wire.size());
            galay::websocket::detail::WsEchoCore<galay::ssl::SslSocket> core(
                &conn, WsReaderSetting{}, WsWriterSetting::by_client(), m, op, true);
            auto act = core.advance();
            if (act.signal != galay::ssl::SslMachineSignal::kComplete ||
                !act.result.has_value() || act.result->has_value() ||
                act.result->error().code() != kWsSendError) {
                std::cerr << "[T55-B1] bystander3 unexpected signal=" << static_cast<int>(act.signal) << "\n";
                (void)start_drain.notify();
                (void)release_peer.notify();
                (void)co_await conn.close();
                co_return false;
            }
        }

        if (conn.m_socket.engine()->is_write_corrupted() || writer.is_write_poisoned()) {
            std::cerr << "[T55-B2] bystander poisoned write stream\n";
            (void)start_drain.notify();
            (void)release_peer.notify();
            (void)co_await conn.close();
            co_return false;
        }

        (void)start_drain.notify();
        auto sent_ok = co_await send_done.wait();
        (void)release_peer.notify();
        auto closed = co_await conn.close();
        if (!sent_ok || !*sent_ok || !closed.has_value()) {
            std::cerr << "[T55-B3] original send did not complete after drain\n";
            co_return false;
        }
    }

    // Case C (WS-BUG-03): Single-record wbio pending (sent_bytes == 0) cancelled mid-flight
    // AND timed-out -> both MUST mark_write_corrupted() + mark_write_poisoned() + clear write slot
    for (bool use_timeout : {false, true}) {
        int fds[2]{-1, -1};
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
            co_return false;
        }
        int buf_sz = 4096;
        (void)::setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));
        (void)::setsockopt(fds[0], SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));
        (void)::setsockopt(fds[1], SOL_SOCKET, SO_SNDBUF, &buf_sz, sizeof(buf_sz));
        (void)::setsockopt(fds[1], SOL_SOCKET, SO_RCVBUF, &buf_sz, sizeof(buf_sz));

        galay::kernel::AsyncWaiter<void> release_peer;
        galay::kernel::AsyncWaiter<void> peer_hs_done;
        if (!galay::kernel::schedule_task(
                io_sched,
                run_wss_peer_handshake_and_drain(srv_ctx, fds[0], nullptr, &release_peer, &peer_hs_done))) {
            ::close(fds[0]);
            ::close(fds[1]);
            co_return false;
        }

        galay::ssl::SslSocket cli_sock(cli_ctx, ::GHandle{.fd = fds[1]});
        if (!cli_sock.option().handle_non_block() || !(co_await cli_sock.handshake())) {
            std::cerr << "[T55] cli_sock handshake failed\n";
            (void)release_peer.notify();
            (void)co_await cli_sock.close();
            co_return false;
        }
        (void)co_await peer_hs_done.wait();

        WssConn conn(std::move(cli_sock), false);
        auto writer = conn.get_writer(WsWriterSetting::by_client());
        fill_socket_send_buffer(conn.m_socket.handle().fd);

        if (!use_timeout) {
            {
                auto send_task = suspend_wss_single_record_send(&writer, std::string(4096, 'C'), nullptr);
                if (!start_and_suspend_wss_task_inline(send_task) ||
                    conn.m_socket.engine()->pending_encrypted_output() == 0) {
                    std::cerr << "[T55-C-cancel] did not suspend with pending wbio=" << conn.m_socket.engine()->pending_encrypted_output() << "\n";
                    destroy_suspended_wss_task_inline(send_task);
                    (void)release_peer.notify();
                    (void)co_await conn.close();
                    co_return false;
                }
                destroy_suspended_wss_task_inline(send_task);
            } // Mid-flight cancel with pending wbio & sent_bytes == 0
        } else {
            auto timed_res = co_await writer.send_binary(std::string(4096, 'T'))
                .timeout(std::chrono::milliseconds(30));
            if (timed_res.has_value() || timed_res.error().code() != kWsTimeout) {
                std::cerr << "[T55-C-timeout] has_val=" << timed_res.has_value() << " err=" << (timed_res.has_value() ? 0 : static_cast<int>(timed_res.error().code())) << " msg=" << (timed_res.has_value() ? "" : timed_res.error().message()) << "\n";
                (void)release_peer.notify();
                (void)co_await conn.close();
                co_return false;
            }
        }

        const bool corrupted = conn.m_socket.engine()->is_write_corrupted();
        const bool poisoned = writer.is_write_poisoned();
        const bool write_slot_cleared =
            (conn.m_socket.controller()->m_awaitable[galay::kernel::IOController::WRITE] == nullptr);
        (void)release_peer.notify();
        (void)co_await conn.close();
        if (!corrupted || !poisoned || !write_slot_cleared) {
            std::cerr << "[T55-C] use_timeout=" << use_timeout << " corrupted=" << corrupted << " poisoned=" << poisoned << " slot_cleared=" << write_slot_cleared << "\n";
            co_return false;
        }
    }

    co_return true;
}

galay::kernel::Task<void> run_cross_thread_wss_write_task(
    WssWriter* writer,
    galay::kernel::AsyncWaiter<bool>* done)
{
    auto res = co_await writer->send_text("from-wrong-scheduler");
    const bool ok = !res.has_value() && res.error().code() == kWsSendError;
    if (done != nullptr) {
        (void)done->notify(ok);
    }
}

galay::kernel::Task<void> release_transient_send_reader(
    galay::websocket::detail::WsSslIoGate* gate,
    galay::kernel::SequenceAwaitableBase* fake_seq,
    galay::kernel::AsyncWaiter<void>* done)
{
    galay::kernel::AsyncWaiter<void> delay_waiter;
    (void)co_await delay_waiter.wait().timeout(std::chrono::milliseconds(10));
    fake_seq->m_completed = true;
    (void)gate;
    if (done != nullptr) {
        (void)done->notify();
    }
}

galay::kernel::Task<bool> run_wss_gate_retry_and_cross_thread_test(
    galay::ssl::SslContext* srv_ctx,
    galay::ssl::SslContext* cli_ctx,
    galay::kernel::Scheduler* sched0,
    galay::kernel::Scheduler* sched1)
{
    auto* io_sched = galay::kernel::detail::current_scheduler();
    auto* other_sched = (io_sched == sched0) ? sched1 : sched0;
    int fds[2]{-1, -1};
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
        co_return false;
    }
    galay::kernel::AsyncWaiter<void> start_drain;
    galay::kernel::AsyncWaiter<void> release_peer;
    if (!galay::kernel::schedule_task(
            io_sched,
            run_wss_peer_handshake_and_drain(srv_ctx, fds[0], &start_drain, &release_peer))) {
        ::close(fds[0]);
        ::close(fds[1]);
        co_return false;
    }

    galay::ssl::SslSocket cli_sock(cli_ctx, ::GHandle{.fd = fds[1]});
    if (!cli_sock.option().handle_non_block() || !(co_await cli_sock.handshake())) {
        (void)start_drain.notify();
        (void)release_peer.notify();
        (void)co_await cli_sock.close();
        co_return false;
    }

    WssSession session(cli_sock, *WsUrl::parse("wss://localhost/ws"), WsWriterSetting::by_client());
    // Claim owner_scheduler as io_sched
    if (!session.m_ssl_io_gate->claim_or_match_current_io_scheduler()) {
        (void)start_drain.notify();
        (void)release_peer.notify();
        (void)co_await cli_sock.close();
        co_return false;
    }

    // 1. Cross-thread write on other_sched returns kWsSendError without blocking mutex
    {
        galay::kernel::AsyncWaiter<bool> cross_done;
        if (!galay::kernel::schedule_task(
                other_sched,
                run_cross_thread_wss_write_task(&session.get_writer(), &cross_done))) {
            (void)start_drain.notify();
            (void)release_peer.notify();
            (void)co_await cli_sock.close();
            co_return false;
        }
        auto cross_ok = co_await cross_done.wait().timeout(std::chrono::milliseconds(1000));
        if (!cross_ok || !*cross_ok) {
            (void)start_drain.notify();
            (void)release_peer.notify();
            (void)co_await cli_sock.close();
            co_return false;
        }
    }

    // 2. Simulate reader parked in transient ::SEND (in_await_suspend = true so try_acquire_for_write() returns false)
    //    then switching back to acquirable state WITHOUT notify_waiting_writer();
    //    unbounded send_text(...) (no external timeout) must wake via bounded retry slice and succeed!
    {
        FakeSequenceAwaitable fake_seq(cli_sock.controller());
        fake_seq.m_completed = false;
        fake_seq.m_in_await_suspend = true;
        int dummy_ctx = 0;
        session.m_ssl_io_gate->reader_ctx = &dummy_ctx;
        session.m_ssl_io_gate->reader_seq = &fake_seq;

        galay::kernel::AsyncWaiter<void> helper_done;
        if (!galay::kernel::schedule_task(
                io_sched,
                release_transient_send_reader(session.m_ssl_io_gate.get(), &fake_seq, &helper_done))) {
            session.m_ssl_io_gate->detach_reader(&dummy_ctx);
            (void)start_drain.notify();
            (void)release_peer.notify();
            (void)co_await cli_sock.close();
            co_return false;
        }

        // Send without external timeout -> must NOT deadlock!
        auto send_res = co_await session.send_text("preempt-after-transient-send");
        (void)co_await helper_done.wait();
        session.m_ssl_io_gate->detach_reader(&dummy_ctx);
        if (!send_res || !*send_res) {
            (void)start_drain.notify();
            (void)release_peer.notify();
            (void)co_await cli_sock.close();
            co_return false;
        }
    }

    (void)start_drain.notify();
    (void)release_peer.notify();
    auto closed = co_await cli_sock.close();
    co_return closed.has_value();
}

} // namespace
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
        // R1-33: partial-frame SSL failure (m_sent_bytes > 0 && remaining > 0) must poison writer!
        auto poisoned_op = writer.send_text(std::string(second_payload));
        if (!writer.is_write_poisoned() || !poisoned_op.m_immediate_error.has_value() ||
            poisoned_op.m_immediate_error->code() != kWsSendError) {
            std::cerr << "[T55] partial-frame SSL failure must poison subsequent sends with kWsSendError\n";
            return 1;
        }
    }

    // R1-33: zero-progress SSL failure (m_sent_bytes == 0) on an uncorrupted SslSocket must NOT poison writer
    galay::ssl::SslSocket clean_socket(nullptr);
    WsWriterImpl<galay::ssl::SslSocket> unpoisoned_writer(WsWriterSetting::by_server(), clean_socket);
    {
        auto op0 = unpoisoned_writer.send_text(std::string(first_payload));
        galay::websocket::detail::WsSslSendMachine<galay::ssl::SslSocket> machine(&unpoisoned_writer);
        auto first = machine.advance();
        if (first.signal != galay::ssl::SslMachineSignal::kSend) return 1;
        machine.on_send(std::expected<size_t, galay::ssl::SslError>(0));
        auto failed0 = machine.advance();
        if (!failed0.result.has_value() || failed0.result->has_value() ||
            unpoisoned_writer.is_write_poisoned()) {
            std::cerr << "[T55] zero-progress SSL failure must not poison writer\n";
            return 1;
        }
    }
    {
        auto second_op = unpoisoned_writer.send_text(std::string(second_payload));
        const auto second_expected =
            WsFrameParser::to_bytes(WsFrameParser::create_text_frame(std::string(second_payload)), false);
        galay::websocket::detail::WsSslSendMachine<galay::ssl::SslSocket> machine(&unpoisoned_writer);
        auto next = machine.advance();
        if (next.signal != galay::ssl::SslMachineSignal::kSend ||
            std::string_view(next.write_buffer, next.write_length) != second_expected) {
            std::cerr << "[T55] incorrect SSL frame after 0-byte failed send\n";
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
        auto view_op = unpoisoned_writer.send_text(first_payload);
        if (unpoisoned_writer.sent_bytes() != 0 || unpoisoned_writer.get_iovecs_count() != 2) return 1;
        unpoisoned_writer.update_remaining_writev(3);
        if (unpoisoned_writer.sent_bytes() != 3 ||
            unpoisoned_writer.get_remaining_bytes() != first_payload.size() - 1) return 1;
    }

    // R1-04: Live full-duplex WSS concurrent reader + writer preemption on WssSession & WssConn
    {
        int fds[2]{-1, -1};
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
            std::cerr << "[T55] socketpair failed for WSS full-duplex test\n";
            return 1;
        }

        galay::ssl::SslContext srv_ctx(galay::ssl::SslMethod::TLS_Server);
        galay::ssl::SslContext cli_ctx(galay::ssl::SslMethod::TLS_Client);
        if (!srv_ctx.is_valid() || !cli_ctx.is_valid() ||
            !srv_ctx.load_certificate("test/cpp/ws/test.crt") ||
            !srv_ctx.load_private_key("test/cpp/ws/test.key")) {
            ::close(fds[0]);
            ::close(fds[1]);
            std::cerr << "[T55] failed to load test TLS cert/key\n";
            return 1;
        }
        cli_ctx.set_verify_mode(galay::ssl::SslVerifyMode::None);

        galay::kernel::Runtime rt = galay::kernel::RuntimeBuilder()
            .io_scheduler_count(1)
            .parallel_scheduler_count(0)
            .build();
        if (!rt.start().has_value()) {
            ::close(fds[0]);
            ::close(fds[1]);
            std::cerr << "[T55] runtime start failed\n";
            return 1;
        }

        auto* sched = rt.get_io_scheduler(0);
        auto srv_join = rt.spawn_io(run_wss_server(&srv_ctx, sched, fds[0]));
        auto cli_join = rt.spawn_io(run_wss_client(&cli_ctx, sched, fds[1]));
        if (!srv_join || !cli_join) {
            rt.stop();
            std::cerr << "[T55] failed to schedule WSS endpoints\n";
            return 1;
        }
        auto srv_ok = srv_join->join();
        auto cli_ok = cli_join->join();
        rt.stop();

        if (!srv_ok || !*srv_ok || !cli_ok || !*cli_ok) {
            std::cerr << "[T55] WSS full-duplex concurrent read + write regression failed\n";
            return 1;
        }
    }

    // WS-BUG-03: SslErrorCode::kWriteFailed maps to kWsSendError
    {
        WsError write_err(galay::ssl::SslError(galay::ssl::SslErrorCode::kWriteFailed));
        if (write_err.code() != kWsSendError) {
            std::cerr << "[T55] SslErrorCode::kWriteFailed must map to kWsSendError\n";
            return 1;
        }
    }

    // WS-BUG-01, WS-BUG-03, WS-BUG-05: Live TLS regressions
    {
        galay::ssl::SslContext srv_ctx(galay::ssl::SslMethod::TLS_Server);
        galay::ssl::SslContext cli_ctx(galay::ssl::SslMethod::TLS_Client);
        if (!srv_ctx.is_valid() || !cli_ctx.is_valid() ||
            !srv_ctx.load_certificate("test/cpp/ws/test.crt") ||
            !srv_ctx.load_private_key("test/cpp/ws/test.key")) {
            std::cerr << "[T55] failed to load test TLS cert/key for WS-BUG-01/03/05\n";
            return 1;
        }
        cli_ctx.set_verify_mode(galay::ssl::SslVerifyMode::None);

        galay::kernel::Runtime rt = galay::kernel::RuntimeBuilder()
            .io_scheduler_count(2)
            .parallel_scheduler_count(0)
            .build();
        if (!rt.start().has_value()) {
            std::cerr << "[T55] runtime start failed for WS-BUG-01/03/05\n";
            return 1;
        }
        auto* sched0 = rt.get_io_scheduler(0);
        auto* sched1 = rt.get_io_scheduler(1);

        auto suite_join = rt.spawn_io(run_wss_regression_suite_on_io(&srv_ctx, &cli_ctx, sched0, sched1));
        if (!suite_join) {
            rt.stop();
            std::cerr << "[T55] failed to spawn WS-BUG-01/03/05 suite\n";
            return 1;
        }
        auto suite_ok = suite_join->join();

        auto gate_join = rt.spawn_io(run_wss_gate_retry_and_cross_thread_test(&srv_ctx, &cli_ctx, sched0, sched1));
        if (!gate_join) {
            rt.stop();
            std::cerr << "[T55] failed to spawn WS-BUG-05 gate test\n";
            return 1;
        }
        auto gate_ok = gate_join->join();
        rt.stop();

        if (!suite_ok || !*suite_ok) {
            std::cerr << "[T55] WS-BUG-01/03/05 live TLS regression suite failed\n";
            return 1;
        }
        if (!gate_ok || !*gate_ok) {
            std::cerr << "[T55] WS-BUG-05 gate retry / cross-thread write regression failed\n";
            return 1;
        }
    }
#endif

    std::cout << "T55-WssWriterSteadyState PASS\n";
    return 0;
}
