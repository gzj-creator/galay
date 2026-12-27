#include <iostream>
#include <vector>

#include <sstream>

#define private public
#include <galay/cpp/galay-http/kernel/http_reader.h>
#undef private

#include <galay/cpp/galay-kernel/async/async_tcp.h>

int main() {
    using namespace galay::http;
    using namespace galay::async;
    using namespace galay::kernel;
    using ::galay::utils::RingBuffer;

    RingBuffer ring_buffer(4096);
    HttpReaderSetting setting;
    AsyncTcpSocket socket(IPType::IPV4);
    HttpReader reader(ring_buffer, setting, socket);

    HttpRequest request1;
    HttpRequest request2;

    (void) reader.get_request(request1);
    if (!reader.m_request_read_state) {
        std::cerr << "[T69] first getRequest should create cached request state\n";
        return 1;
    }

    auto* first_state = reader.m_request_read_state.get();
    if (first_state->m_request != &request1) {
        std::cerr << "[T69] cached state should bind first request object\n";
        return 1;
    }

    first_state->m_total_received = 123;
    first_state->m_parse_iovecs.push_back({nullptr, 7});
    first_state->m_http_error = HttpError(kRecvError, "stale");

    (void) reader.get_request(request2);
    if (!reader.m_request_read_state) {
        std::cerr << "[T69] second getRequest should keep cached request state\n";
        return 1;
    }
    if (reader.m_request_read_state.get() != first_state) {
        std::cerr << "[T69] getRequest should reuse the same request state instance\n";
        return 1;
    }
    if (reader.m_request_read_state->m_request != &request2) {
        std::cerr << "[T69] reused state should rebind the request pointer\n";
        return 1;
    }
    if (reader.m_request_read_state->m_total_received != 0) {
        std::cerr << "[T69] reused state should clear accumulated receive bytes\n";
        return 1;
    }
    if (!reader.m_request_read_state->m_parse_iovecs.empty()) {
        std::cerr << "[T69] reused state should clear temporary parse iovecs\n";
        return 1;
    }
    if (reader.m_request_read_state->m_http_error.has_value()) {
        std::cerr << "[T69] reused state should clear previous parse errors\n";
        return 1;
    }

    // R1-22: Moving or copying HttpReaderImpl must rebind m_request_read_state->m_setting
    // instead of leaving a dangling pointer into the moved-from reader.
    {
        RingBuffer move_ring(512);
        AsyncTcpSocket move_socket(IPType::IPV4);
        std::optional<HttpReader> moved_reader;
        std::shared_ptr<galay::http::detail::HttpRequestReadState> pre_move_state;
        HttpRequest req_moved;
        {
            HttpReaderSetting tight_setting;
            tight_setting.set_max_header_size(40);
            HttpReader temp_reader(move_ring, tight_setting, move_socket);
            (void)temp_reader.get_request(req_moved);
            pre_move_state = temp_reader.m_request_read_state;
            moved_reader.emplace(std::move(temp_reader));
        }
        if (!moved_reader->m_request_read_state ||
            moved_reader->m_request_read_state != pre_move_state ||
            moved_reader->m_request_read_state->m_setting != &moved_reader->m_setting) {
            std::cerr << "[T69] R1-22 move constructor must rebind m_request_read_state->m_setting\n";
            return 1;
        }
        const std::string oversized =
            "GET / HTTP/1.1\r\nHost: localhost\r\nX-Long: 12345678901234567890\r\n\r\n";
        if (move_ring.try_write_batch(oversized.data(), oversized.size()) != oversized.size()) {
            std::cerr << "[T69] failed to write oversized request to move_ring\n";
            return 1;
        }
        moved_reader->m_request_read_state->on_bytes_received(oversized.size());
        if (!moved_reader->m_request_read_state->parse_from_ring_buffer()) {
            std::cerr << "[T69] R1-22 moved reader parse should finish with header limit error\n";
            return 1;
        }
        auto move_res = moved_reader->m_request_read_state->take_result();
        if (move_res.has_value() || move_res.error().code() != kHeaderTooLarge) {
            std::cerr << "[T69] R1-22 moved reader did not enforce rebound m_setting\n";
            return 1;
        }

        // Copy must not share m_request_read_state or corrupt original's m_setting pointer.
        HttpReader copied_reader(*moved_reader);
        if (copied_reader.m_request_read_state != nullptr ||
            moved_reader->m_request_read_state->m_setting != &moved_reader->m_setting) {
            std::cerr << "[T69] R1-22 copy constructor must isolate cached request read state\n";
            return 1;
        }
        HttpRequest req_copied;
        (void)copied_reader.get_request(req_copied);
        if (!copied_reader.m_request_read_state ||
            copied_reader.m_request_read_state == moved_reader->m_request_read_state ||
            copied_reader.m_request_read_state->m_setting != &copied_reader.m_setting) {
            std::cerr << "[T69] R1-22 copied reader must bind its own m_setting\n";
            return 1;
        }

        // Move assignment must also rebind m_setting.
        HttpReader assigned_reader(ring_buffer, setting, socket);
        assigned_reader = std::move(*moved_reader);
        if (!assigned_reader.m_request_read_state ||
            assigned_reader.m_request_read_state->m_setting != &assigned_reader.m_setting) {
            std::cerr << "[T69] R1-22 move assignment must rebind m_request_read_state->m_setting\n";
            return 1;
        }
    }

    std::cout << "T69-HttpReaderRequestStateReuse PASS\n";
    return 0;
}
