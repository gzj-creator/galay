#include "mongo_protocol.h"
#include "crc32c.h"
#include "../base/wire_codec.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <new>
#include <utility>
#include <vector>

namespace galay::mongo::protocol
{

namespace
{

std::expected<void, std::string> finalize_op_msg_frame(std::string& out,
                                                       size_t base,
                                                       int32_t request_id,
                                                       int32_t flags)
{
    const bool has_checksum =
        (static_cast<uint32_t>(flags) & static_cast<uint32_t>(kOpMsgFlagChecksumPresent)) != 0;
    const size_t body_len = out.size() - base;
    const size_t checksum_bytes = has_checksum ? 4u : 0u;
    if (body_len > static_cast<size_t>(std::numeric_limits<int32_t>::max()) - checksum_bytes) {
        out.resize(base);
        return std::unexpected("OP_MSG exceeds maximum int32 length");
    }

    const int32_t total_len = static_cast<int32_t>(body_len + checksum_bytes);
    galay::mongo::detail::write_int32_le_at(out, base + 0, total_len);
    galay::mongo::detail::write_int32_le_at(out, base + 4, request_id);
    galay::mongo::detail::write_int32_le_at(out, base + 8, 0); // responseTo for request
    galay::mongo::detail::write_int32_le_at(out, base + 12, kMongoOpMsg);

    if (has_checksum) {
        const uint32_t checksum = detail::crc32c(out.data() + base, body_len);
        galay::mongo::detail::append_uint32_le(out, checksum);
    }
    return {};
}

void reserve_additional_geometric(std::string& out, size_t additional)
{
    const size_t needed = out.size() + additional;
    if (needed <= out.capacity()) {
        return;
    }
    const size_t doubled = out.capacity() > (std::numeric_limits<size_t>::max() / 2)
        ? std::numeric_limits<size_t>::max()
        : out.capacity() * 2;
    out.reserve(std::max({needed, doubled, size_t{128}}));
}

template <typename BodyAppender>
std::expected<void, std::string> append_op_msg_frame_with_body(std::string& out,
                                                               int32_t request_id,
                                                               int32_t flags,
                                                               size_t extra_reserve,
                                                               BodyAppender&& append_body)
{
    const size_t base = out.size();
    try {
        if ((static_cast<uint32_t>(flags) & kOpMsgRequiredUnknownFlagsMask) != 0) {
            return std::unexpected("Unsupported required OP_MSG flags");
        }

        reserve_additional_geometric(out, extra_reserve);
        out.resize(base + 16, '\0');

        galay::mongo::detail::append_int32_le(out, flags);
        out.push_back(static_cast<char>(0));
        auto body_appended = append_body(out);
        if (!body_appended) {
            out.resize(base);
            return std::unexpected(body_appended.error());
        }

        return finalize_op_msg_frame(out, base, request_id, flags);
    } catch (const std::bad_alloc&) {
        out.resize(base);
        return std::unexpected(galay::mongo::detail::make_oom_error_string());
    } catch (const std::exception& e) {
        out.resize(base);
        return std::unexpected(galay::mongo::detail::make_exception_error_string(e));
    } catch (...) {
        out.resize(base);
        return std::unexpected(galay::mongo::detail::make_unknown_error_string());
    }
}

} // namespace

MongoMessage MongoMessage::clone() const
{
    MongoMessage copy;
    copy.header = header;
    copy.body = body.clone();
    copy.flags = flags;
    return copy;
}

std::expected<std::string, std::string> MongoProtocol::encode_op_msg(int32_t request_id,
                                                                   const MongoDocument& body,
                                                                   int32_t flags)
{
    try {
        std::string out;
        auto appended = append_op_msg(out, request_id, body, flags);
        if (!appended) {
            return std::unexpected(appended.error());
        }
        return out;
    } catch (const std::bad_alloc&) {
        return std::unexpected(galay::mongo::detail::make_oom_error_string());
    } catch (const std::exception& e) {
        return std::unexpected(galay::mongo::detail::make_exception_error_string(e));
    } catch (...) {
        return std::unexpected(galay::mongo::detail::make_unknown_error_string());
    }
}

std::expected<void, std::string> MongoProtocol::append_op_msg(std::string& out,
                                                            int32_t request_id,
                                                            const MongoDocument& body,
                                                            int32_t flags)
{
    return append_op_msg_frame_with_body(
        out,
        request_id,
        flags,
        16 + 4 + 1 + 64 + 4,
        [&body](std::string& buffer) {
            return BsonCodec::append_document(buffer, body);
        });
}

std::expected<void, std::string> MongoProtocol::append_op_msg_with_database(std::string& out,
                                                                        int32_t request_id,
                                                                        const MongoDocument& body,
                                                                        std::string_view database,
                                                                        int32_t flags)
{
    return append_op_msg_frame_with_body(
        out,
        request_id,
        flags,
        16 + 4 + 1 + 64 + database.size() + 4,
        [&body, database](std::string& buffer) {
            return BsonCodec::append_document_with_database(buffer, body, database);
        });
}

std::expected<MongoMessage, MongoError> MongoProtocol::decode_message(const char* data, size_t len)
{
    try {
        if (data == nullptr || len < 16) {
            return std::unexpected(MongoError(MongoErrorType::kProtocol, "Mongo message too short"));
        }

        MongoMessage message;
        message.header.message_length = galay::mongo::detail::read_int32_le(data + 0);
        message.header.request_id = galay::mongo::detail::read_int32_le(data + 4);
        message.header.response_to = galay::mongo::detail::read_int32_le(data + 8);
        message.header.op_code = galay::mongo::detail::read_int32_le(data + 12);

        if (message.header.message_length < 21) {
            return std::unexpected(MongoError(MongoErrorType::kProtocol, "Invalid Mongo message length"));
        }

        if (static_cast<size_t>(message.header.message_length) > len) {
            return std::unexpected(MongoError(MongoErrorType::kProtocol, "Incomplete Mongo message"));
        }

        if (message.header.op_code == kMongoOpCompressed) {
            return std::unexpected(MongoError(MongoErrorType::kUnsupported,
                                              "OP_COMPRESSED is not supported"));
        }

        if (message.header.op_code != kMongoOpMsg) {
            return std::unexpected(MongoError(MongoErrorType::kProtocol,
                                              "Unsupported Mongo opCode: " +
                                              std::to_string(message.header.op_code)));
        }

        size_t pos = 16;
        message.flags = galay::mongo::detail::read_int32_le(data + pos);
        pos += 4;

        const uint32_t flag_bits = static_cast<uint32_t>(message.flags);
        if ((flag_bits & kOpMsgRequiredUnknownFlagsMask) != 0) {
            return std::unexpected(MongoError(MongoErrorType::kProtocol,
                                              "Unsupported required OP_MSG flags"));
        }

        const size_t message_size = static_cast<size_t>(message.header.message_length);
        const bool has_checksum =
            (flag_bits & static_cast<uint32_t>(kOpMsgFlagChecksumPresent)) != 0;
        if (has_checksum) {
            if (message_size < 25) {
                return std::unexpected(MongoError(MongoErrorType::kProtocol,
                                                  "OP_MSG checksum missing"));
            }

            const uint32_t expected_checksum = galay::mongo::detail::read_uint32_le(data + message_size - 4);
            const uint32_t actual_checksum = detail::crc32c(data, message_size - 4);
            if (actual_checksum != expected_checksum) {
                return std::unexpected(MongoError(MongoErrorType::kProtocol,
                                                  "OP_MSG checksum mismatch"));
            }
        }

        const size_t parseable_end = has_checksum ? (message_size - 4) : message_size;
        bool body_found = false;
        std::vector<std::pair<std::string, MongoArray>> doc_sequences;

        while (pos < parseable_end) {
            const auto section_kind = static_cast<uint8_t>(data[pos++]);

            if (section_kind == 0) {
                if (body_found) {
                    return std::unexpected(MongoError(MongoErrorType::kProtocol,
                                                      "Duplicate OP_MSG body(section 0)"));
                }
                size_t consumed = 0;
                auto document_or_err = BsonCodec::decode_document(
                    data + pos,
                    parseable_end - pos,
                    consumed);
                if (!document_or_err) {
                    return std::unexpected(MongoError(MongoErrorType::kProtocol,
                                                      "Failed to decode OP_MSG body: " +
                                                      document_or_err.error()));
                }
                message.body = std::move(document_or_err.value());
                pos += consumed;
                body_found = true;
                continue;
            }

            if (section_kind == 1) {
                if (pos + 4 > parseable_end) {
                    return std::unexpected(MongoError(MongoErrorType::kProtocol,
                                                      "Invalid OP_MSG section(1) header"));
                }

                const int32_t section_size = galay::mongo::detail::read_int32_le(data + pos);
                if (section_size <= 4) {
                    return std::unexpected(MongoError(MongoErrorType::kProtocol,
                                                      "Invalid OP_MSG section(1) size"));
                }

                if (pos + static_cast<size_t>(section_size) > parseable_end) {
                    return std::unexpected(MongoError(MongoErrorType::kProtocol,
                                                      "Incomplete OP_MSG section(1)"));
                }

                const size_t section_end = pos + static_cast<size_t>(section_size);
                size_t seq_pos = pos + 4;
                const void* ident_end_ptr =
                    std::memchr(data + seq_pos, '\0', section_end - seq_pos);
                if (ident_end_ptr == nullptr) {
                    return std::unexpected(MongoError(MongoErrorType::kProtocol,
                                                      "Unterminated OP_MSG section(1) identifier"));
                }
                const size_t ident_end =
                    static_cast<size_t>(static_cast<const char*>(ident_end_ptr) - data);
                if (ident_end == seq_pos) {
                    return std::unexpected(MongoError(MongoErrorType::kProtocol,
                                                      "Empty OP_MSG section(1) identifier"));
                }
                std::string identifier(data + seq_pos, ident_end - seq_pos);
                seq_pos = ident_end + 1;

                for (const auto& [existing_identifier, _] : doc_sequences) {
                    if (existing_identifier == identifier) {
                        return std::unexpected(MongoError(
                            MongoErrorType::kProtocol,
                            "Duplicate OP_MSG section(1) identifier: " + identifier));
                    }
                }

                MongoArray sequence_docs;
                while (seq_pos < section_end) {
                    size_t doc_consumed = 0;
                    auto seq_doc = BsonCodec::decode_document(
                        data + seq_pos,
                        section_end - seq_pos,
                        doc_consumed);
                    if (!seq_doc || doc_consumed == 0) {
                        return std::unexpected(MongoError(
                            MongoErrorType::kProtocol,
                            "Failed to decode OP_MSG section(1) document: " +
                                (seq_doc ? std::string("zero consumed bytes") : seq_doc.error())));
                    }
                    sequence_docs.append(MongoValue(std::move(*seq_doc)));
                    seq_pos += doc_consumed;
                }
                if (seq_pos != section_end) {
                    return std::unexpected(MongoError(MongoErrorType::kProtocol,
                                                      "OP_MSG section(1) boundary mismatch"));
                }

                doc_sequences.emplace_back(std::move(identifier), std::move(sequence_docs));
                pos = section_end;
                continue;
            }

            return std::unexpected(MongoError(MongoErrorType::kProtocol,
                                              "Unknown OP_MSG section kind: " +
                                              std::to_string(section_kind)));
        }

        if (!body_found) {
            return std::unexpected(MongoError(MongoErrorType::kProtocol,
                                              "OP_MSG body(section 0) missing"));
        }

        for (auto& [identifier, seq_docs] : doc_sequences) {
            if (message.body.has(identifier)) {
                return std::unexpected(MongoError(
                    MongoErrorType::kProtocol,
                    "OP_MSG section(1) identifier conflicts with section(0) field: " + identifier));
            }
            message.body.append(std::move(identifier), MongoValue(std::move(seq_docs)));
        }

        return std::move(message);
    } catch (const std::bad_alloc&) {
        return std::unexpected(galay::mongo::detail::make_oom_mongo_error());
    } catch (const std::exception& e) {
        return std::unexpected(galay::mongo::detail::make_exception_mongo_error(e));
    } catch (...) {
        return std::unexpected(galay::mongo::detail::make_unknown_mongo_error());
    }
}

std::expected<MongoMessage, MongoError>
MongoProtocol::extract_message(const char* data, size_t len, size_t& consumed)
{
    try {
        if (data == nullptr || len < 4) {
            return std::unexpected(MongoError(MongoErrorType::kProtocol, "Mongo message header incomplete"));
        }

        const int32_t message_length = galay::mongo::detail::read_int32_le(data);
        if (message_length < 16) {
            return std::unexpected(MongoError(MongoErrorType::kProtocol, "Invalid Mongo message length"));
        }

        const size_t frame_len = static_cast<size_t>(message_length);
        if (frame_len > len) {
            return std::unexpected(MongoError(MongoErrorType::kProtocol, "Incomplete Mongo message"));
        }

        auto decoded = decode_message(data, frame_len);
        if (!decoded) {
            return decoded;
        }
        consumed = frame_len;
        return decoded;
    } catch (const std::bad_alloc&) {
        return std::unexpected(galay::mongo::detail::make_oom_mongo_error());
    } catch (const std::exception& e) {
        return std::unexpected(galay::mongo::detail::make_exception_mongo_error(e));
    } catch (...) {
        return std::unexpected(galay::mongo::detail::make_unknown_mongo_error());
    }
}

} // namespace galay::mongo::protocol
