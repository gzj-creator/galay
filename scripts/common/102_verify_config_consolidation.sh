#!/usr/bin/env bash
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"

if [[ -e "${root}/src/cpp/galay-etcd/async/config.h" ||
      -e "${root}/src/cpp/galay-mysql/async/config.h" ||
      -e "${root}/src/cpp/galay-mongo/async/config.h" ||
      -e "${root}/src/cpp/galay-redis/async/config.h" ||
      -e "${root}/src/cpp/galay-redis/base/redis_config.cc" ]]; then
  echo "obsolete config files still exist" >&2
  exit 1
fi

run_obsolete_scan() {
  local message="$1"
  local pattern="$2"
  local status
  shift 2

  set +e
  rg -n "${pattern}" "$@"
  status=$?
  set -e

  if [[ "${status}" -eq 0 ]]; then
    echo "${message}" >&2
    exit 1
  fi
  if [[ "${status}" -gt 1 ]]; then
    exit "${status}"
  fi
}

config_scan_paths=(
  "${root}/src/cpp/galay-etcd"
  "${root}/src/cpp/galay-mysql"
  "${root}/src/cpp/galay-mongo"
  "${root}/src/cpp/galay-redis"
  "${root}/test/cpp/etcd"
  "${root}/test/cpp/mysql"
  "${root}/test/cpp/mongo"
  "${root}/test/cpp/redis"
  "${root}/test/cpp/config"
  "${root}/examples/cpp/etcd"
  "${root}/examples/cpp/mysql"
  "${root}/examples/cpp/mongo"
  "${root}/examples/cpp/redis"
  "${root}/benchmark/cpp/etcd"
  "${root}/benchmark/cpp/mysql"
  "${root}/benchmark/cpp/mongo"
  "${root}/benchmark/cpp/redis"
  "${root}/docs/cpp/modules/etcd"
  "${root}/docs/cpp/modules/mysql"
  "${root}/docs/cpp/modules/mongo"
  "${root}/docs/cpp/modules/redis"
)
existing_config_paths=()
for path in "${config_scan_paths[@]}"; do
  if [[ -d "${path}" ]]; then
    existing_config_paths+=("${path}")
  fi
done

if [[ "${#existing_config_paths[@]}" -gt 0 ]]; then
  run_obsolete_scan \
    "obsolete config include or compatibility API remains" \
    'galay-etcd/async/(config|client_cfg)\.h|galay-mysql/async/config\.h|galay-mongo/async/config\.h|galay-redis/async/config\.h' \
    "${existing_config_paths[@]}"
fi

redis_scan_paths=(
  "${root}/src/cpp/galay-redis"
  "${root}/test/cpp/redis"
  "${root}/examples/cpp/redis"
  "${root}/benchmark/cpp/redis"
  "${root}/docs/cpp/modules/redis"
)
existing_redis_paths=()
for path in "${redis_scan_paths[@]}"; do
  if [[ -d "${path}" ]]; then
    existing_redis_paths+=("${path}")
  fi
done

if [[ "${#existing_redis_paths[@]}" -gt 0 ]]; then
  run_obsolete_scan \
    "obsolete config include or compatibility API remains" \
    'std::any|\bRedisConfig\b|RedisConnectionOption|getConnectOption|getParams' \
    "${existing_redis_paths[@]}"
fi

cd "${root}"
exec scripts/common/107_mcpp.py test --profile release config/t_module_config_surface
