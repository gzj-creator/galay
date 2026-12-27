/**
 * @file test_static_file_transfer_modes.cc
 * @brief 测试静态文件的不同传输模式（MEMORY、CHUNK、SENDFILE）
 */

#include <iostream>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <galay/cpp/galay-http/server/http_router.h>
#include <galay/cpp/galay-http/server/http_server.h>
#include <galay/cpp/galay-http/server/file_settings.h>

using namespace galay::http;
namespace fs = std::filesystem;

// 创建测试文件
void create_test_files(const std::string& baseDir) {
    fs::create_directories(baseDir);

    // 小文件 (10KB)
    std::ofstream small(baseDir + "/small.txt");
    for (int i = 0; i < 10 * 1024; i++) small.put('A');
    small.close();

    // 中等文件 (100KB)
    std::ofstream medium(baseDir + "/medium.txt");
    for (int i = 0; i < 100 * 1024; i++) medium.put('B');
    medium.close();

    // 大文件 (2MB)
    std::ofstream large(baseDir + "/large.txt");
    for (int i = 0; i < 2 * 1024 * 1024; i++) large.put('C');
    large.close();
}

void cleanup_test_files(const std::string& baseDir) {
    if (fs::exists(baseDir)) {
        fs::remove_all(baseDir);
    }
}

// 测试 1: MEMORY 模式
void test_memory_mode() {
    std::cout << "\n=== Test 1: MEMORY Transfer Mode ===" << std::endl;

    HttpRouter router;
    std::string testDir = "./test_memory_mode";
    create_test_files(testDir);

    // 配置为 MEMORY 模式
    StaticFileSetting config;
    config.set_transfer_mode(FileTransferMode::MEMORY);

    router.mount("/memory", testDir, config);

    // 验证路由注册
    auto match = router.find_handler(HttpMethod::GET, "/memory/small.txt");
    assert(match.handler != nullptr);
    std::cout << "✓ MEMORY mode route registered" << std::endl;

    // 验证配置
    assert(config.get_transfer_mode() == FileTransferMode::MEMORY);
    std::cout << "✓ Transfer mode is MEMORY" << std::endl;

    cleanup_test_files(testDir);
    std::cout << "✓ Test 1 passed!" << std::endl;
}

// 测试 2: CHUNK 模式
void test_chunk_mode() {
    std::cout << "\n=== Test 2: CHUNK Transfer Mode ===" << std::endl;

    HttpRouter router;
    std::string testDir = "./test_chunk_mode";
    create_test_files(testDir);

    // 配置为 CHUNK 模式
    StaticFileSetting config;
    config.set_transfer_mode(FileTransferMode::CHUNK);
    config.set_chunk_size(32 * 1024);  // 32KB chunks

    router.mount("/chunk", testDir, config);

    auto match = router.find_handler(HttpMethod::GET, "/chunk/medium.txt");
    assert(match.handler != nullptr);
    std::cout << "✓ CHUNK mode route registered" << std::endl;

    assert(config.get_transfer_mode() == FileTransferMode::CHUNK);
    assert(config.get_chunk_size() == 32 * 1024);
    std::cout << "✓ Transfer mode is CHUNK with 32KB chunks" << std::endl;

    cleanup_test_files(testDir);
    std::cout << "✓ Test 2 passed!" << std::endl;
}

// 测试 3: SENDFILE 模式
void test_sendfile_mode() {
    std::cout << "\n=== Test 3: SENDFILE Transfer Mode ===" << std::endl;

    HttpRouter router;
    std::string testDir = "./test_sendfile_mode";
    create_test_files(testDir);

    // 配置为 SENDFILE 模式
    StaticFileSetting config;
    config.set_transfer_mode(FileTransferMode::SENDFILE);
    config.set_send_file_chunk_size(1024 * 1024);  // 1MB per sendfile call

    router.mount("/sendfile", testDir, config);

    auto match = router.find_handler(HttpMethod::GET, "/sendfile/large.txt");
    assert(match.handler != nullptr);
    std::cout << "✓ SENDFILE mode route registered" << std::endl;

    assert(config.get_transfer_mode() == FileTransferMode::SENDFILE);
    assert(config.get_send_file_chunk_size() == 1024 * 1024);
    std::cout << "✓ Transfer mode is SENDFILE with 1MB chunks" << std::endl;

    cleanup_test_files(testDir);
    std::cout << "✓ Test 3 passed!" << std::endl;
}

