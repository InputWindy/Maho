<#
.SYNOPSIS
    Runs a REAL external MCP client against a REAL `MahoAgentHost.exe` process, over both transports.

.DESCRIPTION
    This is the M3 acceptance gate of the AI-Native route: everything here talks to the engine the way a
    third-party agent does -- through a pipe or a socket, with JSON-RPC 2.0 text and nothing else. No
    engine type, header, `.lib` or in-process call is involved, so a green run proves the WIRE, the
    protocol, the frame pump and the tools -- not a shared C++ object.

    Mode A -- `--mcp-stdio --headless --empty-scene`
        * the host is mounted as a CHILD PROCESS and driven through its `stdin` / `stdout`;
        * HARD ASSERTION: every single line the child writes to `stdout` is a legal JSON-RPC 2.0
          response (0 bytes of log noise, which is what `Log::SetConsoleStream` + `MAHO_LOG_STDERR`
          exist for);
        * `tools/list` advertises exactly 34 tools (7 groups, the `material.*` group included);
          `resources/list` exactly 6 resources;
        * an AI builds a scene from zero (ground + three coloured boxes), patches a component,
          undoes / redoes it, runs Lua, authors a typed Master Material + Material Instance through
          `material.*` (including a compile check that must report the EXACT author line of an
          illegal body), binds the instance to an ECS material slot, takes TWO pictures from TWO
          different camera poses, saves the scene and shuts the engine down with `engine.shutdown`.

    Mode B -- `--mcp-port=0 --empty-scene` (a real Win32 preview window)
        * the bound port is read from the `[AgentHost] MCP_TCP_READY port=<P>` line on `stderr`;
        * an external TCP client connects to `127.0.0.1:<P>` and runs the same scenario, plus
          `inspect.gpu_timings` / `inspect.memory_snapshot`;
        * `engine.shutdown` ends the session and the process exits with code 0.

    The two PNGs of Mode A are decoded HERE (a self-contained PNG reader: IHDR + zlib inflate + the
    five scanline filters), so the assertions are about PIXELS, not about a file merely existing:
    both images are the render target's extent, neither is all black, they contain real colour
    variety, and their pixel hashes DIFFER -- which is the proof that the second shot was rendered
    from the camera the client asked for instead of re-using the previous frame.

.EXAMPLE
    powershell -NoProfile -ExecutionPolicy Bypass -File Scripts\McpClientSmokeTest.ps1
    powershell -NoProfile -ExecutionPolicy Bypass -File Scripts\McpClientSmokeTest.ps1 -Config Release
#>
[CmdletBinding()]
param(
	# Which build of `MahoAgentHost.exe` to drive (`build\editor\bin\<Config>`).
	[ValidateSet("Debug", "Release")]
	[string]$Config = "Debug",
	# Keep the captured PNGs / .mscene next to the logs (they are deleted on a green run by default).
	[switch]$KeepArtifacts,
	# Per-request and per-handshake budgets; a wedged run is killed, never waited on forever.
	[int]$HandshakeTimeoutSeconds = 90,
	[int]$RequestTimeoutSeconds = 60,
	[int]$ExitTimeoutSeconds = 30
)

$ErrorActionPreference = "Stop"
# 1.0 catches an uninitialised variable (the mistake that actually happens here) while still letting a
# defensive `$null -ne $object.field` probe an optional field of a parsed JSON document.
Set-StrictMode -Version 1.0

$script:Checks   = 0
$script:Failures = 0

function Check {
	param([bool]$Condition, [string]$Label, [switch]$Quiet)
	$script:Checks++
	if (-not $Condition) {
		$script:Failures++
		Write-Host ("[FAIL] {0}" -f $Label) -ForegroundColor Red
	}
	elseif (-not $Quiet) {
		Write-Host ("[ok]   {0}" -f $Label)
	}
}

function Fail {
	param([string]$Label)
	Check $false $Label
}

# ── Paths ────────────────────────────────────────────────────────────────────────────────────────
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
$BinDir   = Join-Path $RepoRoot ("build\editor\bin\{0}" -f $Config)
$ExePath  = Join-Path $BinDir "MahoAgentHost.exe"
$WorkRoot = Join-Path $RepoRoot ("build\mcp_smoke\{0}" -f $Config)

if (-not (Test-Path -LiteralPath $ExePath)) {
	Write-Host ("[FAIL] {0} is not built (cmake --preset editor; cmake --build --preset editor-{1})" -f $ExePath, $Config.ToLowerInvariant()) -ForegroundColor Red
	exit 1
}
if (Test-Path -LiteralPath $WorkRoot) { Remove-Item -LiteralPath $WorkRoot -Recurse -Force -ErrorAction SilentlyContinue }
New-Item -ItemType Directory -Path $WorkRoot -Force | Out-Null

Write-Host ""
Write-Host "==================== Maho M3 external MCP client smoke test ===================="
Write-Host ("  host      : {0}" -f $ExePath)
Write-Host ("  config    : {0}" -f $Config)
Write-Host ("  artifacts : {0}" -f $WorkRoot)
Write-Host ""

# ── Process helpers ──────────────────────────────────────────────────────────────────────────────
function Start-AgentHost {
	param([string[]]$Arguments, [string]$Tag)

	$psi = New-Object System.Diagnostics.ProcessStartInfo
	$psi.FileName               = $ExePath
	$psi.Arguments              = ($Arguments -join " ")
	$psi.WorkingDirectory       = $BinDir
	$psi.UseShellExecute        = $false
	$psi.CreateNoWindow         = $true
	$psi.RedirectStandardInput  = $true
	$psi.RedirectStandardOutput = $true
	$psi.RedirectStandardError  = $true
	$psi.StandardOutputEncoding = New-Object System.Text.UTF8Encoding($false)
	$psi.StandardErrorEncoding  = New-Object System.Text.UTF8Encoding($false)
	$process = [System.Diagnostics.Process]::Start($psi)
	Write-Host ("[{0}] started pid={1}" -f $Tag, $process.Id)
	return $process
}

# A blocking read with a deadline, backed by ONE outstanding `ReadLineAsync` per stream.
#
# `StreamReader` allows a single pending read at a time, so the task is kept on the channel between calls:
# a timeout must not abandon it (doing so is exactly the "the stream is currently in use by a previous
# operation" failure, and it silently eats the line the next call was waiting for).
function New-LineChannel {
	param($Reader)
	return [pscustomobject]@{
		Reader = $Reader
		Task   = $null
		Lines  = (New-Object System.Collections.Generic.List[string])
	}
}

function Read-ChannelLine {
	param($Channel, [int]$TimeoutMs)
	if ($null -eq $Channel.Task) { $Channel.Task = $Channel.Reader.ReadLineAsync() }
	if (-not $Channel.Task.Wait($TimeoutMs)) { return [pscustomobject]@{ Ok = $false; Line = $null } }
	$line = $Channel.Task.Result
	$Channel.Task = $null
	if ($null -ne $line) { $Channel.Lines.Add($line) }
	return [pscustomobject]@{ Ok = $true; Line = $line }
}

# Reads whatever is ALREADY available (never blocks): keeps a chatty stream from filling its pipe.
function Drain-Channel {
	param($Channel, [int]$MaxLines = 4000)
	$drained = 0
	while ($drained -lt $MaxLines) {
		$read = Read-ChannelLine -Channel $Channel -TimeoutMs 0
		if (-not $read.Ok -or $null -eq $read.Line) { break }
		$drained++
	}
	return $drained
}

function Get-ChannelText {
	param($Channel)
	return ($Channel.Lines -join "`n")
}

