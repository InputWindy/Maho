<#
.SYNOPSIS
    Drag-resize stress harness: drives a REAL app window through the same message sequence a user
    produces when they grab a window border and drag it bigger, and proves the frame loop never stalls.

.DESCRIPTION
    Two phases, because they exercise two different code paths:

      Phase A - "cooperative resize sweep": `WM_ENTERSIZEMOVE`, then 30 x `MoveWindow` steps from
                150x150 up to 1280x720, each followed by a small burst of `WM_SIZE` messages (which is
                what the OS emits while a border is being dragged), then `WM_EXITSIZEMOVE`.
                This is the "hundreds of resize events per second" path: it proves the platform coalesces
                consecutive `WM_SIZE` in place and the host rebuilds its swapchain at most ONCE per frame.

      Phase B - "modal size loop": `WM_NCLBUTTONDOWN` with `HTBOTTOMRIGHT` makes `DefWindowProcW` enter
                Win32's MODAL move/size loop INSIDE `DispatchMessageW` on the platform thread and stay
                there until a `WM_LBUTTONUP` arrives. While it is there the pump thread cannot run any of
                its own loop, which is precisely the situation that used to freeze the whole process (a
                `PollEvents` that synchronously waits on that thread) and could deadlock the video driver
                (`vkCreateSwapchainKHR` `SendMessage`s the `HWND`). More `MoveWindow` steps happen inside
                the loop; a posted `WM_LBUTTONUP` then ends it.

    Against the run it measures:
      * the process exits on its own with code 0 (no hang, no crash);
      * `validationErrors=0 validationWarnings=0 failures=0` in the app's summary line;
      * the final window client area == the requested 1280x720 and the swapchain ended at that size;
      * the render targets followed the dragged swapchain extent;
      * LIVENESS, from the exported Chrome Trace: the largest gap between two consecutive
        `Render.SubmitFrame` spans. A stalled frame loop shows the whole drag duration as one gap; a live
        loop shows <= a few hundred milliseconds even on a debug build.

.PARAMETER Exe
    The application to drive (default: the editor Debug build).

.PARAMETER Frames
    `--frames=N` handed to the app, so it exits by itself. Must outlast the drag (default 900).

.PARAMETER Steps
    Number of `MoveWindow` increments per phase (default 30).

.PARAMETER TimeoutSeconds
    How long the process may take to exit once the drag has finished (default 120).

.EXAMPLE
    pwsh -File Scripts\DragResizeStress.ps1
    pwsh -File Scripts\DragResizeStress.ps1 -Exe build\runtime\bin\Debug\MahoScene3DDemo.exe -NoModalDrag
#>
[CmdletBinding()]
param(
	[string]$Exe = "build\editor\bin\Debug\MahoAgentHost.exe",
	[int]$Frames = 1800,
	[int]$Steps = 30,
	[int]$TimeoutSeconds = 120,
	[int]$StepDelayMs = 18,
	[int]$SettleMs = 5000,
	[switch]$NoModalDrag,
	[string]$LogPath = "",
	[string]$TracePath = "",
	[string]$WindowClass = "MahoPlatformWindowClass",
	[int]$TargetWidth = 1280,
	[int]$TargetHeight = 720,
	[int]$StartWidth = 150,
	[int]$StartHeight = 150
)

$ErrorActionPreference = "Stop"

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
if (-not (Test-Path $Exe)) {
	$Exe = Join-Path $RepoRoot $Exe
}
if (-not (Test-Path $Exe)) {
	throw "executable not found: $Exe"
}
$ExePath = (Resolve-Path $Exe).Path
$ExeDir = Split-Path -Parent $ExePath
$BuildDir = Join-Path $RepoRoot "build"
if (-not (Test-Path $BuildDir)) { New-Item -ItemType Directory -Path $BuildDir | Out-Null }

$Name = [System.IO.Path]::GetFileNameWithoutExtension($ExePath)
if ([string]::IsNullOrWhiteSpace($LogPath)) { $LogPath = Join-Path $BuildDir "drag_$($Name)_run.log" }
if ([string]::IsNullOrWhiteSpace($TracePath)) { $TracePath = Join-Path $BuildDir "drag_$($Name)_trace.json" }
$LogPath = [System.IO.Path]::GetFullPath($LogPath)
$TracePath = [System.IO.Path]::GetFullPath($TracePath)
foreach ($File in @($LogPath, $TracePath)) { if (Test-Path $File) { Remove-Item $File -Force } }

