#!/usr/bin/env bash
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "${root}"

check_features() {
  local features="$1" expects_ssl="$2" bin_dir
  bin_dir="$(scripts/common/107_mcpp.py --bin-dir --release --strict --features "${features}" -j "${MCPP_JOBS:-4}")"
  python3 - "${bin_dir}/../resolution.json" "${expects_ssl}" <<'CHECK'
import json
import sys

with open(sys.argv[1]) as source:
    packages = json.load(source)["graph"]["packages"]
resolved = {p["package"]["name"] for p in packages}
if ("openssl" in resolved) != (sys.argv[2] == "yes"):
    raise SystemExit(f"Unexpected OpenSSL dependency selection in {resolved}")
CHECK
}

check_features kernel no
check_features http,websocket,http2,redis no
check_features http,websocket,http2,redis,ssl yes
