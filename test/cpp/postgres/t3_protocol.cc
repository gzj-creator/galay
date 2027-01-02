#include <galay/cpp/galay-kernel/async/async_waiter.h>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-postgres/async/client.h>
#include <galay/cpp/galay-postgres/protoc/builder.h>
#include <galay/cpp/galay-postgres/protoc/postgres_protocol.h>

#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <netinet/in.h>
#include <optional>
#include <poll.h>
#include <span>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#if defined(GALAY_SSL_FEATURE_ENABLED)
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#endif

using namespace galay::postgres;
using namespace galay::postgres::protocol;

namespace
{

void require(bool condition, std::string_view message)
{
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(EXIT_FAILURE);
    }
}

void append_c_string(std::string& output, std::string_view value)
{
    output.append(value);
    output.push_back('\0');
}

std::string build_frame(char type, const std::string& body)
{
    std::string out;
    out.push_back(type);
    write_int32(out, static_cast<uint32_t>(body.size() + 4));
    out.append(body);
    return out;
}

void test_big_endian_helpers_and_c_string()
{
    std::string bytes;
    write_int16(bytes, 0x1234);
    write_int32(bytes, 0x56789abc);
    require(bytes == std::string("\x12\x34\x56\x78\x9a\xbc", 6),
            "integer writers must use network byte order");
    require(read_int16(bytes.data()) == 0x1234, "int16 big-endian read mismatch");
    require(read_int32(bytes.data() + 2) == 0x56789abc, "int32 big-endian read mismatch");

    const std::string text("alpha\0tail", 10);
    size_t consumed = 99;
    auto parsed = read_c_string(text.data(), text.size(), consumed);
    require(parsed && *parsed == "alpha" && consumed == 6, "CString parse mismatch");

    consumed = 99;
    auto incomplete = read_c_string("alpha", 5, consumed);
    require(!incomplete && incomplete.error() == ParseError::kIncomplete,
            "unterminated CString must be incomplete");
    require(consumed == 99, "failed CString parse must not change consumed");
}

void test_message_extraction_boundaries()
{
    PostgresEncoder encoder;
    PostgresParser parser;
    const std::string query = encoder.encode_query("SELECT 1");
    require(query == std::string("Q\0\0\0\rSELECT 1\0", 14), "Query wire vector mismatch");

    auto header = parser.parse_header(query.data(), query.size());
    require(header && header->type == kMsgQuery && header->length == 13,
            "message header parse mismatch");

    for (size_t length = 0; length < query.size(); ++length) {
        auto partial = parser.extract_message(query.data(), length);
        require(!partial && partial.error() == ParseError::kIncomplete,
                "every truncated message prefix must be incomplete");
    }

    auto complete = parser.extract_message(query.data(), query.size());
    require(complete && complete->type == kMsgQuery, "complete message extraction failed");
    require(complete->payload_len == 9, "message payload length must exclude the length word");
    require(complete->consumed == query.size(), "message consumed byte count mismatch");
    require(std::string_view(complete->payload, complete->payload_len) ==
                std::string_view("SELECT 1\0", 9),
            "message payload view mismatch");

    const std::string invalid_short("Q\0\0\0\3", 5);
    auto invalid = parser.extract_message(invalid_short.data(), invalid_short.size());
    require(!invalid && invalid.error() == ParseError::kInvalidLength,
            "length words smaller than four must be rejected");

    const std::string invalid_signed("Q\x80\0\0\0", 5);
    invalid = parser.extract_message(invalid_signed.data(), invalid_signed.size());
    require(!invalid && invalid.error() == ParseError::kInvalidLength,
            "protocol lengths above INT32_MAX must be rejected");
}

void test_startup_and_frontend_encoders()
{
    PostgresEncoder encoder;
    PostgresConfig config = PostgresConfig::create("127.0.0.1", 5432, "alice", "pw", "appdb");
    config.application_name = "galay-test";

    const std::string startup = encoder.encode_startup_message(config);
    require(!startup.empty(), "valid startup message failed to encode");
    require(read_int32(startup.data()) == startup.size(), "startup length must include itself");
    require(read_int32(startup.data() + 4) == kProtocolVersion3,
            "startup protocol version mismatch");
    std::string expected_parameters;
    append_c_string(expected_parameters, "user");
    append_c_string(expected_parameters, "alice");
    append_c_string(expected_parameters, "database");
    append_c_string(expected_parameters, "appdb");
    append_c_string(expected_parameters, "application_name");
    append_c_string(expected_parameters, "galay-test");
    expected_parameters.push_back('\0');
    require(std::string_view(startup).substr(8) == expected_parameters,
            "startup parameter vector mismatch");

    PostgresConfig invalid = config;
    invalid.username.clear();
    require(encoder.encode_startup_message(invalid).empty(), "startup requires a username");
    invalid = config;
    invalid.database = std::string("bad\0db", 6);
    require(encoder.encode_startup_message(invalid).empty(), "startup must reject embedded NULs");

    constexpr std::string_view kClientFirst = "n,,n=,r=clientnonce";
    const std::string initial = encoder.encode_sasl_initial_response(
        "SCRAM-SHA-256", kClientFirst);
    require(!initial.empty() && initial.front() == kMsgPassword,
            "SASL initial response type mismatch");
    require(read_int32(initial.data() + 1) == initial.size() - 1,
            "SASL initial response length mismatch");
    size_t mechanism_consumed = 0;
    auto mechanism = read_c_string(initial.data() + 5, initial.size() - 5, mechanism_consumed);
    require(mechanism && *mechanism == "SCRAM-SHA-256", "SASL mechanism mismatch");
    require(read_int32(initial.data() + 5 + mechanism_consumed) == kClientFirst.size(),
            "SASL initial payload length mismatch");

    const std::string response = encoder.encode_sasl_response("c=biws,r=nonce,p=proof");
    require(response.front() == kMsgPassword &&
                std::string_view(response).substr(5) == "c=biws,r=nonce,p=proof",
            "SASL response payload mismatch");

    const std::string password = encoder.encode_password_message("secret");
    require(std::string_view(password).substr(5) == std::string_view("secret\0", 7),
            "cleartext password encoding mismatch");

    require(encoder.encode_terminate() == std::string("X\0\0\0\4", 5),
            "Terminate wire vector mismatch");
}

void test_authentication_and_error_parsing()
{
    PostgresParser parser;

    std::string unknown_auth;
    write_int32(unknown_auth, 999);
    auto auth = parser.parse_authentication_request(unknown_auth.data(), unknown_auth.size());
    require(!auth && auth.error() == ParseError::kInvalidType,
            "unknown authentication request kinds must fail");

    std::string sasl;
    write_int32(sasl, static_cast<uint32_t>(AuthRequestKind::Sasl));
    append_c_string(sasl, "SCRAM-SHA-256");
    append_c_string(sasl, "SCRAM-SHA-256-PLUS");
    sasl.push_back('\0');
    auth = parser.parse_authentication_request(sasl.data(), sasl.size());
    require(auth && auth->kind == AuthRequestKind::Sasl, "SASL auth kind mismatch");
    require(auth->mechanisms.size() == 2 && auth->mechanisms[0] == "SCRAM-SHA-256",
            "SASL mechanism list mismatch");

    std::string continuation;
    write_int32(continuation, static_cast<uint32_t>(AuthRequestKind::SaslContinue));
    continuation.append("r=nonce,s=c2FsdA==,i=4096");
    auth = parser.parse_authentication_request(continuation.data(), continuation.size());
    require(auth && auth->data == "r=nonce,s=c2FsdA==,i=4096",
            "SASL continuation bytes mismatch");

    std::string missing_list_terminator;
    write_int32(missing_list_terminator, static_cast<uint32_t>(AuthRequestKind::Sasl));
    missing_list_terminator.append("SCRAM-SHA-256");
    auth = parser.parse_authentication_request(missing_list_terminator.data(),
                                             missing_list_terminator.size());
    require(!auth && auth.error() == ParseError::kIncomplete,
            "unterminated mechanism list must fail");

    std::string error;
    error.push_back('S'); append_c_string(error, "ERROR");
    error.push_back('V'); append_c_string(error, "ERROR-NONLOCALIZED");
    error.push_back('C'); append_c_string(error, "42601");
    error.push_back('M'); append_c_string(error, "syntax error");
    error.push_back('D'); append_c_string(error, "detail");
    error.push_back('H'); append_c_string(error, "hint");
    error.push_back('\0');
    auto fields = parser.parse_error_response(error.data(), error.size());
    require(fields && fields->severity == "ERROR-NONLOCALIZED", "V severity must win over S");
    require(fields->sql_state == "42601" && fields->message == "syntax error",
            "error response core fields mismatch");
    require(fields->detail == "detail" && fields->hint == "hint",
            "error response optional fields mismatch");

    error.pop_back();
    fields = parser.parse_error_response(error.data(), error.size());
    require(!fields && fields.error() == ParseError::kIncomplete,
            "ErrorResponse requires its final zero byte");

    std::string duplicate_error;
    duplicate_error.push_back('M'); append_c_string(duplicate_error, "first");
    duplicate_error.push_back('M'); append_c_string(duplicate_error, "second");
    duplicate_error.push_back('\0');
    fields = parser.parse_error_response(duplicate_error.data(), duplicate_error.size());
    require(!fields && fields.error() == ParseError::kInvalidFormat,
            "duplicate ErrorResponse fields must fail");

    const std::string trailing_error("Mmessage\0\0x", 11);
    fields = parser.parse_error_response(trailing_error.data(), trailing_error.size());
    require(!fields && fields.error() == ParseError::kInvalidFormat,
            "ErrorResponse bytes after the final terminator must fail");
}

void test_rows_and_metadata_parsing()
{
    PostgresParser parser;

    std::string description;
    write_int16(description, 1);
    append_c_string(description, "answer");
    write_int32(description, 42);
    write_int16(description, 3);
    write_int32(description, static_cast<uint32_t>(PostgresOid::INT4));
    write_int16(description, 4);
    write_int32(description, std::bit_cast<uint32_t>(int32_t{-1}));
    write_int16(description, 0);
    auto columns = parser.parse_row_description(description.data(), description.size());
    require(columns && columns->size() == 1, "RowDescription parse failed");
    require((*columns)[0].name == "answer" && (*columns)[0].table_oid == 42,
            "RowDescription name/table metadata mismatch");
    require((*columns)[0].type_oid == static_cast<uint32_t>(PostgresOid::INT4) &&
                (*columns)[0].type_size == 4 && (*columns)[0].type_modifier == -1,
            "RowDescription type metadata mismatch");

    for (size_t length = 0; length < description.size(); ++length) {
        auto partial = parser.parse_row_description(description.data(), length);
        require(!partial, "truncated RowDescription unexpectedly parsed");
    }

    std::string invalid_description = description;
    invalid_description.back() = '\2';
    columns = parser.parse_row_description(invalid_description.data(), invalid_description.size());
    require(!columns && columns.error() == ParseError::kInvalidFormat,
            "RowDescription must reject unknown format codes");

    invalid_description = description;
    invalid_description.push_back('\0');
    columns = parser.parse_row_description(invalid_description.data(), invalid_description.size());
    require(!columns && columns.error() == ParseError::kInvalidLength,
            "RowDescription trailing bytes must fail");

    constexpr std::string_view binary_value("before\0after", 12);
    std::string data_row;
    write_int16(data_row, 4);
    write_int32(data_row, 5); data_row.append("alpha");
    write_int32(data_row, std::numeric_limits<uint32_t>::max());
    write_int32(data_row, 0);
    write_int32(data_row, static_cast<uint32_t>(binary_value.size()));
    data_row.append(binary_value);
    auto row_view = parser.parse_data_row_view(data_row.data(), data_row.size());
    require(row_view && row_view->size() == 4, "DataRow view parse failed");
    require((*row_view)[0] && *(*row_view)[0] == "alpha", "DataRow value mismatch");
    require((*row_view)[0]->data() == data_row.data() + 6,
            "DataRow view must borrow its packet buffer");
    require(!(*row_view)[1] && (*row_view)[2] && (*row_view)[2]->empty(),
            "DataRow NULL/empty distinction mismatch");
    require((*row_view)[3] == binary_value, "DataRow view binary value mismatch");

    auto row = parser.parse_data_row(data_row.data(), data_row.size());
    require(row && row->size() == 4 && row->get_string(0) == "alpha",
            "owned DataRow parse mismatch");
    require(row->is_null(1) && (*row)[2] && (*row)[2]->empty() && (*row)[3] == binary_value,
            "owned DataRow must preserve NULL, empty and binary values");
    data_row[6] = 'A';
    require((*row_view)[0]->front() == 'A', "DataRow view must remain borrowed");
    require(row->get_string(0) == "alpha", "owned DataRow must not borrow packet storage");

    const auto require_data_row_error = [&parser](std::string_view payload,
                                                 ParseError error,
                                                 std::string_view message) {
        const auto view = parser.parse_data_row_view(payload.data(), payload.size());
        const auto owned = parser.parse_data_row(payload.data(), payload.size());
        require(!view && view.error() == error && !owned && owned.error() == error, message);
    };
    for (size_t length = 0; length < data_row.size(); ++length) {
        require_data_row_error(std::string_view(data_row.data(), length), ParseError::kIncomplete,
                               "truncated DataRow must be incomplete");
    }

    std::string invalid_length;
    write_int16(invalid_length, 1);
    write_int32(invalid_length, std::bit_cast<uint32_t>(int32_t{-2}));
    require_data_row_error(invalid_length, ParseError::kInvalidLength,
                           "negative DataRow lengths other than -1 must fail");

    data_row.push_back('\0');
    require_data_row_error(data_row, ParseError::kInvalidLength, "DataRow trailing bytes must fail");

    const std::string empty_row(2, '\0');
    row_view = parser.parse_data_row_view(empty_row.data(), empty_row.size());
    row = parser.parse_data_row(empty_row.data(), empty_row.size());
    require(row_view && row_view->empty() && row && row->empty(), "zero-column DataRow must parse");

    const std::string negative_count(2, '\xff');
    require_data_row_error(negative_count, ParseError::kInvalidLength,
                           "negative DataRow column count must fail");
}