# ---- Win32 interop ----
if (-not ("MahoDragStress" -as [type])) {
	Add-Type -TypeDefinition @"
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;

public static class MahoDragStress
{
    public const uint WM_SIZE            = 0x0005;
    public const uint WM_NCLBUTTONDOWN   = 0x00A1;
    public const uint WM_LBUTTONUP       = 0x0202;
    public const uint WM_ENTERSIZEMOVE   = 0x0231;
    public const uint WM_EXITSIZEMOVE    = 0x0232;
    public const uint WM_MOUSEMOVE       = 0x0200;
    public const int  HTBOTTOMRIGHT      = 17;
    public const int  SIZE_RESTORED      = 0;
    public const int  GWL_STYLE          = -16;
    public const int  GWL_EXSTYLE        = -20;
    public const uint SWP_NOSENDCHANGING = 0x0400;

    [StructLayout(LayoutKind.Sequential)]
    public struct RECT { public int Left, Top, Right, Bottom; }

    [StructLayout(LayoutKind.Sequential)]
    public struct POINT { public int X, Y; }

    public delegate bool EnumWindowsProc(IntPtr hWnd, IntPtr lParam);

    [DllImport("user32.dll")] public static extern bool EnumWindows(EnumWindowsProc cb, IntPtr lParam);
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr hWnd, out uint pid);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] public static extern int GetClassName(IntPtr hWnd, StringBuilder name, int max);
    [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr hWnd, out RECT rect);
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr hWnd, out RECT rect);
    [DllImport("user32.dll")] public static extern int GetWindowLong(IntPtr hWnd, int index);
    [DllImport("user32.dll")] public static extern bool AdjustWindowRectEx(ref RECT rect, uint style, bool menu, uint exStyle);
    [DllImport("user32.dll")] public static extern bool MoveWindow(IntPtr hWnd, int x, int y, int w, int h, bool repaint);
    [DllImport("user32.dll")] public static extern IntPtr SendMessage(IntPtr hWnd, uint msg, IntPtr wParam, IntPtr lParam);
    [DllImport("user32.dll")] public static extern bool PostMessage(IntPtr hWnd, uint msg, IntPtr wParam, IntPtr lParam);
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr hWnd);
    [DllImport("user32.dll")] public static extern bool IsWindow(IntPtr hWnd);
    [DllImport("user32.dll")] public static extern bool IsHungAppWindow(IntPtr hWnd);
    
    public static IntPtr FindWindow(uint pid, string className)
    {
        IntPtr found = IntPtr.Zero;
        EnumWindows(delegate (IntPtr hWnd, IntPtr lParam)
        {
            uint windowPid;
            GetWindowThreadProcessId(hWnd, out windowPid);
            if (windowPid != pid) return true;
            StringBuilder sb = new StringBuilder(256);
            if (GetClassName(hWnd, sb, sb.Capacity) == 0) return true;
            if (string.Equals(sb.ToString(), className, StringComparison.Ordinal))
            {
                found = hWnd;
                return false;
            }
            return true;
        }, IntPtr.Zero);
        return found;
    }

    public static int MakeLParam(int lo, int hi) { return (hi << 16) | (lo & 0xFFFF); }

    public static void ResizeClient(IntPtr hwnd, int clientWidth, int clientHeight, int x, int y)
    {
        RECT r = new RECT();
        r.Right = clientWidth;
        r.Bottom = clientHeight;
        uint style = (uint)GetWindowLong(hwnd, GWL_STYLE);
        uint exStyle = (uint)GetWindowLong(hwnd, GWL_EXSTYLE);
        AdjustWindowRectEx(ref r, style, false, exStyle);
        int outerWidth = r.Right - r.Left;
        int outerHeight = r.Bottom - r.Top;
        MoveWindow(hwnd, x, y, outerWidth, outerHeight, true);
    }

    public static void SendSizeBurst(IntPtr hwnd, int clientWidth, int clientHeight, int count)
    {
        IntPtr lParam = (IntPtr)MakeLParam(clientWidth, clientHeight);
        for (int i = 0; i < count; ++i)
        {
            SendMessage(hwnd, WM_SIZE, (IntPtr)SIZE_RESTORED, lParam);
        }
    }
}
"@
}

