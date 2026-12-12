/**
 * @file toml.hpp
 * @brief TOML 配置文件解析器
 * @author galay-utils
 * @version 1.0.0
 *
 * @details 轻量级 TOML 解析器，支持键值对、[section] 头、点分键名、
 *          字符串、布尔值、数字和数组。不实现 TOML 的数组表、
 *          多行字符串、日期等高级特性。
 */

#ifndef GALAY_UTILS_PARSER_TOML_HPP
#define GALAY_UTILS_PARSER_TOML_HPP

#include "detail.hpp"
#include "parser_base.hpp"
#include <cctype>
#include <unordered_map>
#include <unordered_set>

namespace galay::utils {

/**
 * @brief 轻量级 TOML 配置文件解析器
 * @details 支持键值对、[section] 头、点分键名、字符串、布尔值、数字和数组。
 *          不支持 TOML 的数组表、多行字符串、日期等高级特性。
 */
class TomlParser : public ParserBase {
public:
    TomlParser() = default;
    TomlParser(TomlParser&&) noexcept = default;
    TomlParser& operator=(TomlParser&&) noexcept = default;

    /**
     * @brief 显式克隆 TOML 解析状态
     * @return 独立 TomlParser 副本
     */
    [[nodiscard]] TomlParser clone() const {
        TomlParser copy;
        copy.m_values = m_values;
        copy.m_arrays = m_arrays;
        copy.m_sections = m_sections;
        copy.m_last_error = m_last_error;
        return copy;
    }

    bool parse_file(const std::string& path) override {
        return parse_file_content(path);
    }

    bool parse_string(const std::string& content) override {
        m_values.clear();
        m_arrays.clear();
        m_sections.clear();
        m_last_error.clear();
        std::string current_section;
        std::string pending_array_key;
        std::string pending_array_section;
        std::string pending_array_value;
        int pending_array_line = 0;
        bool has_pending_array = false;

        std::istringstream input(content);
        std::string line;
        int line_num = 0;

        while (std::getline(input, line)) {
            ++line_num;
            line = strip_toml_inline_comment(line);

            if (has_pending_array) {
                if (!line.empty()) {
                    pending_array_value += " ";
                    pending_array_value += line;
                    if (has_closed_array_value(pending_array_value)) {
                        if (!store_value(pending_array_section, pending_array_key, pending_array_value, pending_array_line)) {
                            return false;
                        }
                        has_pending_array = false;
                        pending_array_key.clear();
                        pending_array_section.clear();
                        pending_array_value.clear();
                        pending_array_line = 0;
                    }
                }
                continue;
            }

            if (line.empty()) {
                continue;
            }

            if (line.front() == '[' && line.back() == ']') {
                if (line.length() < 3 || line[1] == '[' || line[line.length() - 2] == ']') {
                    m_last_error = "Unsupported TOML table line " + std::to_string(line_num) + ": " + line;
                    return false;
                }
                current_section = parser_detail::trim(line.substr(1, line.length() - 2));
                if (!is_valid_key(current_section)) {
                    m_last_error = "Invalid TOML section at line " + std::to_string(line_num);
                    return false;
                }
                if (m_sections.find(current_section) != m_sections.end()) {
                    m_last_error = "Duplicate TOML section at line " + std::to_string(line_num) + ": " + current_section;
                    return false;
                }
                if (has_key_conflict(current_section)) {
                    m_last_error = "TOML section conflicts with key at line " + std::to_string(line_num) + ": " + current_section;
                    return false;
                }
                m_sections.insert(current_section);
                continue;
            }

            auto equal_pos = line.find('=');
            if (equal_pos == std::string::npos) {
                m_last_error = "Invalid TOML line " + std::to_string(line_num) + ": " + line;
                return false;
            }

            std::string key = parser_detail::trim(line.substr(0, equal_pos));
            std::string raw_value = parser_detail::trim(line.substr(equal_pos + 1));
            if (key.empty()) {
                m_last_error = "Empty TOML key at line " + std::to_string(line_num);
                return false;
            }
            if (!is_valid_key(key)) {
                m_last_error = "Invalid TOML key at line " + std::to_string(line_num) + ": " + key;
                return false;
            }

            if (!raw_value.empty() && raw_value.front() == '[' && !has_closed_array_value(raw_value)) {
                pending_array_key = key;
                pending_array_section = current_section;
                pending_array_value = raw_value;
                pending_array_line = line_num;
                has_pending_array = true;
                continue;
            }

            if (!store_value(current_section, key, raw_value, line_num)) {
                return false;
            }
        }

        if (has_pending_array) {
            m_last_error = "Invalid TOML array at line " + std::to_string(pending_array_line);
            return false;
        }

        return true;
    }

