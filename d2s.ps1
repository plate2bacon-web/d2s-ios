# SPDX-License-Identifier: MIT-0
# Windows control CLI for Galaxy Note10+ (SM-N975F/DS, d2s, Exynos 9825) iOS 16.5 Port
# Uses the workspace's portable Python 3.12, Arm GNU AArch64 GCC, MinGit, and Android Platform-Tools (no WSL2 needed).
param(
    [Parameter(Position=0, Mandatory=$true)]
    [ValidateSet("preflight", "build-boot", "inspect-ipsw", "partition-plan", "backup", "flash-iosroot", "flash-boot", "pull-logs", "verify-xnu", "fetch-ci", "test")]
    [string]$Action,

    [Parameter(ValueFromRemainingArguments=$true)]
    [string[]]$ExtraArgs
)

$ErrorActionPreference = "Stop"
$PortRoot = Split-Path -Parent $MyInvocation.MyCommand.Path
$WsRoot   = Split-Path -Parent $PortRoot
$Py       = Join-Path $WsRoot "tools\python\python.exe"
$Git      = Join-Path $WsRoot "tools\mingit\cmd\git.exe"
$AdbDir   = Join-Path $WsRoot "tools\platform-tools"

if (-not (Test-Path $Py)) { throw "Portable Python not found at $Py" }
$env:PATH = "$AdbDir;$(Split-Path $Git);$env:PATH"

switch ($Action) {
    "preflight"      { & $Py "$PortRoot\tools\d2s_flash_guard.py" preflight @ExtraArgs }
    "partition-plan" { & $Py "$PortRoot\tools\d2s_flash_guard.py" partition-plan }
    "backup"         { & $Py "$PortRoot\tools\d2s_flash_guard.py" backup @ExtraArgs }
    "flash-iosroot"  { & $Py "$PortRoot\tools\d2s_flash_guard.py" flash-iosroot @ExtraArgs }
    "flash-boot"     { & $Py "$PortRoot\tools\d2s_flash_guard.py" flash-boot @ExtraArgs }
    "pull-logs"      { & $Py "$PortRoot\tools\d2s_flash_guard.py" pull-logs @ExtraArgs }
    "build-boot"     { & $Py "$PortRoot\tools\d2s_make_boot.py" @ExtraArgs }
    "inspect-ipsw"   { & $Py "$PortRoot\tools\extract_ipsw_ios165.py" @ExtraArgs }
    "verify-xnu"     { & $Py "$PortRoot\xnu\d2s\stage_d2s_xnu.py" "$WsRoot\upstream\xnu-xnu-8796.141.3" --git $Git --local-verify }
    "fetch-ci"       { & $Py "$PortRoot\tools\fetch_ci_artifacts.py" @ExtraArgs }
    "test"           { & $Py "$PortRoot\tools\test_d2s_flash_guard.py" }
}
