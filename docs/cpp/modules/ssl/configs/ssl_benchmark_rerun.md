# galay-ssl benchmark rerun config

使用隔离测试服务，在主仓根目录执行。服务端与客户端分别在两个终端运行。

## Build

```bash
mcpp build --profile benchmark --features ssl,benchmarks
```

## Galay TLS Echo

```bash
mcpp run --profile benchmark --features ssl,benchmarks benchmark_ssl_tls_server_throughput -- 8443 test/cpp/ssl/certs/server.crt test/cpp/ssl/certs/server.key 4096 4
mcpp run --profile benchmark --features ssl,benchmarks benchmark_ssl_tls_client_throughput -- 127.0.0.1 8443 50 200 47 4
GALAY_SSL_STATS=1 mcpp run --profile benchmark --features ssl,benchmarks benchmark_ssl_tls_client_throughput -- 127.0.0.1 8443 50 200 47 4
```

## OpenSSL / wrk

```bash
rtk openssl s_time -connect 127.0.0.1:8443 -time 30 -www /
rtk wrk -t4 -c50 -d30s --latency https://127.0.0.1:8443/files/1kb.bin
```

## Cipher Probe

```bash
rtk openssl ciphers -s -v -tls1_3 -ciphersuites TLS_AES_128_GCM_SHA256
rtk openssl ciphers -s -v -tls1_2 'ECDHE-RSA-AES128-GCM-SHA256'
```
