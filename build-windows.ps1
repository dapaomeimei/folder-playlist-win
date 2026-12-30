# 文件夹视频播放列表 — Windows 一键编译与安装脚本
# 由根目录的「一键编译安装-Windows.bat」自动调用，也可在 PowerShell 中直接运行。
# 原理：
#   1. 自动检测你电脑上 OBS 的安装目录与精确版本号（如 33.0.3）。
#   2. 下载对应版本的 OBS 源码头文件（仅 libobs 头文件，约 15MB），不编译 OBS 本体。
#   3. 从你本机 OBS 的 libobs.dll 导出符号生成链接导入库 libobs.lib（无需几 GB 的 OBS 依赖包或 Qt）。
#   4. 用 Visual Studio C++ 编译器（cl.exe）把插件编译成 folder-playlist.dll。
#   5. 复制到当前用户的 OBS 插件目录 %APPDATA%\obs-studio\plugins\folder-playlist\bin\64bit\（免管理员权限）。

param(
	[string]$ObsDir = ""
)

$ErrorActionPreference = "Stop"
$ProgressPreference = "SilentlyContinue"

function Write-Step($msg) {
	Write-Host "`n=== $msg ===" -ForegroundColor Cyan
}

# 检查目录是否为合法的 OBS 安装目录（含 bin\64bit\libobs.dll）
function Test-ObsDir($dir) {
	return ($dir -and ((Test-Path (Join-Path $dir "bin\64bit\obs.dll")) -or (Test-Path (Join-Path $dir "bin\64bit\libobs.dll"))))
}

# 1. 定位 OBS 安装目录
if (-not (Test-ObsDir $ObsDir)) {
	$candidates = @(
		"$env:ProgramFiles\obs-studio",
		"${env:ProgramFiles(x86)}\obs-studio",
		"$env:LOCALAPPDATA\Programs\obs-studio",
		"${env:ProgramFiles(x86)}\Steam\steamapps\common\OBS Studio",
		"$env:ProgramFiles\Steam\steamapps\common\OBS Studio"
	)
	foreach ($keyPath in @(
		"HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\OBS Studio",
		"HKCU:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\OBS Studio",
		"HKLM:\SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall\OBS Studio"
	)) {
		try {
			$loc = (Get-ItemProperty -Path $keyPath -ErrorAction Stop).InstallLocation
			if ($loc) { $candidates = @($loc) + $candidates }
		} catch {}
	}
	$ObsDir = $null
	foreach ($c in $candidates) {
		if (Test-ObsDir $c) { $ObsDir = $c; break }
	}
}

if (-not (Test-ObsDir $ObsDir)) {
	Write-Host "没能自动找到 OBS 安装目录，请在弹出的窗口中选择你的 OBS 安装文件夹（例如 C:\Program Files\obs-studio）..." -ForegroundColor Yellow
	Add-Type -AssemblyName System.Windows.Forms | Out-Null
	$dlg = New-Object System.Windows.Forms.FolderBrowserDialog
	$dlg.Description = "请选择 OBS Studio 的安装文件夹（包含 bin 文件夹的那一层）"
	$dlg.ShowNewFolderButton = $false
	if ($dlg.ShowDialog() -eq [System.Windows.Forms.DialogResult]::OK) {
		$ObsDir = $dlg.SelectedPath
	}
}

if (-not (Test-ObsDir $ObsDir)) {
	throw "所选目录不是有效的 OBS 安装目录（缺少 bin\64bit\obs.dll）。请确认 OBS 已安装后重试。"
}
$ObsDir = (Resolve-Path $ObsDir).Path
$libobsDll = Join-Path $ObsDir "bin\64bit\obs.dll"
if (-not (Test-Path $libobsDll)) { $libobsDll = Join-Path $ObsDir "bin\64bit\libobs.dll" }
$obsExe = Join-Path $ObsDir "bin\64bit\obs64.exe"

# 2. 读取 OBS 精确版本号
$verInfo = (Get-Item $obsExe).VersionInfo
$rawVer = "$($verInfo.ProductVersion) $($verInfo.FileVersion)"
$m = [regex]::Match($rawVer, "\d+\.\d+\.\d+")
if (-not $m.Success) { throw "无法从 obs64.exe 读取 OBS 版本号" }
$ObsVer = $m.Value
Write-Step "检测到本机 OBS：$ObsDir (版本 $ObsVer)"