void test_completion_and_session_metadata()
{
    PostgresParser parser;

    const std::string update("UPDATE 17\0", 10);
    auto command = parser.parse_command_complete(update.data(), update.size());
    require(command && command->tag == "UPDATE 17" && command->affected_rows == 17,
            "UPDATE command tag parse mismatch");

    const std::string insert("INSERT 0 9\0", 11);
    command = parser.parse_command_complete(insert.data(), insert.size());
    require(command && command->affected_rows == 9, "INSERT affected rows mismatch");

    const char ready = 'T';
    auto ready_info = parser.parse_ready_for_query(&ready, 1);
    require(ready_info && ready_info->transaction_status == 'T',
            "ReadyForQuery transaction status mismatch");
    const char invalid_ready = 'X';
    ready_info = parser.parse_ready_for_query(&invalid_ready, 1);
    require(!ready_info && ready_info.error() == ParseError::kInvalidFormat,
            "invalid transaction status must fail");

    std::string status;
    append_c_string(status, "server_version");
    append_c_string(status, "16.4");
    auto parameter = parser.parse_parameter_status(status.data(), status.size());
    require(parameter && parameter->name == "server_version" && parameter->value == "16.4",
            "ParameterStatus parse mismatch");

    const std::string empty_status("\0value\0", 7);
    parameter = parser.parse_parameter_status(empty_status.data(), empty_status.size());
    require(!parameter && parameter.error() == ParseError::kInvalidFormat,
            "ParameterStatus must reject an empty name");

    const std::string truncated_status("name\0value", 10);
    parameter = parser.parse_parameter_status(truncated_status.data(), truncated_status.size());
    require(!parameter && parameter.error() == ParseError::kIncomplete,
            "ParameterStatus must reject an unterminated value");

    const std::string trailing_status("name\0value\0x", 12);
    parameter = parser.parse_parameter_status(trailing_status.data(), trailing_status.size());
    require(!parameter && parameter.error() == ParseError::kInvalidFormat,
            "ParameterStatus trailing bytes must fail");

    std::string key_data;
    write_int32(key_data, 0x10203040);
    write_int32(key_data, 0xa0b0c0d0);
    auto backend = parser.parse_backend_key_data(key_data.data(), key_data.size());
    require(backend && backend->process_id == 0x10203040 &&
                backend->secret_key == 0xa0b0c0d0,
            "BackendKeyData parse mismatch");
    backend = parser.parse_backend_key_data(key_data.data(), key_data.size() - 1);
    require(!backend && backend.error() == ParseError::kIncomplete,
            "truncated BackendKeyData must be incomplete");
    key_data.push_back('\0');
    backend = parser.parse_backend_key_data(key_data.data(), key_data.size());
    require(!backend && backend.error() == ParseError::kInvalidLength,
            "BackendKeyData trailing bytes must fail");
}

void test_extended_query_codec()
{
    PostgresEncoder encoder;
    PostgresParser parser;

    const std::array<uint32_t, 1> parameter_oids{static_cast<uint32_t>(PostgresOid::INT4)};
    const std::string parse = encoder.encode_parse("find_one", "SELECT $1", parameter_oids);
    require(!parse.empty() && parse.front() == kMsgParse, "Parse message encoding failed");

    const std::array<std::optional<std::string_view>, 2> parameters{
        std::string_view("42"), std::nullopt};
    const std::string bind = encoder.encode_bind("", "find_one", parameters);
    require(!bind.empty() && bind.front() == kMsgBind, "Bind message encoding failed");
    require(encoder.encode_describe_statement("find_one").front() == kMsgDescribe,
            "Describe statement encoding failed");
    require(encoder.encode_execute("", 0).front() == kMsgExecute,
            "Execute message encoding failed");
    require(encoder.encode_sync() == std::string("S\0\0\0\4", 5),
            "Sync wire vector mismatch");
    require(encoder.encode_close_statement("find_one").front() == kMsgClose,
            "Close statement encoding failed");

    std::string parameter_description;
    write_int16(parameter_description, 2);
    write_int32(parameter_description, static_cast<uint32_t>(PostgresOid::INT4));
    write_int32(parameter_description, 91042);
    auto oids = parser.parse_parameter_description(parameter_description.data(),
                                                 parameter_description.size());
    require(oids && oids->size() == 2 && (*oids)[0] == 23 && (*oids)[1] == 91042,
            "ParameterDescription parse mismatch");

    require(parser.parse_parse_complete(nullptr, 0).has_value(),
            "empty ParseComplete must parse");
    require(parser.parse_bind_complete(nullptr, 0).has_value(),
            "empty BindComplete must parse");
    require(parser.parse_no_data(nullptr, 0).has_value(), "empty NoData must parse");
    require(parser.parse_portal_suspended(nullptr, 0).has_value(),
            "empty PortalSuspended must parse");
    const char unexpected = 0;
    require(!parser.parse_parse_complete(&unexpected, 1),
            "ParseComplete payload must be empty");
}

std::string_view payload_of(const PostgresParser& parser,
                           const std::string& encoded,
                           char expected_type)
{
    auto message = parser.extract_message(encoded.data(), encoded.size());
    require(message && message->type == expected_type && message->consumed == encoded.size(),
            "frontend message envelope mismatch");
    return std::string_view(message->payload, message->payload_len);
}

