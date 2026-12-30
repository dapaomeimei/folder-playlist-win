#!/bin/bash
# 在 macOS 上编译 / 安装 本插件（直接使用已安装的 OBS.app 自带的 libobs）
#
# 用法：
#   scripts/build-macos.sh            只编译，产物在 build/folder-playlist.plugin
#   scripts/build-macos.sh --install  编译并安装到当前用户的 OBS 插件目录
#
# 可选环境变量：
#   OBS_APP=/Applications/OBS.app       OBS 应用路径
#   OBS_SOURCE_DIR=/path/to/obs-studio  已有 OBS 源码目录（跳过自动下载头文件）

set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OBS_APP="${OBS_APP:-/Applications/OBS.app}"
BUILD_DIR="$ROOT/build"
PLUGIN_NAME="folder-playlist"
BUNDLE="$BUILD_DIR/$PLUGIN_NAME.plugin"
INSTALL_DIR="$HOME/Library/Application Support/obs-studio/plugins"

DO_INSTALL=0
for arg in "$@"; do
	case "$arg" in
	--install) DO_INSTALL=1 ;;
	-h | --help)
		sed -n '2,12p' "$0"
		exit 0
		;;
	*)
		echo "未知参数: $arg" >&2
		exit 1
		;;
	esac
done

if [ ! -d "$OBS_APP" ]; then
	echo "找不到 OBS: $OBS_APP（可以用 OBS_APP=... 指定）" >&2
	exit 1
fi

OBS_VERSION="$(defaults read "$OBS_APP/Contents/Info.plist" CFBundleShortVersionString)"
FRAMEWORKS="$OBS_APP/Contents/Frameworks"
if [ ! -d "$FRAMEWORKS/libobs.framework" ]; then
	echo "在 $FRAMEWORKS 里找不到 libobs.framework" >&2
	exit 1
fi

# ---- 1. 准备 libobs 头文件 -------------------------------------------------
if [ -n "${OBS_SOURCE_DIR:-}" ]; then
	OBS_SRC="$OBS_SOURCE_DIR"
else
	OBS_SRC="$BUILD_DIR/obs-src"
	if [ ! -f "$OBS_SRC/libobs/obs.h" ]; then
		echo "==> 下载 OBS $OBS_VERSION 源码（只为了拿 libobs 头文件，约 15MB）"
		mkdir -p "$BUILD_DIR"
		TARBALL="$BUILD_DIR/obs-$OBS_VERSION.tar.gz"
		curl -fL --retry 3 -o "$TARBALL" \
			"https://codeload.github.com/obsproject/obs-studio/tar.gz/refs/tags/$OBS_VERSION"
		rm -rf "$OBS_SRC"
		mkdir -p "$OBS_SRC"
		tar -xzf "$TARBALL" -C "$OBS_SRC" --strip-components=1
		rm -f "$TARBALL"
	fi
fi

# 头文件里的 LIBOBS_API_VER 必须和你安装的 OBS 版本一致，否则 OBS 会拒绝加载
HEADER_VER="$(grep -E '#define LIBOBS_API_(MAJOR|MINOR|PATCH)_VER' "$OBS_SRC/libobs/obs-config.h" |
	sed -E 's/.*VER ([0-9]+).*/\1/' | paste -sd. -)"
if [ "$HEADER_VER" != "$OBS_VERSION" ]; then
	echo "警告: 头文件版本 ($HEADER_VER) 与已安装的 OBS ($OBS_VERSION) 不一致；" >&2
	echo "      如果 OBS 加载插件失败，请删除 $OBS_SRC 后重新运行本脚本" >&2
fi

# ---- 2. 编译 ----------------------------------------------------------------
echo "==> 编译 $PLUGIN_NAME (OBS $OBS_VERSION)"
mkdir -p "$BUNDLE/Contents/MacOS" "$BUNDLE/Contents/Resources"

EXTRA_FLAGS=()

# OBS 33 起 obs-config.h 会 #include "obsconfig.h"（这份头文件是 cmake 生成的，
# 源码里只有 .in 模板），自己生成一份够用的放进 build 目录
if grep -q 'include "obsconfig.h"' "$OBS_SRC/libobs/obs-config.h"; then
	GEN_DIR="$BUILD_DIR/obs-gen"
	mkdir -p "$GEN_DIR"
	cat >"$GEN_DIR/obsconfig.h" <<'EOF'
#pragma once
#define OBS_DATA_PATH "../Resources"
#define OBS_PLUGIN_PATH "../PlugIns"
#define OBS_PLUGIN_DESTINATION "PlugIns"
#define OBS_RELEASE_CANDIDATE 0
#define OBS_BETA 0
EOF
	EXTRA_FLAGS+=(-I"$GEN_DIR")
fi

# OBS 33 起 libobs 的 SSE 兼容层依赖 simde 头文件
if grep -q 'simde/x86/sse2.h' "$OBS_SRC/libobs/util/sse-intrin.h"; then
	SIMDE_DIR="$BUILD_DIR/simde"
	if [ ! -f "$SIMDE_DIR/simde/x86/sse2.h" ]; then
		echo "==> 下载 simde 头文件"
		mkdir -p "$SIMDE_DIR"
		curl -fL --retry 3 "https://github.com/simd-everywhere/simde/archive/refs/heads/master.tar.gz" |
			tar -xz -C "$SIMDE_DIR" --strip-components=1
	fi
	EXTRA_FLAGS+=(-I"$SIMDE_DIR")
fi

clang++ -std=c++17 -O2 -fPIC -bundle -Wall -Wextra \
	-I"$OBS_SRC/libobs" "${EXTRA_FLAGS[@]}" \
	-F"$FRAMEWORKS" -framework libobs \
	-Wl,-rpath,"$FRAMEWORKS" \
	-o "$BUNDLE/Contents/MacOS/$PLUGIN_NAME" \
	"$ROOT/src/plugin-main.cpp" \
	"$ROOT/src/folder-playlist-source.cpp" \
	"$ROOT/src/playlist.cpp"

cp "$ROOT/packaging/macos/Info.plist" "$BUNDLE/Contents/Info.plist"
codesign --force --sign - "$BUNDLE" >/dev/null 2>&1 || true

echo "==> 编译完成: $BUNDLE"

# ---- 3. 安装 ----------------------------------------------------------------
if [ "$DO_INSTALL" = "1" ]; then
	echo "==> 安装到 $INSTALL_DIR/$PLUGIN_NAME.plugin"
	mkdir -p "$INSTALL_DIR"
	rm -rf "$INSTALL_DIR/$PLUGIN_NAME.plugin"
	cp -R "$BUNDLE" "$INSTALL_DIR/$PLUGIN_NAME.plugin"
	echo "==> 已安装。重启 OBS 后，在「来源 → +」里找到「文件夹视频播放列表」"
fi
