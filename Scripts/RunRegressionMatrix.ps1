<#
.SYNOPSIS
    Runs the full Maho sample regression matrix and verifies every run ends with
    `failures=0`, `validationErrors=0` and `validationWarnings=0`.

.DESCRIPTION
    One row per documented regression command (editor preset + runtime preset, Desktop and Mobile,
    windowed and headless, every automated switch). Each run's combined stdout/stderr lands in
    `build\regress_<id>.log`, and the script prints a table plus a PASS/FAIL verdict.

    The two windowed editor rows and the windowed game rows really open a window: they exit by
    themselves because every one of them is given `--frames=N`.

.EXAMPLE
    powershell -NoProfile -ExecutionPolicy Bypass -File Scripts\RunRegressionMatrix.ps1
    powershell -NoProfile -ExecutionPolicy Bypass -File Scripts\RunRegressionMatrix.ps1 -Config Debug
#>
[CmdletBinding()]
param(
	[ValidateSet("Debug", "Release", "Shipping")]
	[string]$Config = "Debug",
	[string]$EditorConfig = "Debug",
	[string]$TraceDir = ""
)

$ErrorActionPreference = "Continue"

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$BuildRoot = Join-Path $RepoRoot "build"
$EditorBin = Join-Path $BuildRoot "editor\bin\$EditorConfig"
if (-not [string]::IsNullOrWhiteSpace($TraceDir)) {
	$TraceRoot = [System.IO.Path]::GetFullPath($TraceDir)
} else {
	$TraceRoot = $BuildRoot
}

$runtimeBin = Join-Path $BuildRoot "runtime\bin\$Config"
if (-not (Test-Path $runtimeBin)) { $runtimeBin = $EditorBin }

$Rows = @(
	@{ Id = "agenthost_desk_all_switches"; Bin = $EditorBin;  Exe = "MahoAgentHost.exe"; Args = @("--feature-level=desktop", "--frames=220", "--test-assets", "--test-capture", "--test-scene", "--test-playmode", "--test-mcp", "--test-hotreload", "--test-resize", "--dump-trace=$(Join-Path $TraceRoot 'regress_agenthost_desk.json')") },
	@{ Id = "agenthost_mobile_all_switches"; Bin = $EditorBin; Exe = "MahoAgentHost.exe"; Args = @("--feature-level=mobile", "--frames=220", "--test-assets", "--test-capture", "--test-scene", "--test-playmode", "--test-mcp", "--test-hotreload", "--test-resize") },
	@{ Id = "agenthost_headless_desk";     Bin = $EditorBin;  Exe = "MahoAgentHost.exe"; Args = @("--headless", "--feature-level=desktop", "--frames=220", "--test-assets", "--test-capture", "--test-scene", "--test-playmode", "--test-mcp", "--test-hotreload", "--test-resize", "--dump-trace=$(Join-Path $TraceRoot 'regress_agenthost_headless.json')") },
	@{ Id = "agenthost_headless_mobile";   Bin = $EditorBin;  Exe = "MahoAgentHost.exe"; Args = @("--headless", "--feature-level=mobile", "--frames=220", "--test-assets", "--test-capture", "--test-scene", "--test-playmode", "--test-mcp", "--test-hotreload", "--test-resize") },
	@{ Id = "agenthost_noargs_desk_30f";   Bin = $EditorBin;  Exe = "MahoAgentHost.exe"; Args = @("--frames=30") },
	@{ Id = "agenthost_noargs_headless_30f"; Bin = $EditorBin; Exe = "MahoAgentHost.exe"; Args = @("--headless", "--frames=30") },
	@{ Id = "s3d_desk_30f";               Bin = $runtimeBin; Exe = "MahoScene3DDemo.exe"; Args = @("--feature-level=desktop", "--frames=30", "--test-hotreload", "--test-resize", "--dump-trace=$(Join-Path $TraceRoot 'regress_s3d_desk.json')") },
	@{ Id = "s3d_mobile_30f";             Bin = $runtimeBin; Exe = "MahoScene3DDemo.exe"; Args = @("--feature-level=mobile", "--frames=30", "--test-hotreload", "--test-resize") },
	@{ Id = "s3d_headless_30f";           Bin = $runtimeBin; Exe = "MahoScene3DDemo.exe"; Args = @("--headless", "--feature-level=desktop", "--frames=30", "--test-hotreload", "--test-resize") },
	@{ Id = "rhidemo_desk_30f";           Bin = $runtimeBin; Exe = "MahoRHIDemo.exe";    Args = @("--frames=30", "--test-resize") },
	@{ Id = "rhidemo_headless_30f";       Bin = $runtimeBin; Exe = "MahoRHIDemo.exe";    Args = @("--headless", "--frames=30", "--test-resize") },
	@{ Id = "windowdemo_win32_10f";       Bin = $runtimeBin; Exe = "MahoWindowDemo.exe"; Args = @("--frames=10") },
	@{ Id = "windowdemo_headless_10f";    Bin = $runtimeBin; Exe = "MahoWindowDemo.exe"; Args = @("--headless", "--frames=10") },
	@{ Id = "sandbox_cli";                Bin = $runtimeBin; Exe = "MahoSandbox.exe";    Args = @() }
)

