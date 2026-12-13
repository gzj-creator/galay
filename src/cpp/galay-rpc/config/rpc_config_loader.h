/**
 * @file rpc_config_loader.h
 * @brief RPC本地配置加载器
 * @author galay-rpc
 * @version 1.0.0
 *
 * @details 使用 serde 读取 TOML，只接受 RPC 支持的配置键，缺省值由 RpcConfig 提供。
 */

#ifndef GALAY_RPC_CONFIG_LOADER_H
#define GALAY_RPC_CONFIG_LOADER_H

#include "../kernel/rpc_config.h"

#include <expected>
#include <filesystem>
#include <string>

namespace galay::rpc
{

enum class RpcConfigErrorCode {
    kMissingFile,
    kMalformed,
    kInvalidValue
};

struct RpcConfigError {
    RpcConfigErrorCode code = RpcConfigErrorCode::kMalformed;
    std::string message;
};

[[nodiscard]] std::expected<RpcConfig, RpcConfigError>
load_rpc_config(const std::filesystem::path& path);

} // namespace galay::rpc

#endif // GALAY_RPC_CONFIG_LOADER_H
