# Redis 示例

在 Galay 根目录运行。`include/` 使用头文件，`mcpp/` 使用 C++23 命名模块。程序名中的 `_include_` 和 `_import_` 分别对应这两种写法。更多参数见[构建与测试](../../../docs/build.md)。

```bash
mcpp build --release --features redis,examples
# 使用隔离的 Redis 实例
mcpp run --release --features redis,examples example_redis_include_basic -- 127.0.0.1 6379
mcpp run --release --features redis,examples example_redis_import_pipeline -- 127.0.0.1 6379 demo:pipeline: 20
mcpp run --release --features redis,examples example_redis_include_pubsub -- 127.0.0.1 6379
```