void test_extended_query_wire_vectors_and_boundaries()
{
    PostgresEncoder encoder;
    PostgresParser parser;

    const std::array<uint32_t, 2> parameter_oids{
        static_cast<uint32_t>(PostgresOid::INT4),
        static_cast<uint32_t>(PostgresOid::TEXT)};
    const std::string parse = encoder.encode_parse("stmt", "SELECT $1, $2", parameter_oids);
    std::string expected_parse_payload;
    append_c_string(expected_parse_payload, "stmt");
    append_c_string(expected_parse_payload, "SELECT $1, $2");
    write_int16(expected_parse_payload, 2);
    write_int32(expected_parse_payload, static_cast<uint32_t>(PostgresOid::INT4));
    write_int32(expected_parse_payload, static_cast<uint32_t>(PostgresOid::TEXT));
    require(payload_of(parser, parse, kMsgParse) == expected_parse_payload,
            "Parse payload vector mismatch");

    const std::array<std::optional<std::string_view>, 3> viewed_parameters{
        std::string_view("42"), std::nullopt, std::string_view{}};
    const std::string bind = encoder.encode_bind("portal", "stmt", viewed_parameters);
    std::string expected_bind_payload;
    append_c_string(expected_bind_payload, "portal");
    append_c_string(expected_bind_payload, "stmt");
    write_int16(expected_bind_payload, 0);
    write_int16(expected_bind_payload, 3);
    write_int32(expected_bind_payload, 2);
    expected_bind_payload.append("42");
    write_int32(expected_bind_payload, std::numeric_limits<uint32_t>::max());
    write_int32(expected_bind_payload, 0);
    write_int16(expected_bind_payload, 0);
    require(payload_of(parser, bind, kMsgBind) == expected_bind_payload,
            "Bind must distinguish text, NULL, and empty text using default text formats");

    const std::array<std::optional<std::string>, 3> owned_parameters{
        std::string("42"), std::nullopt, std::string{}};
    require(encoder.encode_bind("portal", "stmt", owned_parameters) == bind,
            "owned and borrowed Bind overloads must encode identically");

    const std::string describe_statement = encoder.encode_describe_statement("stmt");
    require(payload_of(parser, describe_statement, kMsgDescribe) ==
                std::string_view("Sstmt\0", 6),
            "Describe statement payload mismatch");
    const std::string describe_portal = encoder.encode_describe_portal("portal");
    require(payload_of(parser, describe_portal, kMsgDescribe) ==
                std::string_view("Pportal\0", 8),
            "Describe portal payload mismatch");

    const std::string execute = encoder.encode_execute("portal", 17);
    std::string expected_execute_payload;
    append_c_string(expected_execute_payload, "portal");
    write_int32(expected_execute_payload, 17);
    require(payload_of(parser, execute, kMsgExecute) == expected_execute_payload,
            "Execute payload mismatch");

    require(payload_of(parser, encoder.encode_close_statement("stmt"), kMsgClose) ==
                std::string_view("Sstmt\0", 6),
            "Close statement payload mismatch");
    require(payload_of(parser, encoder.encode_close_portal("portal"), kMsgClose) ==
                std::string_view("Pportal\0", 8),
            "Close portal payload mismatch");

    const std::string embedded_null("bad\0name", 8);
    require(encoder.encode_parse(embedded_null, "SELECT 1").empty(),
            "Parse must reject a NUL in the statement name");
    require(encoder.encode_parse("stmt", std::string_view("bad\0sql", 7)).empty(),
            "Parse must reject a NUL in SQL");
    require(encoder.encode_bind(embedded_null, "stmt", viewed_parameters).empty(),
            "Bind must reject a NUL in the portal name");
    require(encoder.encode_describe_statement(embedded_null).empty() &&
                encoder.encode_describe_portal(embedded_null).empty(),
            "Describe must reject embedded NUL names");
    require(encoder.encode_close_statement(embedded_null).empty() &&
                encoder.encode_close_portal(embedded_null).empty(),
            "Close must reject embedded NUL names");
    require(encoder.encode_execute(embedded_null, 0).empty(),
            "Execute must reject an embedded NUL portal name");
    require(encoder.encode_execute("", static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
                .size() == 10,
            "Execute must accept the largest signed protocol row limit");
    require(encoder.encode_execute("", static_cast<uint32_t>(std::numeric_limits<int32_t>::max()) + 1U)
                .empty(),
            "Execute must reject row limits above INT32_MAX");

    std::vector<uint32_t> maximum_parameter_oids(
        static_cast<size_t>(std::numeric_limits<int16_t>::max()),
        static_cast<uint32_t>(PostgresOid::TEXT));
    require(!encoder.encode_parse("max_params", "SELECT 1", maximum_parameter_oids).empty(),
            "Parse must accept INT16_MAX parameter OIDs");
    maximum_parameter_oids.push_back(static_cast<uint32_t>(PostgresOid::TEXT));
    require(encoder.encode_parse("too_many", "SELECT 1", maximum_parameter_oids).empty(),
            "Parse must reject more than INT16_MAX parameter OIDs");

    std::vector<std::optional<std::string_view>> maximum_parameters(
        static_cast<size_t>(std::numeric_limits<int16_t>::max()), std::nullopt);
    require(!encoder.encode_bind("", "stmt", maximum_parameters).empty(),
            "Bind must accept INT16_MAX parameters");
    maximum_parameters.push_back(std::nullopt);
    require(encoder.encode_bind("", "stmt", maximum_parameters).empty(),
            "Bind must reject more than INT16_MAX parameters");

    std::string malformed_parameter_description;
    write_int16(malformed_parameter_description, 2);
    write_int32(malformed_parameter_description, 23);
    auto truncated = parser.parse_parameter_description(malformed_parameter_description.data(),
                                                      malformed_parameter_description.size());
    require(!truncated && truncated.error() == ParseError::kIncomplete,
            "truncated ParameterDescription must be incomplete");
    malformed_parameter_description.append(5, '\0');
    auto oversized = parser.parse_parameter_description(malformed_parameter_description.data(),
                                                      malformed_parameter_description.size());
    require(!oversized && oversized.error() == ParseError::kInvalidLength,
            "ParameterDescription trailing bytes must fail");

    require(parser.parse_close_complete(nullptr, 0).has_value(),
            "empty CloseComplete must parse");
    require(!parser.parse_bind_complete("x", 1) &&
                !parser.parse_close_complete("x", 1) &&
                !parser.parse_no_data("x", 1) &&
                !parser.parse_portal_suspended("x", 1),
            "extended completion messages must reject payload bytes");
}

void test_command_builder_boundaries()
{
    PostgresCommandBuilder builder;
    require(builder.empty() && builder.size() == 0, "new command builder must be empty");

    const std::array<uint32_t, 1> parameter_oids{
        static_cast<uint32_t>(PostgresOid::INT4)};
    const std::array<std::optional<std::string_view>, 1> parameters{
        std::string_view("42")};
    builder.reserve(6, 128);
    builder.append_query("SELECT 1")
        .append_parse("find_one", "SELECT $1", parameter_oids)
        .append_bind("", "find_one", parameters)
        .append_describe_statement("find_one")
        .append_execute("", 0)
        .append_sync();

    const auto commands = builder.commands();
    require(commands.size() == 6 && builder.size() == 6,
            "builder must retain every frontend message");
    require(commands[0].kind == PostgresCommandKind::Query &&
                commands[1].kind == PostgresCommandKind::Parse &&
                commands[2].kind == PostgresCommandKind::Bind &&
                commands[3].kind == PostgresCommandKind::Describe &&
                commands[4].kind == PostgresCommandKind::Execute &&
                commands[5].kind == PostgresCommandKind::Sync,
            "builder command kinds mismatch");
    for (const auto& command : commands) {
        require(!command.encoded.empty(), "valid builder command must have encoded bytes");
    }

    auto batch = builder.build();
    require(batch.encoded == builder.encoded(), "build must copy the encoded batch");
    require(batch.expected_ready == 2,
            "only Query and Sync produce ReadyForQuery boundaries");
    auto batch_clone = batch.clone();
    require(batch_clone.encoded == batch.encoded &&
                batch_clone.encoded.data() != batch.encoded.data() &&
                batch_clone.expected_ready == batch.expected_ready,
            "batch clone must own independent encoded storage");

    auto cloned = builder.clone();
    const auto cloned_commands = cloned.commands();
    require(cloned.encoded() == builder.encoded() &&
                cloned.encoded().data() != builder.encoded().data(),
            "builder clone must own independent encoded storage");
    require(cloned_commands[0].encoded.data() == cloned.encoded().data(),
            "cloned command views must be rebound to cloned storage");

    PostgresCommandBuilder moved(std::move(cloned));
    require(cloned.empty(), "moved-from builder must be empty");
    require(moved.commands()[0].encoded.data() == moved.encoded().data(),
            "moved command views must be rebound to moved storage");
    auto released = moved.release();
    require(released.expected_ready == 2 && !released.encoded.empty(),
            "release must preserve encoded bytes and ReadyForQuery count");
    require(moved.empty() && moved.encoded().empty(),
            "release must reset the builder");

    PostgresCommandBuilder invalid;
    invalid.append_query(std::string_view("bad\0sql", 7));
    require(invalid.size() == 1 && invalid.commands()[0].encoded.empty(),
            "invalid commands must retain an empty command slot");
    require(invalid.build().encoded.empty(), "invalid builder must not produce a partial batch");
    auto invalid_release = invalid.release();
    require(invalid_release.encoded.empty() && invalid.empty(),
            "releasing an invalid builder must clear it without partial output");

    invalid.append_parse("bad", "SELECT (").append_query("SELECT 1").append_sync();
    require(invalid.build().encoded.empty() && invalid.release().encoded.empty(),
            "Query before an extended protocol Sync must invalidate the batch");
    invalid.append_parse("ok", "SELECT 1").append_sync().append_query("SELECT 2");
    require(invalid.build().expected_ready == 2, "Query following Sync must start a new cycle");

    // Verify encode_bind_execute_sync omits DescribePortal (7B shorter than encode_bind_describe_execute_sync)
    PostgresEncoder encoder;
    PostgresParser parser;
    const std::string with_describe = encoder.encode_bind_describe_execute_sync("find_one", parameters);
    const std::string without_describe = encoder.encode_bind_execute_sync("find_one", parameters);
    require(!without_describe.empty() && with_describe.size() == without_describe.size() + 7,
            "encode_bind_execute_sync must omit the 7-byte DescribePortal frame");
    auto first_msg = parser.extract_message(without_describe.data(), without_describe.size());
    require(first_msg && first_msg->type == kMsgBind, "first frame must be Bind");
    auto second_msg = parser.extract_message(
        without_describe.data() + first_msg->consumed,
        without_describe.size() - first_msg->consumed);
    require(second_msg && second_msg->type == kMsgExecute,
            "second frame must be Execute without DescribePortal");
    auto third_msg = parser.extract_message(
        without_describe.data() + first_msg->consumed + second_msg->consumed,
        without_describe.size() - first_msg->consumed - second_msg->consumed);
    require(third_msg && third_msg->type == kMsgSync &&
                first_msg->consumed + second_msg->consumed + third_msg->consumed == without_describe.size(),
            "third frame must be Sync");

    // Verify parse_data_row_view_into reuses caller vector capacity across rows
    std::string data_row_payload;
    data_row_payload.push_back(0);
    data_row_payload.push_back(2);
    // col 0: "abc" (len 3)
    data_row_payload.append("\0\0\0\x03""abc", 7);
    // col 1: NULL (len -1)
    data_row_payload.append("\xff\xff\xff\xff", 4);
    std::vector<std::optional<std::string_view>> scratch;
    scratch.reserve(8);
    const auto* initial_buf = scratch.data();
    require(parser.parse_data_row_view_into(data_row_payload.data(), data_row_payload.size(), scratch).has_value(),
            "parse_data_row_view_into must parse valid DataRow");
    require(scratch.size() == 2 && scratch[0] == "abc" && !scratch[1].has_value() &&
                scratch.data() == initial_buf,
            "parse_data_row_view_into must reuse vector capacity and match fields");

    // PG-R2-06: PostgresCommandBuilder::append_query() prepared-cache invalidation
    const std::array<std::string_view, 7> invalidating_sqls{
        "DEALLOCATE ALL",
        "  ;; deallocate p1",
        "SELECT 1; DISCARD ALL",
        "\t\nPrEpArE p1 AS SELECT 1",
        "DEALLOCATE",
        "DISCARD;",
        ";;; prepare;",
    };
    for (const std::string_view sql : invalidating_sqls) {
        PostgresCommandBuilder inv_builder;
        inv_builder.append_query(sql);
        const auto inv_batch = inv_builder.build();
        require(inv_batch.invalidates_prepared_cache,
                "invalidating SQL must set invalidates_prepared_cache");
    }
    const std::array<std::string_view, 4> safe_sqls{
        "SELECT 1",
        "SELECT deallocate_count FROM stats",
        "SELECT discard_flag, prepare_time FROM t",
        "DEALLOCATE_CUSTOM 1",
    };
    for (const std::string_view sql : safe_sqls) {
        PostgresCommandBuilder safe_builder;
        safe_builder.append_query(sql);
        const auto safe_batch = safe_builder.build();
        require(!safe_batch.invalidates_prepared_cache,
                "non-invalidating SQL must leave invalidates_prepared_cache false");
    }
}

galay::kernel::Task<std::expected<int, PostgresError>>
tx_insert_commit_body(AsyncPostgresClient& tx_client)
{
    auto q = co_await tx_client.query("INSERT INTO t VALUES (1)");
    if (!q) {
        co_return std::unexpected(std::move(q.error()));
    }
    co_return 99;
}

galay::kernel::Task<std::expected<void, PostgresError>>
tx_fail_rollback_body(AsyncPostgresClient&)
{
    co_return std::unexpected(PostgresError(PostgresErrorType::kQuery, "pg-boom"));
}

galay::kernel::Task<bool>
run_with_transaction_commit_and_rollback_coro(galay::kernel::IOScheduler* scheduler, int fd)
{
    AsyncPostgresClient client(scheduler);
    client.socket() = galay::async::AsyncTcpSocket(::GHandle{.fd = fd});
    if (!client.socket().option().handle_non_block()) {
        if (auto cl = co_await client.close(); !cl || (!cl->has_value() && !client.is_closed())) {
            co_return false;
        }
        co_return false;
    }
    client.set_closed(false);

    auto committed = co_await with_transaction(client, &tx_insert_commit_body);
    const bool commit_ok = committed && committed->has_value() && committed->value() == 99;

    auto rolled_back = co_await with_transaction(client, &tx_fail_rollback_body);
    const bool rollback_ok = rolled_back && !rolled_back->has_value() &&
                             rolled_back->error().type() == PostgresErrorType::kQuery &&
                             rolled_back->error().message().find("pg-boom") != std::string::npos &&
                             client.transaction_status() == 'I';

    auto cl = co_await client.close();
    co_return commit_ok && rollback_ok && cl.has_value() && (cl->has_value() || client.is_closed());
}

void test_async_with_transaction_commit_and_rollback()
{
    int fds[2]{-1, -1};
    require(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair failed");

    auto recv_exact = [](int fd, char* buf, size_t n) -> bool {
        size_t got = 0;
        while (got < n) {
            const ssize_t r = ::recv(fd, buf + got, n - got, 0);
            if (r <= 0) return false;
            got += static_cast<size_t>(r);
        }
        return true;
    };

    auto make_pg_ok_reply = [](std::string_view tag, char tx_status) {
        std::string out;
        // CommandComplete ('C') + int32(4 + tag.size() + 1) + tag + '\0'
        out.push_back('C');
        write_int32(out, static_cast<uint32_t>(4 + tag.size() + 1));
        out.append(tag.data(), tag.size());
        out.push_back('\0');
        // ReadyForQuery ('Z') + int32(5) + tx_status
        out.push_back('Z');
        write_int32(out, 5);
        out.push_back(tx_status);
        return out;
    };

    std::vector<std::string> observed_sql;
    bool server_ok = true;
    std::thread server_thread([&] {
        // Expect 5 Simple Query ('Q') messages: BEGIN, INSERT, COMMIT, BEGIN, ROLLBACK.
        const std::array<std::pair<std::string_view, char>, 5> replies{{
            {"BEGIN", 'T'},
            {"INSERT 0 1", 'T'},
            {"COMMIT", 'I'},
            {"BEGIN", 'T'},
            {"ROLLBACK", 'I'},
        }};
        for (size_t i = 0; i < replies.size(); ++i) {
            char hdr[5]{};
            if (!recv_exact(fds[1], hdr, 5) || hdr[0] != 'Q') {
                server_ok = false;
                return;
            }
            const uint32_t msg_len = read_int32(hdr + 1);
            if (msg_len < 5) {
                server_ok = false;
                return;
            }
            std::string body(msg_len - 4, '\0');
            if (!recv_exact(fds[1], body.data(), body.size())) {
                server_ok = false;
                return;
            }
            if (!body.empty() && body.back() == '\0') {
                body.pop_back();
            }
            observed_sql.push_back(std::move(body));
            const std::string reply = make_pg_ok_reply(replies[i].first, replies[i].second);
            if (::send(fds[1], reply.data(), reply.size(), 0) != static_cast<ssize_t>(reply.size())) {
                server_ok = false;
                return;
            }
        }
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    require(runtime.start().has_value(), "postgres runtime start failed");
    auto* scheduler = runtime.get_io_scheduler(0);
    auto join = runtime.spawn_io(run_with_transaction_commit_and_rollback_coro(scheduler, fds[0]));

    bool client_ok = false;
    if (join) {
        auto joined = join->join();
        client_ok = joined.has_value() && *joined;
    }
    runtime.stop();
    server_thread.join();
    ::close(fds[1]);

    require(client_ok && server_ok, "postgres async with_transaction check failed");
    require(observed_sql.size() == 5 &&
                observed_sql[0] == "BEGIN" &&
                observed_sql[1] == "INSERT INTO t VALUES (1)" &&
                observed_sql[2] == "COMMIT" &&
                observed_sql[3] == "BEGIN" &&
                observed_sql[4] == "ROLLBACK",
            "postgres async with_transaction SQL wire sequence mismatch");
}

#if defined(GALAY_SSL_FEATURE_ENABLED)
galay::kernel::Task<bool>
run_ssl_upgrade_client_coro(galay::kernel::IOScheduler* sched,
                            uint16_t target_port,
                            std::string ca_file)
{
    AsyncPostgresClient client(sched);
    PostgresConfig cfg = PostgresConfig::create("127.0.0.1", target_port, "pguser", "secret", "pgdb");
    cfg.ssl_mode = PostgresSslMode::kVerifyFull;
    cfg.ssl_ca_path = std::move(ca_file);
    cfg.ssl_server_name = "localhost";

    auto conn = co_await client.connect(cfg);
    if (!conn || !conn->has_value() || !client.is_tls_active()) {
        co_return false;
    }
    auto ping = co_await client.ping();
    if (!ping || !ping->has_value()) {
        if (auto cl = co_await client.close(); !cl || (!cl->has_value() && !client.is_closed())) {
            co_return false;
        }
        co_return false;
    }
    auto cl = co_await client.close();
    co_return cl.has_value() && cl->has_value();
}
#endif

void test_ssl_request_codec_and_async_tls_upgrade()
{
    PostgresEncoder encoder;
    PostgresParser parser;

    const std::string ssl_req = encoder.encode_ssl_request();
    require(ssl_req.size() == 8 &&
                read_int32(ssl_req.data()) == 8U &&
                read_int32(ssl_req.data() + 4) == kSslRequestCode,
            "PostgreSQL SSLRequest wire encoding mismatch");
    const auto accepted = parser.parse_ssl_response('S');
    const auto rejected = parser.parse_ssl_response('N');
    const auto invalid = parser.parse_ssl_response('X');
    require(accepted && *accepted && rejected && !*rejected && !invalid,
            "PostgreSQL SSLResponse parse mismatch");

#if defined(GALAY_SSL_FEATURE_ENABLED)
    using PkeyCtxPtr = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;
    using PkeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
    using X509Ptr = std::unique_ptr<X509, decltype(&X509_free)>;
    using SslCtxPtr = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
    using SslPtr = std::unique_ptr<SSL, decltype(&SSL_free)>;

    PkeyCtxPtr kctx(EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr), &EVP_PKEY_CTX_free);
    require(kctx && EVP_PKEY_keygen_init(kctx.get()) > 0 &&
                EVP_PKEY_CTX_set_rsa_keygen_bits(kctx.get(), 2048) > 0,
            "postgres TLS keygen init failed");
    EVP_PKEY* raw_key = nullptr;
    require(EVP_PKEY_keygen(kctx.get(), &raw_key) > 0 && raw_key != nullptr,
            "postgres TLS keygen failed");
    PkeyPtr pkey(raw_key, &EVP_PKEY_free);

    X509Ptr cert(X509_new(), &X509_free);
    require(cert != nullptr, "postgres TLS X509_new failed");
    X509_set_version(cert.get(), 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 1);
    X509_gmtime_adj(X509_get_notBefore(cert.get()), 0);
    X509_gmtime_adj(X509_get_notAfter(cert.get()), 86400);
    X509_set_pubkey(cert.get(), pkey.get());
    X509_NAME* name = X509_get_subject_name(cert.get());
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                               reinterpret_cast<const unsigned char*>("localhost"), -1, -1, 0);
    X509_set_issuer_name(cert.get(), name);
    X509V3_CTX v3ctx;
    X509V3_set_ctx_nodb(&v3ctx);
    X509V3_set_ctx(&v3ctx, cert.get(), cert.get(), nullptr, nullptr, 0);
    if (X509_EXTENSION* san = X509V3_EXT_conf_nid(nullptr, &v3ctx, NID_subject_alt_name,
                                                  "DNS:localhost,IP:127.0.0.1");
        san != nullptr) {
        X509_add_ext(cert.get(), san, -1);
        X509_EXTENSION_free(san);
    }
    require(X509_sign(cert.get(), pkey.get(), EVP_sha256()) > 0, "postgres TLS cert sign failed");

    const auto ca_path = std::filesystem::temp_directory_path() /
                         ("galay_pg_tls_ca_" + std::to_string(static_cast<long>(::getpid())) + ".pem");
    struct TempFileGuard {
        std::filesystem::path path;
        ~TempFileGuard() {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    } ca_guard{ca_path};
    {
        FILE* fp = std::fopen(ca_path.c_str(), "wb");
        require(fp != nullptr && PEM_write_X509(fp, cert.get()) == 1, "write postgres CA PEM failed");
        std::fclose(fp);
    }

    SslCtxPtr server_ctx(SSL_CTX_new(TLS_server_method()), &SSL_CTX_free);
    require(server_ctx != nullptr &&
                SSL_CTX_use_certificate(server_ctx.get(), cert.get()) == 1 &&
                SSL_CTX_use_PrivateKey(server_ctx.get(), pkey.get()) == 1,
            "postgres mock server SSL_CTX init failed");

    int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    require(listen_fd >= 0, "postgres TLS listen socket failed");
    int opt = 1;
    require(::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) == 0,
            "postgres TLS setsockopt SO_REUSEADDR failed");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    require(::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 &&
                ::listen(listen_fd, 4) == 0,
            "postgres TLS bind/listen failed");
    socklen_t addr_len = sizeof(addr);
    require(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &addr_len) == 0,
            "postgres TLS getsockname failed");
    const uint16_t port = ntohs(addr.sin_port);

    bool server_ok = false;
    std::thread server_thread([&] {
        int client_fd = ::accept(listen_fd, nullptr, nullptr);
        if (client_fd < 0) return;

        auto recv_plain = [&](char* buf, size_t n) -> bool {
            size_t got = 0;
            while (got < n) {
                const ssize_t r = ::recv(client_fd, buf + got, n - got, 0);
                if (r <= 0) return false;
                got += static_cast<size_t>(r);
            }
            return true;
        };

        char ssl_req_wire[8]{};
        if (!recv_plain(ssl_req_wire, 8) ||
            read_int32(ssl_req_wire) != 8U ||
            read_int32(ssl_req_wire + 4) != kSslRequestCode) {
            ::close(client_fd);
            return;
        }
        const char accept_ssl = 'S';
        if (::send(client_fd, &accept_ssl, 1, 0) != 1) {
            ::close(client_fd);
            return;
        }

        SslPtr ssl(SSL_new(server_ctx.get()), &SSL_free);
        if (!ssl || SSL_set_fd(ssl.get(), client_fd) != 1 || SSL_accept(ssl.get()) != 1) {
            ::close(client_fd);
            return;
        }

        auto ssl_read_exact = [&](char* buf, size_t n) -> bool {
            size_t got = 0;
            while (got < n) {
                const int r = SSL_read(ssl.get(), buf + got, static_cast<int>(n - got));
                if (r <= 0) return false;
                got += static_cast<size_t>(r);
            }
            return true;
        };
        auto ssl_write_all = [&](std::string_view data) -> bool {
            size_t sent = 0;
            while (sent < data.size()) {
                const int w = SSL_write(ssl.get(), data.data() + sent, static_cast<int>(data.size() - sent));
                if (w <= 0) return false;
                sent += static_cast<size_t>(w);
            }
            return true;
        };

        // Read encrypted StartupMessage
        char len_buf[4]{};
        if (!ssl_read_exact(len_buf, 4)) {
            ::close(client_fd);
            return;
        }
        const uint32_t startup_len = read_int32(len_buf);
        if (startup_len < 8 || startup_len > 4096) {
            ::close(client_fd);
            return;
        }
        std::string startup_body(startup_len - 4, '\0');
        if (!ssl_read_exact(startup_body.data(), startup_body.size()) ||
            read_int32(startup_body.data()) != kProtocolVersion3) {
            ::close(client_fd);
            return;
        }

        // Reply AuthenticationOk + ReadyForQuery('I') over TLS
        std::string auth_ok;
        auth_ok.push_back('R');
        write_int32(auth_ok, 8);
        write_int32(auth_ok, 0);
        auth_ok.push_back('Z');
        write_int32(auth_ok, 5);
        auth_ok.push_back('I');
        if (!ssl_write_all(auth_ok)) {
            ::close(client_fd);
            return;
        }

        // Expect encrypted SimpleQuery "SELECT 1"
        char q_hdr[5]{};
        if (!ssl_read_exact(q_hdr, 5) || q_hdr[0] != 'Q') {
            ::close(client_fd);
            return;
        }
        const uint32_t q_len = read_int32(q_hdr + 1);
        std::string q_body(q_len - 4, '\0');
        if (!ssl_read_exact(q_body.data(), q_body.size()) ||
            q_body != std::string("SELECT 1\0", 9)) {
            ::close(client_fd);
            return;
        }

        std::string q_reply;
        q_reply.push_back('C');
        write_int32(q_reply, 4 + 9);
        q_reply.append("SELECT 1\0", 9);
        q_reply.push_back('Z');
        write_int32(q_reply, 5);
        q_reply.push_back('I');
        if (!ssl_write_all(q_reply)) {
            ::close(client_fd);
            return;
        }

        // Expect encrypted Terminate ('X', len=4)
        char term[5]{};
        if (ssl_read_exact(term, 5) && term[0] == 'X' && read_int32(term + 1) == 4U) {
            server_ok = true;
        }
        SSL_shutdown(ssl.get());
        ::close(client_fd);
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    require(runtime.start().has_value(), "postgres TLS runtime start failed");
    auto* scheduler = runtime.get_io_scheduler(0);
    auto join = runtime.spawn_io(run_ssl_upgrade_client_coro(scheduler, port, ca_path.string()));

    bool client_ok = false;
    if (join) {
        auto joined = join->join();
        client_ok = joined.has_value() && *joined;
    }
    runtime.stop();
    server_thread.join();
    ::close(listen_fd);

    require(client_ok && server_ok, "postgres async TLS upgrade loopback test failed");
#endif
}

galay::kernel::Task<bool>
run_prepared_cache_and_tx_guard_coro(galay::kernel::IOScheduler* scheduler, int fd)
{
    AsyncPostgresClient client(scheduler);
    client.socket() = galay::async::AsyncTcpSocket(::GHandle{.fd = fd});
    if (!client.socket().option().handle_non_block()) {
        if (auto cl = co_await client.close(); !cl || (!cl->has_value() && !client.is_closed())) {
            co_return false;
        }
        co_return false;
    }
    client.set_closed(false);

    auto unnamed = co_await client.prepare("", "SELECT 1");
    if (!unnamed || !unnamed->has_value() || client.find_prepared_fields("") != nullptr) {
        if (auto cl = co_await client.close(); !cl || (!cl->has_value() && !client.is_closed())) {
            co_return false;
        }
        co_return false;
    }

    auto named_ok = co_await client.prepare("s1", "SELECT 1");
    if (!named_ok || !named_ok->has_value() || client.find_prepared_fields("s1") == nullptr) {
        if (auto cl = co_await client.close(); !cl || (!cl->has_value() && !client.is_closed())) {
            co_return false;
        }
        co_return false;
    }

    auto named_fail = co_await client.prepare("s1", "BAD SQL");
    if (named_fail.has_value() || client.find_prepared_fields("s1") != nullptr) {
        if (auto cl = co_await client.close(); !cl || (!cl->has_value() && !client.is_closed())) {
            co_return false;
        }
        co_return false;
    }

    {
        PostgresTransactionGuard guard(client);
        auto began = co_await guard.begin();
        if (!began || !began->has_value() || !guard.is_active()) {
            if (auto cl = co_await client.close(); !cl || (!cl->has_value() && !client.is_closed())) {
                co_return false;
            }
            co_return false;
        }
        // Destroy uncommitted guard -> must mark client closed!
    }
    const bool poisoned = client.is_closed();
    auto cl = co_await client.close();
    co_return poisoned && cl.has_value() && (cl->has_value() || client.is_closed());
}

void test_prepared_cache_and_transaction_guard_state()
{
    int fds[2]{-1, -1};
    require(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "postgres socketpair failed");

    auto recv_until_sync_or_query = [](int fd) -> bool {
        char hdr[5]{};
        while (true) {
            size_t got = 0;
            while (got < 5) {
                const ssize_t r = ::recv(fd, hdr + got, 5 - got, 0);
                if (r <= 0) return false;
                got += static_cast<size_t>(r);
            }
            const char type = hdr[0];
            const uint32_t len = read_int32(hdr + 1);
            if (len < 4) return false;
            std::string body(len - 4, '\0');
            size_t bgot = 0;
            while (bgot < body.size()) {
                const ssize_t r = ::recv(fd, body.data() + bgot, body.size() - bgot, 0);
                if (r <= 0) return false;
                bgot += static_cast<size_t>(r);
            }
            if (type == 'S' || type == 'Q') {
                return true;
            }
        }
    };

    auto make_prepare_ok_reply = []() {
        std::string reply;
        // ParseComplete ('1', len=4)
        reply.push_back('1');
        write_int32(reply, 4);
        // ParameterDescription ('t', len=6, count=0)
        reply.push_back('t');
        write_int32(reply, 6);
        write_int16(reply, 0);
        // RowDescription ('T', 1 column "id")
        std::string row_desc;
        write_int16(row_desc, 1);
        append_c_string(row_desc, "id");
        write_int32(row_desc, 0);
        write_int16(row_desc, 0);
        write_int32(row_desc, 23);
        write_int16(row_desc, 4);
        write_int32(row_desc, static_cast<uint32_t>(-1));
        write_int16(row_desc, 0);
        reply.push_back('T');
        write_int32(reply, static_cast<uint32_t>(4 + row_desc.size()));
        reply.append(row_desc);
        // ReadyForQuery ('Z', 'I')
        reply.push_back('Z');
        write_int32(reply, 5);
        reply.push_back('I');
        return reply;
    };

    auto make_prepare_err_reply = []() {
        std::string err_body;
        err_body.push_back('S');
        append_c_string(err_body, "ERROR");
        err_body.push_back('C');
        append_c_string(err_body, "42601");
        err_body.push_back('M');
        append_c_string(err_body, "syntax error");
        err_body.push_back('\0');

        std::string reply;
        reply.push_back('E');
        write_int32(reply, static_cast<uint32_t>(4 + err_body.size()));
        reply.append(err_body);
        reply.push_back('Z');
        write_int32(reply, 5);
        reply.push_back('I');
        return reply;
    };

    auto make_begin_ok_reply = []() {
        std::string reply;
        reply.push_back('C');
        write_int32(reply, 4 + 6);
        reply.append("BEGIN\0", 6);
        reply.push_back('Z');
        write_int32(reply, 5);
        reply.push_back('T');
        return reply;
    };

    bool server_ok = true;
    std::thread server_thread([&] {
        // 1) Unnamed prepare -> OK
        if (!recv_until_sync_or_query(fds[1])) { server_ok = false; return; }
        const std::string ok_reply = make_prepare_ok_reply();
        if (::send(fds[1], ok_reply.data(), ok_reply.size(), 0) != static_cast<ssize_t>(ok_reply.size())) {
            server_ok = false;
            return;
        }
        // 2) Named prepare "s1" -> OK
        if (!recv_until_sync_or_query(fds[1])) { server_ok = false; return; }
        if (::send(fds[1], ok_reply.data(), ok_reply.size(), 0) != static_cast<ssize_t>(ok_reply.size())) {
            server_ok = false;
            return;
        }
        // 3) Re-prepare "s1" -> ErrorResponse
        if (!recv_until_sync_or_query(fds[1])) { server_ok = false; return; }
        const std::string err_reply = make_prepare_err_reply();
        if (::send(fds[1], err_reply.data(), err_reply.size(), 0) != static_cast<ssize_t>(err_reply.size())) {
            server_ok = false;
            return;
        }
        // 4) BEGIN for PostgresTransactionGuard
        if (!recv_until_sync_or_query(fds[1])) { server_ok = false; return; }
        const std::string begin_reply = make_begin_ok_reply();
        if (::send(fds[1], begin_reply.data(), begin_reply.size(), 0) != static_cast<ssize_t>(begin_reply.size())) {
            server_ok = false;
            return;
        }
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    require(runtime.start().has_value(), "postgres runtime start failed");
    auto* scheduler = runtime.get_io_scheduler(0);
    auto join = runtime.spawn_io(run_prepared_cache_and_tx_guard_coro(scheduler, fds[0]));

    bool client_ok = false;
    if (join) {
        auto joined = join->join();
        client_ok = joined.has_value() && *joined;
    }
    runtime.stop();
    server_thread.join();
    ::close(fds[1]);
    require(client_ok && server_ok, "postgres prepared cache / transaction guard regression failed");
}

#if defined(GALAY_SSL_FEATURE_ENABLED)
galay::kernel::Task<bool>
run_tls_large_result_client_coro(galay::kernel::IOScheduler* sched,
                                 uint16_t target_port,
                                 std::string ca_file)
{
    AsyncPostgresClient client(sched);

    // 1) IP-SAN 127.0.0.1 kVerifyFull (empty ssl_server_name) + >16 KB TLS result set
    PostgresConfig cfg1 = PostgresConfig::create("127.0.0.1", target_port, "pguser", "secret", "pgdb");
    cfg1.ssl_mode = PostgresSslMode::kVerifyFull;
    cfg1.ssl_ca_path = ca_file;
    auto conn1 = co_await client.connect(cfg1);
    if (!conn1 || !conn1->has_value() || !client.is_tls_active()) {
        co_return false;
    }
    auto qr = co_await client.query("SELECT payload");
    if (!qr || !qr->has_value() || qr->value().row_count() != 40 ||
        qr->value().row(39).get_string(0) != std::string(1000, static_cast<char>('A' + (39 % 26))) ||
        !client.is_closed()) {
        if (auto cl = co_await client.close(); !cl || (!cl->has_value() && !client.is_closed())) {
            co_return false;
        }
        co_return false;
    }
    if (auto cl = co_await client.close(); !cl || (!cl->has_value() && !client.is_closed())) {
        co_return false;
    }

    // 2) kVerifyCa with custom SNI not in SAN
    PostgresConfig cfg2 = PostgresConfig::create("127.0.0.1", target_port, "pguser", "secret", "pgdb");
    cfg2.ssl_mode = PostgresSslMode::kVerifyCa;
    cfg2.ssl_ca_path = ca_file;
    cfg2.ssl_server_name = "sni-only.example";
    auto conn2 = co_await client.connect(cfg2);
    if (!conn2 || !conn2->has_value() || !client.is_tls_active()) {
        if (auto cl = co_await client.close(); !cl || (!cl->has_value() && !client.is_closed())) {
            co_return false;
        }
        co_return false;
    }

    // 3) Reconnect same client in kDisable mode without calling client.close() -> connect() must recreate socket & clear_tls()!
    PostgresConfig cfg3 = PostgresConfig::create("127.0.0.1", target_port, "pguser", "secret", "pgdb");
    cfg3.ssl_mode = PostgresSslMode::kDisable;
    auto conn3 = co_await client.connect(cfg3);
    const bool plain_ok = conn3 && conn3->has_value() && !client.is_tls_active();
    auto cl = co_await client.close();
    co_return plain_ok && cl.has_value() && cl->has_value();
}
#endif

void test_tls_large_result_ip_san_and_reconnect_clear_tls()
{
#if defined(GALAY_SSL_FEATURE_ENABLED)
    using PkeyCtxPtr = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;
    using PkeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
    using X509Ptr = std::unique_ptr<X509, decltype(&X509_free)>;
    using SslCtxPtr = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
    using SslPtr = std::unique_ptr<SSL, decltype(&SSL_free)>;

    PkeyCtxPtr kctx(EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr), &EVP_PKEY_CTX_free);
    require(kctx && EVP_PKEY_keygen_init(kctx.get()) > 0 &&
                EVP_PKEY_CTX_set_rsa_keygen_bits(kctx.get(), 2048) > 0,
            "postgres TLS keygen init failed");
    EVP_PKEY* raw_key = nullptr;
    require(EVP_PKEY_keygen(kctx.get(), &raw_key) > 0 && raw_key != nullptr,
            "postgres TLS keygen failed");
    PkeyPtr pkey(raw_key, &EVP_PKEY_free);

    X509Ptr cert(X509_new(), &X509_free);
    require(cert != nullptr, "postgres TLS X509_new failed");
    X509_set_version(cert.get(), 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 2);
    X509_gmtime_adj(X509_get_notBefore(cert.get()), 0);
    X509_gmtime_adj(X509_get_notAfter(cert.get()), 86400);
    X509_set_pubkey(cert.get(), pkey.get());
    X509_NAME* name = X509_get_subject_name(cert.get());
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                               reinterpret_cast<const unsigned char*>("localhost"), -1, -1, 0);
    X509_set_issuer_name(cert.get(), name);
    X509V3_CTX v3ctx;
    X509V3_set_ctx_nodb(&v3ctx);
    X509V3_set_ctx(&v3ctx, cert.get(), cert.get(), nullptr, nullptr, 0);
    if (X509_EXTENSION* san = X509V3_EXT_conf_nid(nullptr, &v3ctx, NID_subject_alt_name,
                                                  "DNS:localhost,IP:127.0.0.1");
        san != nullptr) {
        X509_add_ext(cert.get(), san, -1);
        X509_EXTENSION_free(san);
    }
    require(X509_sign(cert.get(), pkey.get(), EVP_sha256()) > 0, "postgres TLS cert sign failed");

    const auto ca_path = std::filesystem::temp_directory_path() /
                         ("galay_pg_tls_large_ca_" + std::to_string(static_cast<long>(::getpid())) + ".pem");
    struct TempFileGuard {
        std::filesystem::path path;
        ~TempFileGuard() {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    } ca_guard{ca_path};
    {
        FILE* fp = std::fopen(ca_path.c_str(), "wb");
        require(fp != nullptr && PEM_write_X509(fp, cert.get()) == 1, "write postgres CA PEM failed");
        std::fclose(fp);
    }

    SslCtxPtr server_ctx(SSL_CTX_new(TLS_server_method()), &SSL_CTX_free);
    require(server_ctx != nullptr &&
                SSL_CTX_use_certificate(server_ctx.get(), cert.get()) == 1 &&
                SSL_CTX_use_PrivateKey(server_ctx.get(), pkey.get()) == 1,
            "postgres mock server SSL_CTX init failed");

    int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    require(listen_fd >= 0, "postgres TLS listen socket failed");
    int opt = 1;
    require(::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) == 0,
            "postgres TLS setsockopt SO_REUSEADDR failed");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    require(::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 &&
                ::listen(listen_fd, 4) == 0,
            "postgres TLS bind/listen failed");
    socklen_t addr_len = sizeof(addr);
    require(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &addr_len) == 0,
            "postgres TLS getsockname failed");
    const uint16_t port = ntohs(addr.sin_port);

    std::string observed_sni;
    bool server_ok = false;
    std::thread server_thread([&] {
        auto recv_plain = [](int fd, char* buf, size_t n) -> bool {
            size_t got = 0;
            while (got < n) {
                const ssize_t r = ::recv(fd, buf + got, n - got, 0);
                if (r <= 0) return false;
                got += static_cast<size_t>(r);
            }
            return true;
        };

        // Conn 1: IP-SAN 127.0.0.1 kVerifyFull + ~40 KB TLS query result + immediate SSL_shutdown
        int fd1 = ::accept(listen_fd, nullptr, nullptr);
        if (fd1 < 0) return;
        char ssl_req_wire[8]{};
        if (!recv_plain(fd1, ssl_req_wire, 8)) { ::close(fd1); return; }
        const char accept_ssl = 'S';
        if (::send(fd1, &accept_ssl, 1, 0) != 1) { ::close(fd1); return; }

        SslPtr ssl1(SSL_new(server_ctx.get()), &SSL_free);
        if (!ssl1 || SSL_set_fd(ssl1.get(), fd1) != 1 || SSL_accept(ssl1.get()) != 1) {
            ::close(fd1);
            return;
        }
        auto ssl_read_exact = [](SSL* s, char* buf, size_t n) -> bool {
            size_t got = 0;
            while (got < n) {
                const int r = SSL_read(s, buf + got, static_cast<int>(n - got));
                if (r <= 0) return false;
                got += static_cast<size_t>(r);
            }
            return true;
        };
        auto ssl_write_all = [](SSL* s, std::string_view data) -> bool {
            size_t sent = 0;
            while (sent < data.size()) {
                const int w = SSL_write(s, data.data() + sent, static_cast<int>(data.size() - sent));
                if (w <= 0) return false;
                sent += static_cast<size_t>(w);
            }
            return true;
        };

        char len_buf[4]{};
        if (!ssl_read_exact(ssl1.get(), len_buf, 4)) { ::close(fd1); return; }
        std::string startup_body(read_int32(len_buf) - 4, '\0');
        if (!ssl_read_exact(ssl1.get(), startup_body.data(), startup_body.size())) { ::close(fd1); return; }

        std::string auth_ok;
        auth_ok.push_back('R');
        write_int32(auth_ok, 8);
        write_int32(auth_ok, 0);
        auth_ok.push_back('Z');
        write_int32(auth_ok, 5);
        auth_ok.push_back('I');
        if (!ssl_write_all(ssl1.get(), auth_ok)) { ::close(fd1); return; }

        char q_hdr[5]{};
        if (!ssl_read_exact(ssl1.get(), q_hdr, 5) || q_hdr[0] != 'Q') { ::close(fd1); return; }
        std::string q_body(read_int32(q_hdr + 1) - 4, '\0');
        if (!ssl_read_exact(ssl1.get(), q_body.data(), q_body.size())) { ::close(fd1); return; }

        std::string big_reply;
        std::string row_desc;
        write_int16(row_desc, 1);
        append_c_string(row_desc, "payload");
        write_int32(row_desc, 0);
        write_int16(row_desc, 0);
        write_int32(row_desc, 25);
        write_int16(row_desc, static_cast<uint16_t>(-1));
        write_int32(row_desc, static_cast<uint32_t>(-1));
        write_int16(row_desc, 0);
        big_reply.push_back('T');
        write_int32(big_reply, static_cast<uint32_t>(4 + row_desc.size()));
        big_reply.append(row_desc);

        for (size_t i = 0; i < 40; ++i) {
            const std::string cell(1000, static_cast<char>('A' + (i % 26)));
            std::string drow;
            write_int16(drow, 1);
            write_int32(drow, static_cast<uint32_t>(cell.size()));
            drow.append(cell);
            big_reply.push_back('D');
            write_int32(big_reply, static_cast<uint32_t>(4 + drow.size()));
            big_reply.append(drow);
        }

        big_reply.push_back('C');
        write_int32(big_reply, 4 + 10);
        big_reply.append("SELECT 40\0", 10);
        big_reply.push_back('Z');
        write_int32(big_reply, 5);
        big_reply.push_back('I');

        if (!ssl_write_all(ssl1.get(), big_reply)) { ::close(fd1); return; }
        SSL_shutdown(ssl1.get());
        ::close(fd1);

        // Conn 2: kVerifyCa with custom ssl_server_name not in SAN (SNI sent without host mismatch!)
        int fd2 = ::accept(listen_fd, nullptr, nullptr);
        if (fd2 < 0) return;
        if (!recv_plain(fd2, ssl_req_wire, 8) || ::send(fd2, &accept_ssl, 1, 0) != 1) {
            ::close(fd2);
            return;
        }
        SslPtr ssl2(SSL_new(server_ctx.get()), &SSL_free);
        if (!ssl2 || SSL_set_fd(ssl2.get(), fd2) != 1 || SSL_accept(ssl2.get()) != 1) {
            ::close(fd2);
            return;
        }
        if (const char* sni = SSL_get_servername(ssl2.get(), TLSEXT_NAMETYPE_host_name); sni != nullptr) {
            observed_sni = sni;
        }
        if (!ssl_read_exact(ssl2.get(), len_buf, 4)) { ::close(fd2); return; }
        startup_body.assign(read_int32(len_buf) - 4, '\0');
        if (!ssl_read_exact(ssl2.get(), startup_body.data(), startup_body.size()) ||
            !ssl_write_all(ssl2.get(), auth_ok)) {
            ::close(fd2);
            return;
        }
        SSL_shutdown(ssl2.get());
        ::close(fd2);

        // Conn 3: Plaintext reconnect on the SAME AsyncPostgresClient instance (verifies clear_tls())
        int fd3 = ::accept(listen_fd, nullptr, nullptr);
        if (fd3 < 0) return;
        if (!recv_plain(fd3, len_buf, 4)) { ::close(fd3); return; }
        startup_body.assign(read_int32(len_buf) - 4, '\0');
        if (!recv_plain(fd3, startup_body.data(), startup_body.size()) ||
            read_int32(startup_body.data()) != kProtocolVersion3) {
            ::close(fd3);
            return;
        }
        if (::send(fd3, auth_ok.data(), auth_ok.size(), 0) == static_cast<ssize_t>(auth_ok.size())) {
            char term[5]{};
            if (recv_plain(fd3, term, 5) && term[0] == 'X' && read_int32(term + 1) == 4U) {
                server_ok = true;
            }
        }
        ::close(fd3);
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    require(runtime.start().has_value(), "postgres TLS large runtime start failed");
    auto* scheduler = runtime.get_io_scheduler(0);
    auto join = runtime.spawn_io(run_tls_large_result_client_coro(scheduler, port, ca_path.string()));

    bool client_ok = false;
    if (join) {
        auto joined = join->join();
        client_ok = joined.has_value() && *joined;
    }
    runtime.stop();
    if (::shutdown(listen_fd, SHUT_RDWR) != 0 && errno != ENOTCONN) {
        server_ok = false;
    }
    require(::close(listen_fd) == 0, "postgres TLS close listen_fd failed");
    server_thread.join();

    require(client_ok && server_ok && observed_sni == "sni-only.example",
            "postgres >16 KB TLS / IP-SAN / kVerifyCa SNI / clear_tls reconnect check failed");
#endif
}

galay::kernel::Task<bool>
run_wrap_and_closed_handle_coro(galay::kernel::IOScheduler* scheduler,
                                int close_fd0,
                                int close_fd1,
                                uint16_t port)
{
    // Test close() when m_is_closed == true & socket handle is valid
    AsyncPostgresClient closed_client(scheduler);
    closed_client.socket() = galay::async::AsyncTcpSocket(::GHandle{.fd = close_fd0});
    if (!closed_client.socket().option().handle_non_block()) {
        co_return false;
    }
    closed_client.set_closed(true);
    auto cl_closed = co_await closed_client.close();
    if (!cl_closed || !cl_closed->has_value() ||
        closed_client.socket().handle() != ::GHandle::invalid()) {
        co_return false;
    }

    // Test wrapped ring buffer + reconnect after error
    AsyncPostgresConfig async_cfg = AsyncPostgresConfig::no_timeout();
    async_cfg.buffer_size = 4096;
    AsyncPostgresClient client(scheduler, async_cfg);
    PostgresConfig cfg = PostgresConfig::create("127.0.0.1", port, "pguser", "secret", "pgdb");
    cfg.ssl_mode = PostgresSslMode::kDisable;
    auto conn1 = co_await client.connect(cfg);
    if (!conn1 || !conn1->has_value()) {
        co_return false;
    }

    // Reactor has now flushed IORING_OP_CLOSE(close_fd0) while closed_client is still alive:
    // peer_probe must observe immediate EOF (0) with no Terminate ('X') bytes sent!
    char peer_probe[8]{};
    if (::recv(close_fd1, peer_probe, sizeof(peer_probe), MSG_DONTWAIT) != 0) {
        co_return false;
    }

    const size_t shift = client.ring_buffer().capacity() - 115;
    client.ring_buffer().produce(shift);
    client.ring_buffer().consume(shift);

    auto wrapped = co_await client.query("SELECT wrap_rows");
    if (!wrapped || !wrapped->has_value() ||
        wrapped->value().row_count() != 6 ||
        wrapped->value().row(0).get_string(0) != std::string(45, 'a') ||
        wrapped->value().row(5).get_string(0) != std::string(45, 'f')) {
        co_return false;
    }

    auto dropped = co_await client.ping();
    if (dropped.has_value() || !client.is_closed()) {
        co_return false;
    }

    auto conn2 = co_await client.connect(cfg);
    if (!conn2 || !conn2->has_value() || client.is_closed()) {
        co_return false;
    }
    auto cl2 = co_await client.close();
    co_return cl2.has_value() && cl2->has_value();
}

#if defined(GALAY_SSL_FEATURE_ENABLED)
galay::kernel::Task<void>
run_held_large_query_coro(
    AsyncPostgresClient* client,
    std::string sql,
    std::shared_ptr<galay::kernel::AsyncWaiter<
        std::expected<std::optional<PostgresResultSet>, PostgresError>>> waiter)
{
    waiter->notify(co_await client->query(sql));
}

galay::kernel::Task<bool>
run_tls_key_update_client_coro(galay::kernel::IOScheduler* scheduler,
                               uint16_t port,
                               std::string ca_file,
                               std::atomic<bool>* conflicts_checked)
{
    AsyncPostgresClient client(scheduler);
    PostgresConfig cfg = PostgresConfig::create("127.0.0.1", port, "pguser", "secret", "pgdb");
    cfg.ssl_mode = PostgresSslMode::kVerifyFull;
    cfg.ssl_ca_path = std::move(ca_file);
    cfg.ssl_server_name = "localhost";

    auto conn = co_await client.connect(cfg);
    if (!conn || !conn->has_value() || !client.is_tls_active()) {
        co_return false;
    }

    auto held_done = std::make_shared<
        galay::kernel::AsyncWaiter<std::expected<std::optional<PostgresResultSet>, PostgresError>>>();
    std::string large_sql = "SELECT '";
    large_sql.append(70000, 'P');
    large_sql.push_back('\'');

    if (!galay::kernel::schedule_task(
            scheduler,
            run_held_large_query_coro(&client, std::move(large_sql), held_done))) {
        co_return false;
    }
    co_yield true;

    // Conflicting query / prepare / pipeline while TLS query is in-flight:
    // SharedState MUST NOT call encrypt_outbound (SSL_write) prematurely!
    auto overlap_q = co_await client.query("SELECT overlap");
    auto overlap_prep = co_await client.prepare("s_overlap", "SELECT 1");
    const std::array<std::string_view, 1> pipe_sqls{"SELECT 1"};
    auto overlap_pipe = co_await client.pipeline(pipe_sqls);
    const bool conflicts_ok =
        !overlap_q.has_value() && overlap_q.error().type() == PostgresErrorType::kInternal &&
        !overlap_prep.has_value() && overlap_prep.error().type() == PostgresErrorType::kInternal &&
        !overlap_pipe.has_value() && overlap_pipe.error().type() == PostgresErrorType::kInternal &&
        !client.is_closed() && client.is_tls_active();
    conflicts_checked->store(true, std::memory_order_release);

    auto held_res = co_await held_done->wait();
    const bool held_ok = held_res.has_value() && held_res->has_value() &&
                         held_res->value().has_value() &&
                         held_res->value()->row_count() == 1 &&
                         held_res->value()->row(0).get_string(0) == "pg-ku-ready";

    auto ping_res = co_await client.ping();
    const bool ping_ok = ping_res.has_value() && ping_res->has_value();
    auto cl = co_await client.close();
    co_return conflicts_ok && held_ok && ping_ok && cl.has_value() && cl->has_value();
}
#endif

void test_tls_key_update_deferred_encrypt_close_and_wrap()
{
    // Part 1: close() when m_is_closed == true still closes m_socket without sending Terminate,
    // plus wrapped ring-buffer parsing + reconnect after error without EISCONN.
    {
        int close_fds[2]{-1, -1};
        require(::socketpair(AF_UNIX, SOCK_STREAM, 0, close_fds) == 0,
                "postgres close_fds socketpair failed");

        int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        require(listen_fd >= 0, "postgres wrap/reconnect listen socket failed");
        int opt = 1;
        require(::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) == 0,
                "postgres wrap/reconnect setsockopt failed");
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        require(::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 &&
                    ::listen(listen_fd, 4) == 0,
                "postgres wrap/reconnect bind/listen failed");
        socklen_t addr_len = sizeof(addr);
        require(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &addr_len) == 0,
                "postgres wrap/reconnect getsockname failed");
        const uint16_t port = ntohs(addr.sin_port);

        auto recv_startup_and_send_auth_ok = [](int fd) -> bool {
            char len_buf[4]{};
            if (::recv(fd, len_buf, 4, MSG_WAITALL) != 4) return false;
            const uint32_t len = read_int32(len_buf);
            if (len < 8) return false;
            std::string body(len - 4, '\0');
            if (::recv(fd, body.data(), body.size(), MSG_WAITALL) !=
                static_cast<ssize_t>(body.size())) {
                return false;
            }
            std::string auth_ok;
            auth_ok.push_back('R');
            write_int32(auth_ok, 8);
            write_int32(auth_ok, 0);
            auth_ok.push_back('Z');
            write_int32(auth_ok, 5);
            auth_ok.push_back('I');
            return ::send(fd, auth_ok.data(), auth_ok.size(), 0) ==
                   static_cast<ssize_t>(auth_ok.size());
        };

        auto recv_msg = [](int fd, char& out_type) -> bool {
            char hdr[5]{};
            if (::recv(fd, hdr, 5, MSG_WAITALL) != 5) return false;
            out_type = hdr[0];
            const uint32_t len = read_int32(hdr + 1);
            if (len < 4) return false;
            std::string body(len - 4, '\0');
            return body.empty() ||
                   ::recv(fd, body.data(), body.size(), MSG_WAITALL) ==
                       static_cast<ssize_t>(body.size());
        };

        bool plain_server_ok = false;
        std::thread plain_server([&] {
            int fd1 = ::accept(listen_fd, nullptr, nullptr);
            if (fd1 < 0) return;
            if (!recv_startup_and_send_auth_ok(fd1)) { ::close(fd1); return; }

            char msg_type = '\0';
            if (!recv_msg(fd1, msg_type) || msg_type != 'Q') { ::close(fd1); return; }

            // Multi-row response (~350 bytes) that wraps across 4096-byte ring buffer
            std::string reply;
            std::string row_desc;
            write_int16(row_desc, 1);
            append_c_string(row_desc, "col");
            write_int32(row_desc, 0);
            write_int16(row_desc, 0);
            write_int32(row_desc, 25);
            write_int16(row_desc, static_cast<uint16_t>(-1));
            write_int32(row_desc, static_cast<uint32_t>(-1));
            write_int16(row_desc, 0);
            reply.push_back('T');
            write_int32(reply, static_cast<uint32_t>(4 + row_desc.size()));
            reply.append(row_desc);

            for (int i = 0; i < 6; ++i) {
                const std::string cell(45, static_cast<char>('a' + i));
                std::string drow;
                write_int16(drow, 1);
                write_int32(drow, static_cast<uint32_t>(cell.size()));
                drow.append(cell);
                reply.push_back('D');
                write_int32(reply, static_cast<uint32_t>(4 + drow.size()));
                reply.append(drow);
            }
            reply.push_back('C');
            write_int32(reply, 4 + 9);
            reply.append("SELECT 6\0", 9);
            reply.push_back('Z');
            write_int32(reply, 5);
            reply.push_back('I');
            if (::send(fd1, reply.data(), reply.size(), 0) != static_cast<ssize_t>(reply.size())) {
                ::close(fd1);
                return;
            }
            // Abruptly close fd1 to trigger error on next ping()
            ::close(fd1);

            // Conn 2: reconnect on SAME AsyncPostgresClient after error without EISCONN
            int fd2 = ::accept(listen_fd, nullptr, nullptr);
            if (fd2 < 0) return;
            if (!recv_startup_and_send_auth_ok(fd2)) { ::close(fd2); return; }
            if (recv_msg(fd2, msg_type) && msg_type == 'X') {
                plain_server_ok = true;
            }
            ::close(fd2);
        });

        galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
            .io_scheduler_count(1)
            .parallel_scheduler_count(0)
            .build();
        require(runtime.start().has_value(), "postgres wrap/close runtime start failed");
        auto* scheduler = runtime.get_io_scheduler(0);
        auto join = runtime.spawn_io(
            run_wrap_and_closed_handle_coro(scheduler, close_fds[0], close_fds[1], port));

        bool plain_client_ok = false;
        if (join) {
            auto joined = join->join();
            plain_client_ok = joined.has_value() && *joined;
        }
        runtime.stop();
        if (::shutdown(listen_fd, SHUT_RDWR) != 0 && errno != ENOTCONN) {
            plain_server_ok = false;
        }
        require(::close(listen_fd) == 0, "postgres wrap/close close listen_fd failed");
        plain_server.join();
        require(::close(close_fds[1]) == 0, "postgres close_fds[1] close failed");
        require(plain_client_ok && plain_server_ok,
                "postgres closed-socket close() / wrapped ring-buffer / reconnect check failed");
    }

#if defined(GALAY_SSL_FEATURE_ENABLED)
    using PkeyCtxPtr = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;
    using PkeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
    using X509Ptr = std::unique_ptr<X509, decltype(&X509_free)>;
    using SslCtxPtr = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
    using SslPtr = std::unique_ptr<SSL, decltype(&SSL_free)>;

    PkeyCtxPtr kctx(EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr), &EVP_PKEY_CTX_free);
    require(kctx && EVP_PKEY_keygen_init(kctx.get()) > 0 &&
                EVP_PKEY_CTX_set_rsa_keygen_bits(kctx.get(), 2048) > 0,
            "postgres KeyUpdate TLS keygen init failed");
    EVP_PKEY* raw_key = nullptr;
    require(EVP_PKEY_keygen(kctx.get(), &raw_key) > 0 && raw_key != nullptr,
            "postgres KeyUpdate TLS keygen failed");
    PkeyPtr pkey(raw_key, &EVP_PKEY_free);

    X509Ptr cert(X509_new(), &X509_free);
    require(cert != nullptr, "postgres KeyUpdate TLS X509_new failed");
    X509_set_version(cert.get(), 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 3);
    X509_gmtime_adj(X509_get_notBefore(cert.get()), 0);
    X509_gmtime_adj(X509_get_notAfter(cert.get()), 86400);
    X509_set_pubkey(cert.get(), pkey.get());
    X509_NAME* name = X509_get_subject_name(cert.get());
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                               reinterpret_cast<const unsigned char*>("localhost"), -1, -1, 0);
    X509_set_issuer_name(cert.get(), name);
    X509V3_CTX v3ctx;
    X509V3_set_ctx_nodb(&v3ctx);
    X509V3_set_ctx(&v3ctx, cert.get(), cert.get(), nullptr, nullptr, 0);
    if (X509_EXTENSION* san = X509V3_EXT_conf_nid(nullptr, &v3ctx, NID_subject_alt_name,
                                                  "DNS:localhost,IP:127.0.0.1");
        san != nullptr) {
        X509_add_ext(cert.get(), san, -1);
        X509_EXTENSION_free(san);
    }
    require(X509_sign(cert.get(), pkey.get(), EVP_sha256()) > 0,
            "postgres KeyUpdate TLS cert sign failed");

    const auto ca_path = std::filesystem::temp_directory_path() /
                         ("galay_pg_tls_ku_ca_" + std::to_string(static_cast<long>(::getpid())) + ".pem");
    struct TempFileGuard {
        std::filesystem::path path;
        ~TempFileGuard() {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    } ca_guard{ca_path};
    {
        FILE* fp = std::fopen(ca_path.c_str(), "wb");
        require(fp != nullptr && PEM_write_X509(fp, cert.get()) == 1, "write postgres KU CA PEM failed");
        std::fclose(fp);
    }

    SslCtxPtr server_ctx(SSL_CTX_new(TLS_server_method()), &SSL_CTX_free);
    require(server_ctx != nullptr &&
                SSL_CTX_set_min_proto_version(server_ctx.get(), TLS1_3_VERSION) == 1 &&
                SSL_CTX_use_certificate(server_ctx.get(), cert.get()) == 1 &&
                SSL_CTX_use_PrivateKey(server_ctx.get(), pkey.get()) == 1,
            "postgres KeyUpdate server SSL_CTX init failed");

    int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    require(listen_fd >= 0, "postgres KeyUpdate listen socket failed");
    int opt = 1;
    require(::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) == 0,
            "postgres KeyUpdate setsockopt failed");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    require(::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 &&
                ::listen(listen_fd, 4) == 0,
            "postgres KeyUpdate bind/listen failed");
    socklen_t addr_len = sizeof(addr);
    require(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &addr_len) == 0,
            "postgres KeyUpdate getsockname failed");
    const uint16_t port = ntohs(addr.sin_port);

    std::atomic<bool> conflicts_checked{false};
    bool tls_server_ok = false;
    std::thread tls_server([&] {
        int cfd = ::accept(listen_fd, nullptr, nullptr);
        if (cfd < 0) return;

        char ssl_req_wire[8]{};
        const char accept_ssl = 'S';
        if (::recv(cfd, ssl_req_wire, 8, MSG_WAITALL) != 8 ||
            ::send(cfd, &accept_ssl, 1, 0) != 1) {
            ::close(cfd);
            return;
        }

        SslPtr ssl(SSL_new(server_ctx.get()), &SSL_free);
        if (!ssl || SSL_set_fd(ssl.get(), cfd) != 1 || SSL_accept(ssl.get()) != 1) {
            ::close(cfd);
            return;
        }

        auto ssl_read_exact = [&](char* buf, size_t n) -> bool {
            size_t got = 0;
            while (got < n) {
                const int r = SSL_read(ssl.get(), buf + got, static_cast<int>(n - got));
                if (r <= 0) return false;
                got += static_cast<size_t>(r);
            }
            return true;
        };
        auto ssl_write_all = [&](std::string_view data) -> bool {
            size_t sent = 0;
            while (sent < data.size()) {
                const int w = SSL_write(ssl.get(), data.data() + sent,
                                        static_cast<int>(data.size() - sent));
                if (w <= 0) return false;
                sent += static_cast<size_t>(w);
            }
            return true;
        };

        char len_buf[4]{};
        if (!ssl_read_exact(len_buf, 4)) { ::close(cfd); return; }
        std::string startup_body(read_int32(len_buf) - 4, '\0');
        if (!ssl_read_exact(startup_body.data(), startup_body.size())) { ::close(cfd); return; }

        std::string auth_ok;
        auth_ok.push_back('R');
        write_int32(auth_ok, 8);
        write_int32(auth_ok, 0);
        auth_ok.push_back('Z');
        write_int32(auth_ok, 5);
        auth_ok.push_back('I');
        if (!ssl_write_all(auth_ok)) { ::close(cfd); return; }

        // Read >64 KB Query ('Q')
        char q_hdr[5]{};
        if (!ssl_read_exact(q_hdr, 5) || q_hdr[0] != 'Q') { ::close(cfd); return; }
        const uint32_t q_len = read_int32(q_hdr + 1);
        std::string q_body(q_len - 4, '\0');
        if (!ssl_read_exact(q_body.data(), q_body.size()) || q_body.size() < 70000) {
            ::close(cfd);
            return;
        }

        for (int spin = 0; spin < 200 && !conflicts_checked.load(std::memory_order_acquire); ++spin) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }

        // Send TLS 1.3 KeyUpdate(REQUESTED) via SSL_do_handshake + RowDescription, then wait for client's KeyUpdate reply!
        if (SSL_key_update(ssl.get(), SSL_KEY_UPDATE_REQUESTED) != 1 ||
            SSL_do_handshake(ssl.get()) != 1) {
            ::close(cfd);
            return;
        }
        std::string row_desc_msg;
        std::string row_desc;
        write_int16(row_desc, 1);
        append_c_string(row_desc, "v");
        write_int32(row_desc, 0);
        write_int16(row_desc, 0);
        write_int32(row_desc, 25);
        write_int16(row_desc, static_cast<uint16_t>(-1));
        write_int32(row_desc, static_cast<uint32_t>(-1));
        write_int16(row_desc, 0);
        row_desc_msg.push_back('T');
        write_int32(row_desc_msg, static_cast<uint32_t>(4 + row_desc.size()));
        row_desc_msg.append(row_desc);
        if (!ssl_write_all(row_desc_msg)) {
            ::close(cfd);
            return;
        }

        pollfd pfd{.fd = cfd, .events = POLLIN, .revents = 0};
        if (::poll(&pfd, 1, 2000) <= 0 || (pfd.revents & POLLIN) == 0) {
            ::close(cfd);
            return;
        }

        std::string rest;
        std::string drow;
        write_int16(drow, 1);
        write_int32(drow, 11);
        drow.append("pg-ku-ready");
        rest.push_back('D');
        write_int32(rest, static_cast<uint32_t>(4 + drow.size()));
        rest.append(drow);
        rest.push_back('C');
        write_int32(rest, 4 + 9);
        rest.append("SELECT 1\0", 9);
        rest.push_back('Z');
        write_int32(rest, 5);
        rest.push_back('I');
        if (!ssl_write_all(rest)) {
            ::close(cfd);
            return;
        }

        // Read follow-up ping ("SELECT 1") encrypted under rotated client traffic secret
        if (!ssl_read_exact(q_hdr, 5) || q_hdr[0] != 'Q') { ::close(cfd); return; }
        std::string ping_body(read_int32(q_hdr + 1) - 4, '\0');
        if (!ssl_read_exact(ping_body.data(), ping_body.size())) { ::close(cfd); return; }
        if (!ssl_write_all(row_desc_msg + rest)) { ::close(cfd); return; }

        char term[5]{};
        if (ssl_read_exact(term, 5) && term[0] == 'X' && read_int32(term + 1) == 4U) {
            tls_server_ok = true;
        }
        SSL_shutdown(ssl.get());
        ::close(cfd);
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    require(runtime.start().has_value(), "postgres KeyUpdate runtime start failed");
    auto* scheduler = runtime.get_io_scheduler(0);
    auto join = runtime.spawn_io(
        run_tls_key_update_client_coro(scheduler, port, ca_path.string(), &conflicts_checked));

    bool tls_client_ok = false;
    if (join) {
        auto joined = join->join();
        tls_client_ok = joined.has_value() && *joined;
    }
    runtime.stop();
    if (::shutdown(listen_fd, SHUT_RDWR) != 0 && errno != ENOTCONN) {
        tls_server_ok = false;
    }
    require(::close(listen_fd) == 0, "postgres KeyUpdate close listen_fd failed");
    tls_server.join();
    require(tls_client_ok && tls_server_ok,
            "postgres TLS 1.3 KeyUpdate / >64KB / deferred encrypt conflict check failed");
#endif
}