# 3. 下载并解压对应版本源码头文件
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$cacheRoot = Join-Path $root "build\win-cache"
New-Item -ItemType Directory -Force -Path $cacheRoot | Out-Null
$srcDir = Join-Path $cacheRoot "obs-src-$ObsVer"
if (-not (Test-Path (Join-Path $srcDir "libobs\obs.h"))) {
	$tarball = Join-Path $cacheRoot "obs-$ObsVer.tar.gz"
	if (-not (Test-Path $tarball)) {
		Write-Step "下载 OBS $ObsVer 源码头文件包"
		Invoke-WebRequest -Uri "https://codeload.github.com/obsproject/obs-studio/tar.gz/refs/tags/$ObsVer" -OutFile $tarball -UseBasicParsing
	}
	Write-Step "解压头文件到 build\win-cache\obs-src-$ObsVer"
	if (Test-Path $srcDir) { Remove-Item -Recurse -Force $srcDir }
	New-Item -ItemType Directory -Force -Path $srcDir | Out-Null
	# Windows 10/11 系统自带 tar.exe
	& tar.exe -xzf $tarball -C $srcDir --strip-components=1
	if ($LASTEXITCODE -ne 0) { throw "解压源码包失败" }
}

# 4. 生成 obsconfig.h（与官方 CMake 生成内容一致）
$genDir = Join-Path $cacheRoot "obs-gen-$ObsVer"
New-Item -ItemType Directory -Force -Path $genDir | Out-Null
$obsconfigContent = @"
#pragma once
#define OBS_DATA_PATH "../data/obs-studio"
#define OBS_PLUGIN_PATH "../obs-plugins"
#define OBS_PLUGIN_DESTINATION "obs-plugins"
#define OBS_RELEASE_CANDIDATE 0
#define OBS_BETA 0
"@
[System.IO.File]::WriteAllText((Join-Path $genDir "obsconfig.h"), $obsconfigContent, (New-Object System.Text.UTF8Encoding($false)))

# 5. 查找 Visual Studio MSVC 编译环境（vswhere）
function Find-MsvcPath {
	$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
	if (-not (Test-Path $vswhere)) { return $null }
	$p = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2>$null
	if ($p -and (Test-Path (Join-Path $p "VC\Auxiliary\Build\vcvars64.bat"))) { return $p.Trim() }
	return $null
}

$vsPath = Find-MsvcPath
if (-not $vsPath) {
	Write-Host "你的电脑还没有 Visual Studio 的 C++ 编译工具（MSVC v143）。" -ForegroundColor Yellow
	Write-Host "它只用于把插件代码编译成 .dll，下载约 2~4GB，装好后以后编译都不用再装。"
	$ans = Read-Host "是否现在自动通过系统自带的 winget 安装 VS 2022 Build Tools？（输入 Y 继续，输入其他退出）"
	if ($ans -match "^[Yy]$") {
		$winget = Get-Command winget -ErrorAction SilentlyContinue
		if (-not $winget) {
			throw "系统里没有找到 winget（微软应用安装程序）。请手动安装 Visual Studio 2022 Community（勾选“使用 C++ 的桌面开发”）后重新运行本脚本。"
		}
		Write-Step "正在安装 VS 2022 Build Tools（安装期间可能弹窗询问权限，请允许；若耗时较长属正常）"
		& winget install --id Microsoft.VisualStudio.2022.BuildTools -e --source winget --override "--passive --wait --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended" --accept-package-agreements --accept-source-agreements
		$vsPath = Find-MsvcPath
		if (-not $vsPath) {
			Write-Host "安装程序已结束，但编译环境变量还没就绪。请稍等 1~2 分钟让后台安装收尾，然后再双击一次「一键编译安装-Windows.bat」即可（已下载的文件会自动复用）。" -ForegroundColor Yellow
			Read-Host "按回车键退出"
			exit 0
		}
	} else {
		Write-Host "已取消。你也可以手动安装 Visual Studio 2022 Community（勾选“使用 C++ 的桌面开发”），然后重新运行本脚本。"
		Read-Host "按回车键退出"
		exit 1
	}
}
Write-Step "已找到 C++ 编译工具：$vsPath"

