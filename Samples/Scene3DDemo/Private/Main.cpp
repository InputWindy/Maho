/// @file
/// @brief `MahoScene3DDemo`: the end-to-end verification of the engine's Unity-DOTS-style ECS
///        (`ECS.dll` archetype + 16 KB chunks + fluent query), the project world on top of it
///        (`GameWorld.dll`), an independent anonymous Game -> Render bridge (`SceneMirror.dll`), a
///        textured mesh feature (`MeshFeature.dll`) and an asynchronous asset pipeline (`Asset.dll`:
///        WIC PNG decode + `.obj` parse on its own IO thread).
///
/// Every mode runs the REAL path (no stub, no software rasterizer):
///   - `--feature-level=mobile|desktop|highend` selects `r.RHI.MaxFeatureLevel` BEFORE the device is
///     created, so one executable proves both Vulkan tracks (1.1 Mobile / 1.3 Desktop + HighEnd);
///   - `--headless` renders genuine off-screen 3D through a real `VkDevice` (no surface, no present);
///   - `--test-hotreload` drives the module-level hot swap: uninstall `MeshFeature.dll` at the end of
///     frame 10 (5 frames of clear-only rendering), reinstall it at the end of frame 15;
///   - `--test-resize` drives `Resize(0,0)` (minimized) -> `Resize(800,450)` (restored) so the render
///     targets must follow the swapchain without a single validation error;
///   - `--dump-trace=<path>` records task spans and exports a Chrome Trace JSON that must contain the
///     ECS, RDG and RHI nodes of a real frame — and, per frame, that `MeshFeature.DrawMeshes` starts
///     strictly BEFORE `UIFeature.DrawUI` (the UI composite samples the image the 3D pass wrote; the
///     renderer orders features by `ERenderFeatureStage`, never by module install order);
///   - `--frames=N` runs N frames and then asserts 0 validation errors / 0 failures (0 = interactive).
///
/// A live window drag is forwarded to the RHI (`EInputEventType::WindowResize` carries the new client
/// area), so the swapchain and every off-screen target follow the window instead of presenting a stale
/// extent. The forwarding is COALESCED (at most ONE swapchain rebuild per frame, always at the newest
/// size): every rebuild is a `vkDeviceWaitIdle` plus a full teardown/recreate, so rebuilding per event
/// would freeze a window while it is being dragged.
///
/// Step 3.1 additions (all exercised on every run):
///   - TWENTY-ONE scrambled anonymous plugins are installed through `InstallBatch` (the topological sort
///     has to resolve `Render -> RHI -> Platform`, `GameWorld -> ECS` and `SceneMirror -> GameWorld`
///     from a scrambled list); `VFS` (B1), `Reflect` / `Archive` (B2) and `Transaction` / `FileWatch`
///     (B5) ride along to keep the whole demo honest about the foundation plugins being optional for
///     every consumer;
///   - M3.5: ONE generic asset chain replaces the old texture/mesh-specific one. A procedural
///     checkerboard (`Asset->RegisterAsset("procedural://...", MakeCheckerTextureAsset(...))`) is bound
///     to the ground plane and to every other dynamic object, so the sampled-texture path is drawn in
///     every frame; and a REAL `.png` + a REAL `.obj` are written BY THE ASSET PLUGIN
///     (`ExportAsync<FTexture2DAsset>` / `ExportAsync<FStaticMeshAsset>`), read back
///     (`ImportAsync<T>`) and uploaded by the DOWNSTREAM renderer
///     (`RenderKit->ResolveTextureAsset` / `ResolveMeshAsset`), which then drops the CPU payload
///     (`bHasPayload` -> false) -- the whole point of the generic codec layer.
///
/// Frame-order contract (the RHI's command pools are per ring slot, so a frame is complete only once its
/// submit has been ISSUED): `Advance` -> `PollEvents` -> `Asset.PumpCompleted` ->
/// `GameWorld.BuildFrame` -> `Render.BuildFrame` -> `Tasks->Wait(Render->GetLastSubmitTaskHandle())`.

#include <Asset/IAsset.h>
#include <StandardAssets/StandardAssets.h>
#include <Components/StandardComponents.h>
#include <Config/IConfig.h>
#include <Core/MahoCore.h>
// The default 3D pipeline: `GPUDriven` owns the cull + multi-draw, `NanoMesh` cooks the Cluster-LOD
// assets. Both are HEADER-ONLY interface targets here -- the services are resolved through
// `Maho::GetGPUDriven()` / `Maho::GetNanoMesh()` at run time, never through a `.lib`.
#include <GPUDriven/IGPUDriven.h>
#include <GPUDriven/IGPUDrivenStage.h>
#include <Log/ILog.h>
#include <Math/IMath.h>
#include <NanoMesh/INanoMesh.h>
#include <Paths/IPaths.h>
#include <Platform/IPlatform.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <RenderKit/IRenderKit.h>
#include <Runtime/EngineRuntime.h>
#include <SceneMirror/ISceneMirror.h>
#include <UI/IUI.h>
#include <ECS/EntityQuery.h>
#include <GameWorld/IGameWorld.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace
{

// Win32 virtual key codes (the Platform plugin publishes raw `VK_*` values).
constexpr std::uint32_t KVkEscape = 0x1Bu;
constexpr std::uint32_t KVkKeyA   = 0x41u;
constexpr std::uint32_t KVkKeyD   = 0x44u;
constexpr std::uint32_t KVkKeyE   = 0x45u;
constexpr std::uint32_t KVkKeyQ   = 0x51u;
constexpr std::uint32_t KVkKeyS   = 0x53u;
constexpr std::uint32_t KVkKeyV   = 0x56u;
constexpr std::uint32_t KVkKeyW   = 0x57u;
constexpr std::uint32_t KVkF5     = 0x74u;

/// @brief Default number of dynamic objects in the scene (the plan's 100..300 stress range).
constexpr int KDefaultObjectCount = 200;

/// @brief Camera translation speed in world units per second.
constexpr float KCameraMoveSpeed = 9.0f;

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
		const auto Left  = static_cast<unsigned char>(Lhs[Index]);
		const auto Right = static_cast<unsigned char>(Rhs[Index]);
		const auto LowerLeft  = static_cast<unsigned char>((Left >= 'A' && Left <= 'Z') ? Left + 32 : Left);
		const auto LowerRight = static_cast<unsigned char>((Right >= 'A' && Right <= 'Z') ? Right + 32 : Right);
		if (LowerLeft != LowerRight)
		{
			return false;
		}
	}
	return true;
}

/// @brief Stable identity of this executable's OWN vertex factory (see `FTestCustomVertexFactory`).
struct FScene3DDemoCustomVertexFactoryTag {};

/// @brief Exact comparison of the position / normal / uv0 streams and the indices of two mesh assets.
///
/// The Wavefront `.obj` codec is exact (it prints the shortest round-tripping float), so the round trip
/// is an `==` per component; `Tangents` is excluded because the text format has no tangent channel.
[[nodiscard]] bool MeshStreamsMatchWithoutTangents(const Maho::FStaticMeshAsset& Lhs,
	const Maho::FStaticMeshAsset& Rhs) noexcept
{
	if (Lhs.Positions.size() != Rhs.Positions.size() || Lhs.Normals.size() != Rhs.Normals.size()
		|| Lhs.UV0.size() != Rhs.UV0.size() || Lhs.Indices != Rhs.Indices)
	{
		return false;
	}
	for (std::size_t Index = 0; Index < Lhs.Positions.size(); ++Index)
	{
		const Maho::FVec3& LeftPosition  = Lhs.Positions[Index];
		const Maho::FVec3& RightPosition = Rhs.Positions[Index];
		const Maho::FVec3& LeftNormal    = Lhs.Normals[Index];
		const Maho::FVec3& RightNormal   = Rhs.Normals[Index];
		const Maho::FVec2& LeftUv        = Lhs.UV0[Index];
		const Maho::FVec2& RightUv       = Rhs.UV0[Index];
		if (LeftPosition.X != RightPosition.X || LeftPosition.Y != RightPosition.Y
			|| LeftPosition.Z != RightPosition.Z || LeftNormal.X != RightNormal.X
			|| LeftNormal.Y != RightNormal.Y || LeftNormal.Z != RightNormal.Z
			|| LeftUv.X != RightUv.X || LeftUv.Y != RightUv.Y)
		{
			return false;
		}
	}
	return true;
}

/// @brief An EXTERNAL `IVertexFactory` -- declared and implemented by this EXECUTABLE, not by
///        `Render.dll` -- that only forwards to the built-in one.
///
/// It exists to prove the extension point is real: `RegisterVertexFactory` / `FindVertexFactory` /
/// `GetVertexFactoryCount` / `UnregisterVertexFactory` must accept a factory whose vtable lives in a
/// different module, resolve it by `TypeToken`, and forget it again without ever taking ownership
/// (the renderer stores a raw pointer, so a process that unregisters before unloading is safe).
class FTestCustomVertexFactory final : public Maho::IVertexFactory
{
public:
	explicit FTestCustomVertexFactory(const Maho::IVertexFactory& InInner) noexcept : Inner(&InInner) {}

	[[nodiscard]] const void* GetTypeId() const noexcept override
	{
		return Maho::TypeToken<FScene3DDemoCustomVertexFactoryTag>();
	}

	[[nodiscard]] std::string_view GetName() const noexcept override
	{
		return "Scene3DDemoCustomVertexFactory";
	}

	[[nodiscard]] bool SupportsGeometry(const Maho::FMeshGeometry& Geometry,
		Maho::EVertexFactoryPassType PassType) const noexcept override
	{
		return Inner->SupportsGeometry(Geometry, PassType);
	}

	[[nodiscard]] bool BuildInputLayout(const Maho::FMeshGeometry& Geometry,
		Maho::EVertexFactoryPassType PassType, Maho::FVertexInputLayout& OutLayout) const override
	{
		return Inner->BuildInputLayout(Geometry, PassType, OutLayout);
	}

	bool BindStreams(Maho::IRHICommandList& Commands, const Maho::FMeshGeometry& Geometry,
		Maho::EVertexFactoryPassType PassType) const override
	{
		return Inner->BindStreams(Commands, Geometry, PassType);
	}

private:
	const Maho::IVertexFactory* Inner = nullptr;
};

