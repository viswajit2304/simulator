#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "${BASH_SOURCE[0]}")"
mkdir -p build
compiler="${CXX:-c++}"
"$compiler" -std=c++20 -O2 -pthread -Wall -Wextra -Wpedantic -I include src/main.cpp -o build/feed_engine
"$compiler" -std=c++20 -O2 -pthread -Wall -Wextra -Wpedantic -I include bench/queue_bench.cpp -o build/queue_bench
"$compiler" -std=c++20 -O2 -pthread -Wall -Wextra -Wpedantic -I include bench/false_sharing.cpp -o build/false_sharing_bench
"$compiler" -std=c++20 -O2 -pthread -Wall -Wextra -Wpedantic -I include tests/tests.cpp -o build/feed_engine_tests
echo "Built feed_engine, queue_bench, false_sharing_bench and feed_engine_tests in build/"
