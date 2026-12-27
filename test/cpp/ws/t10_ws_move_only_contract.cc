#include <galay/cpp/galay-ws/builder/ws_frame_builder.h>
#include <galay/cpp/galay-ws/client/ws_client.h>
#include <galay/cpp/galay-ws/kernel/ws_conn.h>
#include <galay/cpp/galay-ws/protoc/ws_error.h>

#include <concepts>
#include <iostream>
#include <string>
#include <type_traits>
#include <utility>

using galay::async::AsyncTcpSocket;
using namespace galay::websocket;
namespace ws_detail = galay::websocket::detail;

namespace {

template <typename T>
concept BuilderClone =
    requires(const T& value) {
        { value.clone() } -> std::same_as<T>;
    };

template <typename T>
constexpr bool kMoveConstructibleOrStableAddress =
    std::is_nothrow_move_constructible_v<T> || !std::is_move_constructible_v<T>;

template <typename T>
constexpr bool kMoveAssignableOrStableAddress =
    std::is_nothrow_move_assignable_v<T> || !std::is_move_assignable_v<T>;

void require(bool condition, const char* message)
{
    if (!condition) {
        std::cerr << "[T10] " << message << "\n";
        std::abort();
    }
}

void test_builder_clone_owns_independent_frame()
{
    const std::string payload(4096, 'x');

    WsFrameBuilder source;
    source.text(payload);
    WsFrameBuilder cloned = source.clone();
    WsFrameBuilder moved = std::move(source);

    WsFrame clone_frame = cloned.build_move();
    WsFrame moved_frame = moved.build_move();

    require(clone_frame.payload == payload, "builder clone should preserve payload");
    require(moved_frame.payload == payload, "moving builder should preserve source payload");
    require(clone_frame.payload.data() != moved_frame.payload.data(),
            "builder clone should own independent payload storage");
}

void test_direct_echo_move_rebinds_partial_header()
{
    ws_detail::WsEchoDirectSendState source;
    source.header[0] = 'a';
    source.header[1] = 'b';
    source.header_size = 2;
    char payload = 'p';
    source.cursor.append({source.header, source.header_size});
    source.cursor.append({&payload, 1});
    require(source.cursor.advance(1) == 1, "advance into the header");

    ws_detail::WsEchoDirectSendState moved(std::move(source));
    require(!source.active(), "moved-from direct send must be inactive");
    require(moved.cursor.data()[0].iov_base == moved.header + 1,
            "the remaining header must point to the destination after move construction");
    require(moved.cursor.data()[1].iov_base == &payload, "preserve the borrowed payload");

    ws_detail::WsEchoDirectSendState assigned;
    assigned = std::move(moved);
    require(!moved.active(), "move assignment must empty the source cursor");
    require(assigned.cursor.data()[0].iov_base == assigned.header + 1,
            "the remaining header must point to the destination after move assignment");
    require(assigned.cursor.advance(1) == 1, "advance past the header");
    source = std::move(assigned);
    require(source.cursor.count() == 1 && source.cursor.data()[0].iov_base == &payload,
            "moving a payload-only cursor must preserve the payload pointer");
}

} // namespace

static_assert(!std::is_copy_constructible_v<ws_detail::WsFrameReadState<>>);
static_assert(!std::is_copy_assignable_v<ws_detail::WsFrameReadState<>>);
static_assert(kMoveConstructibleOrStableAddress<ws_detail::WsFrameReadState<>>);
static_assert(kMoveAssignableOrStableAddress<ws_detail::WsFrameReadState<>>);

static_assert(!std::is_copy_constructible_v<ws_detail::WsMessageReadState<>>);
static_assert(!std::is_copy_assignable_v<ws_detail::WsMessageReadState<>>);
static_assert(kMoveConstructibleOrStableAddress<ws_detail::WsMessageReadState<>>);
static_assert(kMoveAssignableOrStableAddress<ws_detail::WsMessageReadState<>>);

static_assert(!std::is_copy_constructible_v<ws_detail::WsRingBufferTcpReadMachine<ws_detail::WsFrameReadState<>>>);
static_assert(!std::is_copy_assignable_v<ws_detail::WsRingBufferTcpReadMachine<ws_detail::WsFrameReadState<>>>);
static_assert(kMoveConstructibleOrStableAddress<ws_detail::WsRingBufferTcpReadMachine<ws_detail::WsFrameReadState<>>>);
static_assert(kMoveAssignableOrStableAddress<ws_detail::WsRingBufferTcpReadMachine<ws_detail::WsFrameReadState<>>>);

static_assert(!std::is_copy_constructible_v<WsReaderImpl<AsyncTcpSocket>>);
static_assert(!std::is_copy_assignable_v<WsReaderImpl<AsyncTcpSocket>>);
static_assert(std::is_nothrow_move_constructible_v<WsReaderImpl<AsyncTcpSocket>>);
static_assert(std::is_nothrow_move_assignable_v<WsReaderImpl<AsyncTcpSocket>>);
static_assert(!std::is_copy_constructible_v<WsReaderImpl<AsyncTcpSocket, RingBufferBackendStrategy::Mmap>>);
static_assert(std::is_nothrow_move_constructible_v<WsReaderImpl<AsyncTcpSocket, RingBufferBackendStrategy::Mmap>>);