    std::optional<std::string> get_value(const std::string& key) const override {
        auto iter = m_values.find(key);
        if (iter != m_values.end()) {
            return iter->second;
        }
        return std::nullopt;
    }

    bool has_key(const std::string& key) const override {
        return m_values.find(key) != m_values.end();
    }

    std::vector<std::string> get_keys() const override {
        std::vector<std::string> keys;
        keys.reserve(m_values.size());
        for (const auto& entry : m_values) {
            keys.push_back(entry.first);
        }
        return keys;
    }

    std::vector<std::string> get_array(const std::string& key) const {
        auto array_iter = m_arrays.find(key);
        if (array_iter != m_arrays.end()) {
            return array_iter->second;
        }

        auto value = get_value(key);
        if (!value) {
            return {};
        }
        return parser_detail::split_comma_separated(*value);
    }

private:
    TomlParser(const TomlParser&) = delete;
    TomlParser& operator=(const TomlParser&) = delete;

    bool store_value(const std::string& current_section, const std::string& key, const std::string& raw_value, int line_num) {
        std::vector<std::string> array_items;
        bool is_array = !raw_value.empty() && raw_value.front() == '[';
        std::string value = normalize_value(raw_value, line_num, is_array ? &array_items : nullptr);
        if (!m_last_error.empty()) {
            return false;
        }

        std::string full_key = current_section.empty() ? key : current_section + "." + key;
        if (m_values.find(full_key) != m_values.end()) {
            m_last_error = "Duplicate TOML key at line " + std::to_string(line_num) + ": " + full_key;
            return false;
        }
        if (has_key_conflict(full_key)) {
            m_last_error = "TOML key conflicts with existing key at line " + std::to_string(line_num) + ": " + full_key;
            return false;
        }
        m_values[full_key] = value;
        if (is_array) {
            m_arrays[full_key] = std::move(array_items);
        }
        return true;
    }

    std::string normalize_value(const std::string& raw_value, int line_num, std::vector<std::string>* array_items) {
        if (raw_value.empty()) {
            m_last_error = "Empty TOML value at line " + std::to_string(line_num);
            return {};
        }

        if (raw_value.front() == '[') {
            if (raw_value.back() != ']') {
                m_last_error = "Invalid TOML array at line " + std::to_string(line_num);
                return {};
            }
            std::string array_body = raw_value.substr(1, raw_value.length() - 2);
            if (parser_detail::trim(array_body).empty()) {
                if (array_items != nullptr) {
                    array_items->clear();
                }
                return {};
            }
            if (has_nested_array(array_body)) {
                m_last_error = "Unsupported nested TOML array at line " + std::to_string(line_num);
                return {};
            }
            auto items = split_toml_array_items(array_body);
            if (!items.empty() && items.back().empty() && parser_detail::trim(array_body).back() == ',') {
                items.pop_back();
            }
            ScalarKind array_kind = ScalarKind::Unknown;
            std::string result;
            for (size_t index = 0; index < items.size(); ++index) {
                ScalarKind item_kind = scalar_kind(items[index]);
                if (item_kind == ScalarKind::Invalid) {
                    m_last_error = "Invalid TOML array item at line " + std::to_string(line_num);
                    return {};
                }
                if (array_kind == ScalarKind::Unknown) {
                    array_kind = item_kind;
                } else if (array_kind != item_kind) {
                    m_last_error = "Mixed TOML array item types at line " + std::to_string(line_num);
                    return {};
                }
                if (index > 0) {
                    result += ",";
                }
                std::string normalized_item = normalize_scalar(items[index], line_num);
                if (!m_last_error.empty()) {
                    return {};
                }
                result += normalized_item;
                if (array_items != nullptr) {
                    array_items->push_back(std::move(normalized_item));
                }
            }
            return result;
        }

        return normalize_scalar(raw_value, line_num);
    }

