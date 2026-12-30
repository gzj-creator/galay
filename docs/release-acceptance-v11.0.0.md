# Galay v11.0.0 稳定版验收记录

2026-12-30 冻结范围。候选分支为 `release/v11.0.0`，目标为 Git 源码标签 `v11.0.0`。按[工程准则第 8 节](../AGENTS.md)执行。签发前，版本号表示待验收版本。签发取决于下列各项在同一提交上的实际结果。

| 输入 | 固定值 |
|---|---|
| 上一稳定版 | `v10.1.0`，`2be80db9df9f508a76ab09d6cf36589677b10a95` |
| 上一候选版 | `v11.0.0-rc.2`，`3053e01212e5052ea367576fc5554f184302dd0b` |
| 源码修复 | `23a2883a5c3821a370ae89aa2806f3b23e6a1119`、`21469d7aafde623afef01cfacc5813ae27175538` |
| 先前候选 | `9d48ddf92959f0af9706ff3aa3aa94915c05fdce` 未通过。GCC 16 模块示例 `e4_ws_client` 读取 `SslSocket` 的共享指针实例失败；外部共享库消费者缺少 libaio 符号版本，io_uring 链接被强制改为静态。改用独立翻译单元、共享链接版本脚本和显式 liburing 归档后重新冻结。 |
| 第二次预检 | `6df1b95ac1e9e9e2f0f9d3a3f6eec5c1f6afbefa` 未通过。macOS 的 HTTP/2 测试选中了 MongoDB 的 27019 端口，两个内核测试竞争 9091。Linux GCC 的动态消毒器同时加载了另一份 libstdc++。已在端口占用条件和消毒器构建中复核修正。 |
| 候选提交 | 每次从远端递归克隆后用 `git rev-parse HEAD` 写入独立结果文件。发布后由 `git rev-parse 'v11.0.0^{commit}'` 核对。 |
| 子模块 | `thirdparty/serde` 通过 `../serde` 获取，`v1.0.0` 解引用为 `eb869b6f5d1596cb7ea975d7148732608ceba7b7` |
| Linux full | `mcpp.lock` SHA-256 `d7dc6866722e3bf133ccc40130844f291ea16aaf4e851b34f9902029cc8587a0`，libaio 0.3.113、OpenSSL 3.5.1 |
| 平台 | Apple M6、Darwin 27.2 arm64、LLVM 23.1.3、kqueue。Colima Ubuntu 24.04.4 aarch64、内核 6.8.0-117、GCC 16.2、binutils 2.47、liburing 2.5、DPDK 23.11.7，分别使用 epoll 和 io_uring。mcpp 2026.12.13.2。 |
| 隔离服务 | Redis 7.0.15、MySQL 8.4.11、PostgreSQL 16.16、MongoDB 8.0.12 三节点副本集、etcd 3.6.0 三节点集群。镜像摘要及服务就绪检查随运行结果归档。 |

## 签发条件和记录位置

每次运行以完整 SHA 归档，原始输出和本次验收结论保存在本机 `test_results/v11-20261230/`。源码内保存冻结范围，实测记录随候选提交生成，避免在写入结果后改变被测 SHA。2026-12-30 的[预检数据](benchmark/bench.md#colima-arm64-跨版本复测)用于定位回归，正式验收重新测量。

| 清单 | 必跑项与判断依据 |
|---|---|
| 8.1 版本与交付范围 | `git diff --check v10.1.0..HEAD`、完整提交清单、`git status --porcelain`、`git submodule status --recursive`，核对许可证、版本与[公开接口变化](release_note.md#v1100)。 |
| 8.2 构建与依赖 | 从远端全新递归克隆，检查子模块 SHA 和依赖校验值。隔离构建目录，运行 `mcpp build --release --strict --features full`、`--offline --locked`、`test_full_import`、`test_serde_import`，覆盖最小功能、所有示例与压测程序、DPDK、协议、tracing-spdlog 和 RPC 核心。核对实际后端宏、链接产物及运行输出。 |
| 8.3 正确性 | 逐项比对 `mcpp test --list` 和各配置的 `mcpp test --message-format json`。运行 `integration`、独立 MongoDB、真实服务、API 多传输、io_uring 单列目标、DPDK 回环和 TAP 互操作。每个适用分支都要实际执行。 |
| 8.3 可靠性 | 库与测试同时启用 ASan、UBSan、Linux LSan 和并发 TSan。关键并发路径至少 100 次。持续负载至少 12 小时，核对数据、停机、内存、线程、文件描述符、协程和连接资源。 |
| 8.4 性能 | 同机同核同参数，固定输入，完成预热后每组至少 7 对交替测量。逐轮回读校验，检查吞吐、P50、P99、CPU、RSS 和阶段成本。吞吐稳定下降超过 5%、P99 稳定升高超过 10% 或其他未解决的明显回退均阻塞签发。 |
| 8.4 消费者与推送 | 运行 `scripts/common/103_verify_mcpp_consumer.sh` 和外部头文件、模块及多翻译单元消费者，复验移动目录。签发后按远端标签重新克隆、构建并运行消费者。核对远端分支和标签解引用。 |
| 8.4 分发渠道 | 本次仅交付递归 Git 源码。公共 mcpp 包索引、独立二进制发布包及包签名不适用。 |

任一必跑项失败、缺少证据或出现无法解释的波动时，稳定使用方继续锁定 `v10.1.0`。发布后发现问题时停止推广，修复在新版本中交付，已公开的标签保持原指向。
