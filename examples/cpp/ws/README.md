# WebSocket 回显

在 Galay 根目录运行。`include/` 使用头文件，`mcpp/` 使用 C++23 命名模块。程序名中的 `_include_` 和 `_import_` 分别对应这两种写法。更多参数见[构建与测试](../../../docs/build.md)。

```bash
mcpp build --release --features websocket,examples
# 终端 1
mcpp run --release --features websocket,examples example_ws_include_ws_server
# 终端 2
mcpp run --release --features websocket,examples example_ws_import_ws_client -- ws://127.0.0.1:8080/ws
```

含 TLS 的示例用 `mcpp build --release --features websocket,ssl,examples` 构建。