    std::string normalize_scalar(const std::string& raw_value, int line_num) {
        std::string value = parser_detail::trim(raw_value);
        if (value.empty()) {
            m_last_error = "Empty TOML scalar at line " + std::to_string(line_num);
            return {};
        }
        if (value.front() == '"' || value.front() == '\'') {
            if (!is_terminal_quoted_toml_string(value)) {
                m_last_error = "Unterminated TOML string at line " + std::to_string(line_num);
                return {};
            }
            if (value.front() == '"' && !has_valid_escapes(value)) {
                m_last_error = "Invalid TOML escape at line " + std::to_string(line_num);
                return {};
            }
            if (!has_valid_toml_string_quotes(value)) {
                m_last_error = "Invalid TOML string at line " + std::to_string(line_num);
                return {};
            }
            return unquote_toml_string(value);
        }
        if (value.front() == '{' || value.back() == '}') {
            m_last_error = "Unsupported TOML inline table at line " + std::to_string(line_num);
            return {};
        }
        if (value.find('"') != std::string::npos || value.find('\'') != std::string::npos) {
            m_last_error = "Invalid TOML string at line " + std::to_string(line_num);
            return {};
        }
        if (value == "true" || value == "false" || is_number(value)) {
            return value;
        }
        m_last_error = "Unsupported TOML scalar at line " + std::to_string(line_num) + ": " + value;
        return {};
    }

    enum class ScalarKind {
        Unknown,
        String,
        Bool,
        Number,
        Invalid
    };

    ScalarKind scalar_kind(const std::string& raw_value) const {
        std::string value = parser_detail::trim(raw_value);
        if (value.empty() || value.front() == '[' || value.front() == '{' || value.back() == '}') {
            return ScalarKind::Invalid;
        }
        if (value.front() == '"' || value.front() == '\'') {
            if (!is_terminal_quoted_toml_string(value)) {
                return ScalarKind::Invalid;
            }
            if (value.front() == '"' && !has_valid_escapes(value)) {
                return ScalarKind::Invalid;
            }
            if (!has_valid_toml_string_quotes(value)) {
                return ScalarKind::Invalid;
            }
            return ScalarKind::String;
        }
        if (value.find('"') != std::string::npos || value.find('\'') != std::string::npos) {
            return ScalarKind::Invalid;
        }
        if (value == "true" || value == "false") {
            return ScalarKind::Bool;
        }
        if (is_number(value)) {
            return ScalarKind::Number;
        }
        return ScalarKind::Invalid;
    }

    static bool is_valid_key(const std::string& key) {
        if (key.empty() || key.front() == '.' || key.back() == '.') {
            return false;
        }

        bool previous_dot = false;
        for (char character : key) {
            if (character == '.') {
                if (previous_dot) {
                    return false;
                }
                previous_dot = true;
                continue;
            }

            previous_dot = false;
            unsigned char byte = static_cast<unsigned char>(character);
            if (!std::isalnum(byte) && character != '_' && character != '-') {
                return false;
            }
        }
        return true;
    }

    static bool is_number(const std::string& value) {
        size_t index = 0;
        if (value[index] == '+' || value[index] == '-') {
            ++index;
        }
        if (index >= value.length()) {
            return false;
        }
        if (index + 1 < value.length() && value[index] == '0' && std::isdigit(static_cast<unsigned char>(value[index + 1]))) {
            return false;
        }

        bool has_digit = false;
        while (index < value.length() && std::isdigit(static_cast<unsigned char>(value[index]))) {
            has_digit = true;
            ++index;
        }

        if (index < value.length() && value[index] == '.') {
            ++index;
            bool has_fraction_digit = false;
            while (index < value.length() && std::isdigit(static_cast<unsigned char>(value[index]))) {
                has_fraction_digit = true;
                ++index;
            }
            if (!has_fraction_digit) {
                return false;
            }
        }

        return has_digit && index == value.length();
    }

    static std::string strip_toml_inline_comment(const std::string& text) {
        bool in_single_quote = false;
        bool in_double_quote = false;
        bool escaped = false;

        for (size_t index = 0; index < text.length(); ++index) {
            char character = text[index];

            if (in_double_quote && escaped) {
                escaped = false;
                continue;
            }
            if (in_double_quote && character == '\\') {
                escaped = true;
                continue;
            }
            if (character == '\'' && !in_double_quote) {
                in_single_quote = !in_single_quote;
                continue;
            }
            if (character == '"' && !in_single_quote) {
                in_double_quote = !in_double_quote;
                continue;
            }
            if (character == '#' && !in_single_quote && !in_double_quote) {
                return parser_detail::trim(text.substr(0, index));
            }
        }

        return parser_detail::trim(text);
    }