function Get-ClientSize([IntPtr]$Hwnd) {
	$rect = New-Object MahoDragStress+RECT
	[void][MahoDragStress]::GetClientRect($Hwnd, [ref]$rect)
	return @{ Width = $rect.Right - $rect.Left; Height = $rect.Bottom - $rect.Top }
}

# ---- Launch ----
$arguments = @("--frames=$Frames", "--dump-trace=$TracePath")
Write-Host "[drag] launching $ExePath $($arguments -join ' ')"
$stdoutPath = $LogPath
$stderrPath = [System.IO.Path]::ChangeExtension($LogPath, ".stderr.log")
foreach ($File in @($stdoutPath, $stderrPath)) { if (Test-Path $File) { Remove-Item $File -Force } }

$startInfo = New-Object System.Diagnostics.ProcessStartInfo
$startInfo.FileName = $ExePath
$startInfo.Arguments = ($arguments -join " ")
$startInfo.WorkingDirectory = $ExeDir
$startInfo.UseShellExecute = $false
$startInfo.RedirectStandardOutput = $true
$startInfo.RedirectStandardError = $true

$process = [System.Diagnostics.Process]::Start($startInfo)
$stdoutTask = $process.StandardOutput.ReadToEndAsync()
$stderrTask = $process.StandardError.ReadToEndAsync()

$hwnd = [IntPtr]::Zero
$deadline = (Get-Date).AddSeconds(30)
while ((Get-Date) -lt $deadline) {
	Start-Sleep -Milliseconds 120
	if ($process.HasExited) { break }
	$hwnd = [MahoDragStress]::FindWindow([uint32]$process.Id, $WindowClass)
	if ($hwnd -ne [IntPtr]::Zero) { break }
}
if ($hwnd -eq [IntPtr]::Zero) {
	$process.Kill()
	Write-Host "[drag] FAIL: the application window never appeared"
	exit 2
}

# Settle: the window appears long BEFORE the device, the pipeline caches and the first presented frame are
# ready, and a drag started during initialization measures startup rather than resizing. So the harness
# (a) waits until the window is really sized, then (b) gives the app a fixed margin to reach its steady
# frame loop. A polled "first frame" probe would have to read the plugin log, which the logging thread
# holds open for writing 鈥?not something a harness outside the process can rely on.
$settleWatch = [System.Diagnostics.Stopwatch]::StartNew()
$settleClient = Get-ClientSize $hwnd
while ($settleWatch.Elapsed.TotalSeconds -lt 20 -and ($settleClient.Width -le 0 -or $settleClient.Height -le 0)) {
	if ($process.HasExited) { break }
	Start-Sleep -Milliseconds 100
	$hwnd = [MahoDragStress]::FindWindow([uint32]$process.Id, $WindowClass)
	if ($hwnd -eq [IntPtr]::Zero) { break }
	$settleClient = Get-ClientSize $hwnd
}
Start-Sleep -Milliseconds $SettleMs
Write-Host ("[drag] app settled after {0:N0} ms (window sized after {1:N0} ms)" -f $settleWatch.Elapsed.TotalMilliseconds, $settleWatch.Elapsed.TotalMilliseconds)

$startSize = Get-ClientSize $hwnd
Write-Host "[drag] window $hwnd client at drag start: $($startSize.Width)x$($startSize.Height)"
if ($startSize.Width -le 0 -or $startSize.Height -le 0) {
	$process.Kill()
	Write-Host "[drag] FAIL: the window never got a client area (the app may have exited before the drag)"
	exit 2
}
[void][MahoDragStress]::SetForegroundWindow($hwnd)

$windowRect = New-Object MahoDragStress+RECT
[void][MahoDragStress]::GetWindowRect($hwnd, [ref]$windowRect)
$originX = $windowRect.Left
$originY = $windowRect.Top

