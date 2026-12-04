/// @file
/// @brief `FantasyWorld.exe` — 《FantasyWorld》 (Dawn Sanctuary Valley) PC shipping host.
///
/// This host is deliberately thin. It owns the process, the OS window, the Vulkan device and the frame
/// loop; it contains NO terrain, NO PCG asset, NO material and NO render pass. All of that is
/// `FantasyScene.dll`, which this file reaches through ONE anonymous service (`IFantasySceneService`)
/// plus the engine's own plugin services. There is therefore no Editor, no Asset importer and no MCP
/// server anywhere in the process (audited at run time AND with `dumpbin /DEPENDENTS`).
///
/// Modes:
///   * **double-click / `FantasyWorld.exe`** — a 1280x720 resizable window. `WASD` + `Q`/`E` flies at any
///     time (no cursor lock needed), `Shift` sprints (3x), holding the right mouse button or `Tab` locks
///     the cursor for LOOKING, `1`-`4` jump to the four composed key frames, `T` cycles
///     golden -> noon -> twilight, `F12` saves a PPM next to the executable, and `ESC` quits after
///     releasing the cursor. The opening mood is `noon` (a clean white daylight), not a dusk.
///   * **`--headless --frames=N --capture=path.ppm`** — the deterministic automated verification: the
///     host advances fixed 1/60 s steps, the world renders the whole stack, and the finished LDR frame is
///     read back as a real PPM so the frame can be asserted (not black, not a flat colour) and inspected.
///
/// Command line: `--headless`, `--frames=N`, `--width=W`, `--height=H`,
/// `--camera=vista|lake|arch|sky`, `--time=golden|noon|twilight`,
/// `--feature-level=highend|desktop|mobile`, `--capture=<path.ppm>`, `--tour`.
///
/// Link contract: `MahoRuntime` + `MahoCore` + header-only `*.Interfaces`. No plugin import library.
#include <Config/IConfig.h>
#include <Core/MahoCore.h>
#include <FantasyScene/IFantasyScene.h>
#include <Log/ILog.h>
#include <Math/IMath.h>
#include <Paths/IPaths.h>
#include <Platform/IPlatform.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Small helpers
// ══════════════════════════════════════════════════════════════════════════════════════════════════

struct FCheckTracker
{
	int Checks   = 0;
	int Failures = 0;

	void Expect(bool bCondition, const char* Label)
	{
		++Checks;
		if (!bCondition)
		{
			++Failures;
			std::fprintf(stderr, "[FAIL] %s\n", Label);
		}
	}
};

[[nodiscard]] bool EqualsIgnoreCase(std::string_view Lhs, std::string_view Rhs) noexcept
{
	if (Lhs.size() != Rhs.size())
	{
		return false;
	}
	for (std::size_t Index = 0; Index < Lhs.size(); ++Index)
	{
		const unsigned char Left  = static_cast<unsigned char>(Lhs[Index]);
		const unsigned char Right = static_cast<unsigned char>(Rhs[Index]);
		const unsigned char LowerLeft =
			(Left >= 'A' && Left <= 'Z') ? static_cast<unsigned char>(Left + 32) : Left;
		const unsigned char LowerRight =
			(Right >= 'A' && Right <= 'Z') ? static_cast<unsigned char>(Right + 32) : Right;
		if (LowerLeft != LowerRight)
		{
			return false;
		}
	}
	return true;
}

[[nodiscard]] Maho::ERHIFeatureLevel ParseFeatureLevel(std::string_view Text) noexcept
{
	if (EqualsIgnoreCase(Text, "mobile"))
	{
		return Maho::ERHIFeatureLevel::Mobile;
	}
	if (EqualsIgnoreCase(Text, "desktop"))
	{
		return Maho::ERHIFeatureLevel::Desktop;
	}
	return Maho::ERHIFeatureLevel::HighEnd;
}

