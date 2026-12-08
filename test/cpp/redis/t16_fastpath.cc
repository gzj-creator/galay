#include <chrono>
#include <concepts>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <galay/cpp/galay-redis/async/client.h>

using namespace galay::redis;

namespace
{
    using DefaultRedisClient = RedisClient<>;

    template <typename T>
    concept HasUnifiedBorrowedAndBufferFastPath = requires(T& client,
                                                           RedisEncodedCommand owned_cmd,
                                                           RedisBorrowedCommand packet,
                                                           std::span<const RedisCommandView> views,
                                                           const std::string& storage,
                                                           std::vector<RedisValue>& out) {
        { client.command(packet) } -> std::same_as<RedisExchangeOperation>;
        { client.command(packet).timeout(std::chrono::milliseconds(1)) };
        { client.command(packet, out) } -> std::same_as<RedisBufferExchangeOperation>;
        { client.command(packet, out).timeout(std::chrono::milliseconds(1)) };
        { client.command(std::move(owned_cmd), out) } -> std::same_as<RedisBufferExchangeOperation>;
        { client.receive(size_t{1}, out) } -> std::same_as<RedisBufferExchangeOperation>;
        { client.batch(views, out) } -> std::same_as<RedisBufferExchangeOperation>;
        { client.batch(storage, size_t{2}) } -> std::same_as<RedisExchangeOperation>;
        { client.batch(storage, size_t{2}).timeout(std::chrono::milliseconds(1)) };
        { client.batch(storage, size_t{2}, out) } -> std::same_as<RedisBufferExchangeOperation>;
        { client.batch(storage, size_t{2}, out).timeout(std::chrono::milliseconds(1)) };
    };

    template <typename T>
    concept RejectsLegacyBorrowedMethodNames = !requires(T& client,
                                                         RedisBorrowedCommand packet,
                                                         const std::string& storage) {
        client.command_borrowed(packet);
    } && !requires(T& client, const std::string& storage) {
        client.batch_borrowed(storage, size_t{1});
    };

    template <typename T>
    concept RejectsTemporaryBatchString = !requires(T& client) {
        client.batch(std::string("tmp"), size_t{1});
    } && !requires(T& client, std::vector<RedisValue>& out) {
        client.batch(std::string("tmp"), size_t{1}, out);
    };

    template <typename T>
    concept RejectsBatchStringView = !requires(T& client,
                                               std::string_view encoded) {
        client.batch(encoded, size_t{1});
    } && !requires(T& client,
                   std::string_view encoded,
                   std::vector<RedisValue>& out) {
        client.batch(encoded, size_t{1}, out);
    };

    template <typename T>
    concept RejectsTemporaryBorrowedPacket = !requires(T& client,
                                                       RedisBorrowedCommand packet) {
        client.command(std::move(packet));
    } && !requires(T& client,
                   RedisBorrowedCommand packet,
                   std::vector<RedisValue>& out) {
        client.command(std::move(packet), out);
    };

    static_assert(HasUnifiedBorrowedAndBufferFastPath<DefaultRedisClient>);
    static_assert(RejectsLegacyBorrowedMethodNames<DefaultRedisClient>);
    static_assert(RedisBufferExchangeOperation::kSupportsPostSuspendTimeoutBind);
#ifdef GALAY_SSL_FEATURE_ENABLED
    static_assert(detail::RedissBufferExchangeOperation::kSupportsPostSuspendTimeoutBind);
#endif
    static_assert(std::is_same_v<
                  decltype(static_cast<RedisExchangeOperation (DefaultRedisClient::*)(const RedisBorrowedCommand&)>(&DefaultRedisClient::command)),
                  RedisExchangeOperation (DefaultRedisClient::*)(const RedisBorrowedCommand&)>);
    static_assert(std::is_same_v<
                  decltype(static_cast<RedisBufferExchangeOperation (DefaultRedisClient::*)(const RedisBorrowedCommand&, std::vector<RedisValue>&)>(&DefaultRedisClient::command)),
                  RedisBufferExchangeOperation (DefaultRedisClient::*)(const RedisBorrowedCommand&, std::vector<RedisValue>&)>);
    static_assert(std::is_same_v<
                  decltype(static_cast<RedisExchangeOperation (DefaultRedisClient::*)(const std::string&, size_t)>(&DefaultRedisClient::batch)),
                  RedisExchangeOperation (DefaultRedisClient::*)(const std::string&, size_t)>);
    static_assert(std::is_same_v<
                  decltype(static_cast<RedisBufferExchangeOperation (DefaultRedisClient::*)(const std::string&, size_t, std::vector<RedisValue>&)>(&DefaultRedisClient::batch)),
                  RedisBufferExchangeOperation (DefaultRedisClient::*)(const std::string&, size_t, std::vector<RedisValue>&)>);
    static_assert(std::constructible_from<RedisBorrowedCommand, const std::string&, size_t>);
    static_assert(!std::constructible_from<RedisBorrowedCommand, std::string&&, size_t>);
    static_assert(!std::constructible_from<RedisBorrowedCommand, std::string_view, size_t>);
    static_assert(RejectsTemporaryBatchString<DefaultRedisClient>);
    static_assert(RejectsBatchStringView<DefaultRedisClient>);
    static_assert(RejectsTemporaryBorrowedPacket<DefaultRedisClient>);
}

int main()
{
    return 0;
}
