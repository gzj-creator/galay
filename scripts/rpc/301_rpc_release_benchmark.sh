#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
RESULT_DIR="${RPC_RESULT_DIR:-${ROOT_DIR}/benchmark/results/rpc}"
REQUESTS="${RPC_BENCH_REQUESTS:-10000}"
PAYLOAD="${RPC_BENCH_PAYLOAD:-128}"

mkdir -p "${RESULT_DIR}"

BIN_DIR="$("${ROOT_DIR}/scripts/common/107_mcpp.py" --bin-dir --profile benchmark --features rpc,benchmarks)"

{
  echo "# galay-rpc release benchmark"
  date
  uname -a
  echo "requests=${REQUESTS}"
  echo "payload=${PAYLOAD}"
  echo "bin_dir=${BIN_DIR}"
  echo "wire=galay-rpc-custom-frame"
  echo
  echo "scenario=network_unary_loopback"
  "${BIN_DIR}/benchmark_rpc_unary_loopback_latency" 1000
  echo
  echo "scenario=in_process_stream_frame_codec"
  "${BIN_DIR}/benchmark_rpc_stream_pressure" "${REQUESTS}" "${PAYLOAD}"
  echo
  echo "scenario=in_process_admission_control"
  "${BIN_DIR}/benchmark_rpc_unary_concurrent_pressure" "${REQUESTS}"
  echo
  echo "scenario=in_process_pool_state"
  "${BIN_DIR}/benchmark_rpc_pool_pressure" "${REQUESTS}"
  echo
  echo "scenario=in_process_managed_client_state"
  "${BIN_DIR}/benchmark_rpc_managed_client_pressure" "${REQUESTS}"
  echo
  echo "scenario=in_process_wire_codec"
  "${BIN_DIR}/benchmark_rpc_payload_scaling" "${REQUESTS}" "${PAYLOAD}"
} | tee "${RESULT_DIR}/galay-rpc-release.txt"
