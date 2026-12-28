# build-rootfs.ps1 - build a clean, sanitized Omarchy 4.6.3 rootfs.img for
# Xiaomi Pad 9 Pro Max directly on the tablet (Windows PowerShell).
#
# Usage:
#   .\scripts\build-rootfs.ps1 [-Serial <ADB_SERIAL>] [-Tarball <path>] [-Replace] [-Compress] [-KeepStage]
#
# Requirements:
#   - adb in PATH; device connected with temporary root (su -c id -> uid=0)
#   - ~14 GB free on /data; ~1 GB free on PC for the base tarball cache
#   - If -Tarball is omitted the official ArchLinuxARM tarball (~791 MB) is downloaded.
param(
  [string]$Serial = $env:ADB_SERIAL,
  [string]$Tarball = "",
  [string]$Mirror = $(if ($env:O3_ALARM_MIRROR) { $env:O3_ALARM_MIRROR } else { "https://mirrors.tuna.tsinghua.edu.cn/archlinuxarm" }),
  [switch]$Replace,
  [switch]$Compress,
  [switch]$KeepStage
)
$ErrorActionPreference = "Stop"
$ROOT = Split-Path -Parent (Split-Path -Parent $MyInvocation.MyCommand.Path)
$ADB_ARGS = @()
if ($Serial) { $ADB_ARGS += @("-s", $Serial) }
$TAR_NAME = "ArchLinuxARM-aarch64-latest.tar.gz"
$TAR_URL  = "$Mirror/os/$TAR_NAME"
$PAYLOAD  = "/data/local/tmp/o3-build"

function Fail($msg) { Write-Error $msg; exit 1 }
function Invoke-Adb {
  param([Parameter(ValueFromRemainingArguments=$true)][string[]]$Rest)
  & adb @ADB_ARGS @Rest
  if ($LASTEXITCODE -ne 0) { Fail "adb command failed: $($Rest -join ' ')" }
}

$state = (& adb @ADB_ARGS get-state 2>$null | Out-String).Trim()
if ($state -ne "device") { Fail "adb device not found (get-state='$state')" }
$idout = (& adb @ADB_ARGS shell "su -c id" 2>$null | Out-String)
if ($idout -notmatch "uid=0") { Fail "temporary root required (activate KernelSU first)" }

if (-not $Tarball) {
  $cache = Join-Path $env:LOCALAPPDATA "o3-rootfs"
  New-Item -ItemType Directory -Force -Path $cache | Out-Null
  $Tarball = Join-Path $cache $TAR_NAME
  $expMd5 = ""
  try {
    $resp = Invoke-WebRequest -Uri "$TAR_URL.md5" -UseBasicParsing -TimeoutSec 15
    $txt = if ($resp.Content -is [byte[]]) { [Text.Encoding]::ASCII.GetString($resp.Content) } else { [string]$resp.Content }
    $expMd5 = ($txt.Trim() -split "\s+")[0].ToLower()
  } catch { }

  $needDl = -not (Test-Path $Tarball)
  if (-not $needDl -and $expMd5) {
    $curMd5 = (Get-FileHash -Algorithm MD5 -Path $Tarball).Hash.ToLower()
    if ($curMd5 -ne $expMd5) { $needDl = $true }
  }
  if ($needDl) {
    Write-Host "[build-rootfs] downloading ArchLinuxARM base tarball (~791 MB) from $TAR_URL ..."
    & curl.exe -fL --retry 3 -C - -o $Tarball $TAR_URL
    if ($LASTEXITCODE -ne 0) { Fail "download failed" }
  }
  if ($expMd5) {
    $gotMd5 = (Get-FileHash -Algorithm MD5 -Path $Tarball).Hash.ToLower()
    if ($gotMd5 -ne $expMd5) { Fail "tarball md5 mismatch: $gotMd5 != $expMd5 (delete $Tarball and retry)" }
  }
}
if (-not (Test-Path $Tarball)) { Fail "tarball not found: $Tarball" }

Write-Host "[build-rootfs] preparing payload on device ($PAYLOAD)"
Invoke-Adb shell "su -c 'rm -rf $PAYLOAD && mkdir -p $PAYLOAD /data/local/omarchy && chown shell:shell $PAYLOAD && chmod 755 $PAYLOAD'"
Invoke-Adb push "$ROOT\scripts" "$PAYLOAD/scripts" | Out-Null
Invoke-Adb push "$ROOT\prebuilt" "$PAYLOAD/prebuilt" | Out-Null
Write-Host "[build-rootfs] pushing base tarball (~791 MB)..."
Invoke-Adb push $Tarball "$PAYLOAD/$TAR_NAME" | Out-Null
Invoke-Adb shell "su -c 'chmod -R a+rX $PAYLOAD; chmod 755 $PAYLOAD/scripts/build-rootfs-device.sh'"

$opts = @()
if ($Replace) { $opts += "--replace" }
if ($Compress) { $opts += "--compress" }
if ($KeepStage) { $opts += "--keep-stage" }
$optStr = ($opts -join " ")
Write-Host "[build-rootfs] starting on-device rootfs build (downloads packages from mirrors; may take 10-40 min)"
$prevEap = $ErrorActionPreference
$ErrorActionPreference = "Continue"
& adb @ADB_ARGS shell "su -c 'sh $PAYLOAD/scripts/build-rootfs-device.sh $optStr'" 2>&1 | Tee-Object -FilePath (Join-Path $ROOT "build-rootfs.log")
$rc = $LASTEXITCODE
$ErrorActionPreference = $prevEap
if ($rc -ne 0) { Fail "on-device build failed rc=$rc (see build-rootfs.log)" }

Write-Host "[build-rootfs] done. Verify: adb shell `"su -c '/data/local/omarchy/o3-native start'`""
Write-Host "[build-rootfs] default login inside Omarchy: droid / droid (root: root)"
