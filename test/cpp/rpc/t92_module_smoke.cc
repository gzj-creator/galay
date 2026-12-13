#include <expected>
#include <filesystem>
#include <string>

import galay.rpc;

int main()
{
    const auto missing = galay::rpc::load_rpc_config(std::filesystem::path{});
    if (missing || missing.error().code != galay::rpc::RpcConfigErrorCode::kMissingFile) {
        return 1;
    }
    galay::rpc::RpcRequest request(1, "ModuleSmoke", "ping");
    return request.service_name() == "ModuleSmoke" ? 0 : 1;
}