static_assert(!std::is_copy_constructible_v<ws_detail::WsTcpWritevMachine<AsyncTcpSocket>>);
static_assert(!std::is_copy_assignable_v<ws_detail::WsTcpWritevMachine<AsyncTcpSocket>>);
static_assert(kMoveConstructibleOrStableAddress<ws_detail::WsTcpWritevMachine<AsyncTcpSocket>>);
static_assert(kMoveAssignableOrStableAddress<ws_detail::WsTcpWritevMachine<AsyncTcpSocket>>);

static_assert(!std::is_copy_constructible_v<WsWriterImpl<AsyncTcpSocket>>);
static_assert(!std::is_copy_assignable_v<WsWriterImpl<AsyncTcpSocket>>);
static_assert(std::is_nothrow_move_constructible_v<WsWriterImpl<AsyncTcpSocket>>);
static_assert(std::is_nothrow_move_assignable_v<WsWriterImpl<AsyncTcpSocket>>);

static_assert(!std::is_copy_constructible_v<ws_detail::WsEchoMachine<AsyncTcpSocket>>);
static_assert(!std::is_copy_assignable_v<ws_detail::WsEchoMachine<AsyncTcpSocket>>);
static_assert(kMoveConstructibleOrStableAddress<ws_detail::WsEchoMachine<AsyncTcpSocket>>);
static_assert(kMoveAssignableOrStableAddress<ws_detail::WsEchoMachine<AsyncTcpSocket>>);

static_assert(!std::is_copy_constructible_v<ws_detail::WsEchoLoopMachine<AsyncTcpSocket>>);
static_assert(!std::is_copy_assignable_v<ws_detail::WsEchoLoopMachine<AsyncTcpSocket>>);
static_assert(kMoveConstructibleOrStableAddress<ws_detail::WsEchoLoopMachine<AsyncTcpSocket>>);
static_assert(kMoveAssignableOrStableAddress<ws_detail::WsEchoLoopMachine<AsyncTcpSocket>>);


static_assert(!std::is_copy_constructible_v<WsSessionUpgraderImpl<AsyncTcpSocket>>);
static_assert(!std::is_copy_assignable_v<WsSessionUpgraderImpl<AsyncTcpSocket>>);
static_assert(std::is_nothrow_move_constructible_v<WsSessionUpgraderImpl<AsyncTcpSocket>>);
static_assert(std::is_nothrow_move_assignable_v<WsSessionUpgraderImpl<AsyncTcpSocket>>);
static_assert(std::is_same_v<
    decltype(std::declval<WsSession&>().upgrade()()),
    galay::kernel::StateMachineAwaitable<ws_detail::WsSessionTcpUpgradeFlow<AsyncTcpSocket>>>);
static_assert(![]<typename T = ws_detail::WsSessionUpgradeFlowBase> {
    return requires(T b) { b.m_recv_buffer; };
}());

static_assert(!std::is_copy_constructible_v<WsSessionImpl<AsyncTcpSocket>>);
static_assert(!std::is_copy_assignable_v<WsSessionImpl<AsyncTcpSocket>>);
static_assert(kMoveConstructibleOrStableAddress<WsSessionImpl<AsyncTcpSocket>>);
static_assert(kMoveAssignableOrStableAddress<WsSessionImpl<AsyncTcpSocket>>);

static_assert(!std::is_copy_constructible_v<WsFrameBuilder>);
static_assert(!std::is_copy_assignable_v<WsFrameBuilder>);
static_assert(std::is_nothrow_move_constructible_v<WsFrameBuilder>);
static_assert(std::is_nothrow_move_assignable_v<WsFrameBuilder>);
static_assert(BuilderClone<WsFrameBuilder>);

static_assert(std::is_copy_constructible_v<WsFrame>);
static_assert(std::is_copy_assignable_v<WsFrame>);
static_assert(std::is_trivially_copyable_v<WsFrameView>);
static_assert(std::is_copy_constructible_v<WsReaderSetting>);
static_assert(std::is_copy_assignable_v<WsReaderSetting>);
static_assert(std::is_copy_constructible_v<WsWriterSetting>);
static_assert(std::is_copy_assignable_v<WsWriterSetting>);
static_assert(std::is_copy_constructible_v<WsClientConfig>);
static_assert(std::is_copy_assignable_v<WsClientConfig>);
static_assert(std::is_copy_constructible_v<WsUrl>);
static_assert(std::is_copy_assignable_v<WsUrl>);
static_assert(std::is_copy_constructible_v<WsError>);
static_assert(std::is_copy_assignable_v<WsError>);
static_assert(std::is_copy_constructible_v<ws_detail::WsFastPathFramePrefix>);
static_assert(std::is_copy_assignable_v<ws_detail::WsFastPathFramePrefix>);
static_assert(std::is_copy_constructible_v<ws_detail::WsFastPathPrefixResult>);
static_assert(std::is_copy_assignable_v<ws_detail::WsFastPathPrefixResult>);
static_assert(std::is_copy_constructible_v<ws_detail::WsConsumeFastPathView>);
static_assert(std::is_copy_assignable_v<ws_detail::WsConsumeFastPathView>);

