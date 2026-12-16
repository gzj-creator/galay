#!/usr/bin/env bash
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
cd "${root}"
bin_dir="$(scripts/common/107_mcpp.py --bin-dir --release --features doc,http2,ssl,integration)"
exec node test/cpp/api/transport_acceptance.cjs "${bin_dir}/test_api_t11_transport_server" \
  "${1:-target/transport-evidence}"
