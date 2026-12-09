# SPDX-License-Identifier: MIT-0
# Windows control CLI for Galaxy Note10+ (SM-N975F/DS, d2s, Exynos 9825) iOS 16.5 Port
# Uses plain $args (not [CmdletBinding]) so POSIX flags like --out never collide with PowerShell -OutVariable.
$ErrorActionPreference = "Stop"
if ($args.Count -lt 1) {
    throw "Usage: .\d2s.ps1 <preflight|build-boot|inspect-ipsw|partition-plan|backup|flash-iosroot|flash-boot|pull-logs|verify-xnu|fetch-ci|test> [args...]"
}
$Action = $args[0]
$ExtraArgs = if ($args.Count -gt 1) { $args[1..($args.Count - 1)] } else { @() }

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
    default          { throw "Unknown action: $Action" }
}