/// @brief Resolves `K` from the `Config` plugin's read-only `r.FramesInFlight` CVar.
[[nodiscard]] std::size_t ResolveFramesInFlightFromCVars()
{
	constexpr std::size_t KFallback = 2;
	Maho::ICVarRegistry*  CVars = Maho::GetCVarRegistry();
	if (CVars == nullptr)
	{
		return KFallback;
	}
	Maho::IConsoleVariable* Var = CVars->Find("r.FramesInFlight");
	if (Var == nullptr)
	{
		Var = CVars->RegisterInt("r.FramesInFlight", static_cast<int>(KFallback),
			"Maximum number of frames allowed in flight simultaneously.",
			Maho::ECVarFlags::ReadOnly | Maho::ECVarFlags::Shipping);
	}
	if (Var != nullptr)
	{
		const int Value = Var->GetInt();
		if (Value > 0)
		{
			return static_cast<std::size_t>(Value);
		}
	}
	return KFallback;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Frame image analysis / export
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The five numbers the acceptance report prints (and the checks grade).
struct FImageStats
{
	std::uint32_t UniqueBuckets = 0; ///< distinct 5-bit RGB buckets (> 80 is a colour-rich world)
	double        LitPct        = 0.0; ///< fraction of pixels with luma > 0.06 (> 80 % is a lit frame)
	double        SkyMean[3]{ 0.0, 0.0, 0.0 };
	double        GroundMean[3]{ 0.0, 0.0, 0.0 };
	bool          bWarmHighlights = false; ///< a real warm sun / petal HDR highlight survived the grade
	double        MeanLuma        = 0.0;
	std::uint32_t DarkPixels      = 0;
	double        MinLuma         = 1.0;
	double        MaxLuma         = 0.0;
};

[[nodiscard]] FImageStats AnalyzeImage(const std::vector<std::byte>& Rgba, std::uint32_t Width,
	std::uint32_t Height)
{
	FImageStats Stats{};
	const std::size_t Pixels = static_cast<std::size_t>(Width) * Height;
	if (Pixels == 0u || Rgba.size() < Pixels * 4u)
	{
		return Stats;
	}

	std::array<bool, 32768> Buckets{};
	std::uint64_t           LitPixels = 0;
	std::uint64_t           WarmPixels = 0;
	std::uint32_t           SkyRows    = Height / 8u;
	const std::uint32_t     GroundStart = (Height * 7u) / 8u;
	std::uint64_t           SkyCount    = 0;
	std::uint64_t           GroundCount = 0;
	double                  SkySum[3]{ 0.0, 0.0, 0.0 };
	double                  GroundSum[3]{ 0.0, 0.0, 0.0 };

	for (std::uint32_t Y = 0; Y < Height; ++Y)
	{
		for (std::uint32_t X = 0; X < Width; ++X)
		{
			const std::size_t Offset = (static_cast<std::size_t>(Y) * Width + X) * 4u;
			const std::uint32_t R = std::to_integer<std::uint32_t>(Rgba[Offset + 0u]);
			const std::uint32_t G = std::to_integer<std::uint32_t>(Rgba[Offset + 1u]);
			const std::uint32_t B = std::to_integer<std::uint32_t>(Rgba[Offset + 2u]);

			Stats.UniqueBuckets = 0u; // counted from the bucket table below
			const std::uint32_t Bucket = ((R >> 3u) << 10u) | ((G >> 3u) << 5u) | (B >> 3u);
			Buckets[Bucket] = true;

			const double Rf = static_cast<double>(R) / 255.0;
			const double Gf = static_cast<double>(G) / 255.0;
			const double Bf = static_cast<double>(B) / 255.0;
			const double Luma = 0.2126 * Rf + 0.7152 * Gf + 0.0722 * Bf;
			Stats.MeanLuma += Luma;
			Stats.MinLuma = (std::min)(Stats.MinLuma, Luma);
			Stats.MaxLuma = (std::max)(Stats.MaxLuma, Luma);
			if (Luma < 0.10)
			{
				++Stats.DarkPixels;
			}
			if (Luma > 0.06)
			{
				++LitPixels;
			}
			if (Rf > 0.62 && Rf > (Bf + 0.10) && Gf > Bf)
			{
				++WarmPixels;
			}

			if (Y < SkyRows)
			{
				++SkyCount;
				SkySum[0] += Rf;
				SkySum[1] += Gf;
				SkySum[2] += Bf;
			}
			else if (Y >= GroundStart)
			{
				++GroundCount;
				GroundSum[0] += Rf;
				GroundSum[1] += Gf;
				GroundSum[2] += Bf;
			}
		}
	}

	std::uint32_t Unique = 0;
	for (const bool bUsed : Buckets)
	{
		Unique += bUsed ? 1u : 0u;
	}
	Stats.UniqueBuckets = Unique;
	Stats.MeanLuma /= static_cast<double>(Pixels);
	Stats.LitPct = static_cast<double>(LitPixels) / static_cast<double>(Pixels);

	const double SkyDen    = (SkyCount > 0u) ? static_cast<double>(SkyCount) : 1.0;
	const double GroundDen = (GroundCount > 0u) ? static_cast<double>(GroundCount) : 1.0;
	for (int Channel = 0; Channel < 3; ++Channel)
	{
		Stats.SkyMean[Channel]    = SkySum[Channel] / SkyDen;
		Stats.GroundMean[Channel] = GroundSum[Channel] / GroundDen;
	}
	Stats.bWarmHighlights = WarmPixels > (Pixels / 200u);
	return Stats;
}

/// @brief Writes a binary PPM (P6): the zero-dependency frame export the verification asks for.
[[nodiscard]] bool WritePpm(const std::filesystem::path& Path, std::uint32_t Width,
	std::uint32_t Height, const std::vector<std::byte>& Rgba)
{
	std::error_code ErrorCode;
	if (Path.has_parent_path())
	{
		std::filesystem::create_directories(Path.parent_path(), ErrorCode);
	}
	std::ofstream File(Path, std::ios::binary);
	if (!File.is_open())
	{
		return false;
	}
	File << "P6\n" << Width << " " << Height << "\n255\n";
	for (std::size_t Index = 0; Index + 3u < Rgba.size(); Index += 4u)
	{
		const char Pixel[3] = { static_cast<char>(std::to_integer<unsigned int>(Rgba[Index + 0u])),
			static_cast<char>(std::to_integer<unsigned int>(Rgba[Index + 1u])),
			static_cast<char>(std::to_integer<unsigned int>(Rgba[Index + 2u])) };
		File.write(Pixel, 3);
	}
	return File.good();
}

[[nodiscard]] std::string ToUtf8(const std::filesystem::path& Path)
{
	const std::u8string Utf8 = Path.u8string();
	return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
}

} // namespace

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// main
// ══════════════════════════════════════════════════════════════════════════════════════════════════

