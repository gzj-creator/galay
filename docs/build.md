# 用 mcpp 构建和测试 Galay

所有命令从主仓根目录执行。需要 mcpp、Python 3.11 或更高版本（仓库脚本使用 `tomllib`）。[清单](../mcpp.toml) 固定语言标准为 C++23，Linux 默认工具链为 `gcc@16.2.0`（需 GCC 16 或更高版本），macOS 默认工具链为 `llvm@23.1.3`。

在 Linux ARM64 上先核对构建日志中的目标三元组为 `aarch64-linux-gnu`。若 mcpp 选中了 musl，请用 `MCPP_TOOLCHAIN=path:/实际的工具链目录` 指向带有 GCC 16、glibc 头文件和匹配 binutils 的 GNU 工具链。使用独立 sysroot 时，应让 `pkg-config --variable=includedir liburing` 指向该工具链配套的 liburing 头文件目录，避免把宿主机的整套 C 库头文件放到 sysroot 之前。

```bash
git submodule update --init --recursive
mcpp build --release --strict --features full
mcpp run --release --features full test_full_import
```

首次构建需要解析依赖。仓库的 `mcpp.lock` 记录了 Linux `full` 所需的 libaio 和 OpenSSL。缓存齐全后，用 `mcpp build --release --features full --offline --locked --strict` 复验。裁剪 feature 会改变解析结果，分别在独立工作区保留相应的锁文件。使用 `--locked` 时解析结果必须与锁文件一致。

若 GCC 模块扫描在含中文或空格的绝对路径中报 `INCLUDE-TRANSLATE`，将命令中的 `mcpp` 换成 [scripts/common/107_mcpp.py](../scripts/common/107_mcpp.py)。它在当前用户的临时目录下建立 ASCII 路径，输入文件仍指向当前源码。用 `scripts/common/107_mcpp.py --project-dir` 查看实际构建和运行目录。传给程序的自定义文件路径建议用绝对路径。

## 选择组件

| 用途 | feature | 说明 |
|---|---|---|
| 工具库 | 默认 | 导入 `galay.utils`，serde 由子模块提供 |
| 协程和异步 I/O | `kernel` | Linux 默认 epoll，可显式选择 `backend-epoll` 或 `backend-io-uring`，macOS 使用 kqueue |
| 网络协议 | `net`、`tcp`、`udp`、`arp` | 可独立于协程内核使用 |
| 网卡收发 | `dpdk` | 仅 Linux，需要 pkg-config、DPDK 23.11 或更高版本，见 [DPDK 快速开始](cpp/modules/dpdk/00-快速开始.md) |
| 应用协议 | `http`、`websocket`、`http2`、`mcp` | 需要 TLS 时同时选择 `ssl` |
| 文档与序列化 | `doc`、`serde` | `doc` 引入 HTTP 和 serde，提供内嵌文档资源 |
| 数据库 | `redis`、`mysql`、`postgres`、`mongo`、`etcd` | Rediss 还需要 `ssl` |
| RPC | `rpc`、`rpc-etcd` | 后者增加 etcd 服务发现 |
| 可观测性 | `tracing`、`tracing-http`、`tracing-spdlog` | 后两项分别引入 HTTP 导出和 spdlog 适配 |
| 常用组件合集 | `full` | 包含 TLS、文档、RPC-etcd 和 tracing-http。DPDK、spdlog、示例、压测和外部服务测试需另启用 |

[build.mcpp](../build.mcpp) 检查后端互斥和平台支持。Linux epoll 需要 glibc 2.35 及 Linux 5.11 以上。io_uring 需要 pkg-config、liburing 的头文件和静态库，运行环境还需允许建立 ring。显式选择后端后若条件不满足，构建或启动会报错。

## 外部工程

开发时可以从相邻目录引用已初始化子模块的 Galay。以下是使用 HTTP 的应用清单片段。

```toml
[dependencies]
gzj-creator.galay = { path = "../galay", features = ["http", "ssl"] }
```

在应用中使用 `#include <galay/cpp/galay-http/server/http_server.h>`，或者在独立的翻译单元中使用 `import galay.http;`。示例的两种写法分别在 `examples/cpp/http/include/` 和 `examples/cpp/http/mcpp/`。使用同一套编译器、标准库和 feature 重新构建所有调用方。

Linux 消费端默认选择 epoll。若在独立应用里使用 io_uring 和 Galay 公开头文件，给依赖加上 `backend-io-uring`，并为应用指定 liburing 头文件所在目录。用 `pkg-config --variable=includedir liburing` 确认路径。以下配置适用于该命令返回 `/usr/include` 的环境。

```toml
[dependencies]
gzj-creator.galay = { path = "../galay", features = ["http", "ssl", "backend-io-uring"] }

[target.linux.build]
include_dirs_after = ["/usr/include"]
```

Galay 的 `build.mcpp` 为自身编译读取 pkg-config。头文件路径需要在应用侧也可见。使用 `scripts/common/103_verify_mcpp_consumer.sh default backend-io-uring`（Linux）或 `scripts/common/103_verify_mcpp_consumer.sh default backend-kqueue`（macOS）可以在临时外部项目中分别验证头文件与命名模块，并启动和停止运行时。

脚本会在依赖声明中分别设置 `linkage = "static"` 和 `linkage = "shared"`。macOS 共享库消费者在根包 `[build]` 下指定 `cxx_runtime = "host-coupled"`，让程序和动态库使用同一个 libc++。Linux GCC 构建共享库时，随包的 `galay-libaio.specs` 仅为共享链接传入 `galay-libaio.map`，声明 libaio 源码使用的两个符号版本节点。请保留 `src/cpp/galay-kernel/linux/` 下的构建输入。

## 回归测试

```bash
mcpp test --list
mcpp test --list kernel/
mcpp test --profile release kernel/t237_async_dns
mcpp test --profile release --no-run --offline --locked --strict
MCPP_JOBS=1 mcpp test --profile release --offline --locked --strict --message-format json > target/epoll.jsonl
```

在独立的 Linux 工作区验证 io_uring。显式传入 `--features` 会替换测试清单的默认值，因此要同时保留 `full` 和 `test-scheduler`。先用 `--no-run` 编译，等待同机其他构建和压测结束后再串行运行。空闲唤醒延迟用例 `kernel/t205_parallel_resume_delay` 的中位数上限是 400 µs。单独运行测试时用 `mcpp test --list` 显示的路径子串筛选。

```bash
mcpp test --profile release --features full,test-scheduler,backend-io-uring --no-run --offline --locked --strict
MCPP_JOBS=1 mcpp test --profile release --features full,test-scheduler,backend-io-uring --offline --locked --strict --message-format json > target/uring.jsonl
mcpp run --release --features full,backend-io-uring test_kernel_t241_iouring_stream_submission
```

检查命令退出码和末行 `summary`，并逐项检查 `run_output`。按平台或环境跳过的分支不能计作实际覆盖。测试可执行文件保留断言。内核程序使用与库一致的测试调度钩子。mcpp 的运行记录位于实际工程目录的 `target/mtest/runs/`。

| 其他检查 | 命令 |
|---|---|
| 脚本和目标注册 | `scripts/common/101_verify_examples_tests_benchmarks_scripts_style.sh` |
| 模块头文件同步 | `python3 scripts/common/106_gen_module_prelude.py --check` |
| 组件依赖选择 | `scripts/common/104_verify_module_matrix.sh` |
| 序列化模块消费 | `mcpp run --release --features full test_serde_import` |
| 仅 RPC 核心，无 etcd | `mcpp run --release --features test-rpc-core test_rpc_t93_rpc_core_adapter_surface` |
| HTTP API 多传输验收 | `bash test/cpp/api/transport_acceptance.sh`，需 Node.js 和测试证书 |

独立的导入测试、后端专用测试和外部服务测试使用 `[targets]` 中的 `test_*` 名称及 `required_features`。例如，准备好隔离的 etcd 实例后运行以下命令。

```bash
GALAY_IT_ENABLE=1 GALAY_ETCD_ENDPOINT=http://127.0.0.1:2379 \
  mcpp run --release --features rpc-etcd,integration test_rpc_t64_etcd_real_chain
```

## 示例和压测

```bash
mcpp run --release --features kernel,examples example_kernel_import_task_basic
mcpp build --release --features full,examples,benchmarks,integration,asio
mcpp run --profile benchmark --features kernel,benchmarks,asio,backend-epoll benchmark_kernel_tcp_socket_fair_throughput
```

`mcpp run` 在程序名后用 `--` 分隔传给程序的参数。需要在独立进程运行服务端和客户端时，按当前构建报告取得输出目录，避免混用不同配置的二进制。

```bash
bin=$(scripts/common/107_mcpp.py --bin-dir --release --features http,examples)
"$bin/example_http_include_echo_server" 8080
# 在另一终端使用同一个 bin 目录
"$bin/example_http_include_echo_client" http://127.0.0.1:8080/echo hello
```

`benchmark` 配置使用 `-O3 -DNDEBUG`。Boost.Asio 对照需要 Boost 开发头文件，可通过 `BOOST_ROOT` 指定包含 `include/` 的安装前缀。基准程序、校验口径和原始数据见[压测报告](benchmark/bench.md)。
