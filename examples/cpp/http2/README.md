# HTTP/2 明文回显

在 Galay 根目录运行。`include/` 使用头文件，`mcpp/` 使用 C++23 命名模块。程序名中的 `_include_` 和 `_import_` 分别对应这两种写法。更多参数见[构建与测试](../../../docs/build.md)。

```bash
mcpp build --release --features http2,examples
# 终端 1
mcpp run --release --features http2,examples example_http2_include_h2c_echo_server -- 8080
# 终端 2
mcpp run --release --features http2,examples example_http2_import_h2c_echo_client -- 127.0.0.1 8080
```

含 TLS 的示例用 `mcpp build --release --features http2,ssl,examples` 构建。