#if defined(GALAY_SSL_FEATURE_ENABLED)
galay::kernel::Task<bool>
run_tls_disconnect_direct_reconnect_coro(galay::kernel::IOScheduler* sched,
                                         uint16_t target_port,
                                         std::string ca_file)
{
    AsyncPostgresClient client(sched);

    PostgresConfig tls_cfg = PostgresConfig::create("127.0.0.1", target_port, "pguser", "secret", "pgdb");
    tls_cfg.ssl_mode = PostgresSslMode::kVerifyFull;
    tls_cfg.ssl_ca_path = ca_file;
    tls_cfg.ssl_server_name = "localhost";

    PostgresConfig plain_cfg = PostgresConfig::create("127.0.0.1", target_port, "pguser", "secret", "pgdb");
    plain_cfg.ssl_mode = PostgresSslMode::kDisable;

    // 1) Initial TLS connect -> peer disconnects during ping
    auto conn1 = co_await client.connect(tls_cfg);
    if (!conn1 || !conn1->has_value() || !client.is_tls_active() || client.is_closed()) {
        co_return false;
    }
    auto drop1 = co_await client.ping();
    if (drop1.has_value()) {
        co_return false;
    }

    // 2) Direct TLS-to-TLS reconnect WITHOUT calling close()
    auto conn2 = co_await client.connect(tls_cfg);
    if (!conn2 || !conn2->has_value() || !client.is_tls_active() || client.is_closed()) {
        co_return false;
    }
    auto ping2 = co_await client.ping();
    if (!ping2 || !ping2->has_value() || client.is_closed()) {
        co_return false;
    }
    auto drop2 = co_await client.ping();
    if (drop2.has_value()) {
        co_return false;
    }

    // 3) Direct TLS-to-plaintext reconnect WITHOUT calling close()
    auto conn3 = co_await client.connect(plain_cfg);
    if (!conn3 || !conn3->has_value() || client.is_tls_active() || client.is_closed()) {
        co_return false;
    }
    auto ping3 = co_await client.ping();
    if (!ping3 || !ping3->has_value() || client.is_closed()) {
        co_return false;
    }

    auto cl = co_await client.close();
    co_return cl.has_value() && cl->has_value();
}
#endif

