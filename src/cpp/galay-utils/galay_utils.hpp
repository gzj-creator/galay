/**
 * @file galay_utils.hpp
 * @brief galay-utils 总头文件
 * @author galay-utils
 * @version 1.0.0
 *
 * @details 包含 galay-utils 库的所有模块头文件，提供一站式引用。
 */

#ifndef GALAY_UTILS_HPP
#define GALAY_UTILS_HPP

/// 公共类型定义
#include "common/defn.hpp"
/// 类型名称工具
#include "common/type_name.hpp"

/// 字符串工具
#include "common/string.hpp"

/// 随机数生成
#include "algorithm/random.hpp"

/// 系统工具
#include "system/system.hpp"

/// 进程环境变量
#include "system/env.hpp"

/// 时间工具
#include "system/time.hpp"

/// 硬件计数器读取
#include "system/rdtsc.hpp"

/// 堆栈跟踪
#include "system/backtrace.hpp"

/// 信号处理
#include "system/signal.hpp"

/// 对象池
#include "common/pool.hpp"

/// LRU 缓存
#include "cache/lru_cache.hpp"

/// 字节容器
#include "buffer/bytes.hpp"

/// 字节队列视图
#include "buffer/byte_queue_view.hpp"

/// 环形缓冲区
#include "buffer/ring_buffer.hpp"

/// 环形缓冲区批量零拷贝帧扫描器
#include "buffer/ring_buffer_scanner.hpp"

/// 单生产者单消费者 typed 环形缓冲区
#include "buffer/type_ring_buffer.hpp"

/// 结果集连续块单元格内存池
#include "buffer/result_arena.hpp"

/// 线程池
#include "thread/thread.hpp"

/// 熔断器
#include "resilience/circuit_breaker.hpp"
/// 限流器
#include "resilience/rate_limiter.hpp"

/// 一致性哈希
#include "algorithm/consistent_hash.hpp"

/// 布隆过滤器
#include "algorithm/bloom_filter.hpp"

/// 字典树
#include "algorithm/trie.hpp"

/// 哈夫曼编码
#include "encoding/huffman.hpp"

/// 多版本并发控制
#include "algorithm/mvcc.hpp"

/// 命令行参数解析
#include "app/app.hpp"

/// 配置文件解析
#include "config/parser_manager.hpp"

/// 进程管理
#include "system/process.hpp"

/// CPU 信息与线程亲和性
#include "system/cpu.hpp"
/// NUMA 拓扑与节点约束
#include "system/numa.hpp"
/// 页大小与当前线程默认内存策略
#include "system/memory.hpp"

/// 负载均衡
#include "algorithm/balancer.hpp"

/// Base64 编解码
#include "encoding/base64.hpp"
/// SHA1 哈希
#include "crypto/sha1.hpp"
/// MD5 哈希
#include "crypto/md5.hpp"
/// MurmurHash3 哈希
#include "algorithm/murmur_hash3.hpp"
/// 盐值生成
#include "crypto/salt.hpp"
/// HMAC-SHA256
#include "crypto/hmac.hpp"
/// PBKDF2-HMAC-SHA256
#include "crypto/pbkdf2.hpp"
/// SCRAM-SHA-256 派生与密钥缓存
#include "crypto/scram_sha256.hpp"

#endif // GALAY_UTILS_HPP
