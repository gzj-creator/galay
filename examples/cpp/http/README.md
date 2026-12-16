# HTTP 回显与静态目录代理

在 Galay 根目录运行。`include/` 使用头文件，`mcpp/` 使用 C++23 命名模块。程序名中的 `_include_` 和 `_import_` 分别对应这两种写法。更多参数见[构建与测试](../../../docs/build.md)。

```bash
mcpp build --release --features http,examples
# 终端 1
mcpp run --release --features http,examples example_http_include_echo_server -- 8080
# 终端 2
mcpp run --release --features http,examples example_http_import_echo_client -- http://127.0.0.1:8080/echo hello
# 终端 3，在 /static 下挂载指定的静态目录
mcpp run --release --features http,examples example_http_include_http_proxy -- 8081 127.0.0.1 8080 /static ./html nginx
# 另一个终端
curl -X POST http://127.0.0.1:8081/echo -d "via proxy"
```

含 TLS 的示例用 `mcpp build --release --features http,ssl,examples` 构建。