#ifdef GALAY_SSL_FEATURE_ENABLED
static_assert(!std::is_copy_constructible_v<WsReaderImpl<galay::ssl::SslSocket>>);
static_assert(!std::is_copy_assignable_v<WsReaderImpl<galay::ssl::SslSocket>>);
static_assert(std::is_nothrow_move_constructible_v<WsReaderImpl<galay::ssl::SslSocket>>);
static_assert(std::is_nothrow_move_assignable_v<WsReaderImpl<galay::ssl::SslSocket>>);

static_assert(!std::is_copy_constructible_v<ws_detail::WsRingBufferSslReadMachine<ws_detail::WsFrameReadState<>>>);
static_assert(!std::is_copy_assignable_v<ws_detail::WsRingBufferSslReadMachine<ws_detail::WsFrameReadState<>>>);
static_assert(kMoveConstructibleOrStableAddress<ws_detail::WsRingBufferSslReadMachine<ws_detail::WsFrameReadState<>>>);
static_assert(kMoveAssignableOrStableAddress<ws_detail::WsRingBufferSslReadMachine<ws_detail::WsFrameReadState<>>>);

static_assert(!std::is_copy_constructible_v<ws_detail::WsSslSendMachine<galay::ssl::SslSocket>>);
static_assert(!std::is_copy_assignable_v<ws_detail::WsSslSendMachine<galay::ssl::SslSocket>>);
static_assert(kMoveConstructibleOrStableAddress<ws_detail::WsSslSendMachine<galay::ssl::SslSocket>>);
static_assert(kMoveAssignableOrStableAddress<ws_detail::WsSslSendMachine<galay::ssl::SslSocket>>);

static_assert(!std::is_copy_constructible_v<WsWriterImpl<galay::ssl::SslSocket>>);
static_assert(!std::is_copy_assignable_v<WsWriterImpl<galay::ssl::SslSocket>>);
static_assert(std::is_nothrow_move_constructible_v<WsWriterImpl<galay::ssl::SslSocket>>);
static_assert(std::is_nothrow_move_assignable_v<WsWriterImpl<galay::ssl::SslSocket>>);

static_assert(!std::is_copy_constructible_v<ws_detail::WsSslEchoMachine<galay::ssl::SslSocket>>);
static_assert(!std::is_copy_assignable_v<ws_detail::WsSslEchoMachine<galay::ssl::SslSocket>>);
static_assert(kMoveConstructibleOrStableAddress<ws_detail::WsSslEchoMachine<galay::ssl::SslSocket>>);
static_assert(kMoveAssignableOrStableAddress<ws_detail::WsSslEchoMachine<galay::ssl::SslSocket>>);

static_assert(!std::is_copy_constructible_v<ws_detail::WsSslEchoLoopMachine<galay::ssl::SslSocket>>);
static_assert(!std::is_copy_assignable_v<ws_detail::WsSslEchoLoopMachine<galay::ssl::SslSocket>>);
static_assert(kMoveConstructibleOrStableAddress<ws_detail::WsSslEchoLoopMachine<galay::ssl::SslSocket>>);
static_assert(kMoveAssignableOrStableAddress<ws_detail::WsSslEchoLoopMachine<galay::ssl::SslSocket>>);


static_assert(!std::is_copy_constructible_v<WsSessionUpgraderImpl<galay::ssl::SslSocket>>);
static_assert(!std::is_copy_assignable_v<WsSessionUpgraderImpl<galay::ssl::SslSocket>>);
static_assert(std::is_nothrow_move_constructible_v<WsSessionUpgraderImpl<galay::ssl::SslSocket>>);
static_assert(std::is_nothrow_move_assignable_v<WsSessionUpgraderImpl<galay::ssl::SslSocket>>);
static_assert(std::is_same_v<
    decltype(std::declval<WssSession&>().upgrade()()),
    galay::ssl::SslStateMachineAwaitable<ws_detail::WsSessionSslUpgradeMachine<galay::ssl::SslSocket>>>);

static_assert(!std::is_copy_constructible_v<WsSessionImpl<galay::ssl::SslSocket>>);
static_assert(!std::is_copy_assignable_v<WsSessionImpl<galay::ssl::SslSocket>>);
static_assert(kMoveConstructibleOrStableAddress<WsSessionImpl<galay::ssl::SslSocket>>);
static_assert(kMoveAssignableOrStableAddress<WsSessionImpl<galay::ssl::SslSocket>>);

static_assert(std::is_copy_constructible_v<WssClientConfig>);
static_assert(std::is_copy_assignable_v<WssClientConfig>);
#endif

int main()
{
    test_builder_clone_owns_independent_frame();
    test_direct_echo_move_rebinds_partial_header();
    {
        AsyncTcpSocket sock;
        WsWriter w1(WsWriterSetting::by_server(), sock);
        WsWriter w2(std::move(w1));
        (void)w2;
    }
    std::cout << "T10-WsMoveOnlyContract PASS\n";
    return 0;
}