function Stop-AgentHost {
	param($Process, [int]$WaitMs)
	if ($null -eq $Process) { return $true }
	$exited = $false
	try { $exited = $Process.HasExited } catch { $exited = $true }
	if (-not $exited) {
		if (-not $Process.WaitForExit($WaitMs)) {
			try { $Process.Kill() } catch { }
			try { $Process.WaitForExit(5000) | Out-Null } catch { }
			return $false
		}
	}
	return $true
}

# ── JSON-RPC helpers (transport independent) ─────────────────────────────────────────────────────
function New-RpcRequest {
	param([int]$Id, [string]$Method, $Params)
	$frame = [ordered]@{ jsonrpc = "2.0"; id = $Id; method = $Method }
	if ($null -ne $Params) { $frame["params"] = $Params }
	return ($frame | ConvertTo-Json -Depth 16 -Compress)
}

function New-RpcNotification {
	param([string]$Method, $Params)
	$frame = [ordered]@{ jsonrpc = "2.0"; method = $Method }
	if ($null -ne $Params) { $frame["params"] = $Params }
	return ($frame | ConvertTo-Json -Depth 16 -Compress)
}

function Invoke-McpTool {
	param([scriptblock]$Rpc, [string]$Name, $Arguments)
	$response = & $Rpc "tools/call" ([ordered]@{ name = $Name; arguments = $Arguments })
	if ($null -eq $response) { return $null }
	if ($null -ne $response.error) { return $null }
	$text = $response.result.content[0].text
	if ([string]::IsNullOrWhiteSpace($text)) { return $null }
	return ($text | ConvertFrom-Json)
}