// 测试 4: AUTO 模式（根据文件大小自动选择）
void test_auto_mode() {
    std::cout << "\n=== Test 4: AUTO Transfer Mode ===" << std::endl;

    HttpRouter router;
    std::string testDir = "./test_auto_mode";
    create_test_files(testDir);

    // 配置为 AUTO 模式
    StaticFileSetting config;
    config.set_transfer_mode(FileTransferMode::AUTO);
    config.set_small_file_threshold(64 * 1024);   // 64KB
    config.set_large_file_threshold(1024 * 1024); // 1MB

    router.mount("/auto", testDir, config);

    auto match = router.find_handler(HttpMethod::GET, "/auto/small.txt");
    assert(match.handler != nullptr);
    std::cout << "✓ AUTO mode route registered" << std::endl;

    // 测试自动选择逻辑
    size_t smallSize = 10 * 1024;   // 10KB
    size_t mediumSize = 100 * 1024; // 100KB
    size_t largeSize = 2 * 1024 * 1024; // 2MB

    assert(config.decide_transfer_mode(smallSize) == FileTransferMode::MEMORY);
    std::cout << "✓ Small file (10KB) -> MEMORY mode" << std::endl;

    assert(config.decide_transfer_mode(mediumSize) == FileTransferMode::CHUNK);
    std::cout << "✓ Medium file (100KB) -> CHUNK mode" << std::endl;

    assert(config.decide_transfer_mode(largeSize) == FileTransferMode::SENDFILE);
    std::cout << "✓ Large file (2MB) -> SENDFILE mode" << std::endl;

    cleanup_test_files(testDir);
    std::cout << "✓ Test 4 passed!" << std::endl;
}

// 测试 5: mount_hardly 使用不同传输模式
void test_mount_hardly_with_modes() {
    std::cout << "\n=== Test 5: mountHardly with Different Modes ===" << std::endl;

    std::string testDir = "./test_mountHardly_modes";
    create_test_files(testDir);

    // 测试 MEMORY 模式
    {
        HttpRouter router;
        StaticFileSetting config;
        config.set_transfer_mode(FileTransferMode::MEMORY);
        router.mount_hardly("/static1", testDir, config);
        assert(router.size() >= 3);
        std::cout << "✓ mountHardly with MEMORY mode works" << std::endl;
    }

    // 测试 SENDFILE 模式
    {
        HttpRouter router;
        StaticFileSetting config;
        config.set_transfer_mode(FileTransferMode::SENDFILE);
        router.mount_hardly("/static2", testDir, config);
        assert(router.size() >= 3);
        std::cout << "✓ mountHardly with SENDFILE mode works" << std::endl;
    }

    // 测试 AUTO 模式
    {
        HttpRouter router;
        StaticFileSetting config;
        config.set_transfer_mode(FileTransferMode::AUTO);
        router.mount_hardly("/static3", testDir, config);
        assert(router.size() >= 3);
        std::cout << "✓ mountHardly with AUTO mode works" << std::endl;
    }

    cleanup_test_files(testDir);
    std::cout << "✓ Test 5 passed!" << std::endl;
}

// 测试 6: 配置参数验证
void test_config_parameters() {
    std::cout << "\n=== Test 6: Configuration Parameters ===" << std::endl;

    StaticFileSetting config;

    // 测试默认值
    assert(config.get_transfer_mode() == FileTransferMode::AUTO);
    assert(config.get_small_file_threshold() == 64 * 1024);
    assert(config.get_large_file_threshold() == 1024 * 1024);
    assert(config.get_chunk_size() == 64 * 1024);
    assert(config.get_send_file_chunk_size() == 10 * 1024 * 1024);
    std::cout << "✓ Default configuration values are correct" << std::endl;

    // 测试自定义配置
    config.set_transfer_mode(FileTransferMode::CHUNK);
    config.set_small_file_threshold(32 * 1024);
    config.set_large_file_threshold(512 * 1024);
    config.set_chunk_size(16 * 1024);
    config.set_send_file_chunk_size(5 * 1024 * 1024);

    assert(config.get_transfer_mode() == FileTransferMode::CHUNK);
    assert(config.get_small_file_threshold() == 32 * 1024);
    assert(config.get_large_file_threshold() == 512 * 1024);
    assert(config.get_chunk_size() == 16 * 1024);
    assert(config.get_send_file_chunk_size() == 5 * 1024 * 1024);
    std::cout << "✓ Custom configuration values work correctly" << std::endl;

    std::cout << "✓ Test 6 passed!" << std::endl;
}