    static std::vector<std::string> split_toml_array_items(const std::string& text) {
        if (parser_detail::trim(text).empty()) {
            return {};
        }

        std::vector<std::string> result;
        std::string item;
        bool in_single_quote = false;
        bool in_double_quote = false;
        bool escaped = false;

        for (char character : text) {
            if (in_double_quote && escaped) {
                item += character;
                escaped = false;
                continue;
            }
            if (in_double_quote && character == '\\') {
                item += character;
                escaped = true;
                continue;
            }
            if (character == '\'' && !in_double_quote) {
                in_single_quote = !in_single_quote;
                item += character;
                continue;
            }
            if (character == '"' && !in_single_quote) {
                in_double_quote = !in_double_quote;
                item += character;
                continue;
            }
            if (character == ',' && !in_single_quote && !in_double_quote) {
                result.push_back(parser_detail::trim(item));
                item.clear();
                continue;
            }

            item += character;
        }

        result.push_back(parser_detail::trim(item));
        return result;
    }

    static bool is_terminal_quoted_toml_string(const std::string& value) {
        if (value.length() < 2 || (value.front() != '"' && value.front() != '\'') || value.back() != value.front()) {
            return false;
        }
        if (value.front() == '\'') {
            return true;
        }

        size_t slash_count = 0;
        for (size_t index = value.length() - 2; index > 0 && value[index] == '\\'; --index) {
            ++slash_count;
        }
        return slash_count % 2 == 0;
    }

    static bool has_valid_toml_string_quotes(const std::string& value) {
        char quote = value.front();
        if (quote == '\'') {
            for (size_t index = 1; index + 1 < value.length(); ++index) {
                if (value[index] == '\'') {
                    return false;
                }
            }
            return true;
        }

        bool escaped = false;
        for (size_t index = 1; index + 1 < value.length(); ++index) {
            if (escaped) {
                escaped = false;
                continue;
            }
            if (value[index] == '\\') {
                escaped = true;
                continue;
            }
            if (value[index] == '"') {
                return false;
            }
        }
        return !escaped;
    }

    static std::string unquote_toml_string(const std::string& value) {
        if (value.front() == '\'') {
            return value.substr(1, value.length() - 2);
        }
        return decode_toml_basic_escapes(value.substr(1, value.length() - 2));
    }

    static bool parse_hex_codepoint(const std::string& value,
                                    size_t start,
                                    size_t count,
                                    uint32_t& codepoint) noexcept {
        if (start + count > value.length()) {
            return false;
        }
        uint32_t acc = 0;
        for (size_t i = 0; i < count; ++i) {
            const unsigned char ch = static_cast<unsigned char>(value[start + i]);
            uint32_t digit = 0;
            if (ch >= '0' && ch <= '9') {
                digit = static_cast<uint32_t>(ch - '0');
            } else if (ch >= 'a' && ch <= 'f') {
                digit = static_cast<uint32_t>(ch - 'a' + 10);
            } else if (ch >= 'A' && ch <= 'F') {
                digit = static_cast<uint32_t>(ch - 'A' + 10);
            } else {
                return false;
            }
            acc = (acc << 4U) | digit;
        }
        if (acc > 0x10FFFFU || (acc >= 0xD800U && acc <= 0xDFFFU)) {
            return false;
        }
        codepoint = acc;
        return true;
    }

