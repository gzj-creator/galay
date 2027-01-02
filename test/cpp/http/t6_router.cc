/**
 * @file test_http_router.cc
 * @brief HttpRouter 单元测试
 */

#include <atomic>
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <new>
#include <galay/cpp/galay-http/server/http_router.h>
#include <galay/cpp/galay-http/protoc/http_request.h>
#include <galay/cpp/galay-http/protoc/http_response.h>

using namespace galay::http;

namespace {
std::atomic<bool> g_fail_all_allocs{false};
} // namespace

void* operator new(std::size_t size)
{
    if (g_fail_all_allocs.load(std::memory_order_acquire)) {
        throw std::bad_alloc();
    }
    if (size == 0) {
        size = 1;
    }
    if (void* ptr = std::malloc(size)) {
        return ptr;
    }
    throw std::bad_alloc();
}

void operator delete(void* ptr) noexcept
{
    std::free(ptr);
}

void operator delete(void* ptr, std::size_t) noexcept
{
    std::free(ptr);
}

namespace {

std::string resolve_static_dir() {
    namespace fs = std::filesystem;

    const std::string candidates[] = {
        "./test/cpp/http/static_files",
        "../test/cpp/http/static_files",
        "../../test/cpp/http/static_files",
        "./test/static_files",
        "./static_files",
        "../test/static_files",
        "../../test/static_files"
    };

    for (const auto& path : candidates) {
        if (fs::exists(path) && fs::is_directory(path)) {
            return path;
        }
    }

    return "./test/cpp/http/static_files";
}

} // namespace

// 测试用的简单处理器
galay::kernel::Task<void> test_handler(HttpConn& conn, HttpRequest req) {
    co_return;
}

galay::kernel::Task<void> user_handler(HttpConn& conn, HttpRequest req) {
    co_return;
}

galay::kernel::Task<void> post_handler(HttpConn& conn, HttpRequest req) {
    co_return;
}

galay::kernel::Task<void> static_handler(HttpConn& conn, HttpRequest req) {
    co_return;
}

galay::kernel::Task<void> files_handler(HttpConn& conn, HttpRequest req) {
    co_return;
}

void test_exact_match() {

    HttpRouter router;

    // 添加精确匹配路由
    router.add_handler<HttpMethod::GET>("/api/users", test_handler);
    router.add_handler<HttpMethod::POST>("/api/users", post_handler);
    router.add_handler<HttpMethod::GET>("/api/posts", test_handler);

    // 测试精确匹配
    auto match1 = router.find_handler(HttpMethod::GET, "/api/users");
    assert(match1.handler != nullptr);
    assert(match1.params.empty());

    auto match2 = router.find_handler(HttpMethod::POST, "/api/users");
    assert(match2.handler != nullptr);

    auto match3 = router.find_handler(HttpMethod::GET, "/api/posts");
    assert(match3.handler != nullptr);

    // 测试不匹配
    auto match4 = router.find_handler(HttpMethod::GET, "/api/comments");
    assert(match4.handler == nullptr);

    auto match5 = router.find_handler(HttpMethod::DELETE, "/api/users");
    assert(match5.handler == nullptr);

}

void test_path_parameters() {

    HttpRouter router;

    // 添加路径参数路由
    router.add_handler<HttpMethod::GET>("/user/:id", user_handler);
    router.add_handler<HttpMethod::GET>("/user/:id/posts/:postId", post_handler);

    // 测试单个参数
    auto match1 = router.find_handler(HttpMethod::GET, "/user/123");
    assert(match1.handler != nullptr);
    assert(match1.params.size() == 1);
    assert(match1.params["id"] == "123");

    auto match2 = router.find_handler(HttpMethod::GET, "/user/abc");
    assert(match2.handler != nullptr);
    assert(match2.params["id"] == "abc");

    // 测试多个参数
    auto match3 = router.find_handler(HttpMethod::GET, "/user/456/posts/789");
    assert(match3.handler != nullptr);
    assert(match3.params.size() == 2);
    assert(match3.params["id"] == "456");
    assert(match3.params["postId"] == "789");

    // 测试不匹配
    auto match4 = router.find_handler(HttpMethod::GET, "/user");
    assert(match4.handler == nullptr);

    auto match5 = router.find_handler(HttpMethod::GET, "/user/123/posts");
    assert(match5.handler == nullptr);

}

