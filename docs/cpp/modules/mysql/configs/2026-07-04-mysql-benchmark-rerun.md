# 2026-07-04 MySQL Benchmark 补跑命令

本文件只记录补跑入口。本次未启动构建、长压测或写入类 SQL。

## 前置检查

```bash
mcpp --version
rtk mysql --connect-timeout=2 --protocol=TCP -h127.0.0.1 -P3306 -NBe "SELECT 1"
```

## 构建 Release benchmark

```bash
mcpp build --profile benchmark --features mysql,benchmarks
```

## 环境变量

不要把真实密码写入仓库。补跑时在本地 shell 设置：

```bash
export GALAY_MYSQL_HOST=127.0.0.1
export GALAY_MYSQL_PORT=3306
export GALAY_MYSQL_USER=<set-locally>
export GALAY_MYSQL_PASSWORD=<set-locally>
export GALAY_MYSQL_DB=<dedicated-benchmark-db>
```

## 短查询 smoke

```bash
mcpp run --profile benchmark --features mysql,benchmarks benchmark_mysql_sync_query_pressure -- --clients 1 --queries 1 --warmup 1 --timeout-sec 5 --sql "SELECT 1"
mcpp run --profile benchmark --features mysql,benchmarks benchmark_mysql_async_query_pressure -- --clients 1 --queries 1 --warmup 1 --timeout-sec 5 --sql "SELECT 1"
```

## 正式补跑

正式压测前先确认专用测试库、隔离账号、机器配置和原始 stdout 归档策略。不要在业务库上运行写入类 Prepared Statement 压测。

```bash
mcpp run --profile benchmark --features mysql,benchmarks benchmark_mysql_sync_query_pressure -- --clients 50 --queries 1000 --warmup 100 --timeout-sec 180 --sql "SELECT 1"
mcpp run --profile benchmark --features mysql,benchmarks benchmark_mysql_async_query_pressure -- --clients 50 --queries 1000 --warmup 100 --timeout-sec 180 --sql "SELECT 1"
mcpp run --profile benchmark --features mysql,benchmarks benchmark_mysql_async_pool_pressure -- --clients 50 --queries 1000 --warmup 100 --timeout-sec 180 --batch-size 10 --sql "SELECT 1"
mcpp run --profile benchmark --features mysql,benchmarks benchmark_mysql_async_pool_lease_pressure -- --clients 50 --queries 1000 --warmup 100 --timeout-sec 180 --batch-size 10 --sql "SELECT 1"
```
