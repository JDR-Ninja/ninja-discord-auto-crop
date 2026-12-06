# Runs the fake Discord scenarios against a portable, test-only OBS.
#
#   pwsh tests/fake-discord/run-test.ps1 -ObsRoot C:\Tools\obs-33-portable -OutDir <dir> [-Seconds 20]
#
# OBS 33 shows a modal "did not shut down properly / Run in Safe Mode / Run Normal" dialog when a
# previous run left a file in config\obs-studio\.sentinel\run_*, and the dialog blocks startup
# until someone clicks it. OBS 33 has no --disable-shutdown-check, but --multi builds its crash
# handler without a sentinel (frontend/OBSApp.cpp), so the check never runs. Leftover sentinels
# are deleted too, and OBS is closed gracefully (WM_CLOSE on its main window).
param(
	[Parameter(Mandatory)] [string] $ObsRoot,
	[Parameter(Mandatory)] [string] $OutDir,
	[int] $Seconds = 20
)

$ErrorActionPreference = 'Stop'
$bin = Join-Path $ObsRoot 'bin\64bit'
$here = $PSScriptRoot

if (Get-Process obs64 -ErrorAction SilentlyContinue) { throw 'An OBS instance is already running; close it first.' }

$wsConfig = Join-Path $ObsRoot 'config\obs-studio\plugin_config\obs-websocket\config.json'
$password = ([System.IO.File]::ReadAllText($wsConfig) | ConvertFrom-Json).server_password

Get-ChildItem (Join-Path $ObsRoot 'config\obs-studio\.sentinel') -Filter 'run_*' -ErrorAction SilentlyContinue |
	Remove-Item -Force

$obs = Start-Process -FilePath (Join-Path $bin 'obs64.exe') -WorkingDirectory $bin -WindowStyle Minimized -PassThru `
	-ArgumentList '--portable', '--multi', '--disable-updater'

try {
	# Wait for the websocket port rather than a fixed delay.
	$deadline = (Get-Date).AddSeconds(60)
	while ((Get-Date) -lt $deadline) {
		if (Test-NetConnection 127.0.0.1 -Port 4455 -InformationLevel Quiet -WarningAction SilentlyContinue) { break }
		Start-Sleep -Milliseconds 500
	}
	Start-Sleep -Seconds 3
	node (Join-Path $here 'drive_obs.mjs') $password (Join-Path $ObsRoot 'fake-discord') $OutDir $Seconds
}
finally {
	$obs.Refresh()
	if (-not $obs.HasExited) {
		[void]$obs.CloseMainWindow()
		if (-not $obs.WaitForExit(20000)) {
			Write-Warning 'OBS did not close in 20 s; killing it (next launch may show the shutdown dialog).'
			Stop-Process -Id $obs.Id -Force
		}
	}
	$log = Get-ChildItem (Join-Path $ObsRoot 'config\obs-studio\logs') -Filter *.txt | Sort-Object LastWriteTime | Select-Object -Last 1
	if ($log) { Copy-Item $log.FullName (Join-Path $OutDir 'obs.log') }
}