// 测试 7: 向后兼容性（不提供配置参数）
void test_backward_compatibility() {
    std::cout << "\n=== Test 7: Backward Compatibility ===" << std::endl;

    HttpRouter router;
    std::string testDir = "./test_backward_compat";
    create_test_files(testDir);

    // 不提供配置参数，应该使用默认配置（AUTO 模式）
    router.mount("/default", testDir);

    auto match = router.find_handler(HttpMethod::GET, "/default/small.txt");
    assert(match.handler != nullptr);
    std::cout << "✓ mount() without config parameter works (backward compatible)" << std::endl;

    router.mount_hardly("/default2", testDir);
    assert(router.size() >= 4);
    std::cout << "✓ mountHardly() without config parameter works (backward compatible)" << std::endl;

    cleanup_test_files(testDir);
    std::cout << "✓ Test 7 passed!" << std::endl;
}

void test_r1_24_zero_chunk_sizes_and_sendfile_range_bounds() {
    std::cout << "\n=== Test 8: R1-24 Zero Chunk Size Clamping & SendFile Range Bounds ===" << std::endl;

    StaticFileSetting zero_cfg;
    zero_cfg.set_chunk_size(0);
    zero_cfg.set_send_file_chunk_size(0);
    assert(zero_cfg.get_chunk_size() == 1);
    assert(zero_cfg.get_send_file_chunk_size() == 1);

    const fs::path base = fs::temp_directory_path() /
                          ("galay_t9_r1_24_" + std::to_string(::getpid()));
    std::error_code ec;
    fs::remove_all(base, ec);
    fs::create_directories(base, ec);
    std::ofstream(base / "data.txt", std::ios::binary) << "0123456789ABCDEF";

    const int probe = ::socket(AF_INET, SOCK_STREAM, 0);
    assert(probe >= 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = 0;
    (void)::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    assert(::bind(probe, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    socklen_t len = sizeof(addr);
    assert(::getsockname(probe, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
    const uint16_t port = ntohs(addr.sin_port);
    ::close(probe);

    HttpRouter router;
    StaticFileSetting chunk0;
    chunk0.set_transfer_mode(FileTransferMode::CHUNK);
    chunk0.set_chunk_size(0);
    router.mount("/chunk0", base.string(), chunk0);

    StaticFileSetting sf0;
    sf0.set_transfer_mode(FileTransferMode::SENDFILE);
    sf0.set_send_file_chunk_size(0);
    router.mount("/sf0", base.string(), sf0);

    HttpServer server(HttpServerBuilder<>()
        .host("127.0.0.1")
        .port(port)
        .io_scheduler_count(1)
        .build_config());
    server.start(std::move(router));
    assert(server.is_running());

    auto do_raw_req = [&](const std::string& raw) -> std::string {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        assert(fd >= 0);
        timeval tv{2, 0};
        (void)::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(port);
        (void)::inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
        assert(::connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof(sa)) == 0);
        (void)::send(fd, raw.data(), raw.size(), 0);
        std::string resp;
        char buf[1024];
        while (true) {
            const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            resp.append(buf, static_cast<size_t>(n));
        }
        ::close(fd);
        return resp;
    };

    const std::string chunk_resp = do_raw_req(
        "GET /chunk0/data.txt HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    assert(chunk_resp.find("200 OK") != std::string::npos);
    assert(chunk_resp.find("0\r\n\r\n") != std::string::npos);

    const std::string range_resp = do_raw_req(
        "GET /sf0/data.txt HTTP/1.1\r\nHost: 127.0.0.1\r\nRange: bytes=2-5\r\nConnection: close\r\n\r\n");
    server.stop();
    fs::remove_all(base, ec);

    assert(range_resp.find("206 Partial Content") != std::string::npos);
    const size_t body_pos = range_resp.find("\r\n\r\n");
    assert(body_pos != std::string::npos);
    const std::string range_body = range_resp.substr(body_pos + 4);
    assert(range_body == "2345");
    std::cout << "✓ Test 8 passed!" << std::endl;
}

int main() {
    std::cout << "========================================" << std::endl;
    std::cout << "Static File Transfer Modes Tests" << std::endl;
    std::cout << "========================================" << std::endl;

    try {
        test_memory_mode();
        test_chunk_mode();
        test_sendfile_mode();
        test_auto_mode();
        test_mount_hardly_with_modes();
        test_config_parameters();
        test_backward_compatibility();
        test_r1_24_zero_chunk_sizes_and_sendfile_range_bounds();

        std::cout << "\n========================================" << std::endl;
        std::cout << "All tests passed! ✓" << std::endl;
        std::cout << "========================================" << std::endl;

        return 0;
    } catch (const std::exception& e) {
        std::cerr << "\n✗ Test failed with exception: " << e.what() << std::endl;
        return 1;
    } catch (...) {
        std::cerr << "\n✗ Test failed with unknown exception" << std::endl;
        return 1;
    }
}