void test_tls_disconnect_direct_reconnect_without_close()
{
#if defined(GALAY_SSL_FEATURE_ENABLED)
    using PkeyCtxPtr = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;
    using PkeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
    using X509Ptr = std::unique_ptr<X509, decltype(&X509_free)>;
    using SslCtxPtr = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
    using SslPtr = std::unique_ptr<SSL, decltype(&SSL_free)>;

    PkeyCtxPtr kctx(EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr), &EVP_PKEY_CTX_free);
    require(kctx && EVP_PKEY_keygen_init(kctx.get()) > 0 &&
                EVP_PKEY_CTX_set_rsa_keygen_bits(kctx.get(), 2048) > 0,
            "postgres R4-03 TLS keygen init failed");
    EVP_PKEY* raw_key = nullptr;
    require(EVP_PKEY_keygen(kctx.get(), &raw_key) > 0 && raw_key != nullptr,
            "postgres R4-03 TLS keygen failed");
    PkeyPtr pkey(raw_key, &EVP_PKEY_free);

    X509Ptr cert(X509_new(), &X509_free);
    require(cert != nullptr, "postgres R4-03 X509_new failed");
    X509_set_version(cert.get(), 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 403);
    X509_gmtime_adj(X509_get_notBefore(cert.get()), 0);
    X509_gmtime_adj(X509_get_notAfter(cert.get()), 86400);
    X509_set_pubkey(cert.get(), pkey.get());
    X509_NAME* name = X509_get_subject_name(cert.get());
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                               reinterpret_cast<const unsigned char*>("localhost"), -1, -1, 0);
    X509_set_issuer_name(cert.get(), name);
    X509V3_CTX v3ctx;
    X509V3_set_ctx_nodb(&v3ctx);
    X509V3_set_ctx(&v3ctx, cert.get(), cert.get(), nullptr, nullptr, 0);
    if (X509_EXTENSION* san = X509V3_EXT_conf_nid(nullptr, &v3ctx, NID_subject_alt_name,
                                                  "DNS:localhost,IP:127.0.0.1");
        san != nullptr) {
        X509_add_ext(cert.get(), san, -1);
        X509_EXTENSION_free(san);
    }
    require(X509_sign(cert.get(), pkey.get(), EVP_sha256()) > 0, "postgres R4-03 cert sign failed");

    const auto ca_path = std::filesystem::temp_directory_path() /
                         ("galay_pg_r4_03_ca_" + std::to_string(static_cast<long>(::getpid())) + ".pem");
    struct TempFileGuard {
        std::filesystem::path path;
        ~TempFileGuard() {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    } ca_guard{ca_path};
    {
        FILE* fp = std::fopen(ca_path.c_str(), "wb");
        require(fp != nullptr && PEM_write_X509(fp, cert.get()) == 1, "write postgres R4-03 CA PEM failed");
        std::fclose(fp);
    }

    SslCtxPtr server_ctx(SSL_CTX_new(TLS_server_method()), &SSL_CTX_free);
    require(server_ctx != nullptr &&
                SSL_CTX_use_certificate(server_ctx.get(), cert.get()) == 1 &&
                SSL_CTX_use_PrivateKey(server_ctx.get(), pkey.get()) == 1,
            "postgres R4-03 server SSL_CTX init failed");

    int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    require(listen_fd >= 0, "postgres R4-03 listen socket failed");
    int opt = 1;
    require(::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) == 0,
            "postgres R4-03 setsockopt failed");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    require(::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 &&
                ::listen(listen_fd, 8) == 0,
            "postgres R4-03 bind/listen failed");
    socklen_t addr_len = sizeof(addr);
    require(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &addr_len) == 0,
            "postgres R4-03 getsockname failed");
    const uint16_t port = ntohs(addr.sin_port);

    auto make_auth_ok = []() {
        std::string out;
        out.push_back('R');
        write_int32(out, 8);
        write_int32(out, 0);
        out.push_back('Z');
        write_int32(out, 5);
        out.push_back('I');
        return out;
    };
    auto make_ping_reply = []() {
        std::string out;
        out.push_back('C');
        write_int32(out, 4 + 9);
        out.append("SELECT 1\0", 9);
        out.push_back('Z');
        write_int32(out, 5);
        out.push_back('I');
        return out;
    };
    auto recv_plain = [](int fd, char* buf, size_t n) -> bool {
        size_t got = 0;
        while (got < n) {
            const ssize_t r = ::recv(fd, buf + got, n - got, 0);
            if (r <= 0) return false;
            got += static_cast<size_t>(r);
        }
        return true;
    };
    auto send_plain = [](int fd, std::string_view data) -> bool {
        size_t sent = 0;
        while (sent < data.size()) {
            const ssize_t w = ::send(fd, data.data() + sent, data.size() - sent, 0);
            if (w <= 0) return false;
            sent += static_cast<size_t>(w);
        }
        return true;
    };

    const std::string auth_ok = make_auth_ok();
    const std::string ping_reply = make_ping_reply();

    bool server_ok = false;
    std::thread server_thread([&] {
        // Session 1: TLS connect -> receive ping -> abrupt disconnect
        {
            int fd = ::accept(listen_fd, nullptr, nullptr);
            if (fd < 0) return;
            char ssl_req[8]{};
            if (!recv_plain(fd, ssl_req, 8) ||
                read_int32(ssl_req) != 8U ||
                read_int32(ssl_req + 4) != kSslRequestCode) {
                ::close(fd);
                return;
            }
            const char accept_ssl = 'S';
            if (!send_plain(fd, std::string_view(&accept_ssl, 1))) {
                ::close(fd);
                return;
            }
            SslPtr ssl(SSL_new(server_ctx.get()), &SSL_free);
            if (!ssl || SSL_set_fd(ssl.get(), fd) != 1 || SSL_accept(ssl.get()) != 1) {
                ::close(fd);
                return;
            }
            auto ssl_read_exact = [&](char* buf, size_t n) -> bool {
                size_t got = 0;
                while (got < n) {
                    const int r = SSL_read(ssl.get(), buf + got, static_cast<int>(n - got));
                    if (r <= 0) return false;
                    got += static_cast<size_t>(r);
                }
                return true;
            };
            auto ssl_write_all = [&](std::string_view data) -> bool {
                size_t sent = 0;
                while (sent < data.size()) {
                    const int w = SSL_write(ssl.get(), data.data() + sent, static_cast<int>(data.size() - sent));
                    if (w <= 0) return false;
                    sent += static_cast<size_t>(w);
                }
                return true;
            };
            char len_buf[4]{};
            if (!ssl_read_exact(len_buf, 4)) {
                ::close(fd);
                return;
            }
            const uint32_t startup_len = read_int32(len_buf);
            if (startup_len < 8 || startup_len > 4096) {
                ::close(fd);
                return;
            }
            std::string startup_body(startup_len - 4, '\0');
            if (!ssl_read_exact(startup_body.data(), startup_body.size()) ||
                read_int32(startup_body.data()) != kProtocolVersion3 ||
                !ssl_write_all(auth_ok)) {
                ::close(fd);
                return;
            }
            char q_hdr[5]{};
            if (!ssl_read_exact(q_hdr, 5) || q_hdr[0] != 'Q') {
                ::close(fd);
                return;
            }
            const uint32_t q_len = read_int32(q_hdr + 1);
            std::string q_body(q_len - 4, '\0');
            if (!ssl_read_exact(q_body.data(), q_body.size())) {
                ::close(fd);
                return;
            }
            // Abruptly close TLS connection without answering ping
            SSL_shutdown(ssl.get());
            ::close(fd);
        }

        // Session 2: Direct TLS-to-TLS reconnect (without client.close()) -> 1st ping OK, 2nd ping drops
        {
            int fd = ::accept(listen_fd, nullptr, nullptr);
            if (fd < 0) return;
            char ssl_req[8]{};
            if (!recv_plain(fd, ssl_req, 8) ||
                read_int32(ssl_req) != 8U ||
                read_int32(ssl_req + 4) != kSslRequestCode) {
                ::close(fd);
                return;
            }
            const char accept_ssl = 'S';
            if (!send_plain(fd, std::string_view(&accept_ssl, 1))) {
                ::close(fd);
                return;
            }
            SslPtr ssl(SSL_new(server_ctx.get()), &SSL_free);
            if (!ssl || SSL_set_fd(ssl.get(), fd) != 1 || SSL_accept(ssl.get()) != 1) {
                ::close(fd);
                return;
            }
            auto ssl_read_exact = [&](char* buf, size_t n) -> bool {
                size_t got = 0;
                while (got < n) {
                    const int r = SSL_read(ssl.get(), buf + got, static_cast<int>(n - got));
                    if (r <= 0) return false;
                    got += static_cast<size_t>(r);
                }
                return true;
            };
            auto ssl_write_all = [&](std::string_view data) -> bool {
                size_t sent = 0;
                while (sent < data.size()) {
                    const int w = SSL_write(ssl.get(), data.data() + sent, static_cast<int>(data.size() - sent));
                    if (w <= 0) return false;
                    sent += static_cast<size_t>(w);
                }
                return true;
            };
            char len_buf[4]{};
            if (!ssl_read_exact(len_buf, 4)) {
                ::close(fd);
                return;
            }
            const uint32_t startup_len = read_int32(len_buf);
            if (startup_len < 8 || startup_len > 4096) {
                ::close(fd);
                return;
            }
            std::string startup_body(startup_len - 4, '\0');
            if (!ssl_read_exact(startup_body.data(), startup_body.size()) ||
                read_int32(startup_body.data()) != kProtocolVersion3 ||
                !ssl_write_all(auth_ok)) {
                ::close(fd);
                return;
            }
            for (int i = 0; i < 2; ++i) {
                char q_hdr[5]{};
                if (!ssl_read_exact(q_hdr, 5) || q_hdr[0] != 'Q') {
                    ::close(fd);
                    return;
                }
                const uint32_t q_len = read_int32(q_hdr + 1);
                std::string q_body(q_len - 4, '\0');
                if (!ssl_read_exact(q_body.data(), q_body.size())) {
                    ::close(fd);
                    return;
                }
                if (i == 0 && !ssl_write_all(ping_reply)) {
                    ::close(fd);
                    return;
                }
            }
            SSL_shutdown(ssl.get());
            ::close(fd);
        }

        // Session 3: Direct TLS-to-plaintext reconnect (without client.close())
        {
            int fd = ::accept(listen_fd, nullptr, nullptr);
            if (fd < 0) return;
            char len_buf[4]{};
            if (!recv_plain(fd, len_buf, 4)) {
                ::close(fd);
                return;
            }
            const uint32_t startup_len = read_int32(len_buf);
            if (startup_len < 8 || startup_len > 4096) {
                ::close(fd);
                return;
            }
            std::string startup_body(startup_len - 4, '\0');
            if (!recv_plain(fd, startup_body.data(), startup_body.size()) ||
                read_int32(startup_body.data()) != kProtocolVersion3 ||
                !send_plain(fd, auth_ok)) {
                ::close(fd);
                return;
            }
            char q_hdr[5]{};
            if (!recv_plain(fd, q_hdr, 5) || q_hdr[0] != 'Q') {
                ::close(fd);
                return;
            }
            const uint32_t q_len = read_int32(q_hdr + 1);
            std::string q_body(q_len - 4, '\0');
            if (!recv_plain(fd, q_body.data(), q_body.size()) ||
                q_body != std::string("SELECT 1\0", 9) ||
                !send_plain(fd, ping_reply)) {
                ::close(fd);
                return;
            }
            char term[5]{};
            if (recv_plain(fd, term, 5) && term[0] == 'X' && read_int32(term + 1) == 4U) {
                server_ok = true;
            }
            ::close(fd);
        }
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    require(runtime.start().has_value(), "postgres R4-03 runtime start failed");
    auto* scheduler = runtime.get_io_scheduler(0);
    auto join = runtime.spawn_io(
        run_tls_disconnect_direct_reconnect_coro(scheduler, port, ca_path.string()));

    bool client_ok = false;
    if (join) {
        auto joined = join->join();
        client_ok = joined.has_value() && *joined;
    }
    runtime.stop();
    server_thread.join();
    ::close(listen_fd);

    require(client_ok && server_ok, "postgres R4-03 TLS disconnect direct reconnect failed");
#endif
}

void test_encoded_batch_move_and_batch_view_validation()
{
    // PG-10: moved-from PostgresEncodedBatch resets expected_ready and invalidates_prepared_cache
    PostgresCommandBuilder b;
    b.append_parse("s1", "SELECT 1");
    b.append_sync();
    PostgresEncodedBatch batch = b.release();
    require(batch.expected_ready == 1 && batch.invalidates_prepared_cache,
            "initial PostgresEncodedBatch metadata mismatch");
    PostgresEncodedBatch moved_ctor(std::move(batch));
    require(batch.expected_ready == 0 && !batch.invalidates_prepared_cache && batch.encoded.empty(),
            "moved-from PostgresEncodedBatch must reset scalar fields");
    require(moved_ctor.expected_ready == 1 && moved_ctor.invalidates_prepared_cache,
            "move-constructed PostgresEncodedBatch lost metadata");
    PostgresEncodedBatch moved_assign;
    moved_assign = std::move(moved_ctor);
    require(moved_ctor.expected_ready == 0 && !moved_ctor.invalidates_prepared_cache,
            "move-assigned-from PostgresEncodedBatch must reset scalar fields");

    // PG-09: max_packet_size = SIZE_MAX no overflow, Raw tag inference, invalid frame rejection
    AsyncPostgresConfig cfg = AsyncPostgresConfig::no_timeout();
    cfg.max_packet_size = std::numeric_limits<size_t>::max();
    AsyncPostgresClient client(nullptr, cfg);
    client.set_closed(false);

    PostgresEncoder enc;
    const std::string q_frame = enc.encode_query("SELECT 1");
    const std::string sync_frame = enc.encode_sync();
    const std::string term_frame = enc.encode_terminate();
    const std::string pwd_frame = enc.encode_password_message("secret");
    const std::string close_portal = enc.encode_close_portal("p1");

    // Valid Raw Query with max_packet_size == SIZE_MAX
    std::array<PostgresCommandView, 1> raw_q{PostgresCommandView{q_frame, PostgresCommandKind::Raw}};
    require(!client.batch(raw_q).is_invalid(),
            "Raw Query view with SIZE_MAX max_packet_size must be accepted");

    // Valid Raw ClosePortal + Raw Sync
    std::array<PostgresCommandView, 2> raw_cp{
        PostgresCommandView{close_portal, PostgresCommandKind::Raw},
        PostgresCommandView{sync_frame, PostgresCommandKind::Raw}};
    require(!client.batch(raw_cp).is_invalid(),
            "Raw ClosePortal + Sync must be accepted");

    // Reject Terminate ('X') and Password ('p')
    std::array<PostgresCommandView, 1> bad_term{
        PostgresCommandView{term_frame, PostgresCommandKind::Raw}};
    require(client.batch(bad_term).is_invalid(), "Terminate frame in batch must be rejected");
    std::array<PostgresCommandView, 1> bad_pwd{
        PostgresCommandView{pwd_frame, PostgresCommandKind::Raw}};
    require(client.batch(bad_pwd).is_invalid(), "Password frame in batch must be rejected");

    // Reject mismatched kind vs wire tag
    std::array<PostgresCommandView, 1> bad_kind{
        PostgresCommandView{q_frame, PostgresCommandKind::Sync}};
    require(client.batch(bad_kind).is_invalid(), "Mismatched command kind must be rejected");

    // Reject truncated frame and concatenated multi-frame view
    std::string truncated = q_frame.substr(0, q_frame.size() - 1);
    std::array<PostgresCommandView, 1> bad_trunc{
        PostgresCommandView{truncated, PostgresCommandKind::Query}};
    require(client.batch(bad_trunc).is_invalid(), "Truncated frame in batch must be rejected");

    std::string concat = q_frame + q_frame;
    std::array<PostgresCommandView, 1> bad_concat{
        PostgresCommandView{concat, PostgresCommandKind::Query}};
    require(client.batch(bad_concat).is_invalid(), "Concatenated multi-frame view must be rejected");
}

galay::kernel::Task<bool>
run_close_prepared_preserves_other_coro(galay::kernel::IOScheduler* scheduler, int fd)
{
    AsyncPostgresClient client(scheduler);
    client.socket() = galay::async::AsyncTcpSocket(::GHandle{.fd = fd});
    if (!client.socket().option().handle_non_block()) {
        co_return false;
    }
    client.set_closed(false);

    auto p1 = co_await client.prepare("s1", "SELECT 1");
    auto p2 = co_await client.prepare("s2", "SELECT 2");
    if (!p1 || !p1->has_value() || !p2 || !p2->has_value() ||
        client.find_prepared_fields("s1") == nullptr ||
        client.find_prepared_fields("s2") == nullptr) {
        co_return false;
    }

    // PG-12: close_prepared("s1") must erase only "s1" and preserve cached metadata for "s2"
    auto cl1 = co_await client.close_prepared("s1");
    if (!cl1 || !cl1->has_value() ||
        client.find_prepared_fields("s1") != nullptr ||
        client.find_prepared_fields("s2") == nullptr) {
        co_return false;
    }

    // ClosePortal in batch() must preserve cached statement metadata for "s2"
    PostgresEncoder enc;
    const std::string close_portal = enc.encode_close_portal("p1");
    const std::string sync_frame = enc.encode_sync();
    std::array<PostgresCommandView, 2> cp_batch{
        PostgresCommandView{close_portal, PostgresCommandKind::Close},
        PostgresCommandView{sync_frame, PostgresCommandKind::Sync}};
    auto cp_res = co_await client.batch(cp_batch);
    if (!cp_res || !cp_res->has_value() || client.find_prepared_fields("s2") == nullptr) {
        co_return false;
    }

    // CloseStatement in general batch() clears prepared cache
    const std::string close_stmt = enc.encode_close_statement("s2");
    std::array<PostgresCommandView, 2> cs_batch{
        PostgresCommandView{close_stmt, PostgresCommandKind::Close},
        PostgresCommandView{sync_frame, PostgresCommandKind::Sync}};
    auto cs_res = co_await client.batch(cs_batch);
    if (!cs_res || !cs_res->has_value() || client.find_prepared_fields("s2") != nullptr) {
        co_return false;
    }

    auto cl = co_await client.close();
    co_return cl.has_value() && (cl->has_value() || client.is_closed());
}

void test_close_prepared_preserves_other_cached_statements()
{
    int fds[2]{-1, -1};
    require(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair failed");

    bool server_ok = true;
    std::thread server_thread([fd = fds[1], &server_ok]() {
        auto read_exact = [fd](char* dst, size_t n) -> bool {
            size_t got = 0;
            while (got < n) {
                const ssize_t r = ::recv(fd, dst + got, n - got, 0);
                if (r <= 0) return false;
                got += static_cast<size_t>(r);
            }
            return true;
        };
        auto send_all = [fd](const std::string& data) -> bool {
            size_t sent = 0;
            while (sent < data.size()) {
                const ssize_t w = ::send(fd, data.data() + sent, data.size() - sent, 0);
                if (w <= 0) return false;
                sent += static_cast<size_t>(w);
            }
            return true;
        };
        auto make_row_desc = []() {
            std::string body;
            write_int16(body, 1);
            body.append("c1");
            body.push_back(' ');
            write_int32(body, 0);
            write_int16(body, 1);
            write_int32(body, 23);
            write_int16(body, 4);
            write_int32(body, static_cast<uint32_t>(-1));
            write_int16(body, 0);
            return build_frame(kMsgRowDescription, body);
        };

        bool saw_parse = false;
        bool saw_close = false;
        while (true) {
            char hdr[5]{};
            if (!read_exact(hdr, 5)) {
                break;
            }
            const uint32_t len = read_int32(hdr + 1);
            std::string payload(len - 4, ' ');
            if (!payload.empty() && !read_exact(payload.data(), payload.size())) {
                server_ok = false;
                return;
            }
            if (hdr[0] == kMsgTerminate) {
                break;
            }
            if (hdr[0] == kMsgParse) {
                saw_parse = true;
            } else if (hdr[0] == kMsgClose) {
                saw_close = true;
            } else if (hdr[0] == kMsgSync) {
                std::string reply;
                if (saw_parse) {
                    reply += build_frame(kMsgParseComplete, {});
                    std::string pdesc;
                    write_int16(pdesc, 0);
                    reply += build_frame(kMsgParameterDescription, pdesc);
                    reply += make_row_desc();
                    saw_parse = false;
                } else if (saw_close) {
                    reply += build_frame(kMsgCloseComplete, {});
                    saw_close = false;
                }
                reply += build_frame(kMsgReadyForQuery, std::string(1, 'I'));
                if (!send_all(reply)) {
                    server_ok = false;
                    return;
                }
            }
        }
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    require(runtime.start().has_value(), "close_prepared runtime start failed");
    auto* scheduler = runtime.get_io_scheduler(0);
    auto join = runtime.spawn_io(run_close_prepared_preserves_other_coro(scheduler, fds[0]));
    bool client_ok = false;
    if (join) {
        auto joined = join->join();
        client_ok = joined.has_value() && *joined;
    }
    runtime.stop();
    server_thread.join();
    ::close(fds[1]);
    require(client_ok && server_ok, "PG-12 close_prepared metadata preservation failed");
}

#if defined(GALAY_SSL_FEATURE_ENABLED)
galay::kernel::Task<bool>
run_tls_sni_fallback_client_coro(galay::kernel::IOScheduler* sched,
                                 uint16_t target_port,
                                 std::string ca_file)
{
    AsyncPostgresClient client(sched);
    struct Case
    {
        const char* host;
        PostgresSslMode mode;
    };
    const std::array<Case, 4> cases{{
        {"localhost", PostgresSslMode::kPrefer},
        {"localhost.", PostgresSslMode::kRequire},
        {"localhost", PostgresSslMode::kVerifyCa},
        {"127.0.0.1", PostgresSslMode::kRequire},
    }};
    for (const auto& tc : cases) {
        PostgresConfig cfg = PostgresConfig::create(tc.host, target_port, "pguser", "secret", "pgdb");
        cfg.ssl_mode = tc.mode;
        if (tc.mode == PostgresSslMode::kVerifyCa) {
            cfg.ssl_ca_path = ca_file;
        }
        auto conn = co_await client.connect(cfg);
        if (!conn || !conn->has_value() || !client.is_tls_active()) {
            co_return false;
        }
        auto cl = co_await client.close();
        if (!cl || !cl->has_value()) {
            co_return false;
        }
    }
    co_return true;
}

void test_tls_sni_fallback_across_modes()
{
    using PkeyCtxPtr = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;
    using PkeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
    using X509Ptr = std::unique_ptr<X509, decltype(&X509_free)>;
    using SslCtxPtr = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
    using SslPtr = std::unique_ptr<SSL, decltype(&SSL_free)>;

    PkeyCtxPtr kctx(EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr), &EVP_PKEY_CTX_free);
    require(kctx != nullptr && EVP_PKEY_keygen_init(kctx.get()) == 1 &&
                EVP_PKEY_CTX_set_rsa_keygen_bits(kctx.get(), 2048) == 1,
            "OpenSSL RSA keygen init failed");
    EVP_PKEY* raw_key = nullptr;
    require(EVP_PKEY_keygen(kctx.get(), &raw_key) == 1 && raw_key != nullptr,
            "OpenSSL RSA keygen failed");
    PkeyPtr pkey(raw_key, &EVP_PKEY_free);

    X509Ptr cert(X509_new(), &X509_free);
    require(cert != nullptr, "X509_new failed");
    X509_set_version(cert.get(), 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 21);
    X509_gmtime_adj(X509_get_notBefore(cert.get()), -60);
    X509_gmtime_adj(X509_get_notAfter(cert.get()), 3600);
    X509_set_pubkey(cert.get(), pkey.get());
    X509_NAME* name = X509_get_subject_name(cert.get());
    X509_NAME_add_entry_by_txt(
        name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("mock-pg-ca"), -1, -1, 0);
    X509_set_issuer_name(cert.get(), name);
    require(X509_sign(cert.get(), pkey.get(), EVP_sha256()) > 0, "X509_sign failed");

    const auto tmp_dir = std::filesystem::temp_directory_path();
    const auto ca_path = tmp_dir / ("galay_pg_sni_ca_" + std::to_string(::getpid()) + ".pem");
    {
        FILE* fp = std::fopen(ca_path.c_str(), "wb");
        require(fp != nullptr && PEM_write_X509(fp, cert.get()) == 1, "write SNI CA PEM failed");
        std::fclose(fp);
    }
    struct FileCleanup
    {
        std::filesystem::path path;
        ~FileCleanup() noexcept
        {
            std::error_code ec;
            std::filesystem::remove(path, ec);
        }
    } cleanup{ca_path};

    SslCtxPtr server_ctx(SSL_CTX_new(TLS_server_method()), &SSL_CTX_free);
    require(server_ctx != nullptr &&
                SSL_CTX_use_certificate(server_ctx.get(), cert.get()) == 1 &&
                SSL_CTX_use_PrivateKey(server_ctx.get(), pkey.get()) == 1,
            "SSL_CTX setup failed");

    int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    require(listen_fd >= 0, "listen socket failed");
    int opt = 1;
    (void)::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    require(::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 &&
                ::listen(listen_fd, 8) == 0,
            "bind/listen failed");
    socklen_t addr_len = sizeof(addr);
    require(::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &addr_len) == 0,
            "getsockname failed");
    const uint16_t port = ntohs(addr.sin_port);

    std::vector<std::string> observed_sni;
    bool server_ok = true;
    std::thread server_thread([listen_fd, ctx = server_ctx.get(), &observed_sni, &server_ok]() {
        for (int i = 0; i < 4; ++i) {
            int cfd = ::accept(listen_fd, nullptr, nullptr);
            if (cfd < 0) {
                server_ok = false;
                return;
            }
            char ssl_req[8]{};
            size_t got = 0;
            while (got < sizeof(ssl_req)) {
                const ssize_t r = ::recv(cfd, ssl_req + got, sizeof(ssl_req) - got, 0);
                if (r <= 0) {
                    ::close(cfd);
                    server_ok = false;
                    return;
                }
                got += static_cast<size_t>(r);
            }
            const char yes = 'S';
            if (::send(cfd, &yes, 1, 0) != 1) {
                ::close(cfd);
                server_ok = false;
                return;
            }
            SslPtr ssl(SSL_new(ctx), &SSL_free);
            SSL_set_fd(ssl.get(), cfd);
            if (SSL_accept(ssl.get()) != 1) {
                ::close(cfd);
                server_ok = false;
                return;
            }
            const char* sni = SSL_get_servername(ssl.get(), TLSEXT_NAMETYPE_host_name);
            observed_sni.emplace_back(sni != nullptr ? sni : "");

            char len_buf[4]{};
            size_t read_n = 0;
            while (read_n < 4) {
                const int r = SSL_read(ssl.get(), len_buf + read_n, static_cast<int>(4 - read_n));
                if (r <= 0) break;
                read_n += static_cast<size_t>(r);
            }
            if (read_n == 4) {
                const uint32_t slen = read_int32(len_buf);
                std::string body(slen - 4, ' ');
                size_t b = 0;
                while (b < body.size()) {
                    const int r = SSL_read(ssl.get(), body.data() + b, static_cast<int>(body.size() - b));
                    if (r <= 0) break;
                    b += static_cast<size_t>(r);
                }
                std::string ok_payload(4, ' ');
                std::string reply = build_frame(kMsgAuthentication, ok_payload) +
                                    build_frame(kMsgReadyForQuery, std::string(1, 'I'));
                SSL_write(ssl.get(), reply.data(), static_cast<int>(reply.size()));
                char term[5]{};
                (void)SSL_read(ssl.get(), term, 5);
            }
            SSL_shutdown(ssl.get());
            ::close(cfd);
        }
    });

    galay::kernel::Runtime runtime = galay::kernel::RuntimeBuilder()
        .io_scheduler_count(1)
        .parallel_scheduler_count(0)
        .build();
    require(runtime.start().has_value(), "SNI fallback runtime start failed");
    auto* scheduler = runtime.get_io_scheduler(0);
    auto join = runtime.spawn_io(
        run_tls_sni_fallback_client_coro(scheduler, port, ca_path.string()));
    bool client_ok = false;
    if (join) {
        auto joined = join->join();
        client_ok = joined.has_value() && *joined;
    }
    runtime.stop();
    server_thread.join();
    ::close(listen_fd);

    require(client_ok && server_ok, "PG-07 TLS SNI fallback test failed");
    require(observed_sni.size() == 4 &&
                observed_sni[0] == "localhost" &&
                observed_sni[1] == "localhost" &&
                observed_sni[2] == "localhost" &&
                observed_sni[3].empty(),
            "PG-07 observed TLS SNI mismatch across modes");
}
#endif

} // namespace

int main()
{
    test_big_endian_helpers_and_c_string();
    test_message_extraction_boundaries();
    test_startup_and_frontend_encoders();
    test_authentication_and_error_parsing();
    test_rows_and_metadata_parsing();
    test_completion_and_session_metadata();
    test_extended_query_codec();
    test_extended_query_wire_vectors_and_boundaries();
    test_command_builder_boundaries();
    test_async_with_transaction_commit_and_rollback();
    test_ssl_request_codec_and_async_tls_upgrade();
    test_prepared_cache_and_transaction_guard_state();
    test_tls_large_result_ip_san_and_reconnect_clear_tls();
    test_tls_key_update_deferred_encrypt_close_and_wrap();
    test_tls_disconnect_direct_reconnect_without_close();
    test_encoded_batch_move_and_batch_view_validation();
    test_close_prepared_preserves_other_cached_statements();
#if defined(GALAY_SSL_FEATURE_ENABLED)
    test_tls_sni_fallback_across_modes();
#endif
    return EXIT_SUCCESS;
}
