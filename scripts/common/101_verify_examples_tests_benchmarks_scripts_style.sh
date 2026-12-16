#!/usr/bin/env bash
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "${root}"

python3 scripts/common/100_audit_examples_tests_benchmarks_scripts_style.py

for test in test/scripts/t*.py; do
  python3 -B "${test}"
done

scripts/common/107_mcpp.py test --list