    static void append_utf8_codepoint(std::string& out, uint32_t cp) {
        if (cp <= 0x7FU) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FFU) {
            out.push_back(static_cast<char>(0xC0U | (cp >> 6U)));
            out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
        } else if (cp <= 0xFFFFU) {
            out.push_back(static_cast<char>(0xE0U | (cp >> 12U)));
            out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
            out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
        } else {
            out.push_back(static_cast<char>(0xF0U | (cp >> 18U)));
            out.push_back(static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)));
            out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
            out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
        }
    }

    static std::string decode_toml_basic_escapes(const std::string& text) {
        std::string result;
        result.reserve(text.length());
        for (size_t index = 0; index < text.length(); ++index) {
            if (text[index] != '\\' || index + 1 >= text.length()) {
                result.push_back(text[index]);
                continue;
            }
            const char escaped = text[++index];
            switch (escaped) {
                case 'b': result.push_back('\b'); break;
                case 't': result.push_back('\t'); break;
                case 'n': result.push_back('\n'); break;
                case 'f': result.push_back('\f'); break;
                case 'r': result.push_back('\r'); break;
                case '"': result.push_back('"'); break;
                case '\\': result.push_back('\\'); break;
                case 'u': {
                    uint32_t cp = 0;
                    if (parse_hex_codepoint(text, index + 1, 4, cp)) {
                        append_utf8_codepoint(result, cp);
                        index += 4;
                    }
                    break;
                }
                case 'U': {
                    uint32_t cp = 0;
                    if (parse_hex_codepoint(text, index + 1, 8, cp)) {
                        append_utf8_codepoint(result, cp);
                        index += 8;
                    }
                    break;
                }
                default:
                    result.push_back('\\');
                    result.push_back(escaped);
                    break;
            }
        }
        return result;
    }

    static bool has_valid_escapes(const std::string& value) {
        for (size_t index = 1; index + 1 < value.length(); ++index) {
            if (value[index] != '\\') {
                continue;
            }

            char escaped = value[++index];
            switch (escaped) {
                case 'b':
                case 't':
                case 'n':
                case 'f':
                case 'r':
                case '"':
                case '\\':
                    break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!has_hex_digits(value, index + 1, 4) ||
                        !parse_hex_codepoint(value, index + 1, 4, cp)) {
                        return false;
                    }
                    index += 4;
                    break;
                }
                case 'U': {
                    uint32_t cp = 0;
                    if (!has_hex_digits(value, index + 1, 8) ||
                        !parse_hex_codepoint(value, index + 1, 8, cp)) {
                        return false;
                    }
                    index += 8;
                    break;
                }
                default:
                    return false;
            }
        }
        return true;
    }

    static bool has_hex_digits(const std::string& value, size_t start, size_t count) {
        if (start + count > value.length() - 1) {
            return false;
        }
        for (size_t index = start; index < start + count; ++index) {
            if (!std::isxdigit(static_cast<unsigned char>(value[index]))) {
                return false;
            }
        }
        return true;
    }

    static bool has_closed_array_value(const std::string& raw_value) {
        std::string value = parser_detail::trim(raw_value);
        if (value.empty() || value.front() != '[') {
            return true;
        }

        int depth = 0;
        bool in_single_quote = false;
        bool in_double_quote = false;
        bool escaped = false;

        for (char character : value) {
            if (in_double_quote && escaped) {
                escaped = false;
                continue;
            }
            if (in_double_quote && character == '\\') {
                escaped = true;
                continue;
            }
            if (character == '\'' && !in_double_quote) {
                in_single_quote = !in_single_quote;
                continue;
            }
            if (character == '"' && !in_single_quote) {
                in_double_quote = !in_double_quote;
                continue;
            }
            if (in_single_quote || in_double_quote) {
                continue;
            }
            if (character == '[') {
                ++depth;
                continue;
            }
            if (character == ']') {
                --depth;
                if (depth <= 0) {
                    return true;
                }
            }
        }

        return false;
    }

    bool has_key_conflict(const std::string& key) const {
        for (const auto& entry : m_values) {
            const std::string& existing_key = entry.first;
            if (existing_key == key) {
                return true;
            }
            if (existing_key.length() > key.length() &&
                existing_key.compare(0, key.length(), key) == 0 &&
                existing_key[key.length()] == '.') {
                return true;
            }
            if (key.length() > existing_key.length() &&
                key.compare(0, existing_key.length(), existing_key) == 0 &&
                key[existing_key.length()] == '.') {
                return true;
            }
        }
        return false;
    }

    static bool has_nested_array(const std::string& value) {
        bool in_single_quote = false;
        bool in_double_quote = false;
        bool escaped = false;
        for (char character : value) {
            if (in_double_quote && escaped) {
                escaped = false;
                continue;
            }
            if (in_double_quote && character == '\\') {
                escaped = true;
                continue;
            }
            if (character == '\'' && !in_double_quote) {
                in_single_quote = !in_single_quote;
                continue;
            }
            if (character == '"' && !in_single_quote) {
                in_double_quote = !in_double_quote;
                continue;
            }
            if ((character == '[' || character == ']') && !in_single_quote && !in_double_quote) {
                return true;
            }
        }
        if (in_single_quote || in_double_quote) {
            return true;
        }
        return false;
    }

    std::unordered_map<std::string, std::string> m_values;
    std::unordered_map<std::string, std::vector<std::string>> m_arrays;
    std::unordered_set<std::string> m_sections;
};

} // namespace galay::utils

#endif // GALAY_UTILS_PARSER_TOML_HPP
