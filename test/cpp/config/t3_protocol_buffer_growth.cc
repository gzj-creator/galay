#include <galay/cpp/galay-mongo/protoc/mongo_protocol.h>
#include <galay/cpp/galay-mysql/protoc/builder.h>
#include <galay/cpp/galay-postgres/protoc/postgres_protocol.h>

#include <iostream>
#include <string>

namespace {

template<class Append>
bool check_growth(const std::string& wire, Append append)
{
    size_t capacity = wire.capacity();
    size_t growths = 0;
    std::string expected;
    for (int i = 0; i < 2048; ++i) {
        const auto start = wire.size();
        if (!append() || wire.size() <= start) return false;
        if (i == 0) expected = wire;
        if (wire.size() != start + expected.size() || !wire.ends_with(expected)) return false;
        if (wire.capacity() != capacity) {
            capacity = wire.capacity();
            ++growths;
        }
    }
    return growths <= 24;
}

} // namespace

int main()
{
    galay::mysql::protocol::MysqlCommandBuilder mysql;
    galay::postgres::protocol::PostgresEncoder postgres;
    using galay::mongo::protocol::MongoProtocol;
    galay::mongo::MongoDocument ping;
    ping.set("ping", galay::mongo::MongoValue(int32_t{1}));
    std::string pg;
    std::string mongo;
    if (!check_growth(mysql.encoded(), [&] { return !mysql.append_query("SELECT 1").empty(); }) ||
        !check_growth(pg, [&] { return postgres.encode_query_into(pg, "SELECT 1"); }) ||
        !check_growth(mongo, [&] {
            return MongoProtocol::append_op_msg_with_database(mongo, 1, ping, "admin").has_value();
        })) {
        std::cerr << "batch append changed frame bytes or grew capacity too often\n";
        return 1;
    }
    std::cout << "protocol buffer growth PASS\n";
}
