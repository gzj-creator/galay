#include <galay/cpp/galay-doc/ui_assets.h>
#include <galay/cpp/galay-http/server/api_contract.h>

#include <array>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <new>
#include <string_view>
#include <unistd.h>

#if !defined(__SANITIZE_ADDRESS__) && (!defined(__has_feature) || !__has_feature(address_sanitizer))
#define GALAY_DOC_TRACK_PEAK_ALLOC 1
#else
#define GALAY_DOC_TRACK_PEAK_ALLOC 0
#endif

namespace {

#if GALAY_DOC_TRACK_PEAK_ALLOC
bool g_track_alloc = false;
std::size_t g_max_alloc = 0;

void* track_allocate(std::size_t size)
{
    if (g_track_alloc && size > g_max_alloc) {
        g_max_alloc = size;
    }
    if (void* ptr = std::malloc(size == 0 ? 1 : size)) {
        return ptr;
    }
    std::abort();
}
#endif

void require(bool condition, std::string_view message)
{
    if (condition) return;
    std::cerr << "api.embedded: " << message << '\n';
    std::exit(1);
}

} // namespace

#if GALAY_DOC_TRACK_PEAK_ALLOC
void* operator new(std::size_t size) { return track_allocate(size); }
void* operator new[](std::size_t size) { return track_allocate(size); }
void operator delete(void* ptr) noexcept { std::free(ptr); }
void operator delete(void* ptr, std::size_t) noexcept { std::free(ptr); }
void operator delete[](void* ptr) noexcept { std::free(ptr); }
void operator delete[](void* ptr, std::size_t) noexcept { std::free(ptr); }
#endif

int main()
{
    namespace fs = std::filesystem;
    std::array<char, 40> directory{};
    constexpr std::string_view pattern = "/tmp/galay-doc-embedded-XXXXXX";
    require(pattern.copy(directory.data(), pattern.size()) == pattern.size(), "copy directory template");
    require(::mkdtemp(directory.data()) != nullptr, "create empty deployment directory");
    std::error_code error;
    const auto previous = fs::current_path(error);
    require(!error, "read working directory");
    fs::current_path(directory.data(), error);
    require(!error, "switch to empty deployment directory");

    galay::api::router_detail::PreparedRoutes prepared;
    prepared.document = std::make_shared<const std::string>(
        R"({"openapi":"3.1.0","info":{"title":"Embedded","version":"1"},"paths":{}})");
#if GALAY_DOC_TRACK_PEAK_ALLOC
    g_max_alloc = 0;
    g_track_alloc = true;
#endif
    const auto installed = galay::api::router_detail::install_docs(prepared);
#if GALAY_DOC_TRACK_PEAK_ALLOC
    g_track_alloc = false;
    // Embedded Swagger UI bundle is >1.4 MiB in .rodata; zero-copy Resource must never heap-duplicate it.
    require(g_max_alloc < 64 * 1024, "embedded Swagger UI assets must reference .rodata zero-copy without heap duplication");
#endif
    fs::current_path(previous, error);
    require(!error, "restore working directory");
    require(fs::remove(directory.data(), error) && !error, "remove empty deployment directory");
    if (!installed) std::cerr << installed.error().message << '\n';
    require(installed.has_value(), "default documentation must not require a resource directory");
    require(prepared.docs_installed, "document installation marks document routes as installed");
    constexpr std::array names{
        "swagger-ui.css", "swagger-ui-bundle.js", "swagger-ui-standalone-preset.js",
        "favicon-16x16.png", "favicon-32x32.png", "LICENSE", "NOTICE", "README.md", "SHA256SUMS"};
    for (const auto name : names) {
        require(prepared.router.find_handler(galay::http::HttpMethod::GET,
                    std::string("/docs/") + name).fast_handler != nullptr,
                "embedded UI and provenance routes must exist without deployed files");
    }
    require(prepared.router.find_handler(galay::http::HttpMethod::GET, "/openapi.json").fast_handler != nullptr,
            "default documentation installs the API description");
    std::cout << "Embedded UI installs from an empty working directory\n";
}