/// @brief Step 4.1.5 acceptance: multi-stream geometry + the extensible vertex factory contract.
///
/// Runs right after `Render->Initialize()`, so the built-in meshes and the built-in
/// `FLocalVertexFactory` are live and no frame has been recorded yet (a registration here therefore
/// cannot race a draw).
void VerifyVertexStreamAndFactoryContract(Maho::IRenderService& Render,
	Maho::IRenderKitService& Kit, FCheckTracker& Checks)
{
	const Maho::IVertexFactory* Default = Kit.GetLocalVertexFactory();
	Checks.Expect(Default != nullptr
			&& Default->GetTypeId() == Maho::TypeToken<Maho::FLocalVertexFactoryTag>()
			&& Default->GetName() == "LocalVertexFactory",
		"Step 4.1.5: RenderKit::GetLocalVertexFactory() is the standard FLocalVertexFactory");
	Checks.Expect(Render.FindVertexFactory(Maho::TypeToken<Maho::FLocalVertexFactoryTag>()) == Default,
		"Step 4.1.5: FindVertexFactory(TypeToken<FLocalVertexFactoryTag>()) resolves the default factory");
	Checks.Expect(Render.GetVertexFactoryCount() == 1,
		"Step 4.1.5: exactly one factory (the built-in) is registered before the extension test");

	const Maho::FMeshGeometry Cube = Render.GetMeshGeometry(0);
	Checks.Expect(Cube.IsValid() && Cube.StreamCount == 4 && Cube.ElementCount == 4,
		"Step 4.1.5: built-in mesh 0 is FOUR independent GPU streams (position/normal/tangent/uv0)");
	Checks.Expect(Cube.Streams[0].Stride == 12 && Cube.Streams[1].Stride == 12
			&& Cube.Streams[2].Stride == 16 && Cube.Streams[3].Stride == 8,
		"Step 4.1.5: stream strides are 12 / 12 / 16 / 8 bytes (SoA, nothing interleaved)");
	const Maho::FVertexStreamElement* CubeTangent =
		Cube.FindElement(Maho::EVertexAttributeType::Tangent);
	Checks.Expect(CubeTangent != nullptr && CubeTangent->Format == Maho::ERHIVertexFormat::Float4,
		"Step 4.1.5: built-in geometry carries a Float4 tangent element (xyz + handedness w)");

	Maho::FVertexInputLayout DefaultLayout;
	const bool bDefaultLayout =
		Default->BuildInputLayout(Cube, Maho::EVertexFactoryPassType::Default, DefaultLayout);
	bool bLocationsDense = bDefaultLayout && DefaultLayout.Attributes.size() == 4;
	for (std::size_t Index = 0; Index < DefaultLayout.Attributes.size(); ++Index)
	{
		bLocationsDense = bLocationsDense && DefaultLayout.Attributes[Index].Location == Index;
	}
	Checks.Expect(bDefaultLayout && DefaultLayout.Bindings.size() == 4 && bLocationsDense,
		"Step 4.1.5: Default builds 4 bindings + 4 attributes at location 0..3");

	Maho::FVertexInputLayout PositionOnlyLayout;
	const bool bPositionOnly = Default->BuildInputLayout(Cube,
		Maho::EVertexFactoryPassType::PositionOnly, PositionOnlyLayout);
	Checks.Expect(bPositionOnly && PositionOnlyLayout.Bindings.size() == 1
			&& PositionOnlyLayout.Attributes.size() == 1
			&& PositionOnlyLayout.Attributes.front().Location == 0
			&& PositionOnlyLayout.Attributes.front().Binding == 0
			&& PositionOnlyLayout.Bindings.front().Stride == 12
			&& PositionOnlyLayout.Bindings.front().Binding == 0,
		"Step 4.1.5: PositionOnly builds 1 binding / 1 attribute (location 0, stride 12 B) for a depth pass");

	FTestCustomVertexFactory CustomFactory(*Default);
	Checks.Expect(Render.RegisterVertexFactory(&CustomFactory),
		"Step 4.1.5: an EXTERNAL IVertexFactory (implemented by this executable) registers");
	Checks.Expect(Render.GetVertexFactoryCount() == 2
			&& Render.FindVertexFactory(Maho::TypeToken<FScene3DDemoCustomVertexFactoryTag>())
				== &CustomFactory,
		"Step 4.1.5: GetVertexFactoryCount() == 2 and the custom factory is found by its type token");
	Checks.Expect(!Render.RegisterVertexFactory(&CustomFactory),
		"Step 4.1.5: re-registering the same factory is rejected (no duplicate slot)");

	Maho::FVertexInputLayout CustomLayout;
	Checks.Expect(CustomFactory.BuildInputLayout(Cube, Maho::EVertexFactoryPassType::Default,
			CustomLayout)
			&& CustomLayout.Bindings.size() == 4 && CustomLayout.Attributes.size() == 4,
		"Step 4.1.5: the custom factory produces the same 4-stream layout (it forwards to the built-in)");
	Checks.Expect(Render.UnregisterVertexFactory(&CustomFactory),
		"Step 4.1.5: UnregisterVertexFactory removed the external factory");
	Checks.Expect(Render.GetVertexFactoryCount() == 1
			&& Render.FindVertexFactory(Maho::TypeToken<FScene3DDemoCustomVertexFactoryTag>()) == nullptr
			&& Kit.GetLocalVertexFactory() == Default,
		"Step 4.1.5: the built-in default survived the unregister (count back to 1)");
	Checks.Expect(!Render.UnregisterVertexFactory(&CustomFactory),
		"Step 4.1.5: unregistering twice is rejected instead of corrupting the registry");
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

/// @brief Reads a file into a string (used to verify the exported trace's contents).
[[nodiscard]] std::string ReadTextFile(const std::string& Path)
{
	std::ifstream File(Path, std::ios::binary);
	if (!File.is_open())
	{
		return {};
	}
	std::ostringstream Buffer;
	Buffer << File.rdbuf();
	return Buffer.str();
}

// ── Trace order verification (the anti-regression half of `--dump-trace`) ──────────────────────
//
// "The node names are all present" is a WEAK assertion: the render-order bug this demo guards against (a
// UI feature that contributes its passes before the 3D feature) still emits every node name — the UI
// composite merely samples an undrawn (clear-only) 3D target and the window shows UI over a blank
// picture. So the exported trace is parsed back into spans and the SUBMISSION ORDER inside each frame is
// asserted: `MeshFeature.DrawMeshes` must start strictly before `UIFeature.DrawUI`, which samples the
// image the 3D pass wrote.

/// @brief One execution span parsed out of the exported Chrome Trace document.
struct FTraceSpan
{
	std::string_view Name;    ///< Borrows the JSON text (the document outlives the span list).
	std::int64_t     StartUs = 0;
};

/// @brief Parses every `{"name":"...","ts":...}` object of an exported Chrome Trace document.
///
/// The exporter writes one object per line in a stable field order (`name`, `cat`, `ph`, `pid`, `tid`,
/// `ts`, `dur`), so a linear scan for those two fields is exact — and it keeps the demo free of a JSON
/// dependency it would otherwise drag into the executable's import table.
[[nodiscard]] std::vector<FTraceSpan> ParseTraceSpans(const std::string& Json)
{
	std::vector<FTraceSpan> Spans;
	std::size_t             Pos = 0;
	while (true)
	{
		const std::size_t NameKey = Json.find("\"name\":\"", Pos);
		if (NameKey == std::string::npos)
		{
			break;
		}
		const std::size_t NameBegin = NameKey + 8; // strlen("\"name\":\"")
		const std::size_t NameEnd   = Json.find('"', NameBegin);
		if (NameEnd == std::string::npos)
		{
			break;
		}
		const std::size_t TsKey = Json.find("\"ts\":", NameEnd);
		if (TsKey == std::string::npos)
		{
			break;
		}

		std::size_t  Cursor = TsKey + 5; // strlen("\"ts\":")
		std::int64_t Start  = 0;
		while (Cursor < Json.size() && Json[Cursor] >= '0' && Json[Cursor] <= '9')
		{
			Start = Start * 10 + static_cast<std::int64_t>(Json[Cursor] - '0');
			++Cursor;
		}

		Spans.push_back(FTraceSpan{ std::string_view(Json).substr(NameBegin, NameEnd - NameBegin), Start });
		Pos = Cursor;
	}
	return Spans;
}

/// @brief Per-frame verdict of "the 3D pass started strictly before this UI pass".
struct FFrameOrderResult
{
	/// @brief Frames that recorded BOTH the 3D pass and the UI pass (the only frames that can prove order).
	int FramesChecked = 0;
	/// @brief Of those, how many recorded the UI pass FIRST (`uiStart <= meshStart`): must be 0.
	int FramesViolating = 0;
	/// @brief Smallest `uiStart - meshStart` seen; negative means the order was inverted.
	std::int64_t TightestGapUs = 0;
};

/// @brief Splits the trace into PER-FRAME groups and checks the 3D-before-UI order inside each group.
///
/// A frame begins at its `Render.SceneClearPass` span (the first pass the renderer submits), and the host
/// frame loop is strictly sequential (each frame waits for its own submit before the next `BuildFrame`), so
/// every span of one frame lands between that marker and the next. Grouping this way is what makes the
/// assertion "same frame" instead of "somewhere in the run": a UI pass that ran first is caught in the
/// frame it ran first in, and a frame where one of the two passes is absent (a hot-unplugged feature)
/// simply contributes nothing instead of skewing a global earliest-vs-earliest comparison.
[[nodiscard]] FFrameOrderResult AnalyzeFrameOrder(const std::vector<FTraceSpan>& Spans,
	std::string_view UiPassName)
{
	// The 3D pass has TWO legal identities, and which one runs is a property of the pipeline the project
	// configured: `GPUDriven.Draw.0` when the NanoMesh + multi-draw path owns the frame (the default), and
	// `MeshFeature.DrawMeshes` on the classic per-object fallback. Asserting either one alone would make
	// this demo fail for a legitimate configuration, so both are accepted and the ORDER is what is tested.
	constexpr std::string_view K3DPassNames[] = { "GPUDriven.Draw.0", "MeshFeature.DrawMeshes" };
	constexpr std::string_view KFrameMarkerName = "Render.SceneClearPass";

	std::vector<const FTraceSpan*> Sorted;
	Sorted.reserve(Spans.size());
	for (const FTraceSpan& Span : Spans)
	{
		Sorted.push_back(&Span);
	}
	std::sort(Sorted.begin(), Sorted.end(),
		[](const FTraceSpan* Lhs, const FTraceSpan* Rhs) { return Lhs->StartUs < Rhs->StartUs; });

	FFrameOrderResult Result;
	bool              bInFrame  = false;
	std::int64_t      MeshStart = -1;
	std::int64_t      UiStart   = -1;

	const auto FlushFrame = [&Result, &bInFrame, &MeshStart, &UiStart]()
	{
		if (!bInFrame || MeshStart < 0 || UiStart < 0)
		{
			return;
		}
		++Result.FramesChecked;
		const std::int64_t Gap = UiStart - MeshStart;
		if (Result.FramesChecked == 1 || Gap < Result.TightestGapUs)
		{
			Result.TightestGapUs = Gap;
		}
		if (Gap <= 0)
		{
			++Result.FramesViolating;
		}
	};

	for (const FTraceSpan* Span : Sorted)
	{
		if (Span->Name == KFrameMarkerName)
		{
			FlushFrame();
			bInFrame  = true;
			MeshStart = -1;
			UiStart   = -1;
			continue;
		}
		if (!bInFrame)
		{
			continue;
		}
		bool bIs3DPass = false;
		for (const std::string_view Candidate : K3DPassNames)
		{
			if (Span->Name == Candidate)
			{
				bIs3DPass = true;
				break;
			}
		}
		if (bIs3DPass && MeshStart < 0)
		{
			MeshStart = Span->StartUs;
		}
		else if (Span->Name == UiPassName && UiStart < 0)
		{
			UiStart = Span->StartUs;
		}
	}
	FlushFrame();
	return Result;
}

/// @brief `true` when this run is expected to use the `NanoMesh + GPUDriven` pipeline (the default).
///
/// Mirrors `MeshFeature`'s own precedence — `MAHO_GPU_DRIVEN` first (`0` selects the classic path), then
/// the `r.GPUDriven.Instances` CVar (default `true`) — so the demo's assertions can verify WHICHEVER
/// renderer the operator asked for instead of hard-coding one and turning the A/B switch into a failure.
[[nodiscard]] bool ExpectGPUDrivenPipeline()
{
	char*  Value  = nullptr;
	size_t Length = 0;
	if (_dupenv_s(&Value, &Length, "MAHO_GPU_DRIVEN") == 0 && Value != nullptr)
	{
		const bool bDisabled = (Value[0] == '0' && Value[1] == '\0');
		free(Value);
		return !bDisabled;
	}

	const Maho::ICVarRegistry*    CVars = Maho::GetCVarRegistry();
	const Maho::IConsoleVariable* Var =
		(CVars != nullptr) ? CVars->Find("r.GPUDriven.Instances") : nullptr;
	return (Var == nullptr) || Var->GetBool();
}

/// @brief HSV -> linear RGB, used to give every object its own rainbow colour.
[[nodiscard]] Maho::FVec4 MakeRainbowColor(float HueDegrees, float Saturation, float Value) noexcept
{
	const float Hue     = std::fmod(HueDegrees, 360.0f) / 60.0f;
	const int   Sector  = static_cast<int>(Hue) % 6;
	const float Fraction = Hue - std::floor(Hue);

	const float P = Value * (1.0f - Saturation);
	const float Q = Value * (1.0f - Saturation * Fraction);
	const float T = Value * (1.0f - Saturation * (1.0f - Fraction));

	Maho::FVec3 Rgb{ Value, Value, Value };
	switch (Sector)
	{
	case 0:  Rgb = Maho::FVec3{ Value, T, P }; break;
	case 1:  Rgb = Maho::FVec3{ Q, Value, P }; break;
	case 2:  Rgb = Maho::FVec3{ P, Value, T }; break;
	case 3:  Rgb = Maho::FVec3{ P, Q, Value }; break;
	case 4:  Rgb = Maho::FVec3{ T, P, Value }; break;
	default: Rgb = Maho::FVec3{ Value, P, Q }; break;
	}
	return Maho::FVec4{ Rgb, 1.0f };
}

/// @brief Resolves `K` from the `Config` plugin's read-only `r.FramesInFlight` CVar.
///
/// `Engine/Runtime` no longer knows `Config` (Step 4.5), so the HOST is the layer that says where `K`
/// lives: this callback runs after the startup modules are installed -- i.e. after `Config` loaded its
/// INI and registered the CVar -- and before `FTaskSystem` is created. `r.FramesInFlight` therefore
/// stays the single source of truth exactly as it was before the decoupling.
[[nodiscard]] std::size_t ResolveFramesInFlightFromCVars()
{
	constexpr std::size_t KFallback = 2;

	Maho::ICVarRegistry* CVars = Maho::GetCVarRegistry();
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

[[nodiscard]] int ReadVSync(Maho::ICVarRegistry* CVars, int Fallback)
{
	if (CVars != nullptr)
	{
		if (Maho::IConsoleVariable* Variable = CVars->Find("r.VSync"))
		{
			return Variable->GetInt();
		}
	}
	return Fallback;
}

void WriteVSync(Maho::ICVarRegistry* CVars, int Value)
{
	if (CVars != nullptr)
	{
		if (Maho::IConsoleVariable* Variable = CVars->Find("r.VSync"))
		{
			(void)Variable->SetInt(Value);
		}
	}
}

/// @brief The whole gameplay simulation of this demo: a 15-line `IGameWorldSystem` that rotates / moves
///        every object through the fluent query, so the renderer proves the full ECS chain.
class FMotionSystem final : public Maho::IGameWorldSystem
{
public:
	[[nodiscard]] std::string_view GetName() const noexcept override
	{
		return "Scene3DDemo.Motion";
	}

	void RegisterTasks(Maho::FTaskSystem& Tasks, Maho::IGameWorld& World,
		const Maho::FFrameAdvance& Adv, double Dt) override
	{
		(void)Adv;
		const float Delta = static_cast<float>(Dt);
		(void)World.Query().WithAll<Maho::FTransformComponent, Maho::FVelocityComponent>()
			.ScheduleParallel(Tasks, "Motion.Integrate",
				[Delta](Maho::FTransformComponent& Transform, const Maho::FVelocityComponent& Velocity)
				{
					Transform.RotationEuler += Velocity.AngularVelocity * Delta;
					Transform.Position += Velocity.LinearVelocity * Delta;
				});
	}
};

} // namespace

int main(int Argc, char** Argv)
{
	FCheckTracker Checks;

	Maho::FCommandLine Preview;
	Preview.Parse(Argc, Argv);
	const bool        bHeadless     = Preview.GetBool("headless", false);
	const bool        bTestHotReload = Preview.GetBool("test-hotreload", false);
	const bool        bTestResize   = Preview.GetBool("test-resize", false);
	const std::string FeatureText   = Preview.Get("feature-level", "highend");
	const std::string TracePath     = Preview.Get("dump-trace", "");
	const int         RequestedObjects = Preview.GetInt("objects", KDefaultObjectCount);
	const Maho::ERHIFeatureLevel RequestedLevel = ParseFeatureLevel(FeatureText);

	Maho::FEngineConfig Config;
	// Deliberately scrambled install order of TWENTY-THREE anonymous plugins: `FModuleManager::InstallBatch`
	// must topologically sort it (`Asset` -> `Render` -> `RHI` -> `Platform` / `Log` / `Config` / `Name` /
	// `Paths`, `StandardAssets` -> `Asset`, `RenderKit` -> `Render` + `Asset` + `StandardAssets`,
	// `MeshFeature` -> `Render` + `SceneMirror`, `GameWorld` -> `ECS` + `Asset` + `StandardAssets`,
	// `SceneMirror` -> `GameWorld`, `UIFeature` -> `Render` + `UI` + `Platform` + `RHI` + `Log`,
	// `GPUDriven` -> `Render` + `RHI`, `NanoMesh` -> (pure CPU: nothing), the
	// B2 pair `Archive` -> `Reflect` -> `Log`, and the B5 pair `Transaction` / `FileWatch` -> `Log`).
	// `VFS` / `Reflect` / `Archive` / `Transaction` / `FileWatch` sit at the head of the list on purpose:
	// they are the foundation plugins (B1 / B2 / B5), they depend on nothing but `Log`, and every other
	// module must keep working with them installed (the whole point of adding them here is a
	// zero-regression proof, not a new hard dependency -- `StandardAssets` / `GameWorld` only PROBE the
	// reflection registry at run time, and `InstallBatch` is what guarantees `Reflect` starts before both
	// of them: `Reflect` needs only `Log` while `StandardAssets` needs `Asset` -> `Paths` + `Name` + `Log`).
	Config.StartupModules = { "Reflect", "Archive", "Transaction", "FileWatch", "VFS", "MeshFeature",
		"UIFeature", "RenderKit", "StandardAssets", "Asset", "Render", "SceneMirror", "GameWorld", "ECS",
		"Platform", "Log", "Config", "Name", "Paths", "RHI", "UI",
		// The DEFAULT 3D pipeline: `GPUDriven` owns the cull + multi-draw and `NanoMesh` cooks the
		// Cluster-LOD assets the multi-draw consumes. Neither is a build-order dependency of `MeshFeature`
		// (they are resolved anonymously at run time), which is exactly what the scrambled order proves.
		"NanoMesh", "GPUDriven" };
	Config.ResolveFramesInFlight = [](Maho::FEngineRuntime&) { return ResolveFramesInFlightFromCVars(); };
	Config.MaxFrames         = 0;     // `--frames=N` is parsed by FEngineRuntime itself
	Config.bEnableShadowCopy = true;  // keeps MeshFeature.dll unlocked so F5 can unload/reload it live

	Maho::FEngineRuntime Runtime;
	if (!Runtime.Initialize(Argc, Argv, Config))
	{
		std::fprintf(stderr, "[FAIL] FEngineRuntime initialization failed\n");
		return 1;
	}

	Maho::IPlatform*     Platform    = Maho::GetPlatform();
	Maho::IConfig*       ConfigReader = Maho::GetConfig();
	Maho::ICVarRegistry* CVars       = Maho::GetCVarRegistry();
	Maho::IRHI*          RHI         = Maho::GetRHI();
	Maho::IGameWorld*    World       = Maho::GetGameWorld();
	Maho::ISceneMirror*  Mirror      = Maho::GetSceneMirror();
	Maho::IRenderService* Render     = Maho::GetRenderService();
	Maho::IRenderKitService* Kit     = Maho::GetRenderKit();
	Maho::IAssetService* Asset       = Maho::GetAssetService();
	Maho::IUIService*    UI          = Maho::GetUIService();
	Maho::IUIFeatureService* UIFeature = Maho::GetUIFeatureService();
	Maho::IGPUDrivenService* Driven  = Maho::GetGPUDriven();
	Maho::INanoMeshService*  Nano    = Maho::GetNanoMesh();
	Maho::FTaskSystem*   Tasks       = Runtime.GetTaskSystem();
	Maho::FWorkerPool*   Pool        = Runtime.GetWorkerPool();
	Maho::FFrameClock*   Clock       = &Runtime.GetClock();

	Checks.Expect(Platform != nullptr, "IPlatform service resolved anonymously");
	Checks.Expect(ConfigReader != nullptr, "IConfig service resolved anonymously");
	Checks.Expect(CVars != nullptr, "ICVarRegistry service resolved anonymously");
	Checks.Expect(RHI != nullptr, "IRHI service resolved anonymously");
	Checks.Expect(World != nullptr, "IGameWorld service resolved anonymously (ECS + GameWorld)");
	Checks.Expect(Mirror != nullptr, "ISceneMirror service resolved anonymously");
	Checks.Expect(Render != nullptr, "IRenderService resolved anonymously");
	Checks.Expect(Kit != nullptr, "IRenderKitService resolved anonymously (RenderKit.dll)");
	Checks.Expect(Asset != nullptr, "IAssetService service resolved anonymously");
	Checks.Expect(UI != nullptr, "IUIService resolved anonymously (UI.dll)");
	Checks.Expect(UIFeature != nullptr, "IUIFeatureService resolved anonymously (UIFeature.dll)");
	Checks.Expect(Driven != nullptr, "IGPUDrivenService resolved anonymously (GPUDriven.dll)");
	Checks.Expect(Nano != nullptr, "INanoMeshService resolved anonymously (NanoMesh.dll)");
	// Resolved AFTER `Runtime.Initialize`: `MeshFeature::Startup` registers `r.GPUDriven.Instances` during
	// the install batch, so this is the first moment the CVar (and therefore the expectation) exists.
	const bool bExpectGPUDriven = ExpectGPUDrivenPipeline();
	Checks.Expect(Tasks != nullptr && Pool != nullptr, "host task system / worker pool present");
	if (Platform == nullptr || RHI == nullptr || World == nullptr || Mirror == nullptr
		|| Render == nullptr || Kit == nullptr || Asset == nullptr || UI == nullptr
		|| UIFeature == nullptr || Driven == nullptr || Nano == nullptr || Tasks == nullptr
		|| Pool == nullptr)
	{
		std::printf("[Scene3DDemo] bootstrap failure; aborting\n");
		Runtime.Shutdown();
		return 1;
	}

	Checks.Expect(Runtime.GetModules().IsInstalled("MeshFeature"),
		"MeshFeature.dll installed by the batch (topological sort accepted the scrambled order)");
	Checks.Expect(Runtime.GetModules().IsInstalled("Render"), "Render.dll installed by the batch");
	Checks.Expect(Runtime.GetModules().IsInstalled("RenderKit")
			&& Runtime.GetModules().IsInstalled("StandardAssets"),
		"RenderKit.dll + StandardAssets.dll installed by the batch (the project-side layer)");
	Checks.Expect(Runtime.GetModules().IsInstalled("Asset"),
		"Asset.dll installed by the batch (after Render / RHI, resolved from the scrambled list)");
	Checks.Expect(Runtime.GetModules().IsInstalled("UI") && Runtime.GetModules().IsInstalled("UIFeature"),
		"UI.dll + UIFeature.dll installed by the same scrambled batch (UIFeature sorted after Render/UI)");
	Checks.Expect(Runtime.GetModules().InstalledCount() == 23,
		"all twenty-three anonymous plugins are installed (ECS + GameWorld + the B1 VFS + the B2 "
		"Reflect/Archive pair + the B5 Transaction/FileWatch pair + the NanoMesh/GPUDriven 3D pair)");
	Checks.Expect(Runtime.GetModules().IsInstalled("NanoMesh")
			&& Runtime.GetModules().IsInstalled("GPUDriven"),
		"NanoMesh.dll + GPUDriven.dll installed by the same scrambled batch (the default 3D pipeline)");
	Checks.Expect(Runtime.GetModules().IsInstalled("Reflect")
			&& Runtime.GetModules().IsInstalled("Archive"),
		"Reflect.dll + Archive.dll installed by the same scrambled batch (Archive sorted after Reflect)");
	Checks.Expect(Runtime.GetModules().IsInstalled("Transaction")
			&& Runtime.GetModules().IsInstalled("FileWatch"),
		"Transaction.dll + FileWatch.dll installed by the same scrambled batch (the B5 foundation pair)");

	// ── Window ────────────────────────────────────────────────────────────────────────────
	Maho::FWindowDesc WindowDesc{};
	WindowDesc.Title  = "Maho M2 Step2.3 Scene3DDemo";
	WindowDesc.Width  = 960;
	WindowDesc.Height = 540;

	// The demo owns `Config/Scene3DDemo.ini` so the other samples' DefaultEngine.ini cannot rewrite it.
	if (Maho::IPaths* Paths = Maho::GetPaths())
	{
		const std::filesystem::path DemoIni =
			Paths->GetExecutableDir() / "Config" / "Scene3DDemo.ini";
		std::error_code ErrorCode;
		if (std::filesystem::exists(DemoIni, ErrorCode) && !ErrorCode)
		{
			Checks.Expect(ConfigReader->LoadFile(DemoIni), "Config/Scene3DDemo.ini loaded");
		}
	}

	WindowDesc.Title  = ConfigReader->GetString("Window", "Title", WindowDesc.Title);
	WindowDesc.Width  = static_cast<std::uint32_t>(
		(std::max)(1, ConfigReader->GetInt("Window", "Width", static_cast<int>(WindowDesc.Width))));
	WindowDesc.Height = static_cast<std::uint32_t>(
		(std::max)(1, ConfigReader->GetInt("Window", "Height", static_cast<int>(WindowDesc.Height))));
	WindowDesc.bHeadless  = bHeadless;
	WindowDesc.bResizable = true;
	// Step 4.5: the host opens its own window -- `Engine/Runtime` has no window concept any more.
	Checks.Expect(Platform->CreateWindow(WindowDesc), "Platform window created");

	// `--feature-level` must be in effect BEFORE the device is created.
	if (Maho::IConsoleVariable* LevelVariable = CVars->Find("r.RHI.MaxFeatureLevel"))
	{
		Checks.Expect(LevelVariable->SetString(FeatureText),
			"r.RHI.MaxFeatureLevel accepted the CLI value");
	}
	else
	{
		Checks.Expect(false, "r.RHI.MaxFeatureLevel CVar registered by the RHI plugin");
	}

	// ── Device ───────────────────────────────────────────────────────────────────────────
	const std::size_t FramesInFlight = Tasks->FramesInFlight();
	const std::size_t WorkerSlots    = Pool->GetParallelSlotCount();
	Checks.Expect(FramesInFlight >= 1 && FramesInFlight <= 16,
		"single-sourced K (r.FramesInFlight) is in range");
	Checks.Expect(WorkerSlots >= 2, "worker pool exposes at least two recording slots");
	Checks.Expect(RHI->InitializeForPlatform(FramesInFlight, WorkerSlots),
		"IRHI::InitializeForPlatform succeeded");
	if (!RHI->IsInitialized())
	{
		std::printf("[Scene3DDemo] device initialization failure; aborting\n");
		Runtime.Shutdown();
		return 1;
	}

	const Maho::ERHIFeatureLevel EffectiveLevel = RHI->GetFeatureLevel();
	Checks.Expect(EffectiveLevel == RequestedLevel,
		"effective feature level equals the requested ceiling");

	// ── Renderer ─────────────────────────────────────────────────────────────────────────
	Checks.Expect(Render->Initialize(*Pool, FramesInFlight), "IRenderService::Initialize succeeded");
	Checks.Expect(Render->IsInitialized(), "renderer reports initialized");
	// The project-side kit comes up AFTER the renderer and BEFORE the first frame: it registers the
	// standard vertex factory, uploads the three built-in meshes and the `Setup`-stage feature.
	Checks.Expect(Kit->Initialize(), "IRenderKitService::Initialize succeeded");
	Checks.Expect(Kit->IsInitialized(), "render kit reports initialized");
	Checks.Expect(Render->GetFramesInFlight() == FramesInFlight,
		"renderer adopted the host's single-sourced K");
	Checks.Expect(Render->GetFeatureCount() == 4,
		"MeshFeature + UIFeature + GPUDriven registered before Initialize, then RenderKit added the "
		"Setup stage");
	// How many PSOs exist at this instant is now a property of the pipeline: `GPUDriven` compiles its cull
	// and scatter kernels during `Initialize` (which `MeshFeature::InitializeResources` triggers), the UI
	// feature builds its pipeline at the same point, and `MeshFeature`'s own 3D pair is only built when
	// the classic fallback actually draws. The assertion is therefore a LOWER bound, not a magic number.
	Checks.Expect(Render->GetCachedPipelineCount() >= 1,
		"at least the compute / UI pipelines exist before frame 1 (the draw variants are built lazily)");
	if (!Render->IsInitialized())
	{
		std::printf("[Scene3DDemo] renderer initialization failure; aborting\n");
		Runtime.Shutdown();
		return 1;
	}

	// ── Step 4.1.5: multi-stream geometry + the extensible vertex factory ────────────────
	VerifyVertexStreamAndFactoryContract(*Render, *Kit, Checks);

	// ── Declarative UI: one HUD overlay view, translated by a single-context game UI renderer ──
	//
	// The demo NEVER calls ImGui: it declares a tree, drains events and lets `UIFeature.dll` translate.
	Maho::FUIViewDesc HudDesc;
	HudDesc.Id            = "Scene3D.HUD";
	HudDesc.Title         = "Maho HUD";
	HudDesc.RenderScope   = "Game";
	HudDesc.Ownership     = Maho::EUIOwnership::SameThread;
	HudDesc.bVisible      = true;
	HudDesc.bOverlay      = true; // borderless translucent HUD
	HudDesc.bClosable     = false;
	HudDesc.DefaultPosX   = 16.0f;
	HudDesc.DefaultPosY   = 16.0f;
	HudDesc.DefaultWidth  = 400.0f;
	HudDesc.DefaultHeight = 430.0f;

	Checks.Expect(UI->RegisterView(HudDesc), "UI: the Scene3D.HUD overlay view was registered");
	Checks.Expect(UI->GetViewCount() == 1, "UI: exactly one view is registered");

	// The translator's scope must match the view's, or the HUD would never be translated.
	UIFeature->SetRenderScope("Game");
	Checks.Expect(UIFeature->GetRenderScope() == "Game",
		"IUIFeatureService: the render scope was applied verbatim");
	// Both capture queries must be answerable at any time (the demo drives the game camera off them).
	(void)UIFeature->WantCaptureMouse();
	(void)UIFeature->WantCaptureKeyboard();
	Checks.Expect(!UIFeature->WantCaptureKeyboard(),
		"IUIFeatureService: an overlay HUD holds no keyboard focus, so the game keeps its input");
	// The renderer-side feature owns the raw `IPlatform` stream, keeps the ONE GUI context and draws the
	// game UI into `GameCompositeColor` while sampling `Scene3DColor`: the whole "3D RT -> game UI RT"
	// step of the pipeline, with no editor host and no docking anywhere in the process.
	Checks.Expect(UIFeature->GetTheme() == Maho::EUIThemeType::Default,
		"IUIFeatureService: a game process keeps the neutral (stock dark) palette");

	// ── Assets (M3.5): generic pure-CPU asset pipeline + the renderer's GPU mirrors ────────
	//
	// `Asset.dll` knows NOTHING about the device: it owns the decoded CPU payload and the catalog. The
	// GPU mirror belongs to the RENDERER (`RenderKit->ResolveTextureAsset` / `ResolveMeshAsset`), which
	// uploads once per asset and then calls `ReleasePayload`, so the CPU bulk is gone the moment the
	// device owns a copy. This demo exercises the whole chain: a procedural checkerboard registered in
	// memory, plus a REAL PNG and a REAL OBJ that the ASSET PLUGIN itself writes
	// (`ExportAsync<FTexture2DAsset>` -> WIC, `ExportAsync<FStaticMeshAsset>` -> OBJ writer) and reads
	// back (`ImportAsync<T>`), and that the renderer then turns into drawn GPU objects.
	Checks.Expect(Asset->Initialize(), "IAssetService::Initialize started the AssetIO thread");

	const Maho::FAssetHandle CheckerAsset = Asset->RegisterAsset("procedural://DemoChecker",
		Maho::MakeCheckerTextureAsset(256, 256, 32));
	Checks.Expect(CheckerAsset.IsValid()
			&& Asset->GetState(CheckerAsset) == Maho::EAssetLoadState::Ready,
		"procedural checkerboard registered synchronously (Ready, no IO thread involved)");
	Checks.Expect(Asset->Get<Maho::FTexture2DAsset>(CheckerAsset) != nullptr,
		"the registered checkerboard exposes its typed CPU payload through Get<T>");

	const Maho::FRHITextureHandle CheckerTexture = Kit->ResolveTextureAsset(CheckerAsset);
	Checks.Expect(CheckerTexture.IsValid(),
		"RenderKit::ResolveTextureAsset uploaded the checkerboard GPU mirror");
	Checks.Expect(Asset->Get<Maho::FTexture2DAsset>(CheckerAsset) == nullptr,
		"the checkerboard's CPU payload was released once the GPU mirror existed (memory win)");
	Checks.Expect(Kit->ResolveTextureAsset(CheckerAsset) == CheckerTexture,
		"a second ResolveTextureAsset is an O(1) cache hit (one mirror per asset handle)");

	std::filesystem::path TempPng;
	std::filesystem::path TempObj;
	{
		// The executable's own `Saved/` tree: a directory this process provably may write (the plugins are
		// loaded from next to it), unlike `%TEMP%`, which some sandboxes hand out as a read-only or 8.3
		// short path.
		std::error_code ErrorCode;
		std::filesystem::path Base = std::filesystem::path(".") / "Saved" / "AssetTest";
		if (Maho::IPaths* Paths = Maho::GetPaths())
		{
			Base = Paths->GetExecutableDir() / "Saved" / "AssetTest";
		}
		std::filesystem::create_directories(Base, ErrorCode);
		Checks.Expect(!ErrorCode && std::filesystem::is_directory(Base, ErrorCode),
			"the temporary asset directory (Saved/AssetTest) exists");

		TempPng = Base / "Maho_M35_Test.png";
		TempObj = Base / "Maho_M35_Test.obj";
	}

	// The service resolves virtual paths through `IPaths`, which reads them as UTF-8; `u8string()` is the
	// one conversion that survives a non-ASCII executable path (`...\中文目录\...`) end to end.
	const auto ToUtf8 = [](const std::filesystem::path& Path)
	{
		const std::u8string Utf8 = Path.u8string();
		return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
	};

	// The source values are pure CPU: a gradient texture (a distinct value in nearly every texel, so the
	// round trip is a real pixel comparison) and a 5-vertex pyramid whose index list visits its vertices
	// in ascending order (so the OBJ round trip preserves the vertex array exactly).
	const Maho::FTexture2DAsset  SourceTexture = Maho::MakeGradientTextureAsset(64, 64);
	const Maho::FStaticMeshAsset SourceMesh    = Maho::MakePyramidMeshAsset();

	const Maho::FAssetExportHandle PngExport =
		Asset->ExportAsync<Maho::FTexture2DAsset>(ToUtf8(TempPng), SourceTexture);
	const Maho::FAssetExportHandle ObjExport =
		Asset->ExportAsync<Maho::FStaticMeshAsset>(ToUtf8(TempObj), SourceMesh);
	Checks.Expect(PngExport.IsValid() && ObjExport.IsValid(),
		"ExportAsync<FTexture2DAsset> / ExportAsync<FStaticMeshAsset> queued both files");
	Asset->WaitForAll();
	Checks.Expect(Asset->GetExportState(PngExport) == Maho::EAssetExportState::Succeeded
			&& Asset->GetExportState(ObjExport) == Maho::EAssetExportState::Succeeded,
		"both exports finished (real PNG through WIC, real OBJ through the OBJ writer)");
	Checks.Expect(std::filesystem::exists(TempPng) && std::filesystem::exists(TempObj),
		"both exported files exist on disk");

	// ONE template call per file: the codec runs on the `AssetIO` thread and the caller only holds a
	// value handle. Nothing here knows that PNG or OBJ exist.
	const Maho::FAssetHandle PngAsset  = Asset->ImportAsync<Maho::FTexture2DAsset>(ToUtf8(TempPng));
	const Maho::FAssetHandle MeshAsset = Asset->ImportAsync<Maho::FStaticMeshAsset>(ToUtf8(TempObj));
	Checks.Expect(PngAsset.IsValid() && MeshAsset.IsValid(),
		"ImportAsync<T> returned live handles for both files");
	Checks.Expect(Asset->ImportAsync<Maho::FTexture2DAsset>(ToUtf8(TempPng)) == PngAsset,
		"ImportAsync<T> is idempotent per resolved (path, type) pair (same handle, no second decode)");
	Checks.Expect(Asset->GetState(PngAsset) == Maho::EAssetLoadState::Loading
			|| Asset->GetState(PngAsset) == Maho::EAssetLoadState::Ready,
		"the PNG import starts in a non-failed state (async decode queued on the AssetIO thread)");
	Checks.Expect(Asset->Get<Maho::FStaticMeshAsset>(PngAsset) == nullptr,
		"a wrong-type Get<T> is rejected by the type token (no cast, no aliasing)");

	// A disposable asset released at the end, so `ReleaseAsset` is covered without ever unbinding a
	// texture that a recorded frame still references.
	const Maho::FAssetHandle DisposableAsset = Asset->RegisterAsset("procedural://Disposable",
		Maho::MakeCheckerTextureAsset(32, 32, 8));
	Checks.Expect(DisposableAsset.IsValid(),
		"a second procedural texture was registered for the release test");

	// ── Scene (every entity is created in ONE archetype write) ───────────────────────────
	Maho::FTransformComponent CameraTransform{};
	CameraTransform.Position = Maho::FVec3{ 0.0f, 8.0f, 18.0f };

	Maho::FCameraComponent Camera{};
	Camera.Target      = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	Camera.Up          = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
	Camera.FovYRadians = 60.0f * Maho::KDegToRad;
	Camera.NearZ       = 0.1f;
	Camera.FarZ        = 500.0f;
	Camera.bPrimary    = true;

	const Maho::FEntity CameraEntity = World->CreateEntity<Maho::FTransformComponent,
		Maho::FCameraComponent>(CameraTransform, Camera);
	Checks.Expect(CameraEntity.IsValid()
			&& World->HasComponent<Maho::FTransformComponent>(CameraEntity)
			&& World->HasComponent<Maho::FCameraComponent>(CameraEntity),
		"camera entity created in ONE archetype write (transform + camera)");

	Maho::FTransformComponent GroundTransform{};
	GroundTransform.Position = Maho::FVec3{ 0.0f, -2.5f, 0.0f };
	GroundTransform.Scale    = Maho::FVec3{ 24.0f, 1.0f, 24.0f };

	Maho::FMeshRenderComponent GroundMesh{};
	GroundMesh.MeshId    = static_cast<std::uint32_t>(Maho::EBuiltinMesh::Plane);
	GroundMesh.BaseColor = Maho::FVec4{ 0.34f, 0.36f, 0.42f, 1.0f };
	// The checkerboard is what makes the sampled-texture path visible on screen every frame.
	GroundMesh.AlbedoTexture = CheckerTexture;

	const Maho::FEntity GroundEntity = World->CreateEntity<Maho::FTransformComponent,
		Maho::FMeshRenderComponent>(GroundTransform, GroundMesh);
	Checks.Expect(GroundEntity.IsValid(), "ground plane created in ONE archetype write");

	const int ObjectCount = (std::max)(1, (std::min)(RequestedObjects, 4096));
	bool bObjectsCreated = true;
	for (int Index = 0; Index < ObjectCount; ++Index)
	{
		const int Columns = 20;
		const int Column  = Index % Columns;
		const int Row     = Index / Columns;

		Maho::FTransformComponent Transform{};
		Transform.Position = Maho::FVec3{
			(static_cast<float>(Column) - 0.5f * static_cast<float>(Columns - 1)) * 1.7f,
			0.5f + 0.85f * static_cast<float>(Index % 5),
			(static_cast<float>(Row) - 4.5f) * 1.7f,
		};
		Transform.RotationEuler = Maho::FVec3{ 0.0f, static_cast<float>(Index) * 0.21f, 0.0f };
		Transform.Scale         = Maho::FVec3{ 1.0f, 1.0f, 1.0f };

		Maho::FVelocityComponent Velocity{};
		Velocity.AngularVelocity = Maho::FVec3{ 0.35f * static_cast<float>((Index % 3) + 1),
			0.55f * static_cast<float>((Index % 5) + 1), 0.22f * static_cast<float>((Index % 7) + 1) };

		Maho::FMeshRenderComponent Mesh{};
		Mesh.MeshId    = static_cast<std::uint32_t>((Index % 3 == 0) ? Maho::EBuiltinMesh::Sphere
																   : Maho::EBuiltinMesh::Cube);
		Mesh.BaseColor = MakeRainbowColor(static_cast<float>(Index) * 7.3f, 0.72f, 0.95f);
		Mesh.bVisible  = true;
		// Half of the objects sample the procedural checkerboard; the other half keep the invalid handle,
		// which is exactly the "1x1 white fallback" compatibility path of the pre-Step-3.1 renderer.
		if (Index % 2 == 0)
		{
			Mesh.AlbedoTexture = CheckerTexture;
		}
		// Every ~17th object is translucent, so the alpha-blended pipeline (`bAlphaBlend = true`) is
		// really drawn, not merely created.
		if (Index % 17 == 0)
		{
			Mesh.BaseColor.W = 0.55f;
		}

		const Maho::FEntity Entity = World->CreateEntity<Maho::FTransformComponent,
			Maho::FVelocityComponent, Maho::FMeshRenderComponent>(Transform, Velocity, Mesh);
		bObjectsCreated = bObjectsCreated && Entity.IsValid();
	}

	Checks.Expect(bObjectsCreated
			&& World->GetEntityCount() == static_cast<std::size_t>(ObjectCount) + 2u,
		"scene built (camera + ground + dynamic objects)");
	Checks.Expect(World->GetArchetypeCount() == 3,
		"three archetypes (camera / ground / moving mesh) hold the whole scene");
	Checks.Expect(World->GetChunkCount() >= 3,
		"the scene spans several 16 KB chunks (camera + ground + dynamic objects)");

	// ── The 15-line gameplay system: fluent query -> parallel chunk tasks ──────────────
	FMotionSystem MotionSystem;
	Checks.Expect(World->RegisterSystem(&MotionSystem) && World->GetSystemCount() == 2,
		"FMotionSystem registered next to SceneMirror's PostSimulation publish system");

	// ── Frame loop ───────────────────────────────────────────────────────────────────────
	const std::uint64_t MaxFrames = Runtime.GetMaxFrames();

#if MAHO_WITH_TRACE
	const bool bTraceRequested = !TracePath.empty();
	if (bTraceRequested)
	{
		Maho::GetTaskTrace().SetEnabled(true);
	}
#endif

	std::uint64_t FrameCount        = 0;
	std::uint64_t InputCursor       = 0;
	std::uint64_t SnapshotMaxCount  = 0;
	std::uint64_t ReloadCount       = 0;
	bool          bSnapshotSeen     = false;
	bool          bResizeVerified   = false;
	bool          bMinimizedVerified = false;
	bool          bExtentInvariantChecked = false;
	bool          bHotReloadVerified = false;

	// Step 3.1: async asset state, tracked across frames (see the pump below).
	bool                     bAssetLoadsVerified = false;
	bool                     bObjEntityCreated   = false;
	bool                     bObjDrawnSeen       = false;
	Maho::FRHITextureHandle  LoadedTexture{};
	std::uint32_t            LoadedMeshId = Maho::KInvalidMeshId;
	Maho::FEntity            ObjEntity{};

	// Step 3.2: declarative UI observations, tracked across frames.
	std::size_t   UIHudNodeCount        = 0;
	std::uint64_t UIEventCount          = 0;
	std::uint64_t UIViewportResizeCount = 0;
	float         UIViewportWidth       = 0.0f;
	float         UIViewportHeight      = 0.0f;
	bool          bUIHotReloadVerified  = false;

	std::vector<Maho::FInputFrame> InputFrames;

	while (!Runtime.IsExitRequested())
	{
		Clock->Tick();
		const std::uint64_t    Frame = Clock->GetFrameNumber();
		const Maho::FFrameAdvance Adv = Tasks->Advance(Frame);

		Platform->PollEvents(Frame);
		if (Platform->ShouldClose())
		{
			break;
		}

		// ── Input: WASD/QE camera, V vsync, F5 feature hot swap, ESC exit ──────────────────
		float MoveForward = 0.0f;
		float MoveRight   = 0.0f;
		float MoveUp      = 0.0f;
		// The NEWEST client area this frame's input asked for (`0x0` while minimized). The events are only
		// SCANNED here; the swapchain is rebuilt at most ONCE per frame, below (a drag publishes hundreds
		// of `WM_SIZE`, and every rebuild is a `vkDeviceWaitIdle` + full swapchain teardown).
		// `bResizeEventSeen` tells "no resize this frame" apart from "the window was MINIMIZED": 0x0 is a
		// legitimate request (it releases the swapchain).
		std::uint32_t LatestResizeWidth  = 0;
		std::uint32_t LatestResizeHeight = 0;
		bool          bResizeEventSeen   = false;
		InputFrames.clear();
		Platform->ReadInputFrames(InputCursor, InputFrames);
		for (const Maho::FInputFrame& InputFrame : InputFrames)
		{
			for (const Maho::FInputEvent& Event : InputFrame.Events)
			{
				if (Event.Type == Maho::EInputEventType::WindowResize)
				{
					// Interactive window resize: the OS message is not a swapchain rebuild, so the renderer
					// would keep rendering into (and presenting) the old extent forever. The platform
					// publishes the CLIENT area in `X` / `Y` (0x0 while minimized).
					bResizeEventSeen   = true;
					LatestResizeWidth  = static_cast<std::uint32_t>((std::max)(0.0f, Event.X));
					LatestResizeHeight = static_cast<std::uint32_t>((std::max)(0.0f, Event.Y));
					continue;
				}
				if (Event.Type != Maho::EInputEventType::KeyDown)
				{
					continue;
				}
				switch (Event.KeyCode)
				{
				case KVkEscape: Runtime.RequestExit(); break;
				case KVkKeyW:   MoveForward += 1.0f; break;
				case KVkKeyS:   MoveForward -= 1.0f; break;
				case KVkKeyD:   MoveRight += 1.0f; break;
				case KVkKeyA:   MoveRight -= 1.0f; break;
				case KVkKeyE:   MoveUp += 1.0f; break;
				case KVkKeyQ:   MoveUp -= 1.0f; break;
				case KVkKeyV:
					WriteVSync(CVars, ReadVSync(CVars, 1) != 0 ? 0 : 1);
					break;
				case KVkF5:
				{
					// Runtime hot swap from the keyboard, mirroring `--test-hotreload`.
					Tasks->Wait();
					if (Runtime.GetModules().IsInstalled("MeshFeature"))
					{
						(void)Runtime.GetModules().Uninstall("MeshFeature");
					}
					else
					{
						(void)Runtime.GetModules().Install("MeshFeature");
					}
					++ReloadCount;
					break;
				}
				default: break;
				}
			}
		}

		// ── AT MOST ONE swapchain rebuild per frame, always at the newest size ─────────────
		if (!RHI->IsHeadless() && bResizeEventSeen)
		{
			const Maho::FRHIExtent2D Current = RHI->GetSwapchainExtent();
			if (Current.Width != LatestResizeWidth || Current.Height != LatestResizeHeight)
			{
				// A rebuild request, not a command: the RHI clamps it into the surface's legal window and
				// releases the swapchain for a 0x0 (minimized) request.
				(void)RHI->Resize(LatestResizeWidth, LatestResizeHeight);
			}
		}

		if (MoveForward != 0.0f || MoveRight != 0.0f || MoveUp != 0.0f)
		{
			if (Maho::FTransformComponent* CameraPose = World->GetComponent<Maho::FTransformComponent>(CameraEntity))
			{
				const float Dt     = static_cast<float>(Clock->GetDeltaTime());
				const float Scaled = KCameraMoveSpeed * ((Dt > 0.0f) ? Dt : 0.016f);
				CameraPose->Position.X += MoveRight * Scaled;
				CameraPose->Position.Y += MoveUp * Scaled;
				CameraPose->Position.Z += MoveForward * Scaled;
			}
		}

		// ── Scripted window lifecycle (automated regression) ──────────────────────────────
		if (bTestResize && !RHI->IsHeadless())
		{
			if (Frame == 10)
			{
				Checks.Expect(RHI->Resize(0, 0), "Resize(0,0) released the swapchain (minimized)");
				Checks.Expect(RHI->GetSwapchainExtent().Width == 0
						&& RHI->GetSwapchainExtent().Height == 0,
					"minimized swapchain reports a 0x0 extent");
			}
			else if (Frame == 11 && !bMinimizedVerified)
			{
				bMinimizedVerified = true;
				const Maho::FRHIExtent2D Retained = Kit->GetRenderExtent();
				Checks.Expect(Retained.Width > 0 && Retained.Height > 0,
					"a minimized window keeps rendering into the retained off-screen targets");
			}
			else if (Frame == 13)
			{
				Checks.Expect(RHI->Resize(800, 450), "Resize(800,450) rebuilt the swapchain");
			}
			else if (Frame == 14 && !bResizeVerified)
			{
				bResizeVerified = true;
				const Maho::FRHIExtent2D SwapchainExtent = RHI->GetSwapchainExtent();
				const Maho::FRHIExtent2D RenderExtent    = Kit->GetRenderExtent();
				Checks.Expect(SwapchainExtent.Width > 0 && SwapchainExtent.Height > 0,
					"restored swapchain reports a live extent again");
				// A Win32 surface pins `currentExtent` to the window's client area, so the requested
				// 800x450 is clamped by the surface capabilities: the invariant that must hold is that
				// the off-screen targets equal the LIVE swapchain extent (which is what triggers the
				// rebuild whenever the extent really changes).
				Checks.Expect(RenderExtent.Width == SwapchainExtent.Width
						&& RenderExtent.Height == SwapchainExtent.Height,
					"off-screen targets follow the live swapchain extent after the restore");
			}
		}

		// The target-follow invariant, re-checked on EVERY windowed frame (a mismatch here is exactly
		// the class of bug that produces a stretched / clipped 3D image after a real window resize).
		// A frame that FORWARDED a resize is excluded: the swapchain was just rebuilt, so the off-screen
		// targets legitimately finish one build behind and follow on the next frame.
		if (!RHI->IsHeadless() && !bExtentInvariantChecked && !bResizeEventSeen)
		{
			const Maho::FRHIExtent2D SwapchainExtent = RHI->GetSwapchainExtent();
			if (SwapchainExtent.Width > 0 && SwapchainExtent.Height > 0)
			{
				const Maho::FRHIExtent2D RenderExtent = Kit->GetRenderExtent();
				bExtentInvariantChecked = true;
				Checks.Expect(RenderExtent.Width == SwapchainExtent.Width
						&& RenderExtent.Height == SwapchainExtent.Height,
					"render targets match the live swapchain extent on a normal frame");
			}
		}

		// ── Real frame: ECS simulation + immutable snapshot + flat RDG + GPU submit ────────
		//
		// The asset pump runs at the frame boundary BEFORE the frame is built: imports land on the
		// AssetIO thread asynchronously, and this is the one place that publishes their payload, so no
		// GPU object can ever change while a recorded frame still samples it.
		Asset->PumpCompleted();

		// The imports are kicked off before the loop and awaited at frame 4: the gap is what proves the
		// decode really happened off the frame thread (`WaitForAll` would mask a synchronous decode).
		// Frame 4 (not 6) on purpose: the .obj entity is created on the frame the await lands, and the
		// snapshot that carries it is only readable on the NEXT frame -- so a six-frame run
		// (`--frames=6`, the Mobile acceptance command) has to fit await -> entity -> snapshot inside it.
		if (Frame == 2 && !bAssetLoadsVerified)
		{
			Checks.Expect(Asset->GetState(PngAsset) != Maho::EAssetLoadState::Invalid,
				"frame 2: the PNG asset slot is live (queued or already decoded)");
			Checks.Expect(Asset->GetAssetCount() == 4,
				"frame 2: four asset slots exist (checker + PNG + OBJ + disposable)");
		}
		else if (Frame == 4 && !bAssetLoadsVerified)
		{
			bAssetLoadsVerified = true;
			Asset->WaitForAll();

			const Maho::EAssetLoadState PngState  = Asset->GetState(PngAsset);
			const Maho::EAssetLoadState MeshState = Asset->GetState(MeshAsset);
			Checks.Expect(PngState == Maho::EAssetLoadState::Ready,
				"frame 4: the exported PNG finished decoding into a Ready texture");
			Checks.Expect(MeshState == Maho::EAssetLoadState::Ready,
				"frame 4: the exported OBJ finished parsing into a Ready static mesh");

			// The import is the exact inverse of the export: the same pixels, the same vertices/indices.
			const std::shared_ptr<const Maho::FTexture2DAsset> ImportedPixels =
				Asset->Get<Maho::FTexture2DAsset>(PngAsset);
			Checks.Expect(ImportedPixels != nullptr && ImportedPixels->Width == SourceTexture.Width
					&& ImportedPixels->Height == SourceTexture.Height
					&& ImportedPixels->Rgba8 == SourceTexture.Rgba8,
				"frame 4: the imported PNG is PIXEL-IDENTICAL to the exported texture");

			const std::shared_ptr<const Maho::FStaticMeshAsset> ImportedMesh =
				Asset->Get<Maho::FStaticMeshAsset>(MeshAsset);
			// SoA streams: the OBJ codec carries pos/norm/uv (there is no tangent channel in the text
			// format), so the round trip is compared stream by stream.
			Checks.Expect(ImportedMesh != nullptr
					&& MeshStreamsMatchWithoutTangents(*ImportedMesh, SourceMesh),
				"frame 4: the imported OBJ reproduces every position / normal / uv stream and index");
			Checks.Expect(ImportedMesh != nullptr && ImportedMesh->Tangents.empty(),
				"frame 4: the OBJ text format carries no tangent (only the .masset payload does)");

			// The GPU mirrors: uploaded ONCE, and the CPU bulk is dropped with the upload.
			LoadedTexture = Kit->ResolveTextureAsset(PngAsset);
			LoadedMeshId  = Kit->ResolveMeshAsset(MeshAsset);
			Checks.Expect(LoadedTexture.IsValid(),
				"frame 4: RenderKit::ResolveTextureAsset produced the PNG's GPU mirror");
			Checks.Expect(LoadedMeshId != Maho::KInvalidMeshId && LoadedMeshId > 2u,
				"frame 4: RenderKit::ResolveMeshAsset produced a real MeshId (past the built-ins)");
			{
				// The uploaded mirror is a FOUR-stream geometry even though the asset had no tangent:
				// the renderer generated the orthogonal default, which is what keeps the 4-stream
				// `Default` contract true for every mesh (not just the built-ins).
				const Maho::FMeshGeometry LoadedGeometry = Render->GetMeshGeometry(LoadedMeshId);
				Checks.Expect(LoadedGeometry.IsValid() && LoadedGeometry.StreamCount == 4
						&& LoadedGeometry.FindElement(Maho::EVertexAttributeType::Tangent) != nullptr,
					"frame 4: the .obj mirror became 4 GPU streams (a default tangent was generated)");
			}
			Checks.Expect(Asset->Get<Maho::FTexture2DAsset>(PngAsset) == nullptr
					&& Asset->Get<Maho::FStaticMeshAsset>(MeshAsset) == nullptr,
				"frame 4: both CPU payloads were RELEASED by the GPU upload (bHasPayload == false)");
			Checks.Expect(Asset->GetState(PngAsset) == Maho::EAssetLoadState::Ready
					&& Asset->GetState(MeshAsset) == Maho::EAssetLoadState::Ready,
				"frame 4: the released assets keep their catalog entry and stay Ready");
			Checks.Expect(Kit->GetMirroredAssetCount() >= 3,
				"frame 4: the renderer caches one mirror per asset (checker + PNG + OBJ)");
			Checks.Expect(Asset->GetState(CheckerAsset) == Maho::EAssetLoadState::Ready
					&& Kit->ResolveTextureAsset(CheckerAsset) == CheckerTexture,
				"frame 4: the procedural checkerboard survived the async import untouched");

			const std::vector<Maho::FAssetInfo> Listed = Asset->ListAssets();
			std::size_t                         PayloadFree = 0;
			for (const Maho::FAssetInfo& Info : Listed)
			{
				PayloadFree += Info.bHasPayload ? 0u : 1u;
			}
			Checks.Expect(Listed.size() == Asset->GetAssetCount() && (Listed.size() == 4 || Listed.size() == 3),
				"frame 4: ListAssets mirrors GetAssetCount (the live slots)");
			Checks.Expect(PayloadFree >= 3,
				"frame 4: the catalog reports bHasPayload == false for every GPU-backed asset");
		}

		// ── Declarative HUD: re-declare the tree, then replay the interactions it produced ──
		//
		// The tree is a VALUE. The demo rebuilds it every frame and hands it over; `UIFeature.dll`
		// translates the newest snapshot into ImGui and draws it through `IRHI`. Zero ImGui call, zero
		// widget object and zero GPU handle dereference crosses this line.
		{
			std::vector<Maho::FUINode> Children;
			Maho::FUIBuilder           Builder(Children);

			Builder.ColoredText("Maho - M3 Step 3.2", Maho::FVec4{ 1.0f, 0.88f, 0.42f, 1.0f });
			Builder.Text(std::string("Feature level: ") + Maho::ToString(EffectiveLevel)
				+ (bHeadless ? " (headless)" : " (win32)"));
			Builder.Text("Entities: " + std::to_string(World->GetEntityCount()));
			Builder.Text("Frame: " + std::to_string(Frame) + "   features: "
				+ std::to_string(Render->GetFeatureCount()));
			Builder.Separator();
			Builder.Checkbox("VSync", "VSync (V)", ReadVSync(CVars, 1) != 0);
			Builder.Separator();
			// Two Images: a fixed 96x96 checkerboard thumbnail, and one that FILLS the remaining panel
			// area and emits `ViewportResized` whenever that area changes.
			Builder.Image("Checker", CheckerTexture, 96.0f, 96.0f);
			Builder.Image("Viewport", CheckerTexture, 0.0f, 0.0f, true);
			Builder.Separator();
			Maho::FUINode& Stats = Builder.AddCollapsingHeader("Stats", "Frame statistics", true);
			Maho::FUIBuilder(Stats.Children)
				.Text("cached pipelines: " + std::to_string(Render->GetCachedPipelineCount()));
			Maho::FUIBuilder(Stats.Children).ProgressBar(
				static_cast<float>(World->GetEntityCount()) / 4096.0f, "entities");

			UIHudNodeCount = Children.size();
			(void)UI->UpdateViewTree("Scene3D.HUD", std::move(Children));

			std::vector<Maho::FUIEvent> Events;
			UI->DrainEvents("Scene3D.HUD", Events);
			for (const Maho::FUIEvent& Event : Events)
			{
				++UIEventCount;
				switch (Event.Type)
				{
				case Maho::EUIEventType::BoolChanged:
					if (Event.NodeId == "VSync")
					{
						WriteVSync(CVars, Event.BoolValue ? 1 : 0);
					}
					break;
				case Maho::EUIEventType::ViewportResized:
					// The `bFillAvailable` Image measured a new available region: exactly the feedback a
					// producer needs to re-allocate a scene render target for the thumbnail.
					++UIViewportResizeCount;
					UIViewportWidth  = Event.Width;
					UIViewportHeight = Event.Height;
					break;
				default:
					break;
				}
			}

			}

		World->BuildFrame(*Tasks, Adv, Clock->GetDeltaTime());
		Render->BuildFrame(*Tasks, Adv);
		Tasks->Wait(Render->GetLastSubmitTaskHandle());

		++FrameCount;

		// The mesh from the .obj becomes a real entity once, right after its frame's submit has been
		// waited: creating an entity is a structural change and therefore a frame-boundary operation.
		if (bAssetLoadsVerified && !bObjEntityCreated && LoadedTexture.IsValid()
			&& LoadedMeshId != Maho::KInvalidMeshId)
		{
			bObjEntityCreated = true;

			Maho::FTransformComponent Transform{};
			Transform.Position = Maho::FVec3{ 0.0f, 2.4f, 0.0f };
			Transform.Scale    = Maho::FVec3{ 1.6f, 1.6f, 1.6f };

			Maho::FMeshRenderComponent Mesh{};
			Mesh.MeshId        = LoadedMeshId;
			Mesh.BaseColor     = Maho::FVec4{ 1.0f, 1.0f, 1.0f, 1.0f };
			Mesh.AlbedoTexture = LoadedTexture; // the REAL PNG, sampled through the same Set 0 slot

			ObjEntity = World->CreateEntity<Maho::FTransformComponent, Maho::FMeshRenderComponent>(
				Transform, Mesh);
			Checks.Expect(ObjEntity.IsValid(),
				"the .obj mesh became a live ECS entity (textured with the decoded PNG)");
		}

		// Proven on a LATER frame than the creation: the snapshot that carries it was built by the next
		// `World.BuildFrame`, so seeing it here means the asset really reached the renderer.
		if (bObjEntityCreated && !bObjDrawnSeen)
		{
			const std::shared_ptr<const Maho::FRenderSceneSnapshot> Snapshot =
				Mirror->AcquireLatestSnapshot();
			if (Snapshot)
			{
				for (const Maho::FRenderPrimitive& Primitive : Snapshot->Primitives)
				{
					if (Primitive.MeshId == LoadedMeshId && Primitive.AlbedoTexture.IsValid())
					{
						bObjDrawnSeen = true;
						Checks.Expect(Primitive.AlbedoTexture == LoadedTexture,
							"the decoded PNG reached the renderer through the SceneMirror snapshot");
						break;
					}
				}
			}
		}

		if (!bSnapshotSeen && Frame >= 2)
		{
			const std::shared_ptr<const Maho::FRenderSceneSnapshot> Snapshot =
				Mirror->AcquireLatestSnapshot();
			if (Snapshot && !Snapshot->Primitives.empty())
			{
				bSnapshotSeen    = true;
				SnapshotMaxCount = Snapshot->Primitives.size();
				Checks.Expect(Snapshot->FrameNumber > 0, "scene snapshot carries a frame number");
			}
		}

		// ── Scripted feature hot swap (automated regression) ─────────────────────────────
		//
		// BOTH render features are unplugged and re-plugged live: `MeshFeature.dll` (frames 10 -> 15)
		// and `UIFeature.dll` (frames 12 -> 17). Uninstalling `UIFeature` destroys its ImGui context and
		// its GPU objects while `UI.dll` keeps the declared tree, so the HUD reappears untouched after the
		// reinstall -- and the pipeline cache survives both swaps, which is what proves the UI pipeline is
		// renderer-owned (`GetOrCreateGraphicsPipeline`) rather than feature-owned.
		if (bTestHotReload)
		{
			if (Frame == 10)
			{
				Tasks->Wait();
				Checks.Expect(Render->GetFeatureCount() == 4,
					"frame 10: RenderKit + MeshFeature + UIFeature + GPUDriven are registered");
				Checks.Expect(Runtime.GetModules().Uninstall("MeshFeature"),
					"frame 10: MeshFeature.dll uninstalled at runtime");
				Checks.Expect(!Runtime.GetModules().IsInstalled("MeshFeature"),
					"frame 10: MeshFeature module is gone");
				Checks.Expect(Render->GetFeatureCount() == 3,
					"frame 10: the renderer dropped the mesh feature immediately (RenderKit + UIFeature + "
					"GPUDriven stay)");
				// The TWO halves of the hot-unplug contract, asserted where they are observable: the
				// `Gather` hook is gone from the plugin's stage table (its vtable died with the DLL) and
				// the plugin's instance table was cleared (no ghost geometry is left drawn).
				Maho::IGPUDrivenStageRegistry* const StageRegistry = Maho::GetGPUDrivenStageRegistry();
				Checks.Expect(StageRegistry != nullptr
						&& StageRegistry->GetHookCount(Maho::EGPUDrivenStageType::Gather) == 0,
					"frame 10: MeshFeature's Gather hook was unregistered before the DLL unloaded");
				Checks.Expect(Driven != nullptr && Driven->GetInstanceCount() == 0,
					"frame 10: the plugin's instance table was cleared (no ghost geometry after unplug)");
				++ReloadCount;
			}
			else if (Frame == 12)
			{
				Tasks->Wait();
				Checks.Expect(Runtime.GetModules().Uninstall("UIFeature"),
					"frame 12: UIFeature.dll uninstalled at runtime (UI.dll stays installed)");
				Checks.Expect(Maho::GetUIFeatureService() == nullptr,
					"frame 12: the IUIFeatureService left the registry with the DLL");
				Checks.Expect(UI->GetViewCount() == 1,
					"frame 12: the declared HUD view outlived the translator (UI.dll owns it)");
				Checks.Expect(Render->GetFeatureCount() == 2,
					"frame 12: RenderKit's Setup stage + GPUDriven remain while both render features are "
					"unplugged");
				UIFeature = nullptr; // the DLL is unloaded: the pointer is dangling by construction
				++ReloadCount;
			}
			else if (Frame == 15)
			{
				Tasks->Wait();
				Checks.Expect(Runtime.GetModules().Install("MeshFeature"),
					"frame 15: MeshFeature.dll reinstalled at runtime");
				Checks.Expect(Runtime.GetModules().IsInstalled("MeshFeature"),
					"frame 15: MeshFeature module is installed again");
				Checks.Expect(Render->GetFeatureCount() == 3,
					"frame 15: the renderer re-adopted the mesh feature immediately");
				Checks.Expect(Render->GetCachedPipelineCount() >= 1,
					"frame 15: the 3D pipelines survived the reload (PSO cache hit)");
				Maho::IGPUDrivenStageRegistry* const StageRegistry = Maho::GetGPUDrivenStageRegistry();
				Checks.Expect(StageRegistry != nullptr
						&& StageRegistry->GetHookCount(Maho::EGPUDrivenStageType::Gather)
							== (bExpectGPUDriven ? std::size_t{ 1 } : std::size_t{ 0 }),
					bExpectGPUDriven
						? "frame 15: the reinstalled feature re-registered exactly one Gather hook (the "
						  "GPU-Driven hand-off works regardless of module load order)"
						: "frame 15: the classic path re-registered NO Gather hook (GPUDriven is off)");
				++ReloadCount;
				bHotReloadVerified = true;
			}
			else if (Frame == 17)
			{
				Tasks->Wait();
				Checks.Expect(Runtime.GetModules().Install("UIFeature"),
					"frame 17: UIFeature.dll reinstalled at runtime");
				UIFeature = Maho::GetUIFeatureService();
				Checks.Expect(UIFeature != nullptr,
					"frame 17: the reinstalled DLL registered IUIFeatureService again");
				Checks.Expect(Render->GetFeatureCount() == 4,
					"frame 17: the renderer re-adopted the UI feature immediately");
				Checks.Expect(Render->GetCachedPipelineCount() >= 3,
					"frame 17: the UI pipeline survived the reload (PSO cache hit)");
				if (UIFeature != nullptr)
				{
					UIFeature->SetRenderScope("Game");
				}
				bUIHotReloadVerified = true;
				++ReloadCount;
			}
		}

		if (Runtime.IsExitRequested() || (MaxFrames > 0 && Frame >= MaxFrames))
		{
			break;
		}
	}

	// ── Trace export (before any teardown so every node of the run is present) ────────────
	std::size_t TraceEventCount = 0;
	[[maybe_unused]] std::size_t TraceEdgeCount = 0;

#if MAHO_WITH_TRACE
	{
		Maho::FTaskTrace& Trace = Maho::GetTaskTrace();
		Trace.SetEnabled(false);
		TraceEventCount = Trace.RecordedEventCount();
		TraceEdgeCount  = Trace.RecordedEdgeCount();

		if (!TracePath.empty())
		{
			Checks.Expect(TraceEventCount > 0, "FTaskTrace recorded execution spans");
			Checks.Expect(TraceEdgeCount > 0, "FTaskTrace recorded dependency edges");
			Checks.Expect(Trace.WriteChromeTraceFile(TracePath), "Chrome Trace JSON written");

			const std::string Json = ReadTextFile(TracePath);
			Checks.Expect(!Json.empty(), "exported trace file is non-empty");
			Checks.Expect(Json.find("\"traceEvents\"") != std::string::npos,
				"exported trace is a Chrome Trace JSON document");
			Checks.Expect(Json.find("Motion.Integrate") != std::string::npos,
				"trace contains the ECS fluent-query node (Motion.Integrate)");
			Checks.Expect(Json.find("SceneMirror.PublishSnapshot") != std::string::npos,
				"trace contains the snapshot publish node (SceneMirror.PublishSnapshot)");
			Checks.Expect(Json.find("Render.SceneClearPass") != std::string::npos,
				"trace contains the RDG clear node (Render.SceneClearPass)");
			// The 3D node has two legal identities: `GPUDriven.Draw.0` on the default NanoMesh + multi-draw
			// path, `MeshFeature.DrawMeshes` on the classic fallback. Whichever pipeline this run selected is
			// the one that must be in the trace.
			const bool bGPUDrawnTrace = Json.find("GPUDriven.Draw.0") != std::string::npos;
			const bool bClassicTrace  = Json.find("MeshFeature.DrawMeshes") != std::string::npos;
			Checks.Expect(bExpectGPUDriven ? bGPUDrawnTrace : bClassicTrace,
				bExpectGPUDriven
					? "trace contains the RDG 3D node GPUDriven.Draw.0 (the default NanoMesh + multi-draw "
					  "pipeline)"
					: "trace contains the RDG 3D node MeshFeature.DrawMeshes (the classic fallback)");
			Checks.Expect(Json.find("UIFeature.DrawUI") != std::string::npos,
				"trace contains the RDG UI node (UIFeature.DrawUI)");
			Checks.Expect(Json.find("Render.PresentPass") != std::string::npos,
				"trace contains the RDG present node (Render.PresentPass)");
			Checks.Expect(Json.find("Render.SubmitFrame") != std::string::npos,
				"trace contains the RHI submit node (Render.SubmitFrame)");

			// ── HARD ORDER ASSERTION (anti-regression) ────────────────────────────────────────────────
			// Every name above can be present while the frame is drawn in the wrong ORDER — that is
			// exactly the bug this guards: `UIFeature` registered before the 3D pass (the scrambled
			// `InstallBatch` may resolve it that way), so its composite pass was submitted first and
			// sampled a 3D target that had only been CLEARED. So the spans are parsed and the per-frame
			// submission order is asserted: the 3D pass (`GPUDriven.Draw.0`, or `MeshFeature.DrawMeshes`
			// on the fallback path) must start strictly BEFORE `UIFeature.DrawUI` (the game composite
			// that samples the 3D image).
			const std::vector<FTraceSpan> Spans = ParseTraceSpans(Json);
			Checks.Expect(Spans.size() == TraceEventCount,
				"every recorded span was parsed back out of the exported trace");

			const FFrameOrderResult GameOrder = AnalyzeFrameOrder(Spans, "UIFeature.DrawUI");
			Checks.Expect(GameOrder.FramesChecked > 0,
				"the trace holds frames that recorded BOTH the 3D pass and UIFeature.DrawUI");
			Checks.Expect(static_cast<std::uint64_t>(GameOrder.FramesChecked) * 2u >= FrameCount,
				"at least half of the run's frames carry both the 3D pass and the UI pass (order observable)");
			Checks.Expect(GameOrder.FramesViolating == 0,
				"HARD ORDER: the 3D pass (GPUDriven.Draw.0 / MeshFeature.DrawMeshes) starts strictly BEFORE "
				"UIFeature.DrawUI in every frame (the UI composite samples an already-drawn 3D target)");
			Checks.Expect(GameOrder.TightestGapUs > 0,
				"every checked frame has a strictly positive 3D -> UI gap (never a simultaneous sample)");
		}
	}
#else
	(void)TracePath;
	if (!TracePath.empty())
	{
		std::printf("[Scene3DDemo] --dump-trace ignored: MAHO_WITH_TRACE == 0 in this build\n");
	}
#endif

	// ── Frame-loop assertions ────────────────────────────────────────────────────────────
	Checks.Expect(FrameCount > 0, "the frame loop executed at least one frame");
	Checks.Expect(bSnapshotSeen && SnapshotMaxCount >= static_cast<std::uint64_t>(ObjectCount),
		"ISceneMirror published every primitive of the scene to the renderer");

	// ── POSITIVE: the selected 3D pipeline really took the frame ────────────────────────
	//
	// The old demo only proved that *a* 3D pass existed. With the default configuration these assertions
	// prove the NanoMesh + cluster-LOD pipeline is the one running and that it is fed the scene's REAL
	// multi-mesh geometry: the service is up, the plugin published instances this frame, and it holds
	// several CLUSTER RANGES -- `1` range per cluster, so `>= 3` can never come from one hard-coded cube.
	//
	// With `MAHO_GPU_DRIVEN=0` (the documented A/B switch) the SAME block asserts the mirror image: the
	// classic per-object path drew the frame and the plugin was never handed a single instance.
	Checks.Expect(Driven != nullptr, "GPUDriven.dll is installed in either configuration");
	Checks.Expect(Nano != nullptr, "NanoMesh.dll is installed in either configuration");
	if (bExpectGPUDriven)
	{
		Checks.Expect(Driven->IsInitialized(),
			"GPUDriven is initialized: the plugin owns the resident GPU scene of this frame");
		Checks.Expect(Driven->GetLastFrameStats().Instances > 0,
			"GPUDriven published instances: the scene is drawn by the multi-draw pipeline, not dropped");
		Checks.Expect(Driven->GetMeshRangeCount() >= 3,
			"GPUDriven holds >= 3 cluster ranges: the scene's REAL multi-mesh geometry was cooked and "
			"registered through NanoMesh (no hard-coded cube)");
		if (Kit != nullptr)
		{
			// The kit's bridge is what turns a `MeshId` into an `FNanoMeshAsset`; the cube (id 0) and the
			// sphere (id 2) must both exist, and the sphere carries the Tangent stream its generator made.
			const std::shared_ptr<const Maho::FNanoMeshAsset> CubeAsset = Kit->GetMeshNanoAsset(0);
			const std::shared_ptr<const Maho::FNanoMeshAsset> SphereAsset = Kit->GetMeshNanoAsset(2);
			Checks.Expect(CubeAsset != nullptr && CubeAsset->IsValid(),
				"RenderKit::GetMeshNanoAsset(0) answered the Cube's Cluster-LOD asset");
			Checks.Expect(SphereAsset != nullptr && SphereAsset->IsValid()
					&& SphereAsset->HasAttribute(Maho::ENanoAttributeType::Tangent),
				"RenderKit::GetMeshNanoAsset(2) answered the Sphere's Cluster-LOD asset WITH a Tangent "
				"stream");
		}
	}
	else
	{
		Checks.Expect(Driven->GetInstanceCount() == 0,
			"MAHO_GPU_DRIVEN=0: the plugin was never handed an instance (the classic path owns the frame)");
		Checks.Expect(Kit != nullptr && Kit->GetMeshNanoAsset(0) != nullptr,
			"MAHO_GPU_DRIVEN=0: the Cluster-LOD assets are still cooked (the switch changes the DRAW, not "
			"the asset chain)");
	}

	if (bTestHotReload)
	{
		Checks.Expect(bHotReloadVerified && ReloadCount >= 4,
			"--test-hotreload completed BOTH uninstall -> reinstall cycles (MeshFeature + UIFeature)");
		Checks.Expect(bUIHotReloadVerified,
			"UIFeature.dll was genuinely unplugged and re-plugged while the frame loop ran");
		Checks.Expect(Render->GetFeatureCount() == 4,
			"RenderKit, MeshFeature, UIFeature and GPUDriven are all registered after the hot reloads");
		Checks.Expect(Render->GetCachedPipelineCount() >= 3,
			"every PSO cache entry (GPUDriven cull / scatter / draw + UI, plus the classic 3D pair when "
			"the fallback drew) survived the hot reloads");
	}
	if (bTestResize && !RHI->IsHeadless())
	{
		Checks.Expect(bResizeVerified, "--test-resize verified the render target rebuild");
	}

	// ── Step 3.2 declarative UI assertions ──────────────────────────────────────────────
	Checks.Expect(UIHudNodeCount > 0, "the HUD tree was re-declared every frame through FUIBuilder");
	Checks.Expect(UI->GetViewCount() == 1, "UI: the Scene3D.HUD view is still registered");
	// The `bFillAvailable` Image is the feedback loop a viewport needs: the translator measured the
	// available region and pushed `ViewportResized` back through the event queue.
	Checks.Expect(UIViewportResizeCount > 0 && UIViewportWidth > 0.0f && UIViewportHeight > 0.0f,
		"the bFillAvailable Image emitted ViewportResized with a live panel size");
	Checks.Expect(UIEventCount > 0, "the UI event queue round-tripped through PushEvent / DrainEvents");

	// ── M3.5 asset assertions ───────────────────────────────────────────────────────────
	Checks.Expect(bAssetLoadsVerified && bObjEntityCreated,
		"the async PNG + OBJ imports completed and produced a drawn entity");
	Checks.Expect(bObjDrawnSeen,
		"the .obj entity with the imported PNG albedo was published and drawn by the renderer");
	Checks.Expect(World->GetEntityCount() == static_cast<std::size_t>(ObjectCount) + 3u,
		"the scene holds camera + ground + objects + the asset-loaded entity");

	// ── Teardown (fence -> renderer -> idle -> device) ───────────────────────────────────
	Tasks->Wait();

	// Release path: safe here because nothing is being drawn any more. The handle must go inert and a
	// second release must fail (generation check), which is what makes `FAssetHandle` a real value handle.
	Checks.Expect(Asset->ReleaseAsset(DisposableAsset),
		"ReleaseAsset destroyed the disposable asset and invalidated its handle");
	Checks.Expect(Asset->GetState(DisposableAsset) == Maho::EAssetLoadState::Invalid
			&& Asset->Get<Maho::FTexture2DAsset>(DisposableAsset) == nullptr,
		"the released handle reads back as Invalid (generation bumped)");
	Checks.Expect(!Asset->ReleaseAsset(DisposableAsset),
		"releasing the same handle twice fails instead of double-freeing the slot");

	// Snapshot the renderer's counters BEFORE unloading it: reading through the pointer after
	// `Runtime.Shutdown()` would dereference an unloaded DLL.
	const std::size_t FinalFeatureCount    = Render->GetFeatureCount();
	const std::size_t FinalPipelineCount   = Render->GetCachedPipelineCount();
	const std::size_t FinalAssetCount      = Asset->GetAssetCount();
	const std::size_t FinalUIViewCount     = UI->GetViewCount();

	// Final extents, snapshotted while the swapchain is still ALIVE (`RHI->ShutdownDevice()` releases it
	// and publishes a 0x0 extent): the run can then be checked from its own summary line, and a swapchain
	// left behind at a stale size after a real window drag shows up right here.
	const Maho::FRHIExtent2D FinalWindowExtent{ Platform->GetWidth(), Platform->GetHeight() };
	const Maho::FRHIExtent2D FinalSwapchainExtent = RHI->GetSwapchainExtent();
	if (!RHI->IsHeadless())
	{
		Checks.Expect(FinalWindowExtent.Width > 0 && FinalWindowExtent.Height > 0,
			"the window's client area is live at the end of the run");
		Checks.Expect(FinalSwapchainExtent.Width == FinalWindowExtent.Width
				&& FinalSwapchainExtent.Height == FinalWindowExtent.Height,
			"the swapchain ended at exactly the window's client area (no stale extent after a drag)");
	}

	// The asset service owns CPU payloads ONLY, so it can shut down first; the GPU mirrors belong to the
	// renderer and are destroyed by `Render->Shutdown()` (the RHI is still alive there).
	const std::size_t MirrorsBeforeShutdown = Kit->GetMirroredAssetCount();
	Checks.Expect(MirrorsBeforeShutdown >= 3, "the render kit still holds its asset mirrors");
	Asset->Shutdown();
	Checks.Expect(Asset->GetAssetCount() == 0 && Asset->Get<Maho::FTexture2DAsset>(CheckerAsset) == nullptr,
		"IAssetService::Shutdown released every payload and every slot (no GPU object involved)");
	Checks.Expect(Kit->GetMirroredAssetCount() == MirrorsBeforeShutdown,
		"the GPU mirrors outlive the CPU payloads they were built from (Asset -> RenderKit direction)");

	// The kit must go down FIRST: it unregisters its feature / factory and destroys its named targets
	// while the renderer (and therefore the RHI) is still alive.
	Kit->Shutdown();
	Checks.Expect(!Kit->IsInitialized(), "render kit shut down");
	Checks.Expect(Kit->GetMirroredAssetCount() == 0,
		"RenderKit::Shutdown destroyed every asset GPU mirror it owned");

	Render->Shutdown();
	Checks.Expect(!Render->IsInitialized(), "renderer shut down");

	RHI->WaitIdle();
	RHI->ShutdownDevice();

	const std::uint64_t ValidationErrors   = RHI->GetValidationErrorCount();
	const std::uint64_t ValidationWarnings = RHI->GetValidationWarningCount();
	Checks.Expect(ValidationErrors == 0, "Vulkan validation reported 0 errors");
#if MAHO_DO_CHECK
	Checks.Expect(ValidationWarnings == 0, "Vulkan validation reported 0 warnings");
#endif

	Runtime.Shutdown();
	Checks.Expect(Runtime.GetModules().InstalledCount() == 0,
		"every plugin uninstalled cleanly (InstalledCount == 0)");
	Checks.Expect(Maho::GetRenderService() == nullptr && Maho::GetGameWorld() == nullptr
			&& Maho::GetECSService() == nullptr
			&& Maho::GetAssetService() == nullptr && Maho::GetUIService() == nullptr
			&& Maho::GetUIFeatureService() == nullptr,
		"renderer, ECS factory + world, asset and BOTH UI services are gone after shutdown");

	// Clean up the temporary files the demo generated (leaving them behind would make the next run's
	// assertions depend on state this run created).
	{
		std::error_code ErrorCode;
		(void)std::filesystem::remove(TempPng, ErrorCode);
		(void)std::filesystem::remove(TempObj, ErrorCode);
		Checks.Expect(!std::filesystem::exists(TempPng, ErrorCode)
				&& !std::filesystem::exists(TempObj, ErrorCode),
			"the temporary .png / .obj files were removed at exit");
	}

	std::printf("[Scene3DDemo] level=%s mode=%s frames=%llu objects=%d features=%zu "
				"cachedPipelines=%zu assets=%zu uiViews=%zu uiEvents=%llu uiResizes=%llu "
				"validationErrors=%llu validationWarnings=%llu "
				"checks=%d failures=%d traceEvents=%zu reloads=%llu "
				"window=%ux%u swapchain=%ux%u\n",
		Maho::ToString(EffectiveLevel), bHeadless ? "Headless" : "Win32",
		static_cast<unsigned long long>(FrameCount), ObjectCount, FinalFeatureCount,
		FinalPipelineCount, FinalAssetCount, FinalUIViewCount,
		static_cast<unsigned long long>(UIEventCount),
		static_cast<unsigned long long>(UIViewportResizeCount),
		static_cast<unsigned long long>(ValidationErrors),
		static_cast<unsigned long long>(ValidationWarnings), Checks.Checks, Checks.Failures,
		TraceEventCount, static_cast<unsigned long long>(ReloadCount),
		FinalWindowExtent.Width, FinalWindowExtent.Height,
		FinalSwapchainExtent.Width, FinalSwapchainExtent.Height);
	return (Checks.Failures == 0) ? 0 : 1;
}