void test_wildcard() {

    HttpRouter router;

    // 添加通配符路由
    router.add_handler<HttpMethod::GET>("/static/*", static_handler);
    router.add_handler<HttpMethod::GET>("/files/**", files_handler);

    // 测试单段通配符
    auto match1 = router.find_handler(HttpMethod::GET, "/static/css");
    assert(match1.handler != nullptr);

    auto match2 = router.find_handler(HttpMethod::GET, "/static/js");
    assert(match2.handler != nullptr);

    // 单段通配符不应匹配多段
    auto match3 = router.find_handler(HttpMethod::GET, "/static/css/style.css");
    assert(match3.handler == nullptr);

    // 测试贪婪通配符
    auto match4 = router.find_handler(HttpMethod::GET, "/files/a");
    assert(match4.handler != nullptr);

    auto match5 = router.find_handler(HttpMethod::GET, "/files/a/b/c");
    assert(match5.handler != nullptr);

}

void test_multiple_methods() {

    HttpRouter router;

    // 为同一路径添加多个方法
    router.add_handler<HttpMethod::GET, HttpMethod::POST, HttpMethod::PUT>("/api/resource", test_handler);

    auto match1 = router.find_handler(HttpMethod::GET, "/api/resource");
    assert(match1.handler != nullptr);

    auto match2 = router.find_handler(HttpMethod::POST, "/api/resource");
    assert(match2.handler != nullptr);

    auto match3 = router.find_handler(HttpMethod::PUT, "/api/resource");
    assert(match3.handler != nullptr);

    auto match4 = router.find_handler(HttpMethod::DELETE, "/api/resource");
    assert(match4.handler == nullptr);

}

void test_priority_matching() {

    HttpRouter router;

    // 添加不同优先级的路由
    router.add_handler<HttpMethod::GET>("/api/users", test_handler);      // 精确匹配
    router.add_handler<HttpMethod::GET>("/api/:resource", user_handler);  // 参数匹配
    router.add_handler<HttpMethod::GET>("/api/*", static_handler);        // 通配符匹配

    // 精确匹配应该优先
    auto match1 = router.find_handler(HttpMethod::GET, "/api/users");
    assert(match1.handler != nullptr);
    assert(match1.params.empty());

    // 参数匹配应该次之
    auto match2 = router.find_handler(HttpMethod::GET, "/api/posts");
    assert(match2.handler != nullptr);
    assert(match2.params.size() == 1);
    assert(match2.params["resource"] == "posts");

}

void test_router_operations() {

    HttpRouter router;

    // 测试 size
    assert(router.size() == 0);

    router.add_handler<HttpMethod::GET>("/api/users", test_handler);
    router.add_handler<HttpMethod::POST>("/api/users", post_handler);
    router.add_handler<HttpMethod::GET>("/user/:id", user_handler);

    assert(router.size() == 3);

    // 测试 remove
    bool removed = router.del_handler(HttpMethod::GET, "/api/users");
    assert(removed);
    assert(router.size() == 2);

    auto match = router.find_handler(HttpMethod::GET, "/api/users");
    assert(match.handler == nullptr);

    // 测试 clear
    router.clear();
    assert(router.size() == 0);

    match = router.find_handler(HttpMethod::POST, "/api/users");
    assert(match.handler == nullptr);

}

void test_edge_cases() {

    HttpRouter router;

    // 根路径
    router.add_handler<HttpMethod::GET>("/", test_handler);
    auto match1 = router.find_handler(HttpMethod::GET, "/");
    assert(match1.handler != nullptr);

    // 带尾部斜杠的路径
    router.add_handler<HttpMethod::GET>("/api/users/", user_handler);
    auto match2 = router.find_handler(HttpMethod::GET, "/api/users/");
    assert(match2.handler != nullptr);

    // 空段应该被忽略
    auto match3 = router.find_handler(HttpMethod::GET, "//api//users//");
    // 这取决于 split_path 的实现，应该与 /api/users/ 相同

}

void test_proxy_mounting() {

    HttpRouter router;

    router.proxy("/api", "127.0.0.1", 8080);

    auto match1 = router.find_handler(HttpMethod::GET, "/api");
    assert(match1.handler != nullptr);

    auto match2 = router.find_handler(HttpMethod::GET, "/api/users");
    assert(match2.handler != nullptr);

    auto match3 = router.find_handler(HttpMethod::POST, "/api/orders");
    assert(match3.handler != nullptr);

    auto match4 = router.find_handler(HttpMethod::GET, "/other/path");
    assert(match4.handler == nullptr);

    HttpRouter root_proxy_router;
    root_proxy_router.proxy("/", "127.0.0.1", 8080);
    auto match5 = root_proxy_router.find_handler(HttpMethod::GET, "/any/path");
    assert(match5.handler != nullptr);

}