int main(int Argc, char** Argv)
{
	FCheckTracker Checks;

	Maho::FCommandLine Cli;
	Cli.Parse(Argc, Argv);

	const bool        bHeadless = Cli.GetBool("headless", false);
	const bool        bTour     = Cli.GetBool("tour", false);
	// `--test-resize` drives the WindowResize contract deterministically: the world re-creates its six
	// targets at 1.5x the extent and back again, which is exactly what a border drag does.
	const bool        bTestResize = Cli.GetBool("test-resize", false);
	const std::string FeatureText = Cli.Get("feature-level", "highend");
	const std::string CaptureArg  = Cli.Get("capture", "");
	const int         RequestedFrames = Cli.GetInt("frames", bHeadless ? 12 : 0);
	const int         RequestedWidth  = Cli.GetInt("width", 1280);
	const int         RequestedHeight = Cli.GetInt("height", 720);
	const Maho::ERHIFeatureLevel RequestedLevel = ParseFeatureLevel(FeatureText);

	Maho::EFantasyCameraPreset CameraPreset = Maho::EFantasyCameraPreset::Vista;
	if (!Cli.Get("camera", "").empty())
	{
		const std::string CameraText = Cli.Get("camera", "vista");
		if (!Maho::ParseFantasyCameraPreset(CameraText, CameraPreset))
		{
			std::fprintf(stderr, "[FantasyWorld] unknown --camera='%s' (defaulting to vista)\n",
				CameraText.c_str());
			CameraPreset = Maho::EFantasyCameraPreset::Vista;
		}
	}
	// The shipped default is `noon`: a clean white 52-degree sun, a 6500 K neutral grade and a light blue
	// aerial perspective. `--time=golden|twilight` (and the `T` key) still switch the other two moods.
	Maho::EFantasyTimePreset TimePreset = Maho::EFantasyTimePreset::Noon;
	if (!Cli.Get("time", "").empty())
	{
		const std::string TimeText = Cli.Get("time", "noon");
		if (!Maho::ParseFantasyTimePreset(TimeText, TimePreset))
		{
			std::fprintf(stderr, "[FantasyWorld] unknown --time='%s' (defaulting to noon)\n",
				TimeText.c_str());
			TimePreset = Maho::EFantasyTimePreset::Noon;
		}
	}

	// ── the minimal shipping module set: no Editor, no Asset/Assimp, no MCP, no DefaultGame plugin ──
	Maho::FEngineConfig Config;
	Config.StartupModules = { "FantasyScene", "PostProcess", "GPUParticles", "VolumetricCloud",
		"Foliage", "Water", "Terrain", "Atmosphere", "SurfaceCache", "VoxelSDF", "SpatialAccel",
		"VirtualTexture", "GPUDriven", "NanoMesh", "PCGScatter", "PCGMaterial", "PCGGeom", "Render",
		"RHI", "Platform", "VFS", "Config", "Name", "Paths", "Log" };
	Config.ResolveFramesInFlight = [](Maho::FEngineRuntime&) { return ResolveFramesInFlightFromCVars(); };
	Config.MaxFrames         = 0; // the host drives its own loop (`--frames=N` is parsed here)
	Config.bEnableShadowCopy = false;

	Maho::FEngineRuntime Runtime;
	if (!Runtime.Initialize(Argc, Argv, Config))
	{
		std::fprintf(stderr, "[FAIL] FEngineRuntime initialization failed\n");
		return 1;
	}

	Maho::IPlatform*           Platform = Maho::GetPlatform();
	Maho::IConfig*             ConfigReader = Maho::GetConfig();
	Maho::ICVarRegistry*       CVars    = Maho::GetCVarRegistry();
	Maho::IRHI*                RHI      = Maho::GetRHI();
	Maho::IRenderService*      Render   = Maho::GetRenderService();
	Maho::IFantasySceneService* Scene   = Maho::GetFantasyScene();
	Maho::FTaskSystem*         Tasks    = Runtime.GetTaskSystem();
	Maho::FWorkerPool*         Pool     = Runtime.GetWorkerPool();
	Maho::FFrameClock*         Clock    = &Runtime.GetClock();

	Checks.Expect(Platform != nullptr, "IPlatform resolved anonymously");
	Checks.Expect(ConfigReader != nullptr, "IConfig resolved anonymously");
	Checks.Expect(CVars != nullptr, "ICVarRegistry resolved anonymously");
	Checks.Expect(RHI != nullptr, "IRHI resolved anonymously");
	Checks.Expect(Render != nullptr, "IRenderService resolved anonymously");
	Checks.Expect(Scene != nullptr, "IFantasySceneService resolved anonymously (FantasyScene.dll)");
	Checks.Expect(Tasks != nullptr && Pool != nullptr, "host task system / worker pool present");
	if (Platform == nullptr || RHI == nullptr || Render == nullptr || Scene == nullptr || Tasks == nullptr
		|| Pool == nullptr || ConfigReader == nullptr || CVars == nullptr)
	{
		std::printf("[FantasyWorld] bootstrap failure; aborting\n");
		Runtime.Shutdown();
		return 1;
	}

	// ── the shipping module audit: only the engine mechanisms + this project's one plugin ─────────
	Checks.Expect(Runtime.GetModules().IsInstalled("FantasyScene"),
		"FantasyScene.dll installed by the batch");
	Checks.Expect(!Runtime.GetModules().IsInstalled("RenderKit")
			&& !Runtime.GetModules().IsInstalled("MeshFeature")
			&& !Runtime.GetModules().IsInstalled("GameWorld")
			&& !Runtime.GetModules().IsInstalled("JimaoRender")
			&& !Runtime.GetModules().IsInstalled("JimaoWorld"),
		"NO DefaultGame / JimaoGame / editor plugin is loaded");

	// ── window ────────────────────────────────────────────────────────────────────────────────
	Maho::FWindowDesc WindowDesc{};
	// The title carries a BUILD STAMP (`__DATE__ __TIME__`): there are several engine trees on this
	// machine with identically named executables, and a stale one silently renders an older look.
	WindowDesc.Title = std::string("FANTASY WORLD // DAWN SANCTUARY VALLEY  [") + __DATE__ + " " __TIME__
		+ "]";
	WindowDesc.Width  = (std::max)(320, RequestedWidth);
	WindowDesc.Height = (std::max)(240, RequestedHeight);
	if (Maho::IPaths* Paths = Maho::GetPaths())
	{
		const std::filesystem::path Ini = Paths->GetExecutableDir() / "Config" / "FantasyWorld.ini";
		std::error_code             ErrorCode;
		if (std::filesystem::exists(Ini, ErrorCode) && !ErrorCode)
		{
			Checks.Expect(ConfigReader->LoadFile(Ini), "Config/FantasyWorld.ini loaded from the exe dir");
		}
	}
	const std::string IniTitle = ConfigReader->GetString("Window", "Title", WindowDesc.Title);
	if (!IniTitle.empty())
	{
		WindowDesc.Title = IniTitle + "  [" + __DATE__ + " " __TIME__ + "]";
	}
	if (Cli.Get("width", "").empty())
	{
		WindowDesc.Width = static_cast<std::uint32_t>((std::max)(320,
			ConfigReader->GetInt("Window", "Width", static_cast<int>(WindowDesc.Width))));
	}
	if (Cli.Get("height", "").empty())
	{
		WindowDesc.Height = static_cast<std::uint32_t>((std::max)(240,
			ConfigReader->GetInt("Window", "Height", static_cast<int>(WindowDesc.Height))));
	}
	WindowDesc.bHeadless  = bHeadless;
	WindowDesc.bResizable = true;
	Checks.Expect(Platform->CreateWindow(WindowDesc), "Platform window created (or a headless surface)");
	Checks.Expect(Platform->IsHeadless() == bHeadless, "the platform headless flag matches the CLI");

	// The feature-level ceiling must be set BEFORE the device is created (the RHI reads it once).
	if (Maho::IConsoleVariable* LevelVariable = CVars->Find("r.RHI.MaxFeatureLevel"))
	{
		Checks.Expect(LevelVariable->SetString(FeatureText),
			"r.RHI.MaxFeatureLevel accepted the CLI value before device creation");
	}
	else
	{
		Checks.Expect(false, "r.RHI.MaxFeatureLevel CVar registered by the RHI plugin");
	}

	// ── device / renderer / the fantasy world ─────────────────────────────────────────────────
	const std::size_t FramesInFlight = Tasks->FramesInFlight();
	const std::size_t WorkerSlots    = Pool->GetParallelSlotCount();
	Checks.Expect(RHI->InitializeForPlatform(FramesInFlight, WorkerSlots),
		"IRHI::InitializeForPlatform succeeded");
	if (!RHI->IsInitialized())
	{
		std::printf("[FantasyWorld] device initialization failure; aborting\n");
		Runtime.Shutdown();
		return 1;
	}
	const Maho::ERHIFeatureLevel EffectiveLevel = RHI->GetFeatureLevel();
	Checks.Expect(EffectiveLevel == RequestedLevel,
		"the effective feature level equals the requested ceiling");

	Checks.Expect(Render->Initialize(*Pool, FramesInFlight), "IRenderService::Initialize succeeded");

	Maho::FFantasySceneConfig SceneConfig{};
	SceneConfig.Width          = WindowDesc.Width;
	SceneConfig.Height         = WindowDesc.Height;
	SceneConfig.FeatureLevel   = EffectiveLevel;
	SceneConfig.CameraPreset   = CameraPreset;
	SceneConfig.TimePreset     = TimePreset;
	SceneConfig.bTour          = bTour;
	SceneConfig.bAnimateTime   = !bHeadless;
	SceneConfig.FieldOfViewDegrees = 58.0f;

	Checks.Expect(Scene->Initialize(SceneConfig),
		"IFantasySceneService::Initialize baked the valley and registered the frame graph");
	if (!Scene->IsInitialized())
	{
		std::printf("[FantasyWorld] the fantasy world failed to initialize; aborting\n");
		Tasks->Wait();
		Scene->Shutdown();
		Render->Shutdown();
		RHI->WaitIdle();
		RHI->ShutdownDevice();
		Runtime.Shutdown();
		return 1;
	}

	const Maho::FFantasySceneStats InitialStats = Scene->GetStats();
	Checks.Expect(InitialStats.BakedMeshes >= 6u, "the six hero archetypes were cooked and registered");
	Checks.Expect(InitialStats.MaterialSets == 8u, "the eight natural PBR sets baked on the GPU");
	Checks.Expect(InitialStats.ScatterInstances > 100u, "the ecology scatter produced a real layout");
	Checks.Expect(InitialStats.Clusters > 1000u, "the scatter expanded into a cluster-LOD GPU scene");
	Checks.Expect(InitialStats.SpatialPrims == InitialStats.Clusters,
		"the TLAS addresses every cluster instance");

	// ── the frame loop ───────────────────────────────────────────────────────────────────────
	const std::uint64_t MaxFrames = (RequestedFrames > 0)
		? static_cast<std::uint64_t>(RequestedFrames)
		: 0u;
	const std::uint64_t CaptureFrame = (CaptureArg.empty() || MaxFrames == 0u) ? 0u
		: (std::max)(std::uint64_t{ 1 }, MaxFrames * 3u / 4u);

	std::filesystem::path CapturePath;
	if (!CaptureArg.empty())
	{
		// CWD-relative on purpose: the acceptance command hands a path such as
		// `build\runtime\bin\Release\Saved\FantasyWorld\vista_golden.ppm` and expects the file exactly
		// there. Only the F12 hot key resolves against the executable directory.
		CapturePath = std::filesystem::path(CaptureArg);
	}

	std::unordered_set<std::uint32_t> PressedKeys;
	std::uint64_t                     InputCursor   = 0;
	std::uint64_t                     FrameCount    = 0;
	std::uint64_t                     CapturedFrame = 0;
	std::uint32_t                     CaptureWidth  = 0;
	std::uint32_t                     CaptureHeight = 0;
	std::vector<std::byte>            Capture;
	FImageStats                       CaptureStats{};
	bool                              bCaptured = false;
	bool                              bF12Shot  = false;
	std::uint32_t                     LastWidth  = Platform->GetWidth();
	std::uint32_t                     LastHeight = Platform->GetHeight();
	std::vector<Maho::FInputFrame>    InputFrames;

	const auto DoCapture = [&](const char* Reason) -> bool
	{
		Tasks->Wait();
		CaptureWidth  = 0;
		CaptureHeight = 0;
		Capture.clear();
		if (!Scene->CaptureLdrFrameToRgba8(CaptureWidth, CaptureHeight, Capture))
		{
			std::fprintf(stderr, "[FAIL] CaptureLdrFrameToRgba8 failed (%s)\n", Reason);
			return false;
		}
		CaptureStats = AnalyzeImage(Capture, CaptureWidth, CaptureHeight);
		if (!WritePpm(CapturePath, CaptureWidth, CaptureHeight, Capture))
		{
			std::fprintf(stderr, "[FAIL] could not write '%s'\n", ToUtf8(CapturePath).c_str());
			return false;
		}
		CapturedFrame = FrameCount;
		return true;
	};

	while (!Runtime.IsExitRequested() && (MaxFrames == 0u || FrameCount < MaxFrames))
	{
		Clock->Tick();
		const std::uint64_t    Frame = Clock->GetFrameNumber();
		const Maho::FFrameAdvance Adv = Tasks->Advance(Frame);

		Platform->PollEvents(Frame);
		if (Platform->ShouldClose())
		{
			break;
		}

		// A border drag / maximise rebuilds the swapchain; the world re-creates its five targets from
		// the new extent on the very next frame.
		if (!bHeadless)
		{
			const std::uint32_t Width  = Platform->GetWidth();
			const std::uint32_t Height = Platform->GetHeight();
			if (Width > 0u && Height > 0u && (Width != LastWidth || Height != LastHeight))
			{
				LastWidth  = Width;
				LastHeight = Height;
				(void)RHI->Resize(Width, Height);
				(void)Scene->Resize(Width, Height);
			}
		}

		InputFrames.clear();
		Platform->ReadInputFrames(InputCursor, InputFrames);

		// ── input: camera / presets / time / screenshots / quit ────────────────────────────────
		float YawDelta   = 0.0f;
		float PitchDelta = 0.0f;
		Maho::FVec3 MoveIntent{ 0.0f, 0.0f, 0.0f };
		bool        bSprint = false;
		for (const Maho::FInputFrame& InputFrame : InputFrames)
		{
			if (InputFrame.bCursorLocked)
			{
				YawDelta += InputFrame.MouseDeltaX * 0.0026f;
				PitchDelta -= InputFrame.MouseDeltaY * 0.0026f;
			}
			for (const Maho::FInputEvent& Event : InputFrame.Events)
			{
				switch (Event.Type)
				{
				case Maho::EInputEventType::KeyDown:
					if (Event.KeyCode == 0x1Bu) // ESC
					{
						Platform->SetCursorLocked(false);
						Platform->RequestClose();
						Runtime.RequestExit();
					}
					else if (Event.KeyCode >= 0x31u && Event.KeyCode <= 0x34u) // '1' .. '4'
					{
						Scene->SetCameraPreset(static_cast<Maho::EFantasyCameraPreset>(Event.KeyCode - 0x31u));
						Scene->SetTourEnabled(false);
					}
					else if (Event.KeyCode == 0x54u) // 'T'
					{
						Scene->CycleTimePreset();
						std::printf("[FantasyWorld] time of day -> %s\n",
							Maho::ToString(Scene->GetTimePreset()).data());
					}
					else if (Event.KeyCode == 0x09u) // TAB toggles the cursor lock
					{
						Platform->SetCursorLocked(!Platform->IsCursorLocked());
					}
					else if (Event.KeyCode == 0x7Bu && !bF12Shot) // F12
					{
						if (Maho::IPaths* Paths = Maho::GetPaths())
						{
							const std::filesystem::path ShotPath = Paths->GetExecutableDir() / "Saved"
								/ "FantasyWorld" / ("screenshot_" + std::to_string(Frame) + ".ppm");
							Tasks->Wait();
							std::uint32_t          ShotW = 0;
							std::uint32_t          ShotH = 0;
							std::vector<std::byte> Shot;
							if (Scene->CaptureLdrFrameToRgba8(ShotW, ShotH, Shot)
								&& WritePpm(ShotPath, ShotW, ShotH, Shot))
							{
								std::printf("[FantasyWorld] F12 screenshot: %s\n",
									ToUtf8(ShotPath).c_str());
							}
							bF12Shot = true;
						}
					}
					PressedKeys.insert(Event.KeyCode);
					break;
				case Maho::EInputEventType::KeyUp:
					PressedKeys.erase(Event.KeyCode);
					break;
				case Maho::EInputEventType::MouseButtonDown:
					if (Event.Button == 1u) // right button: hold to look
					{
						Platform->SetCursorLocked(true);
					}
					break;
				case Maho::EInputEventType::MouseButtonUp:
					if (Event.Button == 1u)
					{
						Platform->SetCursorLocked(false);
					}
					break;
				default:
					break;
				}
			}
		}

		// ── movement: `WASD` + `Q`/`E` fly at ANY time ─────────────────────────────────────────
		// The movement keys are deliberately NOT gated on the cursor lock: flying with the keyboard and
		// looking with the mouse are two independent things, and demanding a right-drag before `W` works is
		// the "the controls feel dead" half of the feedback. The cursor lock (right button held / `Tab`)
		// still gates LOOKING only, which is what keeps the OS pointer usable for the rest of the time.
		{
			const auto Held = [&PressedKeys](std::uint32_t Key) { return PressedKeys.count(Key) != 0u; };
			const float ForwardAxis = (Held(0x57u) ? 1.0f : 0.0f) - (Held(0x53u) ? 1.0f : 0.0f); // W / S
			const float RightAxis   = (Held(0x44u) ? 1.0f : 0.0f) - (Held(0x41u) ? 1.0f : 0.0f); // D / A
			const float UpAxis      = (Held(0x45u) ? 1.0f : 0.0f) - (Held(0x51u) ? 1.0f : 0.0f); // E / Q
			bSprint = Held(0x10u) || Held(0xA0u);                                               // Shift
			const float SprintScale = bSprint ? 3.0f : 1.0f;
			MoveIntent = Maho::FVec3{ RightAxis * SprintScale, UpAxis * SprintScale,
				ForwardAxis * SprintScale };
		}
		if (!bHeadless && (std::fabs(YawDelta) > 0.0f || std::fabs(PitchDelta) > 0.0f
				|| MoveIntent.LengthSq() > 0.0f))
		{
			const float Dt = static_cast<float>((std::min)(0.05, (std::max)(0.0005, Clock->GetDeltaTime())));
			Scene->MoveFreeCamera(Dt, MoveIntent, YawDelta, PitchDelta);
		}
		(void)bSprint;

		// ── one frame of the world ────────────────────────────────────────────────────────────
		if (bTestResize && (FrameCount == 2u || FrameCount == 4u))
		{
			const bool bGrow = (FrameCount == 2u);
			const std::uint32_t NewWidth  = bGrow ? (WindowDesc.Width * 3u) / 2u : WindowDesc.Width;
			const std::uint32_t NewHeight = bGrow ? (WindowDesc.Height * 3u) / 2u : WindowDesc.Height;
			(void)RHI->Resize(NewWidth, NewHeight);
			Checks.Expect(Scene->Resize(NewWidth, NewHeight),
				bGrow ? "the world re-created its targets at 1.5x (resize up)"
					  : "the world re-created its targets at the original extent (resize down)");
		}
		const float Dt = bHeadless
			? (1.0f / 60.0f)
			: static_cast<float>((std::min)(0.05, (std::max)(0.0005, Clock->GetDeltaTime())));
		Scene->Tick(Dt);

		Render->BuildFrame(*Tasks, Adv);
		Tasks->Wait(Render->GetLastSubmitTaskHandle());

		++FrameCount;

		if (CaptureFrame != 0u && !bCaptured && FrameCount >= CaptureFrame && !CapturePath.empty())
		{
			bCaptured = DoCapture("scheduled");
		}
	}

	// The capture must never be lost to a window that closed early or a frame budget of zero.
	if (!bCaptured && !CapturePath.empty())
	{
		bCaptured = DoCapture("final");
	}

	// The four far-terrain probes are more than 250 m from the spawn point: the 512 m world could not
	// answer them, which is exactly the reported "the landscape disappears when I fly away" bug.
	//
	// ── the world's OWN self-check (blocking: one 2048x2048 atlas readback) ──────────────────
	// It runs here, after the last `Tasks->Wait` and before `GetStats()`, so it grades the frames that were
	// really rendered and cannot perturb any of them.
	Scene->RunSelfChecks();
	const Maho::FFantasySceneStats FinalStats = Scene->GetStats();
	Checks.Expect(FrameCount > 0u, "the frame loop presented at least one frame");
	Checks.Expect(FinalStats.SkyPasses >= FinalStats.Frames, "the sky pass recorded in every frame");
	Checks.Expect(FinalStats.TerrainPasses >= FinalStats.Frames, "the terrain pass recorded in every frame");
	Checks.Expect(FinalStats.FogPasses >= FinalStats.Frames,
		"the aerial-perspective bridge recorded in every frame");
	Checks.Expect(FinalStats.WaterPasses >= FinalStats.Frames, "the water pass recorded in every frame");
	Checks.Expect(FinalStats.CloudPasses >= FinalStats.Frames, "the cloud pass recorded in every frame");
	Checks.Expect(FinalStats.PostPasses >= FinalStats.Frames,
		"the HDR -> LDR chain recorded in every frame");
	Checks.Expect(FinalStats.SetupFailures == 0u, "no render pass hit a missing service or target");

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// BATCH B: the four visual regressions, graded as numbers the world measured itself
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// ② the far terrain: four cameras away from the spawn point, ALL of them with a non-empty CDLOD cut.
	Checks.Expect(FinalStats.FarProbeCameras == 4u,
		"② HARD: the self-check walked four far-terrain cameras");
	Checks.Expect(FinalStats.FarProbeMinPatches > 0u,
		"② HARD: every far camera got a NON-EMPTY CDLOD cut (the landscape never disappears while the "
		"meadow and the collision keep answering)");
	Checks.Expect(FinalStats.FarProbeMaxDistance > 250.0f,
		"② HARD: at least one probe is more than 250 m from the spawn point (the 1024 m world)");

	// ⑤ the shadow atlas: four cascades, rasterised casters, and a real lit/shadow luminance split.
	Checks.Expect(FinalStats.CsmCascades == 4u,
		"⑤ HARD: the sun CSM really produced four cascades");
	Checks.Expect(FinalStats.ShadowCascades == 4u,
		"⑤ HARD: all four cascade tiles of the shadow atlas were rasterised");
	Checks.Expect(FinalStats.ShadowPasses >= FinalStats.Frames,
		"⑤ HARD: the `Fantasy.ShadowMap` pass recorded in every frame");
	Checks.Expect(FinalStats.ShadowAtlasTexels > 0u
			&& FinalStats.ShadowAtlasCasterTexels > (FinalStats.ShadowAtlasTexels / 200u),
		"⑤ HARD: the shadow atlas is NOT the cleared far plane (the mountains and the PCG landmarks really "
		"wrote depth into it)");
	Checks.Expect(FinalStats.ShadowLitLuminance > 0.35f,
		"⑤ HARD: a sun-facing, unshadowed sample reaches a real direct-sun luminance");
	Checks.Expect(FinalStats.ShadowDarkLuminance > 0.0f
			&& FinalStats.ShadowDarkLuminance < 0.70f * FinalStats.ShadowLitLuminance,
		"⑤ HARD: a shadowed sample is SIGNIFICANTLY darker than a lit one (the shadow shifts the direct "
		"term instead of reading as a slightly darker patch)");

	// ⑥ the cloud history: `PrevViewProj` is the PREVIOUS frame's matrix after real camera motion.
	Checks.Expect(FinalStats.CloudReprojectionChecks > 0u
			&& FinalStats.CloudReprojectionValid == FinalStats.CloudReprojectionChecks,
		"⑥ HARD: after a 0.15 rad camera turn `PrevViewProj` is the previous frame's matrix and differs "
		"from the current one (the zero-motion reprojection that smeared the clouds is gone)");

	// The world's own self-check must be clean whatever it measured.
	Checks.Expect(FinalStats.SelfChecks > 10u,
		"B: the world ran its built-in self-check (> 10 assertions)");
	Checks.Expect(FinalStats.SelfCheckFailures == 0u,
		"B HARD: every one of the world's built-in self-checks passed");

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// The screen-space direction self-check (the "A / D are swapped, the mouse turns the wrong way" bug)
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// A rendered frame cannot prove a control's SIGN, so the control is graded as the arithmetic it is:
	//   - `LocalMove = (+1, 0, 0)` (press `D`) must put the new eye on the image's +X, i.e. a point ahead of
	//     the new eye must project to NDC `x > 0` through the ORIGINAL view-projection;
	//   - `YawDelta > 0` (the mouse moves right) must turn `Forward` towards the eye's own right vector
	//     (`Forward x Up`, the exact `Side` of `FMat4::LookAt`), i.e. `dot(NewForward, Right) > 0`.
	// It runs after the frame loop so it can never perturb the frame counters the checks above grade.
	{
		Scene->SetTourEnabled(false); // the tour would re-impose a key frame on every `Tick`
		const Maho::FFantasyCameraPose Pose = Scene->GetCurrentPose();
		const float Aspect = static_cast<float>((std::max)(1u, WindowDesc.Width))
			/ static_cast<float>((std::max)(1u, WindowDesc.Height));
		const Maho::FMat4 View = Maho::FMat4::LookAt(Pose.Position, Pose.Target,
			Maho::FVec3{ 0.0f, 1.0f, 0.0f });
		const Maho::FMat4 Proj = Maho::FMat4::Perspective(Pose.FovYDegrees * Maho::KPi / 180.0f, Aspect,
			0.1f, 8000.0f);
		const Maho::FMat4 ViewProj = Proj * View;

		Maho::FVec3 Forward = (Pose.Target - Pose.Position).Normalized();
		if (!(Forward.LengthSq() > 0.5f))
		{
			Forward = Maho::FVec3{ 0.0f, 0.0f, 1.0f };
		}
		const Maho::FVec3 CameraRight = Forward.Cross(Maho::FVec3{ 0.0f, 1.0f, 0.0f }).Normalized();

		// (a) `D`: the eye walks along the screen's +X.
		Scene->MoveFreeCamera(0.25f, Maho::FVec3{ 1.0f, 0.0f, 0.0f }, 0.0f, 0.0f);
		Scene->Tick(0.0f);
		const Maho::FFantasyCameraPose MovedRight = Scene->GetCurrentPose();
		const Maho::FVec3 RightOffset = MovedRight.Position - Pose.Position;
		// A probe 20 m ahead of the ORIGINAL eye: it sits at a real depth, so the projection is the true one
		// (a point level with the eye would be at `w == 0` and say nothing).
		const Maho::FVec3 Probe = MovedRight.Position + Forward * 20.0f;
		const Maho::FVec4 Clip = ViewProj * Maho::FVec4{ Probe.X, Probe.Y, Probe.Z, 1.0f };
		const float NdcX = (std::fabs(Clip.W) > 1.0e-6f) ? (Clip.X / Clip.W) : 0.0f;
		std::printf("[FantasyWorld] controls: D -> offset (%.2f,%.2f,%.2f) dot(right)=%.2f ndcX=%.3f\n",
			static_cast<double>(RightOffset.X), static_cast<double>(RightOffset.Y),
			static_cast<double>(RightOffset.Z),
			static_cast<double>(RightOffset.Dot(CameraRight)), static_cast<double>(NdcX));
		Checks.Expect(RightOffset.Dot(CameraRight) > 0.05f,
			"controls: HARD: pressing `D` moves the eye along `Forward x Up` -- the SAME axis "
			"`FMat4::LookAt` projects to screen +X (a 90-degree error here is the A/D swap)");
		Checks.Expect(NdcX > 0.0f,
			"controls: HARD: pressing `D` moves the eye to the RIGHT of the image (NDC x > 0)");

		// (b) `A`: exactly the opposite screen direction from the same place.
		Scene->MoveFreeCamera(0.25f, Maho::FVec3{ -1.0f, 0.0f, 0.0f }, 0.0f, 0.0f);
		Scene->Tick(0.0f);
		const Maho::FFantasyCameraPose MovedLeft = Scene->GetCurrentPose();
		const Maho::FVec3 LeftOffset = MovedLeft.Position - MovedRight.Position;
		Checks.Expect(LeftOffset.Dot(CameraRight) < -0.05f,
			"controls: HARD: pressing `A` moves the eye to the LEFT of the image (the exact opposite of `D`)");

		// (c) The mouse: a positive yaw delta must turn the view towards the eye's own right vector.
		const Maho::FFantasyCameraPose BeforeYaw = Scene->GetCurrentPose();
		Maho::FVec3 YawForward = (BeforeYaw.Target - BeforeYaw.Position).Normalized();
		if (!(YawForward.LengthSq() > 0.5f))
		{
			YawForward = Maho::FVec3{ 0.0f, 0.0f, 1.0f };
		}
		const Maho::FVec3 YawRight = YawForward.Cross(Maho::FVec3{ 0.0f, 1.0f, 0.0f }).Normalized();
		Scene->MoveFreeCamera(0.0f, Maho::FVec3{ 0.0f, 0.0f, 0.0f }, 0.05f, 0.0f);
		Scene->Tick(0.0f);
		const Maho::FFantasyCameraPose AfterYaw = Scene->GetCurrentPose();
		const Maho::FVec3 TurnedForward = (AfterYaw.Target - AfterYaw.Position).Normalized();
		const float TurnDot = TurnedForward.Dot(YawRight);
		std::printf("[FantasyWorld] controls: yaw+0.05 -> dot(turned, right)=%.4f\n",
			static_cast<double>(TurnDot));
		Checks.Expect(TurnDot > 0.0f,
			"controls: HARD: `YawDelta > 0` (mouse moves RIGHT) turns the view towards the RIGHT of the "
			"image -- `FreeYaw -= YawDelta`, not `+=`");
		Checks.Expect(std::fabs(TurnedForward.Dot(YawForward) - std::cos(0.05f)) < 1.0e-3f,
			"controls: the yaw step is exactly `0.05 rad` (the turn is proportional to the mouse, not "
			"scaled by some hidden factor)");

		// Leave the world on the opening key frame it reported in its stats line.
		Scene->SetCameraPreset(FinalStats.Camera);
		Scene->SetTourEnabled(FinalStats.bTour);
	}

	std::size_t PpmBytes = 0;
	if (!CapturePath.empty())
	{
		Checks.Expect(bCaptured, "the frame was captured and exported as a binary PPM");
		Checks.Expect(CaptureWidth == WindowDesc.Width && CaptureHeight == WindowDesc.Height,
			"the capture has the frame's own resolution");
		std::error_code ErrorCode;
		PpmBytes = static_cast<std::size_t>(std::filesystem::file_size(CapturePath, ErrorCode));
		// A complete P6 body is `Width * Height * 3` bytes plus the header: an image that is short of it
		// is a truncated capture, whatever its absolute size is.
		const std::size_t ExpectedPpmBytes =
			static_cast<std::size_t>(CaptureWidth) * CaptureHeight * 3u;
		Checks.Expect(!ErrorCode && PpmBytes >= ExpectedPpmBytes,
			"the PPM really holds an image (a complete P6 raster, not a truncated file)");
		Checks.Expect(CaptureStats.MaxLuma - CaptureStats.MinLuma > 0.18,
			"the captured frame has a real dynamic range");
		Checks.Expect(CaptureStats.MeanLuma > 0.10, "the captured frame is not black");

		// The strict art-direction budget of the hero shot; the mobile tier is graded on a looser one
		// because its bindless material table and its indirect draws do not exist.
		const bool bHeroShot = (EffectiveLevel != Maho::ERHIFeatureLevel::Mobile);
		if (bHeroShot)
		{
			Checks.Expect(CaptureStats.UniqueBuckets > 80u,
				"the captured frame is colour-RICH (> 80 distinct 5-bit RGB buckets)");
			Checks.Expect(CaptureStats.LitPct > 0.80,
				"more than 80% of the frame is lit (not a black / clear-colour image)");
		}
		else
		{
			Checks.Expect(CaptureStats.UniqueBuckets > 40u, "the mobile tier frame is colour-rich");
			Checks.Expect(CaptureStats.LitPct > 0.50, "the mobile tier frame is lit");
		}
	}

	// ── teardown: world -> renderer -> device -> modules ─────────────────────────────────────
	Tasks->Wait();
	Platform->SetCursorLocked(false); // the cursor must NEVER be left trapped in the window
	Scene->Shutdown();
	Checks.Expect(!Scene->IsInitialized(), "the world released every mesh / texture / target");
	Render->Shutdown();
	RHI->WaitIdle();
	RHI->ShutdownDevice();

	const std::uint64_t ValidationErrors   = RHI->GetValidationErrorCount();
	const std::uint64_t ValidationWarnings = RHI->GetValidationWarningCount();
#if MAHO_DO_CHECK
	Checks.Expect(ValidationErrors == 0, "Vulkan validation reported 0 errors");
	Checks.Expect(ValidationWarnings == 0, "Vulkan validation reported 0 warnings");
#endif

	Runtime.Shutdown();
	Checks.Expect(Runtime.GetModules().InstalledCount() == 0,
		"every plugin uninstalled cleanly (InstalledCount == 0)");

	const std::string CaptureText = CapturePath.empty() ? std::string("<none>") : ToUtf8(CapturePath);
	const std::string PoseText = std::string(Maho::ToString(FinalStats.Camera));
	std::printf("[FantasyWorld] level=%s mode=%s size=%ux%u frames=%llu camera=%s time=%s "
				"assets=%u meshes=%u materials=%u scatter=%u placements=%u clusters=%u visible=%u "
				"ranges=%u tlas=%u rvtPages=%u uniqueBuckets=%u litPct=%.1f skyMean=%.3f,%.3f,%.3f "
				"groundMean=%.3f,%.3f,%.3f warmHighlights=%d meanLuma=%.3f ppmBytes=%zu "
				"validationErrors=%llu validationWarnings=%llu checks=%d failures=%d capture=%s "
				"tour=%d csm=%u shadowPasses=%u shadowCasters=%u shadowLit=%.3f shadowDark=%.3f "
				"farPatches=%u selfCheck=%u/%u\n",
		Maho::ToString(EffectiveLevel), bHeadless ? "Headless" : "Win32", CaptureWidth == 0u
			? WindowDesc.Width : CaptureWidth, CaptureWidth == 0u ? WindowDesc.Height : CaptureHeight,
		static_cast<unsigned long long>(FrameCount), PoseText.c_str(),
		Maho::ToString(FinalStats.Time).data(), FinalStats.HeroArchetypes, FinalStats.BakedMeshes,
		FinalStats.MaterialSets, FinalStats.ScatterInstances, FinalStats.PlacementInstances,
		FinalStats.Clusters, FinalStats.VisibleClusters, FinalStats.MeshRanges, FinalStats.SpatialPrims,
		FinalStats.RvtPages, CaptureStats.UniqueBuckets, CaptureStats.LitPct * 100.0,
		CaptureStats.SkyMean[0], CaptureStats.SkyMean[1], CaptureStats.SkyMean[2],
		CaptureStats.GroundMean[0], CaptureStats.GroundMean[1], CaptureStats.GroundMean[2],
		CaptureStats.bWarmHighlights ? 1 : 0, CaptureStats.MeanLuma, PpmBytes,
		static_cast<unsigned long long>(ValidationErrors),
		static_cast<unsigned long long>(ValidationWarnings), Checks.Checks, Checks.Failures,
		CaptureText.c_str(), FinalStats.bTour ? 1 : 0, FinalStats.CsmCascades, FinalStats.ShadowPasses,
		FinalStats.ShadowAtlasCasterTexels, static_cast<double>(FinalStats.ShadowLitLuminance),
		static_cast<double>(FinalStats.ShadowDarkLuminance), FinalStats.FarProbeMinPatches,
		FinalStats.SelfChecks - FinalStats.SelfCheckFailures, FinalStats.SelfChecks);

	std::printf("[FantasyWorld] %s\n", (Checks.Failures == 0) ? "SHIPPING BUILD OK" : "VERIFICATION FAILED");
	return (Checks.Failures == 0) ? 0 : 1;
}
