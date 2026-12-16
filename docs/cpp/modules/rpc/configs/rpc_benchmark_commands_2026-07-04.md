# RPC Benchmark 探测与补跑命令

本文件记录 2026-07-04 本轮 `galay-rpc` 压测归档使用的探测命令、结果摘要和后续补跑入口。本轮未执行长压测、未构建新二进制、未等待外部服务。

## 已执行的只读探测命令

当时同时检查了 Debug 和 Release 目录，结果见下表。
工具与环境探测：

```bash
rtk which ghz
rtk ghz --version
rtk which grpc_cpp_plugin
rtk grpc_cpp_plugin --version
rtk pkg-config --modversion grpc++
rtk pkg-config --modversion grpc
rtk which protoc
rtk protoc --version
rtk which brpc
rtk pkg-config --modversion brpc
rtk which thrift
rtk thrift --version
rtk brew list --versions grpc protobuf brpc thrift ghz
rtk uname -a
rtk sysctl -n machdep.cpu.brand_string
rtk sysctl -n hw.ncpu
rtk sysctl -n hw.memsize
rtk /usr/bin/c++ --version
```

## 探测结果摘要

- `build/`：Debug，Ninja，`GALAY_BUILD_BENCHMARKS=OFF`，`BUILD_TESTING=OFF`，未发现 `benchmark_rpc*` 二进制。
- `build-release/`：Release，Unix Makefiles，`GALAY_BUILD_BENCHMARKS=ON`，`BUILD_TESTING=ON`，target help 中存在 `benchmark_rpc_*` targets，但未发现 `benchmark_rpc*` 二进制。
- `ghz`：不可用。
- `grpc_cpp_plugin` / `grpc++` / `grpc`：不可用。
- `brpc`：不可用。
- `thrift`：不可用。
- `protoc`：`libprotoc 29.3`。

## 后续补跑命令

以下命令在主仓根目录运行。

```bash
mcpp build --profile benchmark --features rpc,benchmarks

mcpp run --profile benchmark --features rpc,benchmarks benchmark_rpc_unary_loopback_latency -- 100
mcpp run --profile benchmark --features rpc,benchmarks benchmark_rpc_stream_loopback_latency -- -n 100 -s 128
mcpp run --profile benchmark --features rpc,benchmarks benchmark_rpc_service_discovery_latency -- -w 4 -d 1 -i 1
```

如需跑服务端/客户端 throughput 矩阵，先构建目标，再分别启动服务端和 1 秒短测客户端：

```bash
mcpp build --profile benchmark --features rpc,benchmarks

mcpp run --profile benchmark --features rpc,benchmarks benchmark_rpc_unary_rpc_throughput -- 9000 1 131072
mcpp run --profile benchmark --features rpc,benchmarks benchmark_rpc_streaming_rpc_throughput -- \
  -h 127.0.0.1 -p 9000 -c 4 -d 1 -s 128 -i 1 -l 1 -m unary
mcpp run --profile benchmark --features rpc,benchmarks benchmark_rpc_streaming_rpc_throughput -- \
  -h 127.0.0.1 -p 9000 -c 4 -d 1 -s 128 -i 1 -l 1 -m client_stream
mcpp run --profile benchmark --features rpc,benchmarks benchmark_rpc_streaming_rpc_throughput -- \
  -h 127.0.0.1 -p 9000 -c 4 -d 1 -s 128 -i 1 -l 1 -m server_stream
mcpp run --profile benchmark --features rpc,benchmarks benchmark_rpc_streaming_rpc_throughput -- \
  -h 127.0.0.1 -p 9000 -c 4 -d 1 -s 128 -i 1 -l 1 -m bidi

mcpp run --profile benchmark --features rpc,benchmarks benchmark_rpc_server_stream_throughput -- 9100 1 131072
mcpp run --profile benchmark --features rpc,benchmarks benchmark_rpc_bidirectional_stream_throughput -- \
  -h 127.0.0.1 -p 9100 -c 4 -d 1 -s 128 -f 4 -w 1 -i 1
```
