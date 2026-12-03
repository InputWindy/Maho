/// @file
/// @brief `Jimao3A.exe` — 《几猫》 (Jimao 3A) PC shipping build: Berth 04.
///
/// This host is deliberately thin. It owns the process, the OS window, the Vulkan device and the frame
/// loop; it contains NO level, NO weapon, NO enemy and NO HUD. All of that is `JimaoWorld.dll`, which
/// this file only reached through two anonymous services (`IJimaoWorldService` / `IJimaoRenderService`)
/// plus the engine's own plugin services. There is therefore no Editor, no Asset importer and no MCP
/// server anywhere in the process (audited below at run time AND with `dumpbin /DEPENDENTS`).
///
/// Modes:
///   * **double-click / `Jimao3A.exe`** — a 1280x720 resizable window, real audio, the title screen;
///     ENTER / SPACE / a click deploys into the harbour and locks the cursor, ESC / P pauses and
///     releases it, and the cursor is ALWAYS released before the process exits.
///   * **`--headless --autoplay --frames=N --capture=path`** — the deterministic automated
///     verification: the autopilot plays the mission (moves, aims, fires, cuts the three relays,
///     extracts), the host advances simulated time in large fixed steps and reads the final LDR image
///     back as a real PPM so the frame can be asserted (not black, not a flat colour) and inspected.
///
/// Command line: `--headless`, `--autoplay`, `--frames=N`, `--capture=<path>`, `--silent-audio`,
/// `--feature-level=desktop|mobile`, `--start` (skip the title screen).
///
/// Link contract: `MahoRuntime` + `MahoCore` + header-only `*.Interfaces`. No plugin import library.
#include <Config/IConfig.h>
#include <Core/MahoCore.h>
#include <JimaoRender/IJimaoRender.h>
#include <JimaoWorld/IJimaoWorld.h>
#include <Log/ILog.h>
#include <Math/IMath.h>
#include <PCGAudio/IPCGAudio.h>
#include <PCGGeom/IPCGGeom.h>
#include <PCGMaterial/IPCGMaterial.h>
#include <PCGTex2D/IPCGTex2D.h>
#include <Paths/IPaths.h>
#include <Physics/IPhysics.h>
#include <Platform/IPlatform.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <Runtime/EngineRuntime.h>
#include <Script/IScript.h>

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

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Small helpers
// ══════════════════════════════════════════════════════════════════════════════════════════════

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
		const unsigned char LowerLeft  = (Left >= 'A' && Left <= 'Z') ? static_cast<unsigned char>(Left + 32) : Left;
		const unsigned char LowerRight = (Right >= 'A' && Right <= 'Z') ? static_cast<unsigned char>(Right + 32) : Right;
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

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Frame image analysis / export
// ══════════════════════════════════════════════════════════════════════════════════════════════

struct FImageStats
{
	std::size_t DistinctColors = 0;
	double      MeanLuma       = 0.0;
	double      MinLuma        = 1.0;
	double      MaxLuma        = 0.0;
	std::size_t DarkPixels     = 0;
	std::size_t BrightPixels   = 0;
};

