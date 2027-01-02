#include <chrono>
#include <iostream>
#include <string>

#include <galay/cpp/galay-mongo/base/mongo_error.h>
#include <galay/cpp/galay-mongo/base/mongo_uri.h>

using namespace galay::mongo;

namespace
{

bool fail_case(const std::string& message)
{
    std::cerr << "  FAILED: " << message << std::endl;
    return false;
}

bool expect_error(const std::string& uri, MongoErrorType type)
{
    auto parsed = parse_mongo_uri(uri);
    if (parsed) {
        return fail_case("expected URI parse failure for: " + uri);
    }
    if (parsed.error().type() != type) {
        return fail_case("unexpected error type for " + uri + ": " +
                        parsed.error().message());
    }
    return true;
}

bool test_replica_set_uri_round_trips_to_config()
{
    std::cout << "Testing replica set URI parsing..." << std::endl;

    auto parsed = parse_mongo_uri(
        "mongodb://host1:27017,host2:27018/test"
        "?replicaSet=rs0&authSource=admin"
        "&readPreference=primaryPreferred&serverSelectionTimeoutMS=3000");
    if (!parsed) {
        return fail_case("parse failed: " + parsed.error().message());
    }

    const MongoConfig& cfg = *parsed;
    if (cfg.host != "host1" || cfg.port != 27017) {
        return fail_case("compatibility host/port not set to first seed");
    }
    if (cfg.seeds.size() != 2) {
        return fail_case("seed count mismatch");
    }
    if (cfg.seeds[0].host != "host1" || cfg.seeds[0].port != 27017 ||
        cfg.seeds[1].host != "host2" || cfg.seeds[1].port != 27018) {
        return fail_case("seed endpoints mismatch");
    }
    if (cfg.database != "test") {
        return fail_case("database mismatch");
    }
    if (cfg.auth_database != "admin") {
        return fail_case("authSource mismatch");
    }
    if (cfg.topology.replica_set_name != "rs0") {
        return fail_case("replicaSet mismatch");
    }
    if (cfg.topology.read_preference != MongoReadPreference::kPrimaryPreferred) {
        return fail_case("readPreference mismatch");
    }
    if (cfg.topology.server_selection_timeout != std::chrono::milliseconds(3000)) {
        return fail_case("serverSelectionTimeoutMS mismatch");
    }

    std::cout << "  PASSED" << std::endl;
    return true;
}

bool test_invalid_uri_cases_return_typed_errors()
{
    std::cout << "Testing invalid URI handling..." << std::endl;

    if (!expect_error("postgresql://host1/test", MongoErrorType::kInvalidParam)) {
        return false;
    }
    if (!expect_error("mongodb:///test", MongoErrorType::kInvalidParam)) {
        return false;
    }
    if (!expect_error("mongodb://host1:notaport/test", MongoErrorType::kInvalidParam)) {
        return false;
    }
    if (!expect_error("mongodb://host1:70000/test", MongoErrorType::kInvalidParam)) {
        return false;
    }
    if (!expect_error("mongodb://host1/test?readPreference=unknown",
                     MongoErrorType::kInvalidParam)) {
        return false;
    }
    if (!expect_error("mongodb://host1/test?tls=true", MongoErrorType::kUnsupported)) {
        return false;
    }

    // [MONGO-R1-12] Empty or half-empty credentials
    if (!expect_error("mongodb://:@host1/test", MongoErrorType::kInvalidParam) ||
        !expect_error("mongodb://:secret@host1/test", MongoErrorType::kInvalidParam) ||
        !expect_error("mongodb://user:@host1/test", MongoErrorType::kInvalidParam)) {
        return false;
    }

    // [MONGO-R1-12] Unescaped or percent-encoded '/' in database path
    if (!expect_error("mongodb://host1/db/coll", MongoErrorType::kInvalidParam) ||
        !expect_error("mongodb://host1/db/", MongoErrorType::kInvalidParam) ||
        !expect_error("mongodb://host1/db%2Fcoll", MongoErrorType::kInvalidParam)) {
        return false;
    }
    {
        auto empty_db_ok = parse_mongo_uri("mongodb://host1/?appName=ok");
        if (!empty_db_ok || empty_db_ok->database != MongoConfig::kDefaultDatabase || empty_db_ok->app_name != "ok") {
            return fail_case("mongodb://host1/?appName=ok must remain valid");
        }
    }

    // [MONGO-R1-12] Embedded NUL bytes (%00)
    if (!expect_error("mongodb://user%00a:pass@host1/db", MongoErrorType::kInvalidParam) ||
        !expect_error("mongodb://host1/db%00name", MongoErrorType::kInvalidParam) ||
        !expect_error("mongodb://host1/db?appName=a%00b", MongoErrorType::kInvalidParam)) {
        return false;
    }

    // [MONGO-R1-12] Dangling or empty '&' query segments
    if (!expect_error("mongodb://host1/db?appName=a&", MongoErrorType::kInvalidParam) ||
        !expect_error("mongodb://host1/db?&appName=a", MongoErrorType::kInvalidParam) ||
        !expect_error("mongodb://host1/db?appName=a&&connectTimeoutMS=100",
                      MongoErrorType::kInvalidParam)) {
        return false;
    }

    std::cout << "  PASSED" << std::endl;
    return true;
}

} // namespace

int main()
{
    std::cout << "=== T12: Mongo URI Unit Tests ===" << std::endl;
    if (!test_replica_set_uri_round_trips_to_config()) {
        return 1;
    }
    if (!test_invalid_uri_cases_return_typed_errors()) {
        return 1;
    }
    std::cout << "\nAll Mongo URI tests PASSED!" << std::endl;
    return 0;
}