function Step-Towards([IntPtr]$Handle, [int]$IndexOfStep, [int]$TotalSteps, [int]$FromW, [int]$FromH, [int]$ToW, [int]$ToH, [int]$OriginX, [int]$OriginY) {
	$w = [int]([math]::Round($FromW + ($ToW - $FromW) * ($IndexOfStep / [double]$TotalSteps)))
	$h = [int]([math]::Round($FromH + ($ToH - $FromH) * ($IndexOfStep / [double]$TotalSteps)))
	[MahoDragStress]::ResizeClient($Handle, $w, $h, $OriginX, $OriginY)
	# Three WM_SIZE per step: a real drag emits several per pixel-step, and the platform must fold them
	# into ONE published WindowResize.
	[MahoDragStress]::SendSizeBurst($Handle, $w, $h, 3)
	Start-Sleep -Milliseconds $StepDelayMs
	return @{ Width = $w; Height = $h }
}

# ---- Phase A: cooperative resize sweep ----
Write-Host "[drag] phase A: WM_ENTERSIZEMOVE + $Steps x MoveWindow $StartWidth`x$StartHeight -> $TargetWidth`x$TargetHeight"
[void][MahoDragStress]::SendMessage($hwnd, [MahoDragStress]::WM_ENTERSIZEMOVE, [IntPtr]::Zero, [IntPtr]::Zero)
$phaseStart = Get-Date
for ($i = 1; $i -le $Steps; ++$i) {
	$null = Step-Towards $hwnd $i $Steps $StartWidth $StartHeight $TargetWidth $TargetHeight $originX $originY
	if ($process.HasExited) { break }
}
[void][MahoDragStress]::SendMessage($hwnd, [MahoDragStress]::WM_EXITSIZEMOVE, [IntPtr]::Zero, [IntPtr]::Zero)
$phaseAms = ((Get-Date) - $phaseStart).TotalMilliseconds
$sizeAfterA = Get-ClientSize $hwnd
Write-Host ("[drag] phase A done in {0:N0} ms, client now {1}x{2}" -f $phaseAms, $sizeAfterA.Width, $sizeAfterA.Height)

if ($process.HasExited) {
	Write-Host "[drag] the application exited during phase A (early exit)"
}

# ---- Phase B: real modal size loop (WM_NCLBUTTONDOWN -> DefWindowProc -> modal loop) ----
if (-not $NoModalDrag -and -not $process.HasExited) {
	Write-Host "[drag] phase B: WM_NCLBUTTONDOWN(HTBOTTOMRIGHT) -> modal move/size loop on the platform thread"
	# Shrink first so the growth inside the modal loop is observable.
	[MahoDragStress]::ResizeClient($hwnd, [int]($TargetWidth / 2), [int]($TargetHeight / 2), $originX, $originY)
	Start-Sleep -Milliseconds 120
	[void][MahoDragStress]::PostMessage($hwnd, [MahoDragStress]::WM_NCLBUTTONDOWN, [IntPtr][MahoDragStress]::HTBOTTOMRIGHT, [IntPtr]0)
	Start-Sleep -Milliseconds 150

	$modalStart = Get-Date
	$halfW = [int]($TargetWidth / 2)
	$halfH = [int]($TargetHeight / 2)
	for ($i = 1; $i -le $Steps; ++$i) {
		$null = Step-Towards $hwnd $i $Steps $halfW $halfH $TargetWidth $TargetHeight $originX $originY
		if ($process.HasExited) { break }
	}
	# Release the (synthetic) primary button: this is what ends the modal loop.
	[void][MahoDragStress]::PostMessage($hwnd, [MahoDragStress]::WM_LBUTTONUP, [IntPtr]::Zero, [IntPtr]0)
	[void][MahoDragStress]::SendMessage($hwnd, [MahoDragStress]::WM_EXITSIZEMOVE, [IntPtr]::Zero, [IntPtr]::Zero)
	$phaseBms = ((Get-Date) - $modalStart).TotalMilliseconds

	# Give the modal loop a moment to unwind (its exit happens on the platform thread).
	$unwindDeadline = (Get-Date).AddSeconds(5)
	while ((Get-Date) -lt $unwindDeadline -and -not $process.HasExited) {
		if (-not [MahoDragStress]::IsHungAppWindow($hwnd)) { break }
		Start-Sleep -Milliseconds 100
	}
	Start-Sleep -Milliseconds 300
	Write-Host ("[drag] phase B done in {0:N0} ms, hung={1}" -f $phaseBms, [MahoDragStress]::IsHungAppWindow($hwnd))

	$modalClient = Get-ClientSize $hwnd
	Write-Host "[drag] client after the modal phase: $($modalClient.Width)x$($modalClient.Height) (Win32 owns the geometry while the loop runs)"
}

