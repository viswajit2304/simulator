#!/usr/bin/env bash
set -euo pipefail
qmm_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
qmm_build="${QMM_BUILD_DIR:-$qmm_root/build}"
bash "$qmm_root/scripts/build.sh"
"$qmm_build/qmm_tests"
"$qmm_build/qmm_pipeline_tests"
"$qmm_build/qmm_platform_tests"
"$qmm_build/qmm_sim" --events "${1:-2000000}" --rate "${2:-1000000}" --metrics-out "$qmm_build/metrics.json"
"$qmm_build/queue_bench" --json "$qmm_build/bench.json"
"$qmm_build/affinity_bench"
python3 "$qmm_root/scripts/gen-dashboard-data.py" --metrics "$qmm_build/metrics.json" --bench "$qmm_build/bench.json"
echo "Open $qmm_root/docs/dashboard.html to view the report."
