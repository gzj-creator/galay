/**
 * @file error.hpp
 * @brief 命令行解析错误类型
 * @author galay-utils
 * @version 1.0.0
 *
 * @details 命令行解析全部通过返回值传播错误，不使用异常。
 *          `CliErrorCode::kHelpRequested` 与 `CliErrorCode::kVersionRequested`
 *          表示用户主动请求帮助/版本，属于正常终止而非失败。
 */

#ifndef GALAY_UTILS_APP_ERROR_HPP
#define GALAY_UTILS_APP_ERROR_HPP

#include <string>
#include <utility>

namespace galay::utils {

/// 命令行解析错误码
enum class CliErrorCode {
    kUnknownOption,      ///< 未定义的选项
    kMissingValue,       ///< 选项缺少取值
    kInvalidValue,       ///< 取值无法转换为目标类型
    kMissingRequired,    ///< 必选选项或必选位置参数缺失
    kNotInChoices,       ///< 取值不在候选集合内
    kUnknownSubcommand,  ///< 未定义的子命令
    kHelpRequested,      ///< 用户请求帮助（非失败）
    kVersionRequested,   ///< 用户请求版本（非失败）
};

/**
 * @brief 获取错误码对应的描述字符串
 * @param code 错误码
 * @return 静态字符串，覆盖所有枚举值
 */
inline constexpr const char* cli_error_string(CliErrorCode code) noexcept {
    switch (code) {
    case CliErrorCode::kUnknownOption:
        return "unknown option";
    case CliErrorCode::kMissingValue:
        return "missing value";
    case CliErrorCode::kInvalidValue:
        return "invalid value";
    case CliErrorCode::kMissingRequired:
        return "missing required argument";
    case CliErrorCode::kNotInChoices:
        return "value not allowed";
    case CliErrorCode::kUnknownSubcommand:
        return "unknown subcommand";
    case CliErrorCode::kHelpRequested:
        return "help requested";
    case CliErrorCode::kVersionRequested:
        return "version requested";
    }
    return "unknown cli error";
}

/**
 * @brief 命令行解析错误详情
 * @details `source` 为出错的选项名或位置参数名，`detail` 为补充说明。
 */
struct CliError {
    CliErrorCode code{CliErrorCode::kUnknownOption};
    std::string source;
    std::string detail;

    /// 判断是否为帮助/版本这类正常终止
    /// @return 满足所检查条件时返回 true，否则返回 false
    [[nodiscard]] bool is_termination() const noexcept {
        return code == CliErrorCode::kHelpRequested || code == CliErrorCode::kVersionRequested;
    }

    /// 拼装可直接输出的错误信息
    /// @return 处理后的 std::string 结果
    [[nodiscard]] std::string message() const {
        std::string text = cli_error_string(code);
        if (!source.empty()) {
            text += ": ";
            text += source;
        }
        if (!detail.empty()) {
            text += " (";
            text += detail;
            text += ")";
        }
        return text;
    }
};

/// 构造错误对象的便捷函数
/// @param code 错误码
/// @param source 源信息
/// @param detail 错误详情
/// @return 包含错误码、来源和详情的 CLI 错误
inline CliError make_cli_error(CliErrorCode code, std::string source, std::string detail = {}) {
    return CliError{code, std::move(source), std::move(detail)};
}

} // namespace galay::utils

#endif // GALAY_UTILS_APP_ERROR_HPP