# The modal loop may legitimately leave the window at whatever size the OS last applied (a real drag ends
# where the cursor is). The END STATE the harness verifies is therefore requested once, deterministically,
# after every loop is over: one last client-size change the app MUST follow.
[MahoDragStress]::ResizeClient($hwnd, $TargetWidth, $TargetHeight, $originX, $originY)
[MahoDragStress]::SendSizeBurst($hwnd, $TargetWidth, $TargetHeight, 2)
Start-Sleep -Milliseconds 400
# The window may already be gone: a fast build can finish its frame budget right after the drag. That is a
# PASS condition, not a failure - the app's own summary (window=/swapchain=/viewportTarget=) is authoritative.
$finalSize = Get-ClientSize $hwnd
$windowAliveAtCheck = [MahoDragStress]::IsWindow($hwnd)
Write-Host "[drag] client after the drag: $($finalSize.Width)x$($finalSize.Height)"

# ---- Wait for the app to finish its remaining frames ----
$exitDeadline = (Get-Date).AddSeconds($TimeoutSeconds)
while (-not $process.HasExited -and (Get-Date) -lt $exitDeadline) {
	Start-Sleep -Milliseconds 200
}
$timedOut = -not $process.HasExited
if ($timedOut) {
	Write-Host "[drag] FAIL: the process did not exit within $TimeoutSeconds s after the drag (HUNG)"
	$process.Kill()
	$process.WaitForExit(5000) | Out-Null
}
$exitCode = if ($timedOut) { -1 } else { $process.ExitCode }

$stdout = $stdoutTask.Result
$stderr = $stderrTask.Result
Set-Content -Path $stdoutPath -Value $stdout -Encoding UTF8
Set-Content -Path $stderrPath -Value $stderr -Encoding UTF8

$summaryLine = ($stdout -split "`r?`n" | Where-Object { $_ -match '\] level=\S+ mode=\S+ frames=' } | Select-Object -Last 1)
$failLines = @($stdout -split "`r?`n" | Where-Object { $_ -match '\[FAIL\]' })
$crashed = ($stderr -match 'CRASH') -or ($stdout -match 'CRASH')

function Get-SummaryField([string]$Line, [string]$Field, [string]$Default = "?") {
	if ([string]::IsNullOrWhiteSpace($Line)) { return $Default }
	$m = [regex]::Match($Line, [regex]::Escape($Field) + '=([^\s]+)')
	if ($m.Success) { return $m.Groups[1].Value }
	return $Default
}

$failures = Get-SummaryField $summaryLine "failures"
$validationErrors = Get-SummaryField $summaryLine "validationErrors"
$validationWarnings = Get-SummaryField $summaryLine "validationWarnings"
$checks = Get-SummaryField $summaryLine "checks"
$windowField = Get-SummaryField $summaryLine "window"
$swapchainField = Get-SummaryField $summaryLine "swapchain"
$viewportField = Get-SummaryField $summaryLine "viewportTarget"

# ---- Liveness from the exported trace ----
$maxGapMs = -1.0
$frameCount = 0
if (Test-Path $TracePath) {
	$framePattern = '"name":"Render\.SubmitFrame"[^\r\n]*?"ts":(\d+)'
	$timestamps = New-Object System.Collections.Generic.List[double]
	foreach ($line in [System.IO.File]::ReadLines($TracePath)) {
		$m = [regex]::Match($line, $framePattern)
		if ($m.Success) { $timestamps.Add([double]$m.Groups[1].Value) }
	}
	$frameCount = $timestamps.Count
	if ($frameCount -ge 2) {
		$sorted = $timestamps.ToArray() | Sort-Object
		$maxGapUs = 0.0
		for ($i = 1; $i -lt $sorted.Count; ++$i) {
			$gap = $sorted[$i] - $sorted[$i - 1]
			if ($gap -gt $maxGapUs) { $maxGapUs = $gap }
		}
		$maxGapMs = [math]::Round($maxGapUs / 1000.0, 1)
	}
}

$dockspaceLines = @($stdout -split "`r?`n" | Where-Object { $_ -match 'dockspace host ->' }).Count
$resizeLines = @($stdout -split "`r?`n" | Where-Object { $_ -match 'viewport resized ->' }).Count
$enterSizeMoveLines = @($stdout -split "`r?`n" | Where-Object { $_ -match 'WM_ENTERSIZEMOVE' }).Count