void test_try_files_mounting() {

    HttpRouter router;
    router.try_files("/static", resolve_static_dir(), "127.0.0.1", 8080);

    auto match1 = router.find_handler(HttpMethod::GET, "/static/index.html");
    assert(match1.handler != nullptr);

    auto match2 = router.find_handler(HttpMethod::HEAD, "/static/does-not-exist.txt");
    assert(match2.handler != nullptr);

    auto match3 = router.find_handler(HttpMethod::GET, "/other/path");
    assert(match3.handler == nullptr);

}

void test_fallback_proxy_config() {

    HttpRouter router;
    router.proxy("/", "127.0.0.1", 8080, ProxyMode::Http);
    auto match = router.find_handler(HttpMethod::GET, "/any/path");
    assert(match.handler != nullptr);

}

void test_many_path_parameters_and_oom_safety() {

    HttpRouter router;
    router.add_handler<HttpMethod::GET>(
        "/:p1/:p2/:p3/:p4/:p5/:p6/:p7/:p8/:p9/:p10", test_handler);
    router.add_handler<HttpMethod::GET>(
        "/g/:p1/:p2/:p3/:p4/:p5/:p6/:p7/:p8/:p9/**", test_handler);

    // 1. Normal matching with >8 parameters (overflow path when memory is available)
    RouteParamsView params_view;
    auto* entry = router.find_handler_view(
        HttpMethod::GET, "/v1/v2/v3/v4/v5/v6/v7/v8/v9/v10", params_view);
    assert(entry != nullptr && entry->handler != nullptr);
    assert(params_view.size() == 10);
    assert(params_view.get("p1") == "v1");
    assert(params_view.get("p8") == "v8");
    assert(params_view.get("p9") == "v9");
    assert(params_view.get("p10") == "v10");

    RouteParamsView greedy_params_view;
    auto* greedy_entry = router.find_handler_view(
        HttpMethod::GET, "/g/a1/a2/a3/a4/a5/a6/a7/a8/a9/rest/tail", greedy_params_view);
    assert(greedy_entry != nullptr && greedy_entry->handler != nullptr);
    assert(greedy_params_view.size() == 9);
    assert(greedy_params_view.get("p1") == "a1");
    assert(greedy_params_view.get("p9") == "a9");

    // 2. OOM on overflow allocation must not call std::terminate(); must return nullptr and clear params
    RouteParamsView oom_params;
    g_fail_all_allocs.store(true, std::memory_order_release);
    auto* oom_entry = router.find_handler_view(
        HttpMethod::GET, "/v1/v2/v3/v4/v5/v6/v7/v8/v9/v10", oom_params);
    g_fail_all_allocs.store(false, std::memory_order_release);
    assert(oom_entry == nullptr);
    assert(oom_params.empty());

    RouteParamsView oom_greedy_params;
    g_fail_all_allocs.store(true, std::memory_order_release);
    auto* oom_greedy_entry = router.find_handler_view(
        HttpMethod::GET, "/g/a1/a2/a3/a4/a5/a6/a7/a8/a9/rest/tail", oom_greedy_params);
    g_fail_all_allocs.store(false, std::memory_order_release);
    assert(oom_greedy_entry == nullptr);
    assert(oom_greedy_params.empty());

    // 3. Matching succeeds again once OOM is disarmed
    auto* retry_entry = router.find_handler_view(
        HttpMethod::GET, "/v1/v2/v3/v4/v5/v6/v7/v8/v9/v10", oom_params);
    assert(retry_entry != nullptr && retry_entry->handler != nullptr);
    assert(oom_params.size() == 10);
    assert(oom_params.get("p10") == "v10");

}

int main() {

    try {
        test_exact_match();
        test_path_parameters();
        test_wildcard();
        test_multiple_methods();
        test_priority_matching();
        test_router_operations();
        test_edge_cases();
        test_proxy_mounting();
        test_try_files_mounting();
        test_fallback_proxy_config();
        test_many_path_parameters_and_oom_safety();

        return 0;
    } catch (const std::exception& e) {
        return 1;
    }
}
