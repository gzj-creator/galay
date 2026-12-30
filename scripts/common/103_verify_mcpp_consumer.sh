#!/usr/bin/env bash
set -euo pipefail

# Compile public headers and named modules from a separate mcpp package.
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
project="$("$root/scripts/common/107_mcpp.py" --project-dir)"
work="$(mktemp -d "${TMPDIR:-/tmp}/galay-consumer.XXXXXXXX")"
trap 'rm -rf -- "$work"' EXIT
ln -s "$project" "$work/galay"
cd "$work"
mkdir src
cat > src/headers.cc <<'CPP'
#include <galay/cpp/galay-kernel/async/async_aio.h>
#include <galay/cpp/galay-kernel/async/async_file.h>
#include <galay/cpp/galay-kernel/async/async_file_watcher.h>
#include <galay/cpp/galay-kernel/core/runtime.h>
#include <galay/cpp/galay-http/protoc/http_request.h>
#include <galay/cpp/galay-ssl/ssl/ssl_context.h>

#ifndef GALAY_SSL_FEATURE_ENABLED
#error "The SSL feature must reach consumers"
#endif
#if defined(__linux__) && !defined(USE_IOURING)
static_assert(sizeof(galay::async::AsyncAio) > 0);
#else
static_assert(sizeof(galay::async::AsyncFile) > 0);
#endif
static_assert(sizeof(galay::async::AsyncFileWatcher) > 0);
static_assert(sizeof(galay::ssl::SslContext) > 0);

int main()
{
    galay::http::HttpRequest request;
    auto runtime = galay::kernel::RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!runtime.start()) return 1;
    runtime.stop();
}
CPP
cat > src/modules.cc <<'CPP'
import galay.kernel;
import galay.http;
import galay.ssl;

int main()
{
    galay::http::HttpRequest request;
    auto runtime = galay::kernel::RuntimeBuilder().io_scheduler_count(1).parallel_scheduler_count(0).build();
    if (!runtime.start()) return 1;
    runtime.stop();
}
CPP

check_consumer() {
    local backend="$1" linkage="$2" extra includes
    case "$backend" in
        default) extra='' ;;
        backend-epoll|backend-io-uring|backend-kqueue) extra=", \"$backend\"" ;;
        *) echo "Unknown backend $backend" >&2; exit 2 ;;
    esac
    cat > mcpp.toml <<TOML
[package]
name = "consumer"
namespace = "galay-check"
version = "0.1.0"
standard = "c++23"

[toolchain]
default = "gcc@16.2.0"
macos = "llvm@23.1.3"

[build]
cxx_runtime = "host-coupled"

[dependencies]
gzj-creator.galay = { path = "galay", features = ["http", "ssl"$extra], linkage = "$linkage" }

[targets]
headers = { kind = "bin", main = "src/headers.cc" }
modules = { kind = "bin", main = "src/modules.cc" }
TOML
    if [[ "$backend" == backend-io-uring ]]; then
        # build.mcpp obtains this path for Galay. Public header users also
        # need the same target headers in their own compiler's search path.
        includes="$(pkg-config --variable=includedir liburing)"
        [[ -n "$includes" ]]
        printf '\n[target.linux.build]\ninclude_dirs_after = ["%s"]\n' "$includes" >> mcpp.toml
    fi
    echo "Checking mcpp consumer ($backend, $linkage)"
    mcpp build --release --strict -j "${MCPP_JOBS:-4}"
    for bin in headers modules; do
        mcpp run --release --locked --offline "$bin"
    done
}

for backend in "${@:-default}"; do
    check_consumer "$backend" static
    check_consumer "$backend" shared
done
