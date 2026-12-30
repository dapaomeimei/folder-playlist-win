#!/usr/bin/env bash
# 一键同时发布 macOS (Apple Silicon) 与 Windows 双平台包到 GitHub Releases
# 用法：scripts/release-both.sh <tag> [obs_version] [标题]
#   例：scripts/release-both.sh v0.5.1 33.0.3
# 流程：本机编译苹果版 bundle（免费秒出）+ GitHub Actions 云端编译 Windows .dll，
#       两个平台的安装包一起上传到同一个 GitHub Release（已有则更新，无则新建）。

set -euo pipefail
export LC_ALL=en_US.UTF-8

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TAG="${1:?请提供版本标签，如 v0.5.1}"
OBS_VER="${2:-33.0.3}"
TITLE="${3:-文件夹视频播放列表 ${TAG} (macOS + Windows)}"
GH_BIN="${GH_BIN:-${HOME}/.local/bin/gh}"
if [ ! -x "${GH_BIN}" ]; then GH_BIN="$(command -v gh)"; fi
cd "${ROOT}"
REPO="$(${GH_BIN} repo view --json nameWithOwner --jq .nameWithOwner 2>/dev/null || true)"
if [ -z "${REPO}" ]; then
  REPO="dapaomeimei/folder-playlist-win"
fi

WORK="$(mktemp -d)"
trap 'rm -rf "${WORK}"' EXIT

echo "==> 1) 本机编译 macOS Apple Silicon 版本 (OBS ${OBS_VER})"
OBS_SOURCE_DIR="${ROOT}/build/obs-src" bash "${ROOT}/scripts/build-macos.sh"
MAC_BUNDLE="${ROOT}/build/folder-playlist.plugin"
mkdir -p "${WORK}/macpkg"
cp -R "${MAC_BUNDLE}" "${WORK}/macpkg/folder-playlist.plugin"
cat > "${WORK}/macpkg/安装说明.txt" <<EOF
文件夹视频播放列表 — macOS 苹果版安装说明 (${TAG}，Apple Silicon M 系列芯片专用)

适用：M1 / M2 / M3 / M4 等苹果自研芯片 Mac（针对 OBS ${OBS_VER} 编译），不支持 Intel 芯片 Mac。
安装：退出 OBS，把 folder-playlist.plugin 复制到 ~/Library/Application Support/obs-studio/plugins/ 后重启 OBS。
若提示“插件已损坏”，在终端执行：
  xattr -dr com.apple.quarantine ~/Library/Application\\ Support/obs-studio/plugins/folder-playlist.plugin
EOF
MAC_ZIP="${WORK}/folder-playlist-${TAG}-macos-apple-silicon-arm64.zip"
(cd "${WORK}/macpkg" && zip -r -y "${MAC_ZIP}" "folder-playlist.plugin" "安装说明.txt" >/dev/null)
echo "    Mac 包已生成"

echo "==> 2) 推送源码并触发云端编译 Windows x64 版本"
git push origin main
${GH_BIN} workflow run build-windows.yml --repo "${REPO}" --ref main -f obs_version="${OBS_VER}"
sleep 12
RUN_ID=""
for _ in $(seq 1 20); do
  RUN_ID="$(${GH_BIN} run list --repo "${REPO}" --workflow build-windows.yml --limit 1 --json databaseId --jq '.[0].databaseId' 2>/dev/null || true)"
  if [ -n "${RUN_ID}" ] && [ "${RUN_ID}" != "null" ]; then break; fi
  sleep 3
done
if [ -z "${RUN_ID}" ] || [ "${RUN_ID}" = "null" ]; then echo "未获取到 Windows 编译 run id" >&2; exit 1; fi
echo "    Windows 编译 run id: ${RUN_ID}"
START=$(date +%s)
while true; do
  ST=$(${GH_BIN} api "repos/${REPO}/actions/runs/${RUN_ID}" --jq '.status + " " + (.conclusion // "")' 2>/dev/null || echo "retry")
  echo "    云端状态: ${ST}"
  case "${ST}" in
    "completed success") break ;;
    completed*) echo "Windows 云端编译失败" >&2; exit 1 ;;
  esac
  [ $(( $(date +%s) - START )) -gt 600 ] && { echo "编译超时" >&2; exit 1; }
  sleep 15
done

mkdir -p "${WORK}/dl"
${GH_BIN} run download "${RUN_ID}" --repo "${REPO}" --dir "${WORK}/dl"
INNER_ZIP=$(find "${WORK}/dl" -name "*.zip" | head -n 1)
WIN_ZIP="${WORK}/folder-playlist-${TAG}-windows-x64.zip"
cp "${INNER_ZIP}" "${WIN_ZIP}"

echo "==> 3) 上传两个平台安装包到 GitHub Release (${TAG})"
SHA_M=$(shasum -a 256 "${MAC_ZIP}" | awk '{print $1}')
SHA_W=$(shasum -a 256 "${WIN_ZIP}" | awk '{print $1}')
cat > "${WORK}/notes.md" <<EOF
### 文件夹视频播放列表 ${TAG}（macOS 苹果版 + Windows 双平台发布）

- 适用：本版针对 **OBS ${OBS_VER}** 编译；Windows 版支持 Windows 64 位同主次版本（如 33.x），Mac 版仅支持 Apple Silicon（M 系列芯片，arm64）Mac。
- 核心功能：正序/倒序/乱序列表播放；乱序每轮重洗无限循环 / 单曲循环 / 不循环；首帧纹理预热 + 交叉淡化切换视频不闪；跳过片头/片尾秒数；随机播放百分比（填 >0 时随机起点只播指定比例时长并忽略片头片尾）；硬解；支持中文路径。

#### 安装说明
- **Windows**（附件 \`$(basename "${WIN_ZIP}")\`）：退出 OBS → 按 Win+R 输入 \`%APPDATA%\\obs-studio\\plugins\` 回车 → 复制覆盖 \`folder-playlist\` 文件夹 → 重启 OBS。
- **macOS 苹果版**（附件 \`$(basename "${MAC_ZIP}")\`）：退出 OBS → 把 \`folder-playlist.plugin\` 放进 \`~/Library/Application Support/obs-studio/plugins/\` → 重启 OBS。若提示“插件已损坏”，终端执行：
  \`\`\`bash
  xattr -dr com.apple.quarantine ~/Library/Application\\ Support/obs-studio/plugins/folder-playlist.plugin
  \`\`\`

SHA256：
- Windows: \`${SHA_W}\`
- macOS: \`${SHA_M}\`
EOF

if ${GH_BIN} release view "${TAG}" --repo "${REPO}" >/dev/null 2>&1; then
  ${GH_BIN} release upload "${TAG}" "${WIN_ZIP}" "${MAC_ZIP}" --repo "${REPO}" --clobber
  ${GH_BIN} release edit "${TAG}" --repo "${REPO}" --title "${TITLE}" --notes-file "${WORK}/notes.md"
else
  ${GH_BIN} release create "${TAG}" "${WIN_ZIP}" "${MAC_ZIP}" --repo "${REPO}" --target main --title "${TITLE}" --notes-file "${WORK}/notes.md"
fi
${GH_BIN} release view "${TAG}" --repo "${REPO}" --json url,assets --jq '{url: .url, assets: [.assets[].name]}'