# 6. 生成 libobs.def / libobs.lib 并编译插件
$workDir = Join-Path $cacheRoot "compile-$ObsVer"
New-Item -ItemType Directory -Force -Path $workDir | Out-Null
$objDir = Join-Path $workDir "obj"
New-Item -ItemType Directory -Force -Path $objDir | Out-Null

$vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"

# 先用 dumpbin 读取 libobs.dll 的全部导出函数名
Write-Step "从本机 libobs.dll 生成链接导入库 libobs.lib"
$dumpLines = & cmd.exe /c "call `"$vcvars`" >nul && dumpbin /exports `"$libobsDll`"" 2>&1
$exports = New-Object System.Collections.Generic.List[string]
foreach ($line in $dumpLines) {
	# dumpbin 行格式: "          1    0 00012345 obs_add_direct_filter"
	if ($line -match '^\s+\d+\s+[0-9A-Fa-f]+\s+[0-9A-Fa-f]+\s+(\S+)\s*$') {
		$name = $Matches[1]
		if ($name -match '^[A-Za-z_][A-Za-z0-9_]*$') { $exports.Add($name) }
	}
}
if ($exports.Count -lt 50) {
	throw "未能正确解析 libobs.dll 的导出函数（只识别到 $($exports.Count) 个），请检查 Visual Studio 环境。"
}
$defPath = Join-Path $workDir "libobs.def"
$libNameOnly = Split-Path $libobsDll -Leaf
$defLines = @("LIBRARY $libNameOnly") + @("EXPORTS") + ($exports | Sort-Object -Unique)
[System.IO.File]::WriteAllLines($defPath, $defLines, (New-Object System.Text.ASCIIEncoding))

$libPath = Join-Path $workDir "libobs.lib"
$dllOut = Join-Path $workDir "folder-playlist.dll"
$libobsInc = Join-Path $srcDir "libobs"

$cmdLine = "call `"$vcvars`" && " +
	"lib.exe /nologo /def:`"$defPath`" /out:`"$libPath`" /machine:x64 && " +
	"cl.exe /nologo /std:c++17 /EHsc /utf-8 /O2 /MD /W3 " +
	"/D NOMINMAX /D _CRT_SECURE_NO_WARNINGS /D WIN32_LEAN_AND_MEAN " +
	"/I `"$libobsInc`" /I `"$genDir`" " +
	"`"$root\src\plugin-main.cpp`" `"$root\src\folder-playlist-source.cpp`" `"$root\src\playlist.cpp`" " +
	"`"$libPath`" /Fe:`"$dllOut`" /Fo:`"$objDir\\`" /LD /link /IMPLIB:`"$workDir\folder-playlist.lib`""

Write-Step "使用 MSVC 编译 folder-playlist.dll"
& cmd.exe /c $cmdLine
if ($LASTEXITCODE -ne 0 -or -not (Test-Path $dllOut)) {
	throw "编译失败（错误码 $LASTEXITCODE）。请把上方报错信息截图发回来排查。"
}

# 7. 复制到当前用户的 OBS 插件目录（无需管理员权限，且升级/重装系统 OBS 不丢）
$pluginBinDir = Join-Path $env:APPDATA "obs-studio\plugins\folder-playlist\bin\64bit"
New-Item -ItemType Directory -Force -Path $pluginBinDir | Out-Null
$destDll = Join-Path $pluginBinDir "folder-playlist.dll"
if (Test-Path $destDll) { Remove-Item -Force $destDll }
Copy-Item $dllOut $destDll

$sizeKB = [math]::Round((Get-Item $destDll).Length / 1KB, 1)
Write-Step "安装完成！"
Write-Host "已生成 $ObsVer 版本插件（$sizeKB KB）并安装到：" -ForegroundColor Green
Write-Host "  $destDll" -ForegroundColor White
Write-Host "`n下一步：完全关闭并重新打开 Windows 上的 OBS，在「来源 → +」里就能看到「文件夹视频播放列表」。"
Write-Host "中文路径/中文文件名已做兼容，可以直接选择中文名字的文件夹。" -ForegroundColor Green
Read-Host "`n按回车键退出窗口"