# ---- Verdict ----
$problems = New-Object System.Collections.Generic.List[string]
if ($timedOut) { $problems.Add("the process hung and had to be killed") }
if ($exitCode -ne 0) { $problems.Add("exit code $exitCode (expected 0)") }
if ($crashed) { $problems.Add("the run reported a CRASH") }
if ($failLines.Count -gt 0) { $problems.Add("$($failLines.Count) [FAIL] line(s): $($failLines[0])") }
if ($failures -ne "0") { $problems.Add("failures=$failures") }
if ($validationErrors -ne "0") { $problems.Add("validationErrors=$validationErrors") }
if ($validationWarnings -ne "0") { $problems.Add("validationWarnings=$validationWarnings") }

# A window that is already gone at this point is a PASS: a fast build can finish its frame budget right
# after the drag, and the app's own summary (window= / swapchain= / viewportTarget=) is the authoritative
# end state. The liveness evidence (trace span gaps) was captured from the whole run either way.
if ($windowAliveAtCheck -and ($finalSize.Width -ne $TargetWidth -or $finalSize.Height -ne $TargetHeight)) {
	$problems.Add("final client area $($finalSize.Width)x$($finalSize.Height) != $TargetWidth`x$TargetHeight")
}
if ($windowField -ne "$($TargetWidth)x$($TargetHeight)") {
	$problems.Add("the app reported window=$windowField (expected $TargetWidth`x$TargetHeight)")
}
if ($swapchainField -ne "$($TargetWidth)x$($TargetHeight)") {
	$problems.Add("the swapchain ended at $swapchainField (expected $TargetWidth`x$TargetHeight)")
}
if ($viewportField -match '^(\d+)x(\d+)$') {
	# The editor sample reports its separate 3D viewport target; a game sample has no `viewportTarget` field
	# at all, which is not a failure.
	if ([int]$Matches[1] -le 64 -or [int]$Matches[2] -le 64) {
		$problems.Add("the viewport target stayed at $viewportField (expected >> 64x64)")
	}
}
$traceIgnored = ($stdout -match '--dump-trace ignored')
if (-not $traceIgnored) {
	if ($frameCount -lt 2) { $problems.Add("no Render.SubmitFrame spans in the trace") }
	elseif ($maxGapMs -gt 400) { $problems.Add("largest inter-frame gap was $maxGapMs ms (frame loop stalled)") }
}

Write-Host ""
Write-Host "==================== drag-resize stress ===================="
Write-Host ("exe                : {0}" -f $ExePath)
Write-Host ("frames             : {0}" -f $Frames)
Write-Host ("steps per phase    : {0}" -f $Steps)
Write-Host ("client at start    : {0}x{1}" -f $startSize.Width, $startSize.Height)
Write-Host ("client after drag  : {0}x{1} (window alive: {2})" -f $finalSize.Width, $finalSize.Height, $windowAliveAtCheck)
Write-Host ("phase A sweep      : {0:N0} ms" -f $phaseAms)
Write-Host ("dockspace updates  : {0}" -f $dockspaceLines)
Write-Host ("viewport resizes   : {0}" -f $resizeLines)
Write-Host ("WM_ENTERSIZEMOVE   : {0} log line(s)" -f $enterSizeMoveLines)
Write-Host ("trace frames       : {0}" -f $frameCount)
Write-Host ("max inter-frame gap: {0} ms" -f $maxGapMs)
Write-Host ("app summary        : {0}" -f $summaryLine)
Write-Host ("checks/failures    : {0}/{1}" -f $checks, $failures)
Write-Host ("validation E/W     : {0}/{1}" -f $validationErrors, $validationWarnings)
Write-Host ("window/swapchain   : {0} / {1}" -f $windowField, $swapchainField)
Write-Host ("viewport target    : {0}" -f $viewportField)
Write-Host ("stdout             : {0}" -f $stdoutPath)
Write-Host ("trace              : {0}" -f $TracePath)
if ($problems.Count -eq 0) {
	Write-Host "RESULT             : PASS"
	Write-Host "============================================================="
	exit 0
}
foreach ($problem in $problems) { Write-Host ("  - {0}" -f $problem) }
Write-Host "RESULT             : FAIL"
Write-Host "============================================================="
exit 1