# ── A self-contained PNG reader: IHDR + zlib inflate + the five scanline filters ─────────────────
# Returns the extent plus the tightly packed RGBA8 pixels, so the assertions below can talk about
# PIXELS instead of about a file that merely exists. No System.Drawing, no third-party module.
function Read-PngImage {
	param([string]$Path)

	$bytes = [System.IO.File]::ReadAllBytes($Path)
	if ($bytes.Length -lt 40) { throw "file is too short to be a PNG" }
	$signature = @(0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A)
	for ($i = 0; $i -lt 8; $i++) {
		if ($bytes[$i] -ne $signature[$i]) { throw "the 8-byte PNG signature is missing" }
	}

	$width = 0; $height = 0; $bitDepth = 0; $colorType = 0; $interlace = 0
	$idat = New-Object System.IO.MemoryStream
	$offset = 8
	while ($offset + 8 -le $bytes.Length) {
		$length = ([int]$bytes[$offset] -shl 24) -bor ([int]$bytes[$offset + 1] -shl 16) `
			-bor ([int]$bytes[$offset + 2] -shl 8) -bor ([int]$bytes[$offset + 3])
		if ($length -lt 0) { throw "corrupt chunk length" }
		$type = [System.Text.Encoding]::ASCII.GetString($bytes, $offset + 4, 4)
		$data = $offset + 8
		if ($type -eq "IHDR") {
			$width = ([int]$bytes[$data] -shl 24) -bor ([int]$bytes[$data + 1] -shl 16) `
				-bor ([int]$bytes[$data + 2] -shl 8) -bor ([int]$bytes[$data + 3])
			$height = ([int]$bytes[$data + 4] -shl 24) -bor ([int]$bytes[$data + 5] -shl 16) `
				-bor ([int]$bytes[$data + 6] -shl 8) -bor ([int]$bytes[$data + 7])
			$bitDepth = [int]$bytes[$data + 8]
			$colorType = [int]$bytes[$data + 9]
			$interlace = [int]$bytes[$data + 12]
		}
		elseif ($type -eq "IDAT") {
			$idat.Write($bytes, $data, $length)
		}
		elseif ($type -eq "IEND") { break }
		$offset = $data + $length + 4
	}

	if ($width -le 0 -or $height -le 0) { throw "no IHDR chunk" }
	if ($bitDepth -ne 8) { throw ("unsupported bit depth {0}" -f $bitDepth) }
	if ($colorType -ne 2 -and $colorType -ne 6) { throw ("unsupported colour type {0}" -f $colorType) }
	if ($interlace -ne 0) { throw "interlaced PNG is not supported" }

	$channels = 3
	if ($colorType -eq 6) { $channels = 4 }
	$stride = $width * $channels

	$compressed = $idat.ToArray()
	if ($compressed.Length -le 6) { throw "the IDAT stream is empty" }
	$zlib = New-Object System.IO.MemoryStream
	$zlib.Write($compressed, 2, $compressed.Length - 6) # strip the zlib header and the adler32
	$zlib.Position = 0
	$inflate = New-Object System.IO.Compression.DeflateStream($zlib, [System.IO.Compression.CompressionMode]::Decompress)
	$rawStream = New-Object System.IO.MemoryStream
	$inflate.CopyTo($rawStream)
	$inflate.Dispose()
	$raw = $rawStream.ToArray()

	$expected = ($stride + 1) * $height
	if ($raw.Length -lt $expected) {
		throw ("the inflated stream is {0} bytes, expected {1}" -f $raw.Length, $expected)
	}

	$out = New-Object byte[] ($stride * $height)
	$prev = New-Object byte[] $stride
	for ($y = 0; $y -lt $height; $y++) {
		$srcRow = $y * ($stride + 1)
		$dstRow = $y * $stride
		$filter = [int]$raw[$srcRow]
		if ($filter -gt 4) { throw ("unknown scanline filter {0}" -f $filter) }
		for ($x = 0; $x -lt $stride; $x++) {
			$value = [int]$raw[$srcRow + 1 + $x]
			$a = 0; $b = [int]$prev[$x]; $c = 0
			if ($x -ge $channels) {
				$a = [int]$out[$dstRow + $x - $channels]
				$c = [int]$prev[$x - $channels]
			}
			if ($filter -eq 1) { $value += $a }
			elseif ($filter -eq 2) { $value += $b }
			elseif ($filter -eq 3) { $value += [int][math]::Floor(($a + $b) / 2) }
			elseif ($filter -eq 4) {
				$p = $a + $b - $c
				$pa = [math]::Abs($p - $a); $pb = [math]::Abs($p - $b); $pc = [math]::Abs($p - $c)
				if ($pa -le $pb -and $pa -le $pc) { $value += $a }
				elseif ($pb -le $pc) { $value += $b }
				else { $value += $c }
			}
			$out[$dstRow + $x] = [byte]($value -band 0xFF)
		}
		[Array]::Copy($out, $dstRow, $prev, 0, $stride)
	}

	# Normalise to RGBA8 so a colour-type-2 or colour-type-6 file hashes and counts identically.
	$rgba = New-Object byte[] ($width * $height * 4)
	if ($channels -eq 4) {
		[Array]::Copy($out, $rgba, $rgba.Length)
	}
	else {
		$p = 0
		for ($i = 0; $i -lt ($width * $height); $i++) {
			$rgba[$p]     = $out[$i * 3]
			$rgba[$p + 1] = $out[$i * 3 + 1]
			$rgba[$p + 2] = $out[$i * 3 + 2]
			$rgba[$p + 3] = 255
			$p += 4
		}
	}

	$sha = [System.Security.Cryptography.SHA256]::Create()
	$hash = [System.BitConverter]::ToString($sha.ComputeHash($rgba)).Replace("-", "")
	$sha.Dispose()

	# Pixel statistics: luminance range, the non-black count and a sampled distinct-colour count.
	$pixels = $width * $height
	$maxLuma = 0.0
	$sumLuma = 0.0
	$nonBlack = 0
	$colours = New-Object 'System.Collections.Generic.HashSet[int]'
	$sampleStep = [int][math]::Max(1, [math]::Floor($pixels / 40000))
	for ($i = 0; $i -lt $pixels; $i++) {
		$o = $i * 4
		$r = [int]$rgba[$o]; $g = [int]$rgba[$o + 1]; $bl = [int]$rgba[$o + 2]
		$luma = 0.2126 * $r + 0.7152 * $g + 0.0722 * $bl
		$sumLuma += $luma
		if ($luma -gt $maxLuma) { $maxLuma = $luma }
		if ($r -gt 8 -or $g -gt 8 -or $bl -gt 8) { $nonBlack++ }
		if (($i % $sampleStep) -eq 0) {
			[void]$colours.Add((($r -shl 16) -bor ($g -shl 8) -bor $bl))
		}
	}

	return [pscustomobject]@{
		Width        = $width
		Height       = $height
		Bytes        = $bytes.Length
		PixelHash    = $hash
		MaxLuma      = $maxLuma
		MeanLuma     = $sumLuma / [double]$pixels
		NonBlack     = $nonBlack
		DistinctCols = $colours.Count
	}
}

# ── The scenario BOTH modes run (identical assertions, different wire) ───────────────────────────
function Invoke-AgentScenario {
	param(
		[scriptblock]$Rpc,
		[scriptblock]$Notify,
		[string]$Tag,
		[string]$WorkDir,
		[switch]$IncludeProfiler
	)

	Write-Host ""
	Write-Host ("--- [{0}] the standard MCP handshake ---" -f $Tag)

	$init = & $Rpc "initialize" ([ordered]@{
		protocolVersion = "2024-11-05"
		capabilities    = @{}
		clientInfo      = @{ name = "Maho-McpClientSmokeTest"; version = "1.0.0" }
	})
	Check ($null -ne $init) ("{0}: initialize was answered" -f $Tag)
	if ($null -ne $init) {
		Check ($init.result.protocolVersion -eq "2024-11-05") ("{0}: protocolVersion is 2024-11-05" -f $Tag)
		Check ($init.result.serverInfo.name -eq "Maho-MCP") ("{0}: serverInfo.name is Maho-MCP" -f $Tag)
		Check ($null -ne $init.result.capabilities.tools) ("{0}: initialize advertises the tools capability" -f $Tag)
		Check ($null -ne $init.result.capabilities.resources) ("{0}: initialize advertises the resources capability" -f $Tag)
		Check (-not [string]::IsNullOrWhiteSpace($init.result.instructions)) ("{0}: initialize returned usage instructions for the agent" -f $Tag)
	}

	& $Notify "notifications/initialized" @{}
	Check $true ("{0}: notifications/initialized was sent (a notification is never answered)" -f $Tag) -Quiet

	Write-Host ""
	Write-Host ("--- [{0}] tools/list == 34 and resources/list == 6 ---" -f $Tag)

	$tools = & $Rpc "tools/list" @{}
	Check ($null -ne $tools) ("{0}: tools/list was answered" -f $Tag)
	$expectedTools = @(
		"scene.list_entities", "scene.get_entity", "scene.create_entity", "scene.patch_component",
		"scene.destroy_entity", "scene.spawn_prefab", "scene.save", "scene.load",
		"asset.import_dcc", "asset.import_image", "asset.scan_content", "asset.list_registry",
		"asset.reload", "script.exec_lua", "script.reload_file", "sim.enter_play", "sim.exit_play",
		"sim.step_frames", "inspect.capture_frame", "inspect.gpu_timings", "inspect.memory_snapshot",
		"inspect.recent_logs", "inspect.gpu_driven", "history.undo", "history.redo", "history.list",
		"engine.shutdown",
		"material.list_shading_models", "material.create", "material.update", "material.compile_check",
		"material.create_instance", "material.patch_instance", "material.assign_slot"
	)
	if ($null -ne $tools) {
		$names = @($tools.result.tools | ForEach-Object { $_.name })
		Check ($names.Count -eq 34) ("{0}: HARD: tools/list advertises EXACTLY 34 tools (got {1})" -f $Tag, $names.Count)
		foreach ($name in $expectedTools) {
			Check ($names -contains $name) ("{0}: tools/list contains {1}" -f $Tag, $name) -Quiet
		}
		$missing = @($expectedTools | Where-Object { $names -notcontains $_ })
		Check ($missing.Count -eq 0) ("{0}: every one of the 34 documented tools is present" -f $Tag)
		$schemas = @($tools.result.tools | Where-Object { $null -eq $_.inputSchema })
		Check ($schemas.Count -eq 0) ("{0}: every tool carries a JSON Schema inputSchema" -f $Tag)
	}

	$resources = & $Rpc "resources/list" @{}
	Check ($null -ne $resources) ("{0}: resources/list was answered" -f $Tag)
	if ($null -ne $resources) {
		$uris = @($resources.result.resources | ForEach-Object { $_.uri })
		Check ($uris.Count -eq 6) ("{0}: HARD: resources/list advertises EXACTLY 6 resources" -f $Tag)
		foreach ($uri in @("maho://scene/summary", "maho://scene/document", "maho://assets/registry",
				"maho://profiler/gpu_timings", "maho://memory/snapshot", "maho://history/transactions")) {
			Check ($uris -contains $uri) ("{0}: resources/list contains {1}" -f $Tag, $uri) -Quiet
		}
		$summary = & $Rpc "resources/read" ([ordered]@{ uri = "maho://scene/summary" })
		Check ($null -ne $summary -and $null -ne $summary.result.contents) ("{0}: resources/read maho://scene/summary answered" -f $Tag)
	}

	Write-Host ""
	Write-Host ("--- [{0}] an AI builds a scene from zero ---" -f $Tag)

	$before = Invoke-McpTool $Rpc "scene.list_entities" @{}
	Check ($null -ne $before) ("{0}: scene.list_entities answered" -f $Tag)
	$baseline = 0
	if ($null -ne $before) { $baseline = [int]$before.entityCount }
	Check ($baseline -ge 2) ("{0}: the empty scene already holds the camera + the ground ({1} entities)" -f $Tag, $baseline)

	$boxes = @(
		@{ Position = @(-2.0, 0.5, 0.0); Mesh = 0; Colour = @(1.0, 0.2, 0.2); Label = "red cube" },
		@{ Position = @(0.0, 1.5, 0.0); Mesh = 2; Colour = @(0.2, 1.0, 0.3); Label = "green sphere" },
		@{ Position = @(2.0, 0.5, 0.0); Mesh = 0; Colour = @(0.2, 0.4, 1.0); Label = "blue cube" }
	)
	$created = @()
	foreach ($box in $boxes) {
		$result = Invoke-McpTool $Rpc "scene.create_entity" ([ordered]@{
			position = $box.Position
			meshId   = $box.Mesh
			color    = @($box.Colour[0], $box.Colour[1], $box.Colour[2], 1.0)
			visible  = $true
		})
		Check ($null -ne $result -and $result.ok) ("{0}: scene.create_entity created the {1}" -f $Tag, $box.Label)
		if ($null -ne $result) {
			Check ([bool]$result.recorded) ("{0}: the {1} was recorded in the Undo stack" -f $Tag, $box.Label)
			$created += $result
		}
	}
	Check ($created.Count -eq 3) ("{0}: all three objects exist" -f $Tag)

	$afterCreate = Invoke-McpTool $Rpc "scene.list_entities" @{}
	Check ($null -ne $afterCreate -and [int]$afterCreate.entityCount -eq ($baseline + 3)) `
		("{0}: the entity count grew by exactly three" -f $Tag)

	Write-Host ""
	Write-Host ("--- [{0}] patch a component, then undo / redo it ---" -f $Tag)

	$subject = $created[0]
	$subjectIndex = [int]$subject.index
	$subjectGeneration = [int]$subject.generation
	$patched = Invoke-McpTool $Rpc "scene.patch_component" ([ordered]@{
		index          = $subjectIndex
		generation     = $subjectGeneration
		component      = "Transform"
		patch          = @{ Position = @(4.5, 3.0, -1.5) }
	})
	Check ($null -ne $patched -and $patched.ok -and [bool]$patched.recorded) `
		("{0}: scene.patch_component applied AND recorded a reflected diff" -f $Tag)

	$readPosition = {
		$entity = Invoke-McpTool $Rpc "scene.get_entity" ([ordered]@{
			index = $subjectIndex; generation = $subjectGeneration })
		if ($null -eq $entity) { return $null }
		return , @($entity.components.Transform.Position)
	}
	$position = & $readPosition
	Check ($null -ne $position -and [math]::Abs($position[0] - 4.5) -lt 1e-3 -and
		[math]::Abs($position[1] - 3.0) -lt 1e-3 -and [math]::Abs($position[2] + 1.5) -lt 1e-3) `
		("{0}: scene.get_entity sees the patched position (4.5, 3.0, -1.5)" -f $Tag)

	$undo = Invoke-McpTool $Rpc "history.undo" @{}
	Check ($null -ne $undo -and $undo.ok) ("{0}: history.undo answered ok" -f $Tag)
	$position = & $readPosition
	Check ($null -ne $position -and [math]::Abs($position[0] - (-2.0)) -lt 1e-3 -and
		[math]::Abs($position[1] - 0.5) -lt 1e-3) `
		("{0}: HARD: undo restored the position EXACTLY to the created one" -f $Tag)

	$redo = Invoke-McpTool $Rpc "history.redo" @{}
	Check ($null -ne $redo -and $redo.ok) ("{0}: history.redo answered ok" -f $Tag)
	$position = & $readPosition
	Check ($null -ne $position -and [math]::Abs($position[0] - 4.5) -lt 1e-3 -and
		[math]::Abs($position[1] - 3.0) -lt 1e-3) `
		("{0}: HARD: redo restored the patched position EXACTLY" -f $Tag)

	Write-Host ""
	Write-Host ("--- [{0}] scripting ---" -f $Tag)

	$lua = Invoke-McpTool $Rpc "script.exec_lua" @{ code = "return 6 * 7" }
	Check ($null -ne $lua -and $lua.type -eq "int" -and [int]$lua.value -eq 42) `
		("{0}: script.exec_lua evaluated a real Lua chunk (6 * 7 == 42)" -f $Tag)
	$luaBridge = Invoke-McpTool $Rpc "script.exec_lua" @{ code = "return Game.GetEntityCount()" }
	Check ($null -ne $luaBridge -and [int]$luaBridge.value -ge 5) `
		("{0}: script.exec_lua reached the host's Game.GetEntityCount bridge" -f $Tag)

	Write-Host ""
	Write-Host ("--- [{0}] the typed material control plane (material.*) ---" -f $Tag)

	$models = Invoke-McpTool $Rpc "material.list_shading_models" @{}
	Check ($null -ne $models -and [bool]$models.available) `
		("{0}: material.list_shading_models answered and Material.dll is available" -f $Tag)
	Check ($null -ne $models -and @($models.shadingModels).Count -eq 7) `
		("{0}: HARD: the tool lists all 7 built-in shading models" -f $Tag)
	Check ($null -ne $models -and @($models.blendModes).Count -eq 5) `
		("{0}: HARD: the tool lists all 5 blend modes" -f $Tag)
	Check ($null -ne $models -and [int]$models.materialSlotCount -eq 4) `
		("{0}: the tool reports the 4 material slots of FMeshRenderComponent" -f $Tag)

	$legalSurfaceCode = "surf.BaseColor = vec3(0.8, 0.2, 0.1); surf.Roughness = 0.35;"
	$material = Invoke-McpTool $Rpc "material.create" ([ordered]@{
		name         = "MCP_Smoke_Toon"
		shadingModel = "StylizedToon"
		blendMode    = "Opaque"
		surfaceCode  = $legalSurfaceCode
		outline      = @{ enabled = $true; widthMeters = 0.02; color = @(0, 0, 0, 1) }
		usageFlags   = @("LocalMesh", "GpuDrivenCluster")
		params       = @{ Roughness = 0.4; BaseColor = @(0.8, 0.2, 0.1, 1.0); bUseRim = $true }
	})
	Check ($null -ne $material -and [bool]$material.ok) `
		("{0}: HARD: material.create registered the Master Material" -f $Tag)
	Check ($null -ne $material -and [bool]$material.recorded) `
		("{0}: material.create was recorded in the Undo stack" -f $Tag)
	$materialIndex = 0
	$materialGeneration = 0
	if ($null -ne $material) {
		$materialIndex = [int]$material.handle.index
		$materialGeneration = [int]$material.handle.generation
	}
	Check ($materialGeneration -gt 0) ("{0}: the Master Material handle carries a live generation" -f $Tag)

	# An ILLEGAL body must come back with the EXACT author line (line 3 holds the forbidden `discard`).
	$illegalCode = "surf.BaseColor = vec3(1.0);`nsurf.Roughness = 0.5;`ndiscard;"
	$badCheck = Invoke-McpTool $Rpc "material.compile_check" ([ordered]@{
		name        = "MCP_Smoke_Illegal"
		surfaceCode = $illegalCode
	})
	Check ($null -ne $badCheck -and -not [bool]$badCheck.success) `
		("{0}: HARD: the illegal surface body was REJECTED" -f $Tag)
	Check ($null -ne $badCheck -and $badCheck.section -eq "SurfaceCode" -and [int]$badCheck.line -eq 3) `
		("{0}: HARD: the rejection names SurfaceCode line 3 (the exact author line)" -f $Tag)
	Check ($null -ne $badCheck -and -not [string]::IsNullOrWhiteSpace($badCheck.message)) `
		("{0}: the rejection carries a human message" -f $Tag)

	$goodCheck = Invoke-McpTool $Rpc "material.compile_check" ([ordered]@{
		name         = "MCP_Smoke_Legal"
		shadingModel = "DefaultLit"
		surfaceCode  = "surf.BaseColor = vec3(0.2, 0.6, 0.3); surf.Metallic = 0.1;"
	})
	Check ($null -ne $goodCheck -and [bool]$goodCheck.success) `
		("{0}: HARD: the legal body passed the sandbox + generator + SPIR-V compile" -f $Tag)
	Check ($null -ne $goodCheck -and [bool]$goodCheck.spirvChecked -and [int]$goodCheck.spirvWords -gt 0) `
		("{0}: HARD: the legal body really produced non-empty SPIR-V" -f $Tag)

	$instance = Invoke-McpTool $Rpc "material.create_instance" ([ordered]@{
		index      = $materialIndex
		generation = $materialGeneration
		name       = "MI_MCP_Smoke_Toon"
	})
	Check ($null -ne $instance -and [bool]$instance.ok -and [bool]$instance.recorded) `
		("{0}: HARD: material.create_instance derived a zero-recompile instance inside a Transaction" -f $Tag)
	$instanceIndex = 0
	$instanceGeneration = 0
	$instanceGuid = ""
	if ($null -ne $instance) {
		$instanceIndex = [int]$instance.handle.index
		$instanceGeneration = [int]$instance.handle.generation
		$instanceGuid = [string]$instance.guid
	}
	Check ($instanceGeneration -gt 0 -and $instanceGuid.Length -eq 32) `
		("{0}: the instance carries a live handle and its own .mmatinst identity" -f $Tag)

	$patched = Invoke-McpTool $Rpc "material.patch_instance" ([ordered]@{
		index      = $instanceIndex
		generation = $instanceGeneration
		scalars    = @{ Roughness = 0.15 }
		vectors    = @{ BaseColor = @(0.1, 0.9, 0.2, 1.0) }
		bools      = @{ bUseRim = $false }
	})
	Check ($null -ne $patched -and [bool]$patched.ok -and [bool]$patched.recorded) `
		("{0}: HARD: material.patch_instance wrote the values inside a Transaction" -f $Tag)
	Check ($null -ne $patched -and -not [bool]$patched.compiled) `
		("{0}: HARD: an L2 value patch reported compiled == false (zero recompiles)" -f $Tag)

	$undoMaterial = Invoke-McpTool $Rpc "history.undo" @{}
	Check ($null -ne $undoMaterial -and [bool]$undoMaterial.ok) `
		("{0}: history.undo reverted the instance patch" -f $Tag)
	$redoMaterial = Invoke-McpTool $Rpc "history.redo" @{}
	Check ($null -ne $redoMaterial -and [bool]$redoMaterial.ok) `
		("{0}: history.redo re-applied the instance patch" -f $Tag)

	# Bind the instance identity to slot 1 of a REAL entity and read it back through the reflection codec.
	$slotEntity = $created[1]
	$assignArgs = [ordered]@{
		index        = [int]$slotEntity.index
		generation   = [int]$slotEntity.generation
		slot         = 1
		materialGuid = $instanceGuid
	}
	$assigned = Invoke-McpTool $Rpc "material.assign_slot" $assignArgs
	Check ($null -ne $assigned -and [bool]$assigned.ok -and [bool]$assigned.recorded) `
		("{0}: HARD: material.assign_slot bound the guid and recorded a reflected diff" -f $Tag)
	Check ($null -ne $assigned -and [int]$assigned.materialSlotCount -eq 2) `
		("{0}: HARD: slot 1 extended MaterialSlotCount to 2" -f $Tag)
	Check ($null -ne $assigned -and @($assigned.materialSlotGuids).Count -eq 4 -and
		$assigned.materialSlotGuids[1] -eq $instanceGuid) `
		("{0}: HARD: the component reports the guid in slot 1 of 4" -f $Tag)

	$readEntity = {
		Invoke-McpTool $Rpc "scene.get_entity" ([ordered]@{
			index = [int]$slotEntity.index; generation = [int]$slotEntity.generation })
	}
	$entityAfterAssign = & $readEntity
	Check ($null -ne $entityAfterAssign -and
		($entityAfterAssign.components.MeshRender.MaterialSlotGuids -contains $instanceGuid)) `
		("{0}: HARD: scene.get_entity reads the bound MaterialSlotGuids back (persistent identity)" -f $Tag)

	$undoSlot = Invoke-McpTool $Rpc "history.undo" @{}
	Check ($null -ne $undoSlot -and [bool]$undoSlot.ok) ("{0}: history.undo reverted the slot binding" -f $Tag)
	$entityAfterUndo = & $readEntity
	Check ($null -ne $entityAfterUndo -and
		-not ($entityAfterUndo.components.MeshRender.MaterialSlotGuids -contains $instanceGuid)) `
		("{0}: HARD: Undo removed the guid from the component" -f $Tag)

	$redoSlot = Invoke-McpTool $Rpc "history.redo" @{}
	Check ($null -ne $redoSlot -and [bool]$redoSlot.ok) ("{0}: history.redo restored the slot binding" -f $Tag)
	$entityAfterRedo = & $readEntity
	Check ($null -ne $entityAfterRedo -and
		($entityAfterRedo.components.MeshRender.MaterialSlotGuids -contains $instanceGuid)) `
		("{0}: HARD: Redo restored the exact same guid" -f $Tag)

	$updated = Invoke-McpTool $Rpc "material.update" ([ordered]@{
		index          = $materialIndex
		generation     = $materialGeneration
		blendMode      = "Masked"
		alphaClipValue = 0.25
	})
	Check ($null -ne $updated -and [bool]$updated.ok -and [bool]$updated.recorded) `
		("{0}: HARD: material.update re-compiled the Master and recorded the before/after" -f $Tag)
	Check ($null -ne $updated -and $updated.material.blendMode -eq "Masked") `
		("{0}: the updated Master reports its new blend mode" -f $Tag)
	$undoUpdate = Invoke-McpTool $Rpc "history.undo" @{}
	Check ($null -ne $undoUpdate -and [bool]$undoUpdate.ok) `
		("{0}: history.undo reverted the Master Material update" -f $Tag)

	Write-Host ""
	Write-Host ("--- [{0}] TWO camera poses, each rendered on demand ---" -f $Tag)

	$frontPath = Join-Path $WorkDir ("{0}_front.png" -f $Tag)
	$topPath   = Join-Path $WorkDir ("{0}_top.png" -f $Tag)

	$front = Invoke-McpTool $Rpc "inspect.capture_frame" ([ordered]@{
		outputPath     = $frontPath
		cameraPosition = @(0.0, 3.0, 12.0)
		cameraTarget   = @(0.0, 0.5, 0.0)
	})
	Check ($null -ne $front -and $front.ok) ("{0}: inspect.capture_frame (front view) wrote a PNG" -f $Tag)
	Check ($null -ne $front -and [bool]$front.renderedNow) `
		("{0}: HARD: the front view was RENDERED on demand (renderedNow)" -f $Tag)
	$frontSlot = -1
	if ($null -ne $front) { $frontSlot = [int]$front.slot }

	$top = Invoke-McpTool $Rpc "inspect.capture_frame" ([ordered]@{
		outputPath     = $topPath
		cameraPosition = @(0.0, 18.0, 0.01)
		cameraTarget   = @(0.0, 0.0, 0.0)
	})
	Check ($null -ne $top -and $top.ok) ("{0}: inspect.capture_frame (top view) wrote a PNG" -f $Tag)
	Check ($null -ne $top -and [bool]$top.renderedNow) `
		("{0}: HARD: the top view was RENDERED on demand (renderedNow)" -f $Tag)
	if ($null -ne $front -and $null -ne $top) {
		# Informational only: the ring slot the host published. It is NOT part of the contract (the ring is
		# `K` slots wide and two shots legitimately land on the same slot when `K` frames separate them);
		# the structural proof that a NEW frame was rendered is `captureFrames` in the host's own summary,
		# and the pixel hash below.
		Write-Host ("       ring slots: front {0}, top {1}" -f $frontSlot, [int]$top.slot)
	}

	Check (Test-Path -LiteralPath $frontPath) ("{0}: the front PNG exists on disk" -f $Tag)
	Check (Test-Path -LiteralPath $topPath) ("{0}: the top PNG exists on disk" -f $Tag)

	$frontImage = $null
	$topImage = $null
	try { $frontImage = Read-PngImage -Path $frontPath } catch { Fail ("{0}: the front PNG could not be decoded: {1}" -f $Tag, $_.Exception.Message) }
	try { $topImage = Read-PngImage -Path $topPath } catch { Fail ("{0}: the top PNG could not be decoded: {1}" -f $Tag, $_.Exception.Message) }

	foreach ($pair in @(@("front", $frontImage, $front), @("top", $topImage, $top))) {
		$name = $pair[0]; $image = $pair[1]; $payload = $pair[2]
		if ($null -eq $image) { continue }
		Check ($image.Width -gt 0 -and $image.Height -gt 0) `
			("{0}: the {1} PNG decodes to {2}x{3}" -f $Tag, $name, $image.Width, $image.Height) -Quiet
		Check ([int]$payload.width -eq $image.Width -and [int]$payload.height -eq $image.Height) `
			("{0}: the {1} PNG's IHDR extent matches the extent the tool reported" -f $Tag, $name)
		Check ($image.MaxLuma -gt 16.0) `
			("{0}: HARD: the {1} image is NOT all black (max luminance {2:N1})" -f $Tag, $name, $image.MaxLuma)
		Check ($image.NonBlack -gt 500) `
			("{0}: HARD: the {1} image contains real geometry ({2} non-black pixels)" -f $Tag, $name, $image.NonBlack)
		Check ($image.DistinctCols -gt 8) `
			("{0}: HARD: the {1} image is a rendered scene, not a flat fill ({2} distinct colours)" -f $Tag, $name, $image.DistinctCols)
		Check ($image.Bytes -gt 1000) ("{0}: the {1} PNG is a real image file ({2} bytes)" -f $Tag, $name, $image.Bytes)
	}

	if ($null -ne $frontImage -and $null -ne $topImage) {
		Check ($frontImage.PixelHash -ne $topImage.PixelHash) `
			("{0}: HARD: the two viewpoints produced DIFFERENT pixels (front {1}... vs top {2}...)" -f $Tag, $frontImage.PixelHash.Substring(0, 16), $topImage.PixelHash.Substring(0, 16))
	}

	Write-Host ""
	Write-Host ("--- [{0}] the audit surfaces ---" -f $Tag)

	$history = Invoke-McpTool $Rpc "history.list" @{}
	Check ($null -ne $history -and [int]$history.undoCount -ge 1) ("{0}: history.list reports a live undo stack" -f $Tag)

	if ($IncludeProfiler) {
		$timings = Invoke-McpTool $Rpc "inspect.gpu_timings" @{}
		Check ($null -ne $timings -and [bool]$timings.available -and [int]$timings.passCount -gt 0) `
			("{0}: inspect.gpu_timings returned the per-pass GPU milliseconds" -f $Tag)
		$memory = Invoke-McpTool $Rpc "inspect.memory_snapshot" @{}
		Check ($null -ne $memory -and @($memory.tags).Count -gt 0) `
			("{0}: inspect.memory_snapshot returned the per-tag FMemory table" -f $Tag)
		$logs = Invoke-McpTool $Rpc "inspect.recent_logs" @{ maxCount = 20 }
		Check ($null -ne $logs -and [int]$logs.count -gt 0) ("{0}: inspect.recent_logs returned the log tail" -f $Tag)
	}

	Write-Host ""
	Write-Host ("--- [{0}] save the scene ---" -f $Tag)

	$scenePath = Join-Path $WorkDir ("{0}_scene.mscene" -f $Tag)
	$saved = Invoke-McpTool $Rpc "scene.save" @{ path = $scenePath }
	Check ($null -ne $saved -and $saved.ok) ("{0}: scene.save answered ok" -f $Tag)
	Check (Test-Path -LiteralPath $scenePath) ("{0}: the .mscene file exists on disk" -f $Tag)
	if (Test-Path -LiteralPath $scenePath) {
		$size = (Get-Item -LiteralPath $scenePath).Length
		Check ($size -gt 200) ("{0}: the .mscene file is a real document ({1} bytes)" -f $Tag, $size)
		$document = Get-Content -LiteralPath $scenePath -Raw
		Check ($document.Contains("FSceneDocument")) ("{0}: the .mscene document names its schema" -f $Tag)
	}

	return [pscustomobject]@{
		EntityCount = $(if ($null -ne $afterCreate) { [int]$afterCreate.entityCount } else { 0 })
		FrontHash   = $(if ($null -ne $frontImage) { $frontImage.PixelHash } else { "" })
		TopHash     = $(if ($null -ne $topImage) { $topImage.PixelHash } else { "" })
	}
}

# ════════════════════════════════════════════════════════════════════════════════════════════════
# 实战 1 — `--mcp-stdio --headless --empty-scene`: a REAL child process on a REAL pipe.
# ════════════════════════════════════════════════════════════════════════════════════════════════
Write-Host "==================== Mode A: --mcp-stdio (child process pipe) ===================="

$stdioProcess = $null
$stdioExit = $null
try {
	$stdioProcess = Start-AgentHost -Arguments @("--mcp-stdio", "--headless", "--empty-scene", "--feature-level=desktop") -Tag "A"

	# `stderr` is drained from the very first byte: the host writes its whole start-up log there
	# (`MAHO_LOG_STDERR=1`), and a full pipe would block the child before it ever answers a request.
	$stdoutChannel = New-LineChannel -Reader $stdioProcess.StandardOutput
	$stderrChannel = New-LineChannel -Reader $stdioProcess.StandardError
	$stdin         = $stdioProcess.StandardInput
	$stdin.AutoFlush = $true

	$script:StdioId = 0
	$script:StdioLines = 0
	$script:StdioNoise = New-Object System.Collections.Generic.List[string]
	$requestTimeoutMs = $RequestTimeoutSeconds * 1000

	$stdioRpc = {
		param([string]$Method, $Params)

		$script:StdioId++
		$id = $script:StdioId
		$requestLine = New-RpcRequest -Id $id -Method $Method -Params $Params

		try { $stdin.WriteLine($requestLine) }
		catch { Fail ("A: writing '{0}' to the child's stdin failed: {1}" -f $Method, $_.Exception.Message); return $null }

		$read = Read-ChannelLine -Channel $stdoutChannel -TimeoutMs $requestTimeoutMs
		if (-not $read.Ok) {
			Fail ("A: HARD: no answer to '{0}' within {1}s (the protocol is wedged)" -f $Method, $RequestTimeoutSeconds)
			return $null
		}
		$line = $read.Line
		if ($null -eq $line) {
			Fail ("A: HARD: the child closed stdout while '{0}' was outstanding" -f $Method)
			return $null
		}
		$script:StdioLines++
		# Keep `stderr` moving between requests (it must never fill while we are looking at `stdout`).
		$null = Drain-Channel -Channel $stderrChannel

		# ── THE HARD PURITY ASSERTION: not one byte of non-protocol text may reach stdout ─────────
		if ([string]::IsNullOrWhiteSpace($line)) {
			$script:StdioNoise.Add("<blank line>")
			Fail ("A: HARD: stdout carried a BLANK line (protocol noise)")
			return $null
		}
		$parsed = $null
		try { $parsed = $line | ConvertFrom-Json }
		catch {
			$script:StdioNoise.Add($line)
			Fail ("A: HARD: stdout carried a NON-JSON line: {0}" -f $line)
			return $null
		}
		if ($null -eq $parsed -or $parsed.jsonrpc -ne "2.0") {
			$script:StdioNoise.Add($line)
			Fail ("A: HARD: stdout carried a JSON document that is not JSON-RPC 2.0: {0}" -f $line)
			return $null
		}
		if ([string]$parsed.id -ne [string]$id) {
			$script:StdioNoise.Add($line)
			Fail ("A: HARD: the answer id ({0}) does not match the request id ({1})" -f $parsed.id, $id)
			return $null
		}
		Check ($null -ne $parsed.result -or $null -ne $parsed.error) `
			("A: '{0}' was answered with a JSON-RPC result or error" -f $Method) -Quiet
		return $parsed
	}

	$stdioNotify = {
		param([string]$Method, $Params)
		$line = New-RpcNotification -Method $Method -Params $Params
		try { $stdin.WriteLine($line) } catch { Fail ("A: the notification '{0}' could not be written" -f $Method) }
	}

	# The host announces itself on stderr the moment the transport is up.
	$readyLine = $null
	$deadline = [DateTime]::UtcNow.AddSeconds($HandshakeTimeoutSeconds)
	while ([DateTime]::UtcNow -lt $deadline) {
		$read = Read-ChannelLine -Channel $stderrChannel -TimeoutMs 1000
		if (-not $read.Ok) {
			if ($stdioProcess.HasExited) { break }
			continue
		}
		if ($null -eq $read.Line) { break }
		if ($read.Line -match "MCP_STDIO_READY") { $readyLine = $read.Line; break }
	}
	Check ($null -ne $readyLine) ("A: the host announced [AgentHost] MCP_STDIO_READY on stderr")
	if ($null -eq $readyLine) {
		Check ($false) ("A: the stdio transport never became ready; skipping the scenario")
		throw "stdio transport never became ready"
	}

	$resultA = Invoke-AgentScenario -Rpc $stdioRpc -Notify $stdioNotify -Tag "A" -WorkDir $WorkRoot

	Write-Host ""
	Write-Host "--- [A] engine.shutdown: a graceful exit 0 ---"
	$shutdown = Invoke-McpTool $stdioRpc "engine.shutdown" @{}
	Check ($null -ne $shutdown -and [bool]$shutdown.shuttingDown) `
		("A: engine.shutdown answered { shuttingDown: true }")

	# Closing stdin is the SECOND half of the contract: even without `engine.shutdown` the child must go.
	try { $stdin.Close() } catch { }

	if (-not (Stop-AgentHost -Process $stdioProcess -WaitMs ($ExitTimeoutSeconds * 1000))) {
		Fail ("A: HARD: the child did not exit within {0}s after engine.shutdown (orphan process)" -f $ExitTimeoutSeconds)
	}
	else {
		$stdioExit = $stdioProcess.ExitCode
		Check ($stdioExit -eq 0) ("A: HARD: the child exited with code 0 after engine.shutdown (got {0})" -f $stdioExit)
	}

	# Any line still buffered on stdout after the last answer would be noise: there must be none.
	$trailingRead = Read-ChannelLine -Channel $stdoutChannel -TimeoutMs 5000
	if ($trailingRead.Ok -and $null -ne $trailingRead.Line) {
		$script:StdioNoise.Add($trailingRead.Line)
		Fail ("A: HARD: stdout carried a line after the final answer: {0}" -f $trailingRead.Line)
	}
	else {
		Check $true ("A: HARD: stdout reached EOF with no trailing noise") -Quiet
	}

	$null = Drain-Channel -Channel $stderrChannel
	$stderrText = Get-ChannelText -Channel $stderrChannel
	Check ($script:StdioNoise.Count -eq 0) `
		("A: HARD: stdout carried ZERO non-JSON-RPC lines ({0} lines, {1} noise)" -f $script:StdioLines, $script:StdioNoise.Count)
	Check ($script:StdioLines -ge 20) `
		("A: the child answered every request on the pipe ({0} protocol lines)" -f $script:StdioLines)

	$summaryA = $null
	if (-not [string]::IsNullOrWhiteSpace($stderrText)) {
		$summaryA = ($stderrText -split "`r?`n" | Where-Object { $_ -match "\] level=\S+ mode=\S+ frames=" } | Select-Object -Last 1)
	}
	Check (-not [string]::IsNullOrWhiteSpace($summaryA)) ("A: the host's diagnostic summary was written to STDERR")
	if (-not [string]::IsNullOrWhiteSpace($summaryA)) {
		$failures = 0
		if ($summaryA -match "failures=(\d+)") { $failures = [int]$Matches[1] }
		$valE = -1
		if ($summaryA -match "validationErrors=(\d+)") { $valE = [int]$Matches[1] }
		$valW = -1
		if ($summaryA -match "validationWarnings=(\d+)") { $valW = [int]$Matches[1] }
		$renderedFrames = -1
		if ($summaryA -match "captureFrames=(\d+)") { $renderedFrames = [int]$Matches[1] }
		Check ($failures -eq 0) ("A: the host reported 0 internal check failures") -Quiet
		Check ($valE -eq 0) ("A: the host reported 0 Vulkan validation errors") -Quiet
		Check ($valW -eq 0) ("A: the host reported 0 Vulkan validation warnings") -Quiet
		Check (($failures -eq 0) -and ($valE -eq 0) -and ($valW -eq 0)) `
			("A: HARD: the host's own run was clean (failures={0} validation={1}/{2})" -f $failures, $valE, $valW)
		Check ($renderedFrames -ge 2) `
			("A: HARD: the host rendered {0} extra frame(s) on demand (one per viewpoint)" -f $renderedFrames)
		Write-Host ("       {0}" -f $summaryA.Trim())
	}

	if (Test-Path -LiteralPath $WorkRoot) {
		Set-Content -LiteralPath (Join-Path $WorkRoot "modeA_stderr.log") -Value $stderrText -Encoding UTF8
	}
}
catch {
	Fail ("A: the stdio scenario threw: {0}" -f $_.Exception.Message)
}
finally {
	if ($null -ne $stdioProcess) {
		$null = Stop-AgentHost -Process $stdioProcess -WaitMs 8000
		try { $stdioProcess.Dispose() } catch { }
	}
}

# ════════════════════════════════════════════════════════════════════════════════════════════════
# 实战 2 — `--mcp-port=0 --empty-scene`: a REAL Win32 preview window + a REAL loopback socket.
# ════════════════════════════════════════════════════════════════════════════════════════════════
Write-Host ""
Write-Host "==================== Mode B: --mcp-port=0 (real window + TCP) ===================="

$tcpProcess = $null
$tcpClient = $null
try {
	$tcpProcess = Start-AgentHost -Arguments @("--mcp-port=0", "--empty-scene", "--feature-level=desktop") -Tag "B"

	# `stdout` is drained continuously (it carries the engine log in this mode); the PORT arrives on stderr.
	$stdoutTaskB = $tcpProcess.StandardOutput.ReadToEndAsync()
	$stderrChannelB = New-LineChannel -Reader $tcpProcess.StandardError

	$boundPort = 0
	$portLine = $null
	$deadline = [DateTime]::UtcNow.AddSeconds($HandshakeTimeoutSeconds)
	while ([DateTime]::UtcNow -lt $deadline) {
		$read = Read-ChannelLine -Channel $stderrChannelB -TimeoutMs 1000
		if (-not $read.Ok) {
			if ($tcpProcess.HasExited) { break }
			continue
		}
		if ($null -eq $read.Line) { break }
		if ($read.Line -match "MCP_TCP_READY port=(\d+)") {
			$portLine = $read.Line
			$boundPort = [int]$Matches[1]
			break
		}
		if ($read.Line -match "\[FAIL\]") { Write-Host ("       {0}" -f $read.Line) -ForegroundColor Yellow }
	}

	Check ($null -ne $portLine) ("B: the host announced MCP_TCP_READY on stderr")
	Check ($boundPort -gt 0) ("B: the announced port is a real, non-zero TCP port ({0})" -f $boundPort)

	if ($boundPort -le 0) { throw "no MCP_TCP_READY port was announced" }

	$tcpClient = New-Object System.Net.Sockets.TcpClient
	$tcpClient.Connect("127.0.0.1", $boundPort)
	Check ($tcpClient.Connected) ("B: a REAL TCP socket connected to 127.0.0.1:{0}" -f $boundPort)
	$tcpClient.ReceiveTimeout = $RequestTimeoutSeconds * 1000
	$stream = $tcpClient.GetStream()
	$writer = New-Object System.IO.StreamWriter($stream, (New-Object System.Text.UTF8Encoding($false)))
	$writer.NewLine = "`n"
	$writer.AutoFlush = $true
	$reader = New-Object System.IO.StreamReader($stream, (New-Object System.Text.UTF8Encoding($false)))
	$tcpChannel = New-LineChannel -Reader $reader
	$requestTimeoutMs = $RequestTimeoutSeconds * 1000

	$script:TcpId = 0
	$tcpRpc = {
		param([string]$Method, $Params)
		$script:TcpId++
		$id = $script:TcpId
		$requestLine = New-RpcRequest -Id $id -Method $Method -Params $Params
		try { $writer.WriteLine($requestLine) }
		catch { Fail ("B: send() failed for '{0}': {1}" -f $Method, $_.Exception.Message); return $null }
		$read = Read-ChannelLine -Channel $tcpChannel -TimeoutMs $requestTimeoutMs
		if (-not $read.Ok -or $null -eq $read.Line) {
			Fail ("B: no answer to '{0}' within {1}s" -f $Method, $RequestTimeoutSeconds)
			return $null
		}
		try { $parsed = $read.Line | ConvertFrom-Json }
		catch { Fail ("B: the socket carried a non-JSON line: {0}" -f $read.Line); return $null }
		$null = Drain-Channel -Channel $stderrChannelB
		if ($null -eq $parsed -or $parsed.jsonrpc -ne "2.0") {
			Fail ("B: the socket carried a document that is not JSON-RPC 2.0")
			return $null
		}
		return $parsed
	}
	$tcpNotify = {
		param([string]$Method, $Params)
		try { $writer.WriteLine((New-RpcNotification -Method $Method -Params $Params)) }
		catch { Fail ("B: the notification '{0}' could not be sent" -f $Method) }
	}

	$resultB = Invoke-AgentScenario -Rpc $tcpRpc -Notify $tcpNotify -Tag "B" -WorkDir $WorkRoot -IncludeProfiler

	Write-Host ""
	Write-Host "--- [B] engine.shutdown over TCP: a graceful exit 0 ---"
	$shutdownB = Invoke-McpTool $tcpRpc "engine.shutdown" @{}
	Check ($null -ne $shutdownB -and [bool]$shutdownB.shuttingDown) `
		("B: engine.shutdown answered { shuttingDown: true } over the socket")

	$tcpClient.Close()
	$tcpClient = $null

	# Wait in one-second slices: a wedged host is killed at the deadline, and the run says how long the
	# graceful exit actually took (the swapchain present loop is the slowest part of a windowed teardown).
	$exitWatch = [System.Diagnostics.Stopwatch]::StartNew()
	$exited = $false
	while ($exitWatch.Elapsed.TotalSeconds -lt $ExitTimeoutSeconds) {
		if ($tcpProcess.HasExited) { $exited = $true; break }
		Start-Sleep -Milliseconds 250
		if (($exitWatch.Elapsed.TotalSeconds -as [int]) % 10 -eq 0) {
			$null = Drain-Channel -Channel $stderrChannelB
		}
	}
	if (-not $exited) {
		Fail ("B: HARD: the windowed host did not exit within {0}s after engine.shutdown" -f $ExitTimeoutSeconds)
		$null = Stop-AgentHost -Process $tcpProcess -WaitMs 5000
	}
	else {
		Check ($tcpProcess.ExitCode -eq 0) `
			("B: HARD: the windowed host exited with code 0 after engine.shutdown in {0:N2}s (got {1})" -f $exitWatch.Elapsed.TotalSeconds, $tcpProcess.ExitCode)
	}

	$stdoutB = ""
	if ($null -ne $stdoutTaskB -and $stdoutTaskB.Wait(10000)) { $stdoutB = $stdoutTaskB.Result }
	if (-not [string]::IsNullOrWhiteSpace($stdoutB)) {
		Set-Content -LiteralPath (Join-Path $WorkRoot "modeB_stdout.log") -Value $stdoutB -Encoding UTF8
		$summaryB = ($stdoutB -split "`r?`n" | Where-Object { $_ -match "\] level=\S+ mode=\S+ frames=" } | Select-Object -Last 1)
		Check (-not [string]::IsNullOrWhiteSpace($summaryB)) ("B: the host printed its diagnostic summary")
		if (-not [string]::IsNullOrWhiteSpace($summaryB)) {
			$failuresB = 0
			if ($summaryB -match "failures=(\d+)") { $failuresB = [int]$Matches[1] }
			$valEB = -1
			if ($summaryB -match "validationErrors=(\d+)") { $valEB = [int]$Matches[1] }
			$valWB = -1
			if ($summaryB -match "validationWarnings=(\d+)") { $valWB = [int]$Matches[1] }
			$renderedFramesB = -1
			if ($summaryB -match "captureFrames=(\d+)") { $renderedFramesB = [int]$Matches[1] }
			Check (($failuresB -eq 0) -and ($valEB -eq 0) -and ($valWB -eq 0)) `
				("B: HARD: the host's own run was clean (failures={0} validation={1}/{2})" -f $failuresB, $valEB, $valWB)
			Check ($renderedFramesB -ge 2) `
				("B: HARD: the host rendered {0} extra frame(s) on demand (one per viewpoint)" -f $renderedFramesB)
			Write-Host ("       {0}" -f $summaryB.Trim())
		}
	}
}
catch {
	Fail ("B: the TCP scenario threw: {0}" -f $_.Exception.Message)
}
finally {
	if ($null -ne $tcpClient) { try { $tcpClient.Close() } catch { } ; try { $tcpClient.Dispose() } catch { } }
	if ($null -ne $tcpProcess) {
		$null = Stop-AgentHost -Process $tcpProcess -WaitMs 8000
		try { $tcpProcess.Dispose() } catch { }
	}
}

# ── Verdict + cleanup ───────────────────────────────────────────────────────────────────────────
Write-Host ""
Write-Host "==================== external MCP client smoke test ===================="
Write-Host ("checks   : {0}" -f $script:Checks)
Write-Host ("failures : {0}" -f $script:Failures)

$leftovers = @()
if (Test-Path -LiteralPath $WorkRoot) {
	$leftovers = @(Get-ChildItem -LiteralPath $WorkRoot -File | ForEach-Object { $_.Name })
}

if ($script:Failures -ne 0) {
	Write-Host ("artifacts: {0}" -f ($(if ($leftovers.Count -eq 0) { "<none>" } else { $leftovers -join ", " })))
	Write-Host "RESULT   : FAIL" -ForegroundColor Red
	Write-Host ("           the artifacts were kept in {0}" -f $WorkRoot)
	exit 1
}

if (-not $KeepArtifacts) {
	Remove-Item -LiteralPath $WorkRoot -Recurse -Force -ErrorAction SilentlyContinue
	Write-Host ("artifacts: removed ({0} file(s) in {1})" -f $leftovers.Count, $WorkRoot)
	Write-Host "RESULT   : PASS"
}
else {
	Write-Host ("artifacts: {0}" -f ($(if ($leftovers.Count -eq 0) { "<none>" } else { $leftovers -join ", " })))
	Write-Host ("RESULT   : PASS (artifacts kept in {0})" -f $WorkRoot)
}
exit 0