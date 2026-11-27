#!/usr/bin/env bash
# Configures, builds, and tests http-proxy-server from a clean clone:
#   - Debug build + CTest (unit tests: http_parser, lru_cache, thread_pool)
#   - AddressSanitizer + UndefinedBehaviorSanitizer build + CTest
#   - ThreadSanitizer build + CTest (this project is multithreaded)
#   - Python integration test suite (pytest) against the Debug build:
#     forwarding, caching, timeouts, overload/503, graceful shutdown
#   - the async load generator, writing results/load_test.csv
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT_DIR"

if ! command -v cmake >/dev/null 2>&1; then
  if command -v brew >/dev/null 2>&1; then
    echo "cmake not found; installing via Homebrew..."
    brew install cmake
  else
    echo "error: cmake not found and Homebrew is not available; install cmake manually." >&2
    exit 1
  fi
fi

build_and_test() {
  local dir="$1"
  shift
  echo "=== Configuring $dir ($*) ==="
  cmake -S . -B "$dir" -DCMAKE_BUILD_TYPE=Debug "$@"
  echo "=== Building $dir ==="
  cmake --build "$dir" -j"$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)"
  echo "=== Testing $dir ==="
  ctest --test-dir "$dir" --output-on-failure
}

build_and_test build
build_and_test build-asan -DENABLE_ASAN=ON
build_and_test build-tsan -DENABLE_TSAN=ON

echo "=== Setting up Python virtualenv ==="
if [ ! -x "$ROOT_DIR/.venv/bin/python" ]; then
  python3 -m venv "$ROOT_DIR/.venv"
fi
"$ROOT_DIR/.venv/bin/pip" install --quiet --upgrade pip
"$ROOT_DIR/.venv/bin/pip" install --quiet -r requirements.txt

echo "=== Running Python integration tests (against build/proxy_server) ==="
PROXY_BINARY="$ROOT_DIR/build/proxy_server" "$ROOT_DIR/.venv/bin/python" -m pytest tests/integration -v

echo "=== Running load generator benchmark -> results/load_test.csv ==="
mkdir -p results
"$ROOT_DIR/.venv/bin/python" scripts/load_generator.py --out results/load_test.csv

echo
echo "All builds and tests passed."
