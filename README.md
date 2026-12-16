# Maho Engine

> **Gameplay research is paused.** The [archive guide](docs/GAMEPLAY_ARCHIVE.md) lists what reached the main branch, what remains in this branch and which results come from standalone experiments.

Maho is a modular C++20 Vulkan runtime engine built on a strict five-layer unidirectional architecture:

1. `Engine/Core` (`MahoCore.dll`) — type-agnostic memory, task graph, module loader, and anonymous service registry.
2. `Engine/Runtime` (`MahoRuntime.dll`) — thin host lifecycle and command-line runtime.
3. `Plugins/` — pure runtime mechanism plugins (zero cross-plugin `.lib` static imports, zero runtime shader compiler).
4. `Projects/DefaultGame/` — native scene importer (`ProjectImporter`) and standalone game/presentation player (`MahoGamePlayer.exe`).
5. `Tests/` — independent CTest contract and acceptance suite (`MahoEngineContractTests`, excluded from `Shipping`).

## Architecture & Two Minimal Distribution Profiles

`MahoGamePlayer.exe` runs over one world and rendering implementation in two standalone profiles:

- **Presentation Profile** (27 files: `MahoGamePlayer.exe`, `MahoCore.dll`, `MahoRuntime.dll`, `ShaderLibrary.bin`, and 23 core runtime plugin DLLs; **zero script DLLs**). Loads native `MahoStudio` scene packages or `--demo` (48-cube benchmark), renders HDR/LDR frames, and verifies capture integrity.
- **Scripted Game Profile** (30 files: Presentation + `Script.dll`, `LuaScript.dll`, `ScriptBindings.dll`). Adds Lua 5.4 runtime execution, minimal runtime bindings (`World.*`, `Input.*`, `Time.*`, `Log.*`), deterministic fixed-timestep simulation, input schedules, and isolated game-state save/load round-trips.

All built-in runtime shaders are precompiled offline into `ShaderLibrary.bin` (`MHSL` v1, stamped with deterministic `KShaderRevision`) via `cmake/MahoOfflineShaderPack.py` using `glslangValidator`. Neither runtime shader compilers nor editor/agent protocols ship in the engine tree.

## Build & Verify

The engine builds a single Runtime target. MahoStudio handles authoring in a separate repository. Use Debug for debugging, Release for profiling and test runs, and Shipping for distribution. The [simulation guide](docs/ME02_RUNTIME_GUIDE.md) gives the CPU-only test filter.

When upgrading, reconfigure with `cmake --preset runtime`. Drop the old target selector from local scripts and use the Runtime build directory. Historical benchmark reports describe the configurations available at the recorded revision.

Requirements: Windows x64, Visual Studio 2022 (MSVC 14.40+), CMake 3.25+, Python 3, Vulkan SDK (with `glslangValidator`).

The first build of `PhysicsPhysX` downloads the pinned NVIDIA PhysX 5.9.1 source archive from GitHub and builds static CPU libraries. An offline build can use `cmake --preset runtime -DMAHO_PHYSX_ARCHIVE=<archive.tar.gz>` with the [original archive](https://codeload.github.com/NVIDIA-Omniverse/PhysX/tar.gz/refs/tags/110.3-omni-and-physx-5.9.1). See [SDK build settings](docs/PHYSICS_SDK_BUILD.md) for cache and toolchain details. Projects using [rigid body simulation](docs/PHYSICS_ARCHITECTURE.md) load `PhysicsPhysX.dll` explicitly and distribute `PhysX-LICENSE.md` alongside it. The two minimal player profiles above remain unchanged.

```powershell
# Configure the runtime
cmake --preset runtime

# Build all three configurations (MSVC /W4 0 errors / 0 warnings)
cmake --build --preset runtime-debug
cmake --build --preset runtime-release
cmake --build --preset runtime-shipping

# Run full CTest contract & acceptance suite (0 failures, 0 skipped)
ctest --preset runtime-release --output-on-failure --no-tests=error
```

## Minimal Player Commands

```powershell
# Print build & shader revision identity (no GPU required)
.\build\runtime\bin\Shipping\MahoGamePlayer.exe --version

# Default 48-cube benchmark scene (640x360, 30 frames, headless)
.\build\runtime\bin\Shipping\MahoGamePlayer.exe --headless --demo --width=640 --height=360 --frames=30 --capture=demo48.png --runtime-report=demo48.json

# Native MahoStudio scene package (Presentation mode)
.\build\runtime\bin\Shipping\MahoGamePlayer.exe --headless --content-dir=<package_dir> --width=640 --height=360 --frames=12 --capture=frame.png --runtime-report=report.json

# Scripted Game mode (with Lua entry script, fixed timestep, deterministic input, isolated save file)
.\build\runtime\bin\Shipping\MahoGamePlayer.exe --headless --content-dir=<package_dir> --require-script --fixed-dt=0.0166667 --input-events=2:Space:press --save-file=save.mscene --width=640 --height=360 --frames=12 --capture=frame.png --runtime-report=report.json
```

## CPU simulation and performance

The [six simulation chapters](docs/SIMULATION_DESIGN_REVIEW.md) examine gameplay, physics, animation, AI, pathfinding and replication. Each chapter defines the problem, compares established approaches against a counterexample and identifies what still needs measurement. The [moving platform experiment](docs/PLATFORM_REPLAY_EXPERIMENT.md) tests how delayed observations, competing requests and corrected motion affect predicted footsteps in a finite Python model.

The [fixed-step character walkthrough](docs/NAVIGATION_WORLD.md) follows an AI move request through weighted pathfinding, gameplay authorization, capsule collision, distance-driven animation and remote pose sampling. It includes a blocked route, a clear route and an independent trace for comparison.

See the [simulation and measurement guide](docs/ME02_RUNTIME_GUIDE.md) for a minimal CPU-only package, fixed-step execution, profiling and the interpretation of capture windows.

```powershell
.\build\runtime\bin\Release\MahoGamePlayer.exe --simulate --demo --frames=300 --runtime-report=cpu.json
```

## Engineering Contracts

[ME-03 data-oriented design](docs/ME03_DATA_ORIENTED_DESIGN.md) sets the review criteria for layout, lifetime, change tracking, spatial queries and CPU-only validation.

[ME-02 world simulation and 3C contract](docs/ME02_WORLD_SIMULATION.md) defines the boundary. Run gameplay with `--simulate` and no graphics modules. The separate `--headless` mode renders off-screen.

See [`AGENTS.md`](AGENTS.md), [`docs/MAHO_ENGINEERING_RED_LINES.md`](docs/MAHO_ENGINEERING_RED_LINES.md), and [`docs/ME01_MIGRATION_AND_ACCEPTANCE_LEDGER.md`](docs/ME01_MIGRATION_AND_ACCEPTANCE_LEDGER.md).