[[nodiscard]] FImageStats AnalyzeImage(const std::vector<std::byte>& Rgba, std::uint32_t Width,
	std::uint32_t Height)
{
	FImageStats                      Stats{};
	std::unordered_set<std::uint32_t> Colors;
	Colors.reserve(8192);
	const std::size_t Pixels = static_cast<std::size_t>(Width) * Height;
	if (Pixels == 0 || Rgba.size() < Pixels * 4u)
	{
		return Stats;
	}
	for (std::size_t Index = 0; Index < Pixels; ++Index)
	{
		const std::uint32_t R = std::to_integer<std::uint32_t>(Rgba[Index * 4u + 0u]);
		const std::uint32_t G = std::to_integer<std::uint32_t>(Rgba[Index * 4u + 1u]);
		const std::uint32_t B = std::to_integer<std::uint32_t>(Rgba[Index * 4u + 2u]);
		const double Luma = (0.2126 * R + 0.7152 * G + 0.0722 * B) / 255.0;
		Stats.MeanLuma += Luma;
		Stats.MinLuma = (std::min)(Stats.MinLuma, Luma);
		Stats.MaxLuma = (std::max)(Stats.MaxLuma, Luma);
		if (Luma < 0.10)
		{
			++Stats.DarkPixels;
		}
		if (Luma > 0.60)
		{
			++Stats.BrightPixels;
		}
		if (Colors.size() < 120000)
		{
			Colors.insert(((R >> 3) << 10) | ((G >> 3) << 5) | (B >> 3));
		}
	}
	Stats.DistinctColors = Colors.size();
	Stats.MeanLuma /= static_cast<double>(Pixels);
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
	for (std::size_t Index = 0; Index + 3 < Rgba.size(); Index += 4)
	{
		const char Pixel[3] = { static_cast<char>(std::to_integer<unsigned int>(Rgba[Index + 0])),
			static_cast<char>(std::to_integer<unsigned int>(Rgba[Index + 1])),
			static_cast<char>(std::to_integer<unsigned int>(Rgba[Index + 2])) };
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

// ══════════════════════════════════════════════════════════════════════════════════════════════
// main
// ══════════════════════════════════════════════════════════════════════════════════════════════

int main(int Argc, char** Argv)
{
	FCheckTracker Checks;

	Maho::FCommandLine Cli;
	Cli.Parse(Argc, Argv);

	const bool        bHeadless    = Cli.GetBool("headless", false);
	const bool        bAutoplay    = Cli.GetBool("autoplay", false);
	const bool        bSilentAudio = Cli.GetBool("silent-audio", false);
	const bool        bStartNow    = Cli.GetBool("start", false);
	const std::string FeatureText  = Cli.Get("feature-level", "desktop");
	const std::string CaptureArg   = Cli.Get("capture", "");
	const Maho::ERHIFeatureLevel RequestedLevel = ParseFeatureLevel(FeatureText);

	// ── the minimal shipping module set: no Editor, no Asset/Assimp, no MCP, no DefaultGame plugin ──
	Maho::FEngineConfig Config;
	Config.StartupModules = { "JimaoWorld", "JimaoRender", "PCGAudio", "PCGTex2D", "PCGMaterial",
		"PCGGeom", "LuaScript", "Script", "Physics", "Render", "RHI", "Platform", "VFS", "Config",
		"Name", "Paths", "Log" };
	Config.ResolveFramesInFlight = [](Maho::FEngineRuntime&) { return ResolveFramesInFlightFromCVars(); };
	Config.MaxFrames         = 0; // `--frames=N` is parsed by FEngineRuntime itself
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
	Maho::IPCGMaterialService* Material = Maho::GetPCGMaterialService();
	Maho::IJimaoRenderService* Jimao    = Maho::GetJimaoRender();
	Maho::IJimaoWorldService*  World    = Maho::GetJimaoWorld();
	Maho::FTaskSystem*         Tasks    = Runtime.GetTaskSystem();
	Maho::FWorkerPool*         Pool     = Runtime.GetWorkerPool();
	Maho::FFrameClock*         Clock    = &Runtime.GetClock();

	Checks.Expect(Platform != nullptr, "IPlatform resolved anonymously");
	Checks.Expect(ConfigReader != nullptr, "IConfig resolved anonymously");
	Checks.Expect(CVars != nullptr, "ICVarRegistry resolved anonymously");
	Checks.Expect(RHI != nullptr, "IRHI resolved anonymously");
	Checks.Expect(Render != nullptr, "IRenderService resolved anonymously");
	Checks.Expect(Material != nullptr, "IPCGMaterialService resolved anonymously");
	Checks.Expect(Jimao != nullptr, "IJimaoRenderService resolved anonymously (JimaoRender.dll)");
	Checks.Expect(World != nullptr, "IJimaoWorldService resolved anonymously (JimaoWorld.dll)");
	Checks.Expect(Tasks != nullptr && Pool != nullptr, "host task system / worker pool present");
	if (Platform == nullptr || RHI == nullptr || Render == nullptr || Material == nullptr
		|| Jimao == nullptr || World == nullptr || Tasks == nullptr || Pool == nullptr
		|| ConfigReader == nullptr || CVars == nullptr)
	{
		std::printf("[Jimao3A] bootstrap failure; aborting\n");
		Runtime.Shutdown();
		return 1;
	}

	// ── the shipping module audit: exactly the 17 gameplay modules, and no project/editor plugin ──
	Checks.Expect(Runtime.GetModules().IsInstalled("JimaoWorld")
			&& Runtime.GetModules().IsInstalled("JimaoRender"),
		"JimaoWorld.dll + JimaoRender.dll installed by the batch");
	Checks.Expect(Runtime.GetModules().InstalledCount() == 17u,
		"exactly the 17 configured gameplay modules are installed");
	Checks.Expect(!Runtime.GetModules().IsInstalled("RenderKit")
			&& !Runtime.GetModules().IsInstalled("MeshFeature")
			&& !Runtime.GetModules().IsInstalled("GameWorld")
			&& !Runtime.GetModules().IsInstalled("Transaction"),
		"NO DefaultGame / editor plugin is loaded (no RenderKit, MeshFeature, GameWorld, Transaction)");

	// ── window ────────────────────────────────────────────────────────────────────────────
	Maho::FWindowDesc WindowDesc{};
	// The title carries a BUILD STAMP (`__DATE__ __TIME__`): there are several engine trees on this
	// machine with identically named executables, and a stale one silently renders an older look.
	// Reading the stamp off the title bar is the fastest way to tell which binary is actually running.
	WindowDesc.Title = std::string("JIMAO 3A // BERTH 04  [") + __DATE__ + " " __TIME__ + "]";
	WindowDesc.Width  = 1280;
	WindowDesc.Height = 720;
	if (Maho::IPaths* Paths = Maho::GetPaths())
	{
		const std::filesystem::path Ini = Paths->GetExecutableDir() / "Config" / "Jimao3A.ini";
		std::error_code             ErrorCode;
		if (std::filesystem::exists(Ini, ErrorCode) && !ErrorCode)
		{
			Checks.Expect(ConfigReader->LoadFile(Ini), "Config/Jimao3A.ini loaded from the executable dir");
		}
	}
	WindowDesc.Title = ConfigReader->GetString("Window", "Title", WindowDesc.Title);
	WindowDesc.Width = static_cast<std::uint32_t>(
		(std::max)(320, ConfigReader->GetInt("Window", "Width", static_cast<int>(WindowDesc.Width))));
	WindowDesc.Height = static_cast<std::uint32_t>(
		(std::max)(240, ConfigReader->GetInt("Window", "Height", static_cast<int>(WindowDesc.Height))));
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

	// ── device / renderer / render plugin ─────────────────────────────────────────────────
	const std::size_t FramesInFlight = Tasks->FramesInFlight();
	const std::size_t WorkerSlots    = Pool->GetParallelSlotCount();
	Checks.Expect(RHI->InitializeForPlatform(FramesInFlight, WorkerSlots),
		"IRHI::InitializeForPlatform succeeded");
	if (!RHI->IsInitialized())
	{
		std::printf("[Jimao3A] device initialization failure; aborting\n");
		Runtime.Shutdown();
		return 1;
	}
	const Maho::ERHIFeatureLevel EffectiveLevel = RHI->GetFeatureLevel();
	Checks.Expect(EffectiveLevel == RequestedLevel,
		"the effective feature level equals the requested ceiling");

	Checks.Expect(Render->Initialize(*Pool, FramesInFlight), "IRenderService::Initialize succeeded");
	Checks.Expect(Material->Initialize(512), "IPCGMaterialService::Initialize(512) succeeded");
	Checks.Expect(Jimao->Initialize(2048, 512), "IJimaoRenderService::Initialize(2048, 512) succeeded");
	if (!Jimao->IsInitialized())
	{
		std::printf("[Jimao3A] the 《几猫》 render pipeline failed to initialize; aborting\n");
		Runtime.Shutdown();
		return 1;
	}

	// ── the game itself ──────────────────────────────────────────────────────────────────
	const bool bStartImmediately = bAutoplay || bStartNow;
	Checks.Expect(World->Initialize(bSilentAudio, bStartImmediately),
		"IJimaoWorldService::Initialize built the harbour, the PAC-9 and the machines");
	if (!World->IsInitialized())
	{
		std::printf("[Jimao3A] the 《几猫》 gameplay plugin failed to initialize; aborting\n");
		Jimao->Shutdown();
		Render->Shutdown();
		Material->Shutdown();
		RHI->ShutdownDevice();
		Runtime.Shutdown();
		return 1;
	}
	World->SetAutoplayEnabled(bAutoplay);

	const Maho::FJimaoGameStats InitialStats = World->GetStats();
	Checks.Expect(InitialStats.RelaysTotal == 3u, "the mission declares three relays");
	Checks.Expect(InitialStats.EnemiesAlive >= 2u, "the opening garrison is already on the apron");
	Checks.Expect(Jimao->GetMeshCount() >= 24u, "the level uploaded at least 24 procedural meshes");
	Checks.Expect(Jimao->GetMaterialCount() >= 20u, "the level registered at least 20 PBR materials");

	// ── the frame loop ───────────────────────────────────────────────────────────────────
	const std::uint64_t MaxFrames = Runtime.GetMaxFrames();
	const std::uint64_t CaptureFrame = (CaptureArg.empty() || MaxFrames == 0)
		? 0
		: (std::max)(std::uint64_t{ 1 }, MaxFrames * 11u / 20u);

	std::filesystem::path CapturePath;
	if (!CaptureArg.empty())
	{
		CapturePath = std::filesystem::path(CaptureArg);
		if (CapturePath.is_relative())
		{
			// CWD-independent: a relative `--capture` lands next to the executable, never in the CWD.
			CapturePath = (Maho::GetPaths() != nullptr)
				? (Maho::GetPaths()->GetExecutableDir() / CapturePath)
				: CapturePath;
		}
	}

	// The autopilot advances simulated time in large fixed steps (the world splits them into 1/60 s
	// substeps), so a 120-frame headless run plays a whole mission instead of two seconds of it.
	const float AutoplayDt = bHeadless ? 0.40f : 0.20f;

	std::vector<Maho::FInputFrame> InputFrames;
	std::uint64_t                  InputCursor = 0;
	std::uint64_t                  FrameCount  = 0;
	std::uint64_t                  CapturedFrame = 0;
	std::uint32_t                  CaptureWidth  = 0;
	std::uint32_t                  CaptureHeight = 0;
	std::vector<std::byte>         Capture;
	FImageStats                    CaptureStats{};
	bool                           bCaptured   = false;
	bool                           bF12Shot    = false;
	std::uint32_t                  LastWidth   = Platform->GetWidth();
	std::uint32_t                  LastHeight  = Platform->GetHeight();

	const auto DoCapture = [&](const char* Reason) -> bool
	{
		Tasks->Wait();
		CaptureWidth  = 0;
		CaptureHeight = 0;
		Capture.clear();
		if (!Jimao->CaptureLdrFrameToRgba8(0, CaptureWidth, CaptureHeight, Capture))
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

	while (!Runtime.IsExitRequested() && (MaxFrames == 0 || FrameCount < MaxFrames))
	{
		Clock->Tick();
		const std::uint64_t    Frame = Clock->GetFrameNumber();
		const Maho::FFrameAdvance Adv = Tasks->Advance(Frame);

		Platform->PollEvents(Frame);
		if (Platform->ShouldClose())
		{
			break;
		}

		// A border drag / maximise rebuilds the swapchain; the render plugin re-creates its own targets
		// from the new extent on the very next frame.
		if (!bHeadless)
		{
			const std::uint32_t Width  = Platform->GetWidth();
			const std::uint32_t Height = Platform->GetHeight();
			if (Width > 0 && Height > 0 && (Width != LastWidth || Height != LastHeight))
			{
				LastWidth  = Width;
				LastHeight = Height;
				(void)RHI->Resize(Width, Height);
			}
		}

		InputFrames.clear();
		Platform->ReadInputFrames(InputCursor, InputFrames);

		// F12 is the host's own hot key (a timestamped PPM next to the executable) -- the game never
		// needs to know that a screenshot exists.
		if (!bF12Shot && Maho::GetPaths() != nullptr)
		{
			for (const Maho::FInputFrame& InputFrame : InputFrames)
			{
				for (const Maho::FInputEvent& Event : InputFrame.Events)
				{
					if (Event.Type == Maho::EInputEventType::KeyDown && Event.KeyCode == 0x7Bu)
					{
						const std::filesystem::path ShotPath = Maho::GetPaths()->GetExecutableDir() / "Saved"
							/ "Jimao3A" / ("F12_" + std::to_string(Frame) + ".ppm");
						Tasks->Wait();
						std::uint32_t             ShotW = 0;
						std::uint32_t             ShotH = 0;
						std::vector<std::byte>    Shot;
						if (Jimao->CaptureLdrFrameToRgba8(0, ShotW, ShotH, Shot)
							&& WritePpm(ShotPath, ShotW, ShotH, Shot))
						{
							std::printf("[Jimao3A] F12 screenshot: %s\n", ToUtf8(ShotPath).c_str());
						}
						bF12Shot = true;
					}
				}
			}
		}

		// ── one frame of gameplay ─────────────────────────────────────────────────────────
		const std::uint32_t ViewportWidth  = (std::max)(320u, Platform->GetWidth());
		const std::uint32_t ViewportHeight = (std::max)(240u, Platform->GetHeight());
		const float Dt = bAutoplay
			? AutoplayDt
			: static_cast<float>((std::min)(0.05, (std::max)(0.0005, Clock->GetDeltaTime())));
		World->Tick(Dt, InputFrames, ViewportWidth, ViewportHeight);

		Render->BuildFrame(*Tasks, Adv);
		Tasks->Wait(Render->GetLastSubmitTaskHandle());

		++FrameCount;

		if (CaptureFrame != 0 && !bCaptured && FrameCount >= CaptureFrame && !CapturePath.empty())
		{
			bCaptured = DoCapture("scheduled");
		}
		if (World->WantsQuit())
		{
			break;
		}
	}

	// The capture must never be lost to a window that closed early or a frame budget of zero.
	if (!bCaptured && !CapturePath.empty())
	{
		bCaptured = DoCapture("final");
	}

	const Maho::FJimaoGameStats FinalStats = World->GetStats();
	Checks.Expect(FrameCount > 0, "the frame loop presented at least one frame");
	if (!CapturePath.empty())
	{
		Checks.Expect(bCaptured, "the frame was captured and exported as a binary PPM");
		Checks.Expect(CaptureStats.DistinctColors > 200,
			"the captured frame is a real image (never black, never one flat colour)");
		// The strict gameplay-image assertions only apply to the automated playthrough, which is the
		// frame the shipping verification hands to a reviewer (the title screen is INTENTIONALLY darker).
		if (bAutoplay)
		{
			// The colour count scales with the pixel count, so the assertion is expressed against the
			// 1280x720 reference frame instead of being a flat constant: a smaller window legitimately
			// has fewer distinct colours and used to fail a check it had not actually regressed.
			const std::size_t ReferencePixels = 1280u * 720u;
			const std::size_t MinColors = (std::max)(static_cast<std::size_t>(200),
				(500u * static_cast<std::size_t>(CaptureWidth) * CaptureHeight) / ReferencePixels);
			Checks.Expect(CaptureStats.DistinctColors > MinColors,
				"the captured gameplay frame holds enough distinct colours for its size");
			Checks.Expect(CaptureStats.MaxLuma - CaptureStats.MinLuma > 0.18,
				"the captured gameplay frame has a real dynamic range");
			Checks.Expect(CaptureStats.BrightPixels > 0,
				"the captured gameplay frame carries genuinely bright pixels (sky / specular / HUD)");
		}
	}
	if (bAutoplay && bHeadless && MaxFrames >= 100)
	{
		Checks.Expect(FinalStats.RelaysCut >= 1u,
			"the autopilot cut at least one relay during the automated run");
		Checks.Expect(FinalStats.ShotsFired > 0u, "the autopilot fired the PAC-9 during the automated run");
	}

	// ── teardown: game -> render plugin -> renderer -> device -> modules ──────────────────
	Tasks->Wait();
	Platform->SetCursorLocked(false); // the cursor must NEVER be left trapped in the window
	World->Shutdown();
	Checks.Expect(!World->IsInitialized(), "the gameplay plugin released every mesh / voice / collider");
	Jimao->Shutdown();
	Checks.Expect(!Jimao->IsInitialized(), "IJimaoRenderService::Shutdown released every GPU object");
	Render->Shutdown();
	Material->Shutdown();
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
	std::printf("[Jimao3A] level=%s mode=%s audio=%s autoplay=%d frames=%llu captured=%llu "
				"capture=%ux%u colors=%zu meanLuma=%.3f minLuma=%.3f maxLuma=%.3f "
				"state=%u relays=%u/%u kills=%u shots=%u hits=%u health=%.0f retries=%u pos=%.1f,%.1f,%.1f "
				"validationErrors=%llu validationWarnings=%llu checks=%d failures=%d capturePath=%s\n",
		Maho::ToString(EffectiveLevel), bHeadless ? "Headless" : "Win32",
		bSilentAudio ? "Silent" : "Device", bAutoplay ? 1 : 0,
		static_cast<unsigned long long>(FrameCount), static_cast<unsigned long long>(CapturedFrame),
		CaptureWidth, CaptureHeight, CaptureStats.DistinctColors, CaptureStats.MeanLuma,
		CaptureStats.MinLuma, CaptureStats.MaxLuma, static_cast<unsigned>(FinalStats.StateType),
		FinalStats.RelaysCut, FinalStats.RelaysTotal, FinalStats.EnemiesKilled, FinalStats.ShotsFired,
		FinalStats.ShotsHit, FinalStats.PlayerHealth, FinalStats.Retries, FinalStats.PlayerPos.X,
		FinalStats.PlayerPos.Y, FinalStats.PlayerPos.Z,
		static_cast<unsigned long long>(ValidationErrors),
		static_cast<unsigned long long>(ValidationWarnings), Checks.Checks, Checks.Failures,
		CaptureText.c_str());

	std::printf("[Jimao3A] %s\n", (Checks.Failures == 0) ? "SHIPPING BUILD OK" : "VERIFICATION FAILED");
	return (Checks.Failures == 0) ? 0 : 1;
}