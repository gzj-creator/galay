# Galay v11.0.0-rc.2 发版验收记录

本文档按 [AGENTS.md 第 8 节稳定发版验收清单](../AGENTS.md) 逐项记录 `v11.0.0-rc.2` 候选版的验收结果、命令、环境、基线 SHA 与正式版阻塞原因。

- **记录日期**：2026-12-19
- **目标标签**：`v11.0.0-rc.2`（候选版；正式稳定版 `v11.0.0` 因跨平台同 SHA 复验与长稳/消毒器等必跑项尚未闭环，本次不予发布）
- **上一稳定标签与 SHA**：`v10.1.0`（`2be80db9df9f508a76ab09d6cf36589677b10a95`）
- **上一候选标签与 SHA**：`v11.0.0-rc.1`（`78d333fc3e94ed910e2af7075450c168dc31b6a4`）
- **父提交 SHA**：`7b80115d8e0d70f9fa15631e6eb66fa5a68f15e6`（`v11.0.0-rc.2` 最终候选提交 SHA 以该标签解引用 `git rev-parse v11.0.0-rc.2^{commit}` 为准）
- **子模块递归 SHA**：`thirdparty/serde` = `eb869b6f5d1596cb7ea975d7148732608ceba7b7`（远端 `https://github.com/gzj-creator/serde` 标签 `v1.0.0^{}`）
- **锁文件**：`mcpp.lock`（version 2，锁定 Linux `full` 依赖集 `compat.libaio@0.3.113` `fnv1a:298964da1eb74e01`、`compat.openssl@3.5.1` `fnv1a:493bf976865af208`）
- **本机验收环境**：macOS 27.2.1（Build `26B131`，内核 `Darwin 27.2.0 arm64`），Apple M6（12 核，16 GiB RAM），`mcpp 2026.12.13.2`，工具链 `llvm@23.1.3`（`libc++ 23.1.3`，部署目标 `arm64-apple-macos14.0`），运行后端 `USE_KQUEUE`

---

## 8.1 范围、版本与源码冻结

| 清单项 | 状态 | 命令 / 证据 / 说明 |
|---|---|---|
| 审查 `v10.1.0..HEAD` 全部提交、修改与新增文件，排除本机配置/凭据/产物，通过 `git diff --check`，主仓与子模块干净 | **通过** | 审查 `2be80db9..HEAD` 提交及本次 macOS / Clang 23 模块适配文件（新增 `src/cpp/galay-rpc/details/kqueue_listener.h`、`test/cpp/common/test_socket.h`）。执行 `git diff --check`、`python3 scripts/common/106_gen_module_prelude.py --check`（20 个模块）、样式与目标注册审计零错误；提交后主仓与 `thirdparty/serde` 均无未提交改动。 |
| 盘点公开头文件、命名模块导出、配置与协议契约变更，列出破坏性变更与迁移新用法，不加兼容包装 | **通过** | 已盘点自 `v10.1.0` 以来的全部破坏性变更（移除 CMake/Bazel 构建入口统一为 `mcpp`；移除 `TomlParser` 统一使用 `serde` `toml::deserialize`；Redis/Rediss 连接池与拓扑客户端改为模板别名；新增批量与零拷贝视图 I/O 接口及 `bound_port()`），均在 `CHANGELOG.md` 与 `docs/release_note.md` 说明新用法，未添加兼容包装。 |
| 按 `CHANGELOG.md` 版本规则定级，同步 `mcpp.toml`、`README.md`、`docs/build.md`、`docs/release_note.md`，收束 `Unreleased` | **通过** | 因包含构建系统移除与公开配置/连接池接口破坏性变更，主版本升级为 `v11.0.0`，当前定级为候选版 `v11.0.0-rc.2`。已同步 `mcpp.toml` `version = "11.0.0-rc.2"`、`CHANGELOG.md`、`README.md`、`docs/build.md`、`docs/release_note.md`，版本文件均纳入最终候选提交。 |
| 冻结候选 SHA，不在不同提交间拼接验收结果 | **部分通过（仅发 rc.2）** | 本机 macOS 全量验收在冻结前的完整候选内容上重新执行；但 `7b80115d` 的 Linux 双后端记录（见 [regression-2026-12-16.md](regression-2026-12-16.md)）执行于本次 macOS 与模块头文件修复之前，按不拼接不同提交结果的原则，不将旧 SHA 的 Linux 结果计作最终候选 SHA 的正式版通过证据。 |

---

## 8.2 依赖与可复现构建

| 清单项 | 状态 | 命令 / 证据 / 说明 |
|---|---|---|
| 核对上游依赖已发布且可从远端实际获取，核对 `.gitmodules`、标签解引用与许可证 | **通过** | 执行 `git -C thirdparty/serde ls-remote origin` 实测远端 `HEAD`、`refs/heads/main` 与 `refs/tags/v1.0.0^{}` 均为 `eb869b6f5d1596cb7ea975d7148732608ceba7b7`；`.gitmodules` 使用相对 URL `../serde`（GitHub 同组织相邻仓库可递归克隆），许可证为 `Apache-2.0`。 |
| 独立环境从远端全新递归克隆候选，核实 `git submodule status --recursive` 无 `-`/`+`/`U` | **通过（推送后复验）** | 本地 `git submodule status --recursive` 为 ` eb869b6f5d1596cb7ea975d7148732608ceba7b7 thirdparty/serde (v1.0.0)`；推送 `v11.0.0-rc.2` 后在独立临时目录从远端标签全新递归克隆并复验构建与外部消费者。 |
| Linux GCC 16 双后端（`backend-epoll` / `backend-io-uring`）与 macOS `kqueue` 独立构建验收 | **部分通过（阻塞正式版）** | macOS `llvm@23.1.3` / `USE_KQUEUE` 已在最终候选内容上完成严格构建与全量测试；Linux `gcc@16.2.0` 的 `backend-epoll` 与 `backend-io-uring` 需在本次 `v11.0.0-rc.2` 冻结 SHA 上重新独立构建验收后方可转正。 |
| 覆盖最小依赖、全功能、可选开关（`doc`、`rpc-etcd`、独立网络协议、`dpdk`）及测试/示例/benchmark 全目标构建 | **部分通过（阻塞正式版）** | macOS 已通过 `bash scripts/common/104_verify_module_matrix.sh`（验证 `kernel`、无 TLS 协议集与带 `ssl` 协议集的精确依赖解析）、`mcpp run --release --features test-rpc-core test_rpc_t93_rpc_core_adapter_surface`（无 etcd 的纯 RPC 核心）及 `mcpp build --release --strict --features full,examples,benchmarks,integration`（全部 916 个单元含 `doc`、`rpc-etcd`、`net/tcp/udp/arp`、全部示例与压测二进制）。Linux 专属 `dpdk` 与 `tracing-spdlog` 需在 Linux 环境对同一 SHA 复验。 |
| 通过 mcpp 构建并运行 C++23 命名模块与纯头文件消费者，核验 `--offline --locked` 重建 | **部分通过（阻塞正式版）** | macOS 已通过 `mcpp run --release --features full test_full_import`、`mcpp run --release --features full test_serde_import` 及 `bash scripts/common/103_verify_mcpp_consumer.sh default backend-kqueue`（独立消费者工程内构建并 `--locked --offline` 运行 `headers` 与 `modules` 目标）。主仓 `mcpp.lock` 针对 Linux `full`（含 `compat.libaio`），Linux 侧 `--offline --locked --strict` 需在 Linux 同 SHA 复验。 |

---

## 8.3 正确性、集成与可靠性

| 清单项 | 状态 | 命令 / 证据 / 说明 |
|---|---|---|
| 全量运行 `mcpp test --message-format json`，核对非零用例数与进程内跳过项，修复缺陷附回归测试 | **部分通过（macOS 通过，Linux 待同 SHA 复验）** | macOS 执行 `mcpp test --profile release --no-run --strict`（572 项全部编译成功）及 `MCPP_JOBS=1 mcpp test --profile release --strict --message-format json`：**`passed: 572, failed: 0, not_run: 0`**。逐项核查 `run_output` 中共 21 项含进程内跳过提示：7 项 `io_uring` 专属（`kernel/t35,t51,t108,t111,t114,t141,t199`）、7 项 `epoll` 专属（`kernel/t28,t67,t143,t148,t177,t189,t195`）、5 项 Linux 系统调用专属（`utils/t20,t21,t23,t25,t29`），以及 2 项未配置实时外部服务时的附加子分支（`redis/t25` 实时 TLS 分支、`rpc/t62` 实时 etcd 分支）。本次发现的 kqueue RPC 空闲监听停机、`ThreadPool` 空函数指针/move-only 包装、`http2/t95` 半关闭与生命周期均已补充回归断言并通过。Linux 互斥后端用例需在 Linux 同 SHA 执行。 |
| 隔离固定版本服务执行 `integration` 及独立集成目标（Redis/MySQL/PostgreSQL/MongoDB/etcd/RPC） | **未验证（阻塞正式版）** | 本机 macOS 未部署隔离的 MySQL、PostgreSQL、MongoDB 副本集、Redis Cluster/Sentinel/TLS 与三节点 etcd 集群。`7b80115d` 在 Linux 容器环境的实测结果见 [regression-2026-12-16.md](regression-2026-12-16.md)，转正式版前须在最终候选 SHA 上重跑全部必跑集成目标且零跳过、零失败。 |
| 网络协议互操作、TLS 校验、异常/分片报文及批量/单条、零拷贝/持有型、模块/头文件一致性验证 | **通过（本机单测与回环范围）** | 全量 572 项测试覆盖 TLS 证书/IP SAN/SNI（`ssl/t14`、`http2/t92`、`ws/t9`）、HTTP/1.1 与 HTTP/2 RFC 异常报文及分片推送（`http/t33,t91`、`http2/t27,t95`）、WS 掩码/分片/超大帧零拷贝视图（`ws/t7,t11,t12`）、TCP/SSL/RPC 批量与视图收发（`kernel/t239`、`ssl/t18`、`rpc/t108`）以及模块/头文件双模式示例编译。 |
| 取消、超时、部分读写、背压、协程帧提前销毁、跨调度器操作、连接池关闭与重复启停验证 | **通过（本机回归范围）** | `kernel/t212,t238`、`http2/t95`、`ws/t7`、`mcp/t18,t20`、`rpc/t30,t41,t104,t107`、`tracing/t20`、`redis/t28,t29`、`mysql/t21`、`postgres/t16`、`mongo/t15,t17` 在 macOS kqueue 下全部通过，其中 `rpc/t104` 验证空闲监听无定时器重复启停。 |
| 全仓启用 ASan/LSan/UBSan 与并发路径 TSan，关键并发回归重复 ≥100 次，持续负载 ≥12 小时 | **未验证（阻塞正式版）** | 本轮未在最终候选 SHA 上运行全仓 `asan`/`tsan` profile、100 次全集并发压力与 12 小时持续负载资源监测；该项为转正式 `v11.0.0` 的必跑门禁。 |

---

## 8.4 性能与交付

| 清单项 | 状态 | 命令 / 证据 / 说明 |
|---|---|---|
| 与上一稳定版 `v10.1.0` 同机同核预热后交替 ≥7 轮配对压测并核查吞吐/P99/资源无超阈值回退 | **未验证（阻塞正式版）** | [docs/benchmark/bench.md](benchmark/bench.md) 已记录 2026-12-16 Linux 双后端回显复测数据，但尚未在 `v11.0.0-rc.2` 最终候选 SHA 上与 `v10.1.0` 完成全核心场景同机 ≥7 轮交替配对复测。 |
| 从源码树和构建树之外通过独立 `mcpp.toml` 构建运行最小及多组件消费者（覆盖头文件与命名模块） | **通过** | `bash scripts/common/103_verify_mcpp_consumer.sh default backend-kqueue` 在临时外部目录通过独立 `mcpp.toml` 编译并运行 `headers` 与 `modules` 两个消费者程序（覆盖 `kernel`、`http`、`ssl` 与 `Runtime` 启停），`api/consumer/t1_loopback`、`api/consumer/t2_install_consumer`、`serde/consumer/t13_native_modules` 均通过。 |
| 待发布源码包/索引资源解包与独立消费者环境验证 | **不适用（本次仅发布 Git 候选标签）** | 本次仅推送 Git 候选标签 `v11.0.0-rc.2`，不发布公共 mcpp 索引包或二进制压缩包；仓库标签不等同于包索引已发布。 |
| 汇总验收矩阵、阻塞项与回滚方案，获授权后对已验收候选 SHA 打标签并从远端全新克隆复验 | **通过（候选标签范围）** | 已获用户明确授权发布并推送候选标签 `v11.0.0-rc.2`。若候选标签在后续 Linux 验收发现问题，回滚方案为保持稳定消费者停留在 `v10.1.0` 并在后续修复提交上发布 `v11.0.0-rc.3`，不覆盖已公开标签。 |

---

## 下一步（候选版 `v11.0.0-rc.2` 转正式版 `v11.0.0` 清单）

1. 在干净的 Linux x86-64（GCC 16.2.0，内核 ≥5.11，glibc ≥2.35）环境从远端检出 `v11.0.0-rc.2`（`--recurse-submodules`），分别执行 `backend-epoll`、`backend-io-uring`、`dpdk`、`tracing-spdlog` 的 `--offline --locked --strict` 构建、全量 572 项测试及 `103_verify_mcpp_consumer.sh default backend-epoll backend-io-uring`。
2. 在隔离固定版本容器环境中对同一 SHA 运行全部 `integration` 目标（Redis 单机/ACL/TLS/Sentinel/Cluster、MySQL、PostgreSQL、MongoDB 三节点副本集、etcd 三节点集群、RPC etcd 真实链路），确认零跳过、零失败。
3. 在同一 SHA 上执行全仓 `asan`（ASan/LSan/UBSan）与并发路径 `tsan` 测试、关键并发用例 ≥100 次重复运行及 ≥12 小时持续负载监测。
4. 与 `v10.1.0` 同机绑核执行 ≥7 轮交替配对压测，同步更新 `docs/benchmark/bench.md` 并确认无超阈值吞吐/P99 回退后，再收束正式 `11.0.0` 版本号完成正式版签发。
