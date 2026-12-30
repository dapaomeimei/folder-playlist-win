#!/bin/bash
# 编译并运行播放列表纯逻辑的单元测试（不依赖 OBS）
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$ROOT/build/playlist_test"
mkdir -p "$ROOT/build"
clang++ -std=c++17 -O2 -Wall -Wextra -o "$OUT" "$ROOT/tests/playlist_test.cpp" "$ROOT/src/playlist.cpp"
"$OUT"
