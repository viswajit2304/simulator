#!/usr/bin/env bash
set -euo pipefail
qmm_root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
qmm_build="${QMM_BUILD_DIR:-$qmm_root/build}"
qmm_cmake="${CMAKE:-cmake}"
if command -v "$qmm_cmake" >/dev/null 2>&1; then
    "$qmm_cmake" -S "$qmm_root" -B "$qmm_build" -DCMAKE_BUILD_TYPE=Release
    "$qmm_cmake" --build "$qmm_build" --parallel
else
    # A compiler-only route for laptops with Xcode tools but no CMake yet.
    qmm_cxx="${CXX:-c++}"
    echo "CMake unavailable; building Release binaries directly with $qmm_cxx."
    mkdir -p "$qmm_build"
    qmm_flags=(-std=c++20 -O2 -DNDEBUG -pthread -I "$qmm_root/include")
    if [[ "$(uname -s)" == Linux ]]; then qmm_flags+=(-D_GNU_SOURCE); fi
    qmm_sources=(src/main.cpp bench/queue_bench.cpp bench/affinity_bench.cpp tests/run_tests.cpp tests/pipeline_tests.cpp tests/platform_tests.cpp)
    qmm_targets=(qmm_sim queue_bench affinity_bench qmm_tests qmm_pipeline_tests qmm_platform_tests)
    for ((i=0; i<${#qmm_sources[@]}; ++i)); do
        "$qmm_cxx" "${qmm_flags[@]}" "$qmm_root/${qmm_sources[$i]}" -o "$qmm_build/${qmm_targets[$i]}"
    done
fi
echo "Binaries ready in $qmm_build"