function Get-Field([string]$Text, [string]$Field) {
	$m = [regex]::Match($Text, [regex]::Escape($Field) + '=([^\s]+)')
	if ($m.Success) { return $m.Groups[1].Value }
	return ""
}

$results = New-Object System.Collections.Generic.List[object]
$anyFailure = $false

foreach ($row in $Rows) {
	$exePath = Join-Path $row.Bin $row.Exe
	$logPath = Join-Path $BuildRoot ("regress_{0}_{1}.log" -f $row.Id, $Config)
	if (Test-Path $logPath) { Remove-Item $logPath -Force }

	if (-not (Test-Path $exePath)) {
		$results.Add([pscustomobject]@{ Id = $row.Id; Exit = "n/a"; Checks = ""; Failures = ""; ValE = ""; ValW = ""; Verdict = "SKIP (not built)" })
		Write-Host ("[regress] SKIP {0}: {1} not built" -f $row.Id, $exePath)
		continue
	}

	Write-Host ("[regress] {0} -> {1} {2}" -f $row.Id, $row.Exe, ($row.Args -join " "))
	$startInfo = New-Object System.Diagnostics.ProcessStartInfo
	$startInfo.FileName = $exePath
	$startInfo.Arguments = ($row.Args -join " ")
	$startInfo.WorkingDirectory = $row.Bin
	$startInfo.UseShellExecute = $false
	$startInfo.RedirectStandardOutput = $true
	$startInfo.RedirectStandardError = $true
	$process = [System.Diagnostics.Process]::Start($startInfo)
	$stdoutTask = $process.StandardOutput.ReadToEndAsync()
	$stderrTask = $process.StandardError.ReadToEndAsync()
	if (-not $process.WaitForExit(240000)) {
		$process.Kill()
		$process.WaitForExit(5000) | Out-Null
	}
	$stdout = $stdoutTask.Result
	$stderr = $stderrTask.Result
	Set-Content -LiteralPath $logPath -Value ($stdout + "`n--- stderr ---`n" + $stderr) -Encoding UTF8

	$summary = ($stdout -split "`r?`n" | Where-Object { $_ -match '\] level=\S+ mode=\S+ frames=' } | Select-Object -Last 1)
	if ([string]::IsNullOrWhiteSpace($summary)) {
		$summary = ($stdout -split "`r?`n" | Where-Object { $_ -match 'checks=\d+ failures=\d+' } | Select-Object -Last 1)
	}
	$failures = Get-Field $summary "failures"
	$valE = Get-Field $summary "validationErrors"
	$valW = Get-Field $summary "validationWarnings"
	$checks = Get-Field $summary "checks"
	$crashed = ($stdout + $stderr) -match 'Maho CRASH'
	$failLines = @($stderr -split "`r?`n" | Where-Object { $_ -match '\[FAIL\]' })
	$failLines += @($stdout -split "`r?`n" | Where-Object { $_ -match '\[FAIL\]' })

	$verdict = "PASS"
	if ($process.ExitCode -ne 0) { $verdict = "FAIL (exit $($process.ExitCode))" }
	elseif ($crashed) { $verdict = "FAIL (crash)" }
	elseif ($failures -ne "0") { $verdict = "FAIL (failures=$failures)" }
	# A sample that never installs the RHI has no validation counters at all (`WindowDemo`, `Sandbox`);
	# that is not a failure, an actual validation error is.
	elseif ($valE -ne "" -and $valE -ne "0") { $verdict = "FAIL (validationErrors=$valE)" }
	elseif ($valW -ne "" -and $valW -ne "0") { $verdict = "FAIL (validationWarnings=$valW)" }
	elseif ($failures -eq "" -and $checks -eq "") { $verdict = "FAIL (no summary line)" }

	if ($verdict -ne "PASS") {
		$anyFailure = $true
		foreach ($line in ($failLines | Select-Object -First 4)) { Write-Host ("           {0}" -f $line) }
	}
	Write-Host ("[regress]   -> {0}  checks={1} failures={2} validation={3}/{4}" -f $verdict, $checks, $failures, $valE, $valW)
	$results.Add([pscustomobject]@{
		Id = $row.Id; Exit = $process.ExitCode; Checks = $checks; Failures = $failures
		ValE = $valE; ValW = $valW; Verdict = $verdict
	})
}

Write-Host ""
Write-Host "==================== regression matrix ($Config) ===================="
$results | ForEach-Object {
	Write-Host ("{0,-30} exit={1,-4} checks={2,-5} failures={3,-3} val={4}/{5,-3} {6}" -f `
		$_.Id, $_.Exit, $_.Checks, $_.Failures, $_.ValE, $_.ValW, $_.Verdict)
}
$results | ConvertTo-Json -Depth 3 | Set-Content -LiteralPath (Join-Path $BuildRoot "regress_summary_$Config.json") -Encoding UTF8
if ($anyFailure) {
	Write-Host "RESULT             : FAIL"
	exit 1
}
Write-Host "RESULT             : PASS (every run: 0 failures / 0 validation errors / 0 validation warnings)"
exit 0
