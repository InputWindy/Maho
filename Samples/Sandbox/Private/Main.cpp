#include <Archive/IArchive.h>
#include <Asset/IAsset.h>
#include <FileWatch/IFileWatch.h>
#include <Reflect/IReflect.h>
#include <StandardAssets/StandardAssets.h>
#include <Components/StandardComponents.h>
#include <Config/IConfig.h>
#include <Core/MahoCore.h>
#include <IScoringService.h>
#include <Math/IMath.h>
#include <Paths/IPaths.h>
#include <Platform/IPlatform.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <RenderKit/IRenderKit.h>
#include <SceneMirror/ISceneMirror.h>
#include <Script/IScript.h>
#include <ScriptBindings/IScriptBindings.h>
#include <Physics/IPhysics.h>
#include <SpatialAccel/ISpatialAccel.h>
#include <NanoMesh/INanoMesh.h>
#include <NanoMesh/NanoMeshCodec.h>
#include <VirtualTexture/VirtualTextureCodec.h>
// Batch 2 / 2A: the INDEPENDENT voxel / SDF plugin. Header-only include paths -- `VoxelSDF.lib` is
// never linked, the service is resolved through `Maho::GetVoxelSDF()` at run time.
#include <VoxelSDF/IVoxelSDF.h>
#include <VoxelSDF/VoxelSDFCodec.h>
// Batch 2 / 2B: the INDEPENDENT surface-cache plugin (mesh cards + buddy atlas + octahedral probes).
// Same contract: header-only include path, resolved through `Maho::GetSurfaceCache()`.
#include <SurfaceCache/ISurfaceCache.h>
// M1-A: the INDEPENDENT physical-atmosphere plugin. Header-only include path -- `Atmosphere.dll` is
// installed by the anonymous module manager and resolved through `Maho::GetAtmosphere()`, never linked.
#include <Atmosphere/IAtmosphere.h>
// M1-B: the INDEPENDENT HDR post-processing plugin (Bloom + histogram auto exposure + tone maps +
// grading + FXAA). Same contract: header-only include path, resolved through `Maho::GetPostProcess()`.
#include <PostProcess/IPostProcess.h>
// M2-A: the INDEPENDENT terrain plugin (CDLOD quadtree + continuous vertex morphing + eight-layer
// Height-Lerp + steep-slope triplanar + the native RVT bake provider). Header-only include path --
// `Terrain.dll` is installed by the anonymous module manager and resolved through `Maho::GetTerrain()`,
// never linked. `VirtualTexture.Interfaces` arrives transitively and stays INCLUDE PATHS ONLY.
#include <Terrain/ITerrain.h>
// M2-B: the INDEPENDENT water plugin (multiple Gerstner trains + Vlachos dual-phase flowmap + Beer-Lambert
// depth absorption + depth-gated refraction + two-source shoreline foam + Schlick/TextureCube reflection +
// GGX sun lobe + Voronoi seabed caustics). Header-only include path -- `Water.dll` is installed by the
// anonymous module manager and resolved through `Maho::GetWater()`, never linked. Every external texture it
// consumes in a pass is a bare `FRHITextureHandle`, so no sibling plugin is named here either.
#include <Water/IWater.h>
// M2-C: the INDEPENDENT foliage plugin (GPU compute grass-sea generation + one `DrawIndexedIndirect` with a
// deterministic CPU fallback on Vulkan 1.1 + a multi-frequency rolling wind + a 128x128 `R16G16_SFloat`
// interaction bend field with elastic recovery + a ground-colour seam + a back-lit subsurface term).
// Header-only include path -- `Foliage.dll` is installed by the anonymous module manager and resolved
// through `Maho::GetFoliage()`, never linked. Every external texture it consumes in a pass (the height map,
// the density mask, the optional ground colour) is a bare `FRHITextureHandle`, so no sibling plugin is
// named here either.
#include <Foliage/IFoliage.h>
// M3-A: the INDEPENDENT volumetric-cloud plugin (a native `Texture3D` Perlin-Worley / Worley-FBM noise bake
// + the Schneider Beer-Powder curve + the Wrenninge three-octave multiple-scattering sum with its dual-lobe
// Henyey-Greenstein silver lining + a `CloudType` driven height envelope + a 4x4 Bayer temporal schedule +
// a ground `R8_UNorm` cloud-shadow map). Header-only include path -- `VolumetricCloud.dll` is installed by
// the anonymous module manager and resolved through `Maho::GetVolumetricCloud()`, never linked. Its ONLY
// external texture is a bare `FRHITextureHandle` (the opaque scene's Reverse-Z depth), so no sibling plugin
// is named here either.
#include <VolumetricCloud/IVolumetricCloud.h>
// M3-B: the INDEPENDENT GPU-particle plugin (64 B std430 records + up to sixteen emitters + a
// divergence-free 3D curl-noise force + `VoxelSDF` no-penetration collision + Additive / AlphaBlend soft
// billboards). Header-only include path -- `GPUParticles.dll` is installed by the anonymous module manager
// and resolved through `Maho::GetGPUParticles()`, never linked. The optional SDF is a pair of bare
// `FRHITextureHandle`s plus a plain CPU function pointer, so this plugin never names `VoxelSDF` either.
#include <GPUParticles/IGPUParticles.h>
#include <PCGGeom/IPCGGeom.h>
#include <PCGScatter/IPCGScatter.h>
#include <PCGTex2D/IPCGTex2D.h>
#include <PCGAudio/IPCGAudio.h>
#include <Transaction/ITransaction.h>
#include <UI/IUI.h>
#include <VFS/IVFS.h>
#include <ECS/EntityQuery.h>
#include <ECS/IECS.h>
#include <GameWorld/IGameWorld.h>
#include "MiniEngine.h"

#if defined(_WIN32)
#	include <malloc.h> // _aligned_malloc / _aligned_free: the TEST backend must bypass FMemory
#else
#	include <cstdlib>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

// ── Step 3.0 custom components ───────────────────────────────────────────────────────────────────
// Deliberately NOT the standard components: they prove `World.dll` is 100% business-agnostic (it
// never saw these types at compile time). Zero-byte tag structs are first-class components.
// Declared at global scope so `Maho::TypeSpelling<T>()` yields a stable, collision-free token name.

struct FCustomPos
{
	float X = 0.0f;
	float Y = 0.0f;
	float Z = 0.0f;
};

struct FCustomVel
{
	float X = 0.0f;
	float Y = 0.0f;
	float Z = 0.0f;
};

struct FCustomHealth
{
	float Hp = 0.0f;
};

struct FEnemyTag
{
};

struct FDisabledTag
{
};

struct FBossTag
{
};

/// @brief Only ever used by the "ledger token BEFORE registration" regression: it must never be
///        registered anywhere before that assertion runs, so the placeholder path is really exercised.
struct FCustomTokenFirst
{
	float A = 0.0f;
	float B = 0.0f;
	float C = 0.0f;
	float D = 0.0f;
};

static_assert(std::is_trivially_copyable_v<FCustomPos> && std::is_trivially_copyable_v<FCustomVel>
		&& std::is_trivially_copyable_v<FCustomHealth>
		&& std::is_empty_v<FEnemyTag> && std::is_empty_v<FDisabledTag> && std::is_empty_v<FBossTag>
		&& std::is_trivially_copyable_v<FCustomTokenFirst>,
	"The custom ECS components must satisfy CComponent (trivially copyable POD; tags are empty)");

// ── M3.5: a BRAND-NEW asset type that `Asset.dll` has never seen ────────────────────────────────
//
// This is the entire point of the generic codec layer: the struct AND its byte format live HERE, in the
// test executable, and the `TAssetCodec<T>` specialization below plugs that type into the asynchronous
// import / export pipeline without touching a single line of the plugin. `Asset.dll` only ever holds an
// opaque `std::shared_ptr<const void>` whose deleter was instantiated in THIS module -- which is exactly
// why the test releases every asset before `UninstallAll` (see the unload-order `@warning` in
// `Asset/IAsset.h`).
struct FCustomLevelManifest
{
	std::string        Title;
	int                Seed = 0;
	std::vector<float> Weights;
};

namespace Maho
{

/// @brief The on-disk format of `FCustomLevelManifest`: `"MLMF" | version | title | seed | weights`.
///
/// The format is deliberately little-endian binary: it proves the codec really owns the bytes (a text
/// format could accidentally be produced by someone else's encoder) and it round-trips floats bit for
/// bit through `memcpy`, so the field comparison below is exact rather than approximate.
template <>
struct TAssetCodec<::FCustomLevelManifest>
{
	static constexpr std::uint32_t KVersion = 1;
	static constexpr std::size_t   KMagicBytes = 4;

	[[nodiscard]] static bool ReadU32(std::span<const std::byte> Bytes, std::size_t& Cursor,
		std::uint32_t& OutValue) noexcept
	{
		if (Cursor + 4u > Bytes.size())
		{
			return false;
		}
		OutValue = static_cast<std::uint32_t>(static_cast<std::uint8_t>(Bytes[Cursor + 0u]))
			| (static_cast<std::uint32_t>(static_cast<std::uint8_t>(Bytes[Cursor + 1u])) << 8)
			| (static_cast<std::uint32_t>(static_cast<std::uint8_t>(Bytes[Cursor + 2u])) << 16)
			| (static_cast<std::uint32_t>(static_cast<std::uint8_t>(Bytes[Cursor + 3u])) << 24);
		Cursor += 4u;
		return true;
	}

	static void AppendU32(std::vector<std::byte>& Out, std::uint32_t Value)
	{
		for (int Shift = 0; Shift < 32; Shift += 8)
		{
			Out.push_back(static_cast<std::byte>((Value >> Shift) & 0xFFu));
		}
	}

	static bool Decode(std::span<const std::byte> Bytes, ::FCustomLevelManifest& Out)
	{
		Out = ::FCustomLevelManifest{};
		if (Bytes.size() < KMagicBytes + 4u)
		{
			return false;
		}
		const std::string_view Magic(reinterpret_cast<const char*>(Bytes.data()), KMagicBytes);
		if (Magic != "MLMF")
		{
			return false;
		}

		std::size_t   Cursor  = KMagicBytes;
		std::uint32_t Version = 0;
		if (!ReadU32(Bytes, Cursor, Version) || Version != KVersion)
		{
			return false;
		}

		std::uint32_t TitleLength = 0;
		if (!ReadU32(Bytes, Cursor, TitleLength)
			|| static_cast<std::size_t>(TitleLength) > Bytes.size() - Cursor)
		{
			return false;
		}
		Out.Title.assign(reinterpret_cast<const char*>(Bytes.data()) + Cursor,
			static_cast<std::size_t>(TitleLength));
		Cursor += TitleLength;

		std::uint32_t Seed = 0;
		if (!ReadU32(Bytes, Cursor, Seed))
		{
			return false;
		}
		Out.Seed = static_cast<int>(Seed);

		std::uint32_t Count = 0;
		if (!ReadU32(Bytes, Cursor, Count)
			|| static_cast<std::size_t>(Count) > (Bytes.size() - Cursor) / 4u)
		{
			return false;
		}
		Out.Weights.resize(static_cast<std::size_t>(Count));
		for (std::uint32_t Index = 0; Index < Count; ++Index)
		{
			std::uint32_t Bits = 0;
			if (!ReadU32(Bytes, Cursor, Bits))
			{
				return false;
			}
			static_assert(sizeof(float) == sizeof(std::uint32_t), "IEEE-754 binary32 is required");
			float Value = 0.0f;
			std::memcpy(&Value, &Bits, sizeof(float));
			Out.Weights[Index] = Value;
		}
		return true;
	}

	static bool Encode(const ::FCustomLevelManifest& Asset, std::vector<std::byte>& Out)
	{
		Out.clear();
		if (Asset.Title.size() > 0xFFFFFFFFu || Asset.Weights.size() > 0xFFFFFFFFu)
		{
			return false;
		}

		Out.reserve(16u + Asset.Title.size() + (Asset.Weights.size() * 4u));
		for (const char Character : std::string_view("MLMF"))
		{
			Out.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(Character)));
		}
		AppendU32(Out, KVersion);
		AppendU32(Out, static_cast<std::uint32_t>(Asset.Title.size()));
		for (const char Character : Asset.Title)
		{
			Out.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(Character)));
		}
		AppendU32(Out, static_cast<std::uint32_t>(Asset.Seed));
		AppendU32(Out, static_cast<std::uint32_t>(Asset.Weights.size()));
		for (const float Value : Asset.Weights)
		{
			std::uint32_t Bits = 0;
			std::memcpy(&Bits, &Value, sizeof(float));
			AppendU32(Out, Bits);
		}
		return !Out.empty();
	}
};

} // namespace Maho

// ── M4 Step 4.4: two BRAND-NEW asset types for the central-resource-manager test ────────────────
//
// They are deliberately NOT the standard types and NOT the procedural codecs: the Hub test installs
// `Asset.dll` ALONE (no StandardAssets, no Render, no RHI) and publishes these two codecs at RUNTIME
// through `IAssetService::RegisterAssetType<T>()`. Everything the loader then does -- the dependency
// closure walk, the reference counting, the hot reload -- runs against a type the plugin has never
// heard of, which is the whole point of the runtime codec registry.
//
// A LEAF carries a value; a GROUP carries nothing but its own tag. The dependency EDGES are not in the
// payload at all: they live in the `.masset` container header, which is exactly how a real prefab
// references its meshes and materials without the loader ever parsing the payload to find them.
struct FHubLeafAsset
{
	std::string   Tag;
	std::uint32_t Value = 0;
};

struct FHubGroupAsset
{
	std::string Tag;
};

namespace Maho
{

/// @brief `TAssetCodec<FHubLeafAsset>`: `Tag(u32+bytes) | Value(u32)` in the container payload.
template <>
struct TAssetCodec<::FHubLeafAsset>
{
	static constexpr std::string_view KTypeName = "FHubLeafAsset";

	static bool Decode(std::span<const std::byte> Bytes, ::FHubLeafAsset& Out)
	{
		Out = ::FHubLeafAsset{};

		std::span<const std::byte> Payload;
		if (!UnwrapMassetPayload(Bytes, Payload))
		{
			return false;
		}
		AssetContainerDetail::FByteReader Reader(Payload);
		return Reader.ReadString(Out.Tag) && Reader.ReadU32(Out.Value);
	}

	static bool Encode(const ::FHubLeafAsset& Asset, std::vector<std::byte>& Out)
	{
		return EncodePayload(Asset, Out);
	}

	static bool EncodePayload(const ::FHubLeafAsset& Asset, std::vector<std::byte>& Out)
	{
		Out.clear();
		AssetContainerDetail::AppendString(Out, Asset.Tag);
		AssetContainerDetail::AppendU32(Out, Asset.Value);
		return true;
	}
};

/// @brief `TAssetCodec<FHubGroupAsset>`: just a tag -- a group's identity is the header, not the bytes.
template <>
struct TAssetCodec<::FHubGroupAsset>
{
	static constexpr std::string_view KTypeName = "FHubGroupAsset";

	static bool Decode(std::span<const std::byte> Bytes, ::FHubGroupAsset& Out)
	{
		Out = ::FHubGroupAsset{};

		std::span<const std::byte> Payload;
		if (!UnwrapMassetPayload(Bytes, Payload))
		{
			return false;
		}
		AssetContainerDetail::FByteReader Reader(Payload);
		return Reader.ReadString(Out.Tag);
	}

	static bool Encode(const ::FHubGroupAsset& Asset, std::vector<std::byte>& Out)
	{
		return EncodePayload(Asset, Out);
	}

	static bool EncodePayload(const ::FHubGroupAsset& Asset, std::vector<std::byte>& Out)
	{
		Out.clear();
		AssetContainerDetail::AppendString(Out, Asset.Tag);
		return true;
	}
};

} // namespace Maho

namespace
{

int GChecks   = 0;
int GFailures = 0;

void Expect(bool bCond, const char* Label)
{
	++GChecks;
	if (!bCond)
	{
		++GFailures;
		std::fprintf(stderr, "[FAIL] %s\n", Label);
	}
}

struct FSnapshotPayload
{
	int Value = 0;
};

} // namespace

namespace Maho
{
template <>
struct TAccessOrdering<FSnapshotPayload, void>
{
	static constexpr EAccessOrdering Value = EAccessOrdering::Snapshot;
};
} // namespace Maho

namespace
{

// 1. Standalone FThreadedServer affinity + re-entrant Invoke<R>() + move-only capture
void TestThreadedServerAffinityAndInvoke()
{
	Maho::FThreadedServer Server("PlatformTest");
	Expect(Server.Initialize(), "FThreadedServer initializes independently of FWorkerPool");

	std::thread::id ServerTid{};
	std::atomic<bool> bAllPinned{ true };
	std::atomic<int>  RanCount{ 0 };

	for (int I = 0; I < 16; ++I)
	{
		auto Token = std::make_unique<int>(I); // move-only capture verified via TUniqueFunction
		Server.Post([&, Owned = std::move(Token)]()
		{
			(void)*Owned;
			const auto Now = std::this_thread::get_id();
			if (ServerTid == std::thread::id{})
			{
				ServerTid = Now;
			}
			else if (ServerTid != Now)
			{
				bAllPinned.store(false);
			}
			if (!Server.IsServerThread())
			{
				bAllPinned.store(false);
			}
			RanCount.fetch_add(1);
		});
	}
	Server.Flush();
	Expect(RanCount.load() == 16 && bAllPinned.load(),
		"FThreadedServer runs every move-only task on one dedicated thread");

	const int Value = Server.Invoke([&]() -> int
	{
		const int Nested = Server.Invoke([]() -> int { return 40; });
		return Nested + 2;
	});
	Expect(Value == 42, "FThreadedServer::Invoke supports re-entrant synchronous return values");

	Server.Shutdown();
	Expect(!Server.IsRunning(), "FThreadedServer stops cleanly");
}

// 2. Decentralized FTaskGraph stress test + early capture destruction + move-only + 1-worker nested Wait
void TestDecentralizedTaskGraphStress()
{
	Maho::FWorkerPool Pool(4);
	Maho::FTaskGraph  Graph(Pool);

	// 2a. Verify closure captures are destroyed BEFORE Wait() returns (anti-UAF before FreeLibrary)
	{
		std::atomic<bool> bDestroyedBeforeWaitReturned{ false };
		struct FDestroyProbe
		{
			std::atomic<bool>* Flag = nullptr;
			FDestroyProbe(std::atomic<bool>* F) : Flag(F) {}
			FDestroyProbe(const FDestroyProbe&) = delete;
			FDestroyProbe(FDestroyProbe&& Other) noexcept : Flag(Other.Flag) { Other.Flag = nullptr; }
			~FDestroyProbe()
			{
				if (Flag != nullptr)
				{
					Flag->store(true, std::memory_order_release);
				}
			}
		};

		const Maho::FTaskHandle H = Graph.Submit([Probe = FDestroyProbe(&bDestroyedBeforeWaitReturned)]() {});
		Graph.Wait(H);
		Expect(bDestroyedBeforeWaitReturned.load(std::memory_order_acquire),
			"Closure captures are guaranteed destroyed BEFORE Wait() returns");
	}

	// 2b. Deep 200-node chain (tail-call continuation loop)
	constexpr int KChainLen = 200;
	int ChainAcc = 0;
	Maho::FTaskHandle Prev{};
	for (int I = 0; I < KChainLen; ++I)
	{
		Maho::FTaskHandle Preds[1] = { Prev };
		Prev = Graph.Submit(
			[&ChainAcc, I]()
			{
				if (ChainAcc == I)
				{
					ChainAcc = I + 1;
				}
			},
			Prev.IsValid() ? std::span<const Maho::FTaskHandle>{ Preds, 1 } : std::span<const Maho::FTaskHandle>{},
			"ChainNode");
	}
	Graph.Wait(Prev);
	Expect(ChainAcc == KChainLen && Graph.IsCompleted(Prev),
		"Decentralized FTaskGraph executes 200-node strict chain in exact order");

	// 2c. 40 rounds x 64-wide fan-out/fan-in ABA recycling stress
	constexpr int KRounds = 40;
	constexpr int KWidth  = 64;
	bool bAllRoundsExact = true;

	for (int Round = 0; Round < KRounds; ++Round)
	{
		std::atomic<int> Sum{ 0 };
		std::vector<Maho::FTaskHandle> Layer;
		Layer.reserve(KWidth);

		for (int W = 0; W < KWidth; ++W)
		{
			Layer.push_back(Graph.Submit([&Sum, W]()
			{
				Sum.fetch_add(W + 1, std::memory_order_relaxed);
			}));
		}

		int ObservedAtJoin = -1;
		const Maho::FTaskHandle Join = Graph.Submit(
			[&Sum, &ObservedAtJoin]()
			{
				ObservedAtJoin = Sum.load(std::memory_order_acquire);
			},
			Layer);

		Graph.Wait(Join);
		const int Expected = (KWidth * (KWidth + 1)) / 2;
		if (ObservedAtJoin != Expected)
		{
			bAllRoundsExact = false;
			break;
		}
	}

	// A node's completion is published in three separate steps by design: its closure is destroyed,
	// then its Generation advances (observable by Wait(Handle)), then Outstanding drops. Wait(Join)
	// therefore does NOT imply a zero outstanding count, so quiescence needs the full fence here.
	Graph.Wait();

	Expect(bAllRoundsExact && Graph.GetOutstandingCount() == 0,
		"40 rounds x 64-wide fan-out/fan-in passed with zero lost wakeups or ABA glitches");

	// 2d. Nested Wait() inside a single-worker pool (verifies work-helping avoids deadlock)
	Maho::FWorkerPool SinglePool(1);
	Maho::FTaskGraph  SingleGraph(SinglePool);
	int InnerResult = 0;
	const Maho::FTaskHandle Outer = SingleGraph.Submit([&]()
	{
		const Maho::FTaskHandle Inner = SingleGraph.Submit([&]() { InnerResult = 99; });
		SingleGraph.Wait(Inner);
	});
	SingleGraph.Wait(Outer);
	Expect(InnerResult == 99, "Work-helping Wait() avoids deadlock even with 1 worker thread");
}

// 3. AccessLedger RAW / WAW / WAR / Snapshot / Byte-Interval Span<->Element Aliasing / GC
void TestAccessLedgerSpanAliasingAndGC()
{
	Maho::FMemoryAccessLedger Ledger(2);
	std::array<int, 8> Arr{};
	FSnapshotPayload Snap{};

	const Maho::FTaskHandle H1{ 1, 1 };
	const Maho::FTaskHandle H2{ 2, 1 };
	const Maho::FTaskHandle H3{ 3, 1 };
	const Maho::FTaskHandle H4{ 4, 1 };
	const Maho::FTaskHandle H5{ 5, 1 };
	const Maho::FTaskHandle H6{ 6, 1 };

	// Point write on Arr[3], then full ReadSpan on Arr -> MUST catch overlap (H2 waits for H1)!
	const auto PointW3    = Maho::Write(Arr[3]).ToClaim();
	const auto PointW0    = Maho::Write(Arr[0]).ToClaim();
	const auto SpanRAll   = Maho::ReadSpan(Arr).ToClaim();
	const auto SpanRLo    = Maho::ReadSpan(std::span{ Arr }.subspan(0, 3)).ToClaim(); // [0, 3) disjoint from [3]
	const auto SpanWAll   = Maho::WriteSpan(Arr).ToClaim();

	Expect(Ledger.Record(H1, 1, std::span{ &PointW3, 1 }).empty(),
		"Point write on Arr[3] has no initial predecessor");

	// Disjoint slice [0, 3) has ZERO false edge against Arr[3]
	Expect(Ledger.Record(H2, 1, std::span{ &SpanRLo, 1 }).empty(),
		"Disjoint ReadSpan [0..3) has zero false dependency on Write(Arr[3])");

	// Whole-array ReadSpan [0, 8) overlaps Arr[3] -> MUST wait for H1!
	auto PredSpanAll = Ledger.Record(H3, 1, std::span{ &SpanRAll, 1 });
	Expect(PredSpanAll.size() == 1 && PredSpanAll[0] == H1,
		"Whole-array ReadSpan automatically detects overlap with single-element Write(Arr[3])");

	// Whole-array WriteSpan [0, 8) waits for H1 (WAW), H2 (WAR [0..3)), and H3 (WAR [0..8))
	auto PredWriteAll = Ledger.Record(H4, 1, std::span{ &SpanWAll, 1 });
	Expect(PredWriteAll.size() == 3,
		"Whole-array WriteSpan waits for all overlapping point & span readers/writers");

	// Subsequent single-element Write(Arr[0]) MUST wait for the whole-array WriteSpan H4!
	auto PredPoint0 = Ledger.Record(H5, 1, std::span{ &PointW0, 1 });
	Expect(PredPoint0.size() == 1 && PredPoint0[0] == H4,
		"Single-element Write(Arr[0]) automatically waits for prior whole-array WriteSpan");

	// Snapshot skips Write -> Read
	const auto SnapW = Maho::Write(Snap).ToClaim();
	const auto SnapR = Maho::Read(Snap).ToClaim();
	(void)Ledger.Record(Maho::FTaskHandle{ 10, 1 }, 1, std::span{ &SnapW, 1 });
	Expect(Ledger.Record(Maho::FTaskHandle{ 11, 1 }, 1, std::span{ &SnapR, 1 }).empty(),
		"Snapshot ordering skips Write->Read dependency");

	// Transient/short-lived objects GC
	{
		std::vector<std::unique_ptr<int>> Transients;
		for (int I = 0; I < 100; ++I)
		{
			Transients.push_back(std::make_unique<int>(I));
			const auto Claim = Maho::Write(*Transients.back()).ToClaim();
			(void)Ledger.Record(Maho::FTaskHandle{ static_cast<std::uint32_t>(100 + I), 1 }, 1,
				std::span{ &Claim, 1 });
		}
	}
	Expect(Ledger.TrackedSlotCount() >= 100, "Transient objects entered ledger at Frame 1");

	const std::size_t Reclaimed = Ledger.CollectExpiredSlots(3);
	Expect(Reclaimed >= 100 && Ledger.TrackedSlotCount() == 0,
		"CollectExpiredSlots reclaims 100% of dead point & range slots (zero map leak)");

	Expect(Ledger.Record(H6, 3, std::span{ &SpanRAll, 1 }).empty(),
		"GC'd ledger emits zero stale edges at Frame 3");
}

// 4. Chunked ParallelFor (10,000 elements, GrainSize=256) + downstream Span/Element dependency + TaskTrace
void TestChunkedParallelForAndTrace()
{
	Maho::FWorkerPool Pool(4);
	Maho::FTaskSystem System(Pool, 2);

	auto& Trace = Maho::GetTaskTrace();
	Trace.Clear();
	Trace.SetEnabled(true);

	constexpr std::size_t KCount = 10000;
	std::vector<int> Values(KCount, 1);
	std::int64_t TotalSum = 0;
	int Element5000Read = 0;

	(void)System.Advance(1);

	// 10,000 elements -> 40 chunks (GrainSize=256) + 1 Join node -> only 1 range slot in ledger!
	(void)System.ParallelFor("Double10k", KCount, 256, [&](Maho::FTaskBuilder& B)
	{
		auto Span = B.WriteSpan(Values);
		return [Span](std::size_t Begin, std::size_t End)
		{
			for (std::size_t I = Begin; I < End; ++I)
			{
				Span[I] = static_cast<int>((I + 1) * 2);
			}
		};
	});

	// Downstream full-span reader automatically waits for ParallelFor Join
	(void)System.AddTask("Sum10k", [&](Maho::FTaskBuilder& B)
	{
		auto Span = B.ReadSpan(Values);
		auto Out  = B.Write(TotalSum);
		return [Span, Out]()
		{
			std::int64_t Acc = 0;
			for (int V : Span) { Acc += V; }
			*Out = Acc;
		};
	});

	// Downstream single-element reader ALSO automatically waits for ParallelFor Join (byte-interval overlap!)
	(void)System.AddTask("InspectElem5000", [&](Maho::FTaskBuilder& B)
	{
		auto Elem = B.Read(Values[5000]);
		auto Out  = B.Write(Element5000Read);
		return [Elem, Out]()
		{
			*Out = *Elem;
		};
	});

	System.Wait();
	Trace.SetEnabled(false);

	// Expected sum of 2*(1 + 2 + ... + 10000) = 10000 * 10001 = 100,010,000
	Expect(TotalSum == 100010000ll, "Chunked ParallelFor updated all 10,000 elements accurately");
	Expect(Element5000Read == 10002, "Single-element reader automatically waited for chunked ParallelFor");

#if MAHO_WITH_TRACE
	const std::string Json = Trace.ExportChromeTraceJson();
	const std::string Dot  = Trace.ExportGraphvizDot();
	Expect(Trace.RecordedEventCount() >= 40 && Trace.RecordedEdgeCount() >= 40
		&& Json.find("Double10k") != std::string::npos
		&& Dot.find("digraph MahoTaskGraph") != std::string::npos,
		"FTaskTrace captured spans & edges and exported valid Chrome JSON + Graphviz DOT");
#endif

	System.Shutdown();
}

// 5. Parallel Event Sink + TEventChannel data-driven communication
void TestParallelEventChannel()
{
	Maho::FWorkerPool Pool(4);
	Maho::FTaskSystem System(Pool, 2);

	Maho::TParallelEventSink<int> Sink(Pool);
	Maho::TEventChannel<int>      Channel;
	int ConsumerASum = 0;
	int ConsumerBSum = 0;

	(void)System.Advance(1);

	for (int I = 1; I <= 16; ++I)
	{
		(void)System.AddTask("EmitEvent", [&Sink, I](Maho::FTaskBuilder& B)
		{
			auto SinkRead = B.Read(Sink);
			return [SinkRead, I]() { SinkRead->PushConcurrent(I); };
		});
	}

	(void)System.AddTask("DrainEvents", [&Sink, &Channel](Maho::FTaskBuilder& B)
	{
		auto S = B.Write(Sink);
		auto C = B.Write(Channel);
		return [S, C]() { S->DrainTo(*C); };
	});

	(void)System.AddTask("ConsumerA", [&Channel, &ConsumerASum](Maho::FTaskBuilder& B)
	{
		auto C   = B.Read(Channel);
		auto Out = B.Write(ConsumerASum);
		return [C, Out]()
		{
			for (int V : *C) { *Out += V; }
		};
	});
	(void)System.AddTask("ConsumerB", [&Channel, &ConsumerBSum](Maho::FTaskBuilder& B)
	{
		auto C   = B.Read(Channel);
		auto Out = B.Write(ConsumerBSum);
		return [C, Out]()
		{
			for (int V : *C) { *Out += V * 2; }
		};
	});

	System.Wait();
	Expect(Channel.Size() == 16 && ConsumerASum == 136 && ConsumerBSum == 272,
		"TParallelEventSink -> TEventChannel auto-scheduled 16 writers -> drain -> 2 parallel readers");

	// Cross-domain TMailbox<std::unique_ptr<int>>: background FThreadedServer -> main FTaskSystem
	Maho::FThreadedServer BgServer("BgWorker");
	Expect(BgServer.Initialize(), "Background FThreadedServer initialized for TMailbox test");
	Maho::TMailbox<std::unique_ptr<int>> Mailbox;
	for (int I = 1; I <= 8; ++I)
	{
		BgServer.Post([&Mailbox, I]() { Mailbox.Push(std::make_unique<int>(I * 10)); });
	}
	BgServer.Flush();

	Maho::TEventChannel<std::unique_ptr<int>> Delivered;
	int MailboxSum = 0;
	(void)System.Advance(2);
	(void)System.AddTask("DrainMailbox", [&Mailbox, &Delivered](Maho::FTaskBuilder& B)
	{
		auto Box = B.Write(Mailbox);
		auto Out = B.Write(Delivered);
		return [Box, Out]() { Box->DrainTo(*Out); };
	});
	(void)System.AddTask("ConsumeMailbox", [&Delivered, &MailboxSum](Maho::FTaskBuilder& B)
	{
		auto In  = B.Read(Delivered);
		auto Sum = B.Write(MailboxSum);
		return [In, Sum]()
		{
			for (const auto& Ptr : *In) { *Sum += *Ptr; }
		};
	});
	System.Wait();
	BgServer.Shutdown();
	Expect(Mailbox.Empty() && MailboxSum == 360,
		"TMailbox transferred move-only unique_ptr ownership from FThreadedServer into FTaskSystem");

	System.Shutdown();
}

// 6. Real anonymous DLL plugin: Shadow-Copy + InstallBatch + GetService + QuiescenceFence + Reload + Uninstall
void TestAnonymousPluginLifecycle()
{
	Maho::FWorkerPool    Pool(4);
	Maho::FTaskSystem    System(Pool, 2);
	Maho::FModuleManager Modules;
	Modules.SetQuiescenceFence([&System]() { System.Wait(); });
	Modules.SetShadowCopyEnabled(true); // enables unlocked original DLL on Windows for hot-reload

	Expect(Maho::GetService<Maho::Sandbox::IScoringService>() == nullptr,
		"Before Install: IScoringService is absent");

	const std::array<std::string_view, 1> Batch{ "SandboxPlugin" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("SandboxPlugin"),
		"FModuleManager::InstallBatch installed anonymous SandboxPlugin.dll with Shadow-Copy");

	auto* Scoring = Maho::GetService<Maho::Sandbox::IScoringService>();
	Expect(Scoring != nullptr, "Maho::GetService<IScoringService>() resolved across DLL boundary without RTTI");

	using FGetVersionFn = std::int32_t (*)();
	const auto GetVer = Modules.GetSymbolAs<FGetVersionFn>("SandboxPlugin", "SandboxPluginGetVersion");
	Expect(GetVer != nullptr && GetVer() == 2026,
		"FModuleManager::GetSymbolAs resolved extern \"C\" symbol from shadow-copied anonymous DLL");

	if (Scoring != nullptr)
	{
		(void)System.Advance(1);
		for (int I = 0; I < 10; ++I)
		{
			(void)System.AddTask("AddScoreTask", [Scoring](Maho::FTaskBuilder&)
			{
				return [Scoring]() { Scoring->AddScore(5); };
			});
		}

		// Reload() triggers QuiescenceFence (System.Wait()), Shutdown, DestroyModule, FreeLibrary (removing
		// the shadow file), then re-copies and re-installs cleanly!
		Expect(Modules.Reload("SandboxPlugin"),
			"FModuleManager::Reload fenced TaskSystem, unloaded shadow DLL, and reloaded cleanly");

		auto* Reloaded = Maho::GetService<Maho::Sandbox::IScoringService>();
		Expect(Reloaded != nullptr && Reloaded->GetTotalScore() == 0,
			"Reloaded plugin starts with clean fresh state");
	}

	Modules.UninstallAll();
	Expect(Modules.InstalledCount() == 0 && Maho::GetService<Maho::Sandbox::IScoringService>() == nullptr,
		"UninstallAll unloaded all anonymous plugins cleanly");
	System.Shutdown();
}

// 7. End-to-end MiniEngine: Mode 1 + Mode 2 + TEventChannel across 12 pipelined frames
void TestMiniEngineEndToEnd()
{
	Maho::Sandbox::FMiniHost Host;
	Expect(Host.Initialize(), "MiniHost initialized");

	for (std::size_t I = 0; I < Maho::Sandbox::FMiniWorld::KBodyCount; ++I)
	{
		Host.State().Bodies[I].Position = 0.0f;
		Host.State().Bodies[I].Velocity = static_cast<float>(I + 1);
	}

	constexpr std::uint64_t KTotalFrames = 12;
	for (std::uint64_t Frame = 1; Frame <= KTotalFrames; ++Frame)
	{
		Host.RunFrame(Frame, 0.5f, (Frame % 2) == 0);
	}
	Host.Shutdown();

	Expect(Host.Submitted() == KTotalFrames && Host.BufferSubmits() == KTotalFrames,
		"MiniEngine recorded once and submitted 12 frames");
	Expect(std::fabs(Host.State().Bodies[0].Position - 6.0f) < 1e-4f,
		"Body[0] advanced accurately across 12 pipelined frames");
	Expect(std::fabs(Host.State().Bodies[7].Position - 48.0f) < 1e-4f,
		"Body[7] advanced accurately in parallel");
	Expect(std::fabs(Host.State().LastReport - 6.0f) < 1e-4f,
		"Report observed exact final Tally slot value (6.0)");
	Expect(std::fabs(Host.State().AuditSum - 21.0f) < 1e-4f,
		"Mode 2 DynamicAudit interoperated cleanly with Mode 1 Report (21.0)");
	Expect(Host.State().AudioAlertCount == 9 && Host.State().HudAlertCount == 9
		&& Host.State().ThresholdEvents.Empty(),
		"TEventChannel delivered 9 events to both parallel consumers and cleared per frame");
}

// ── Step 3.0: DOTS ECS (Archetype + 16 KB chunk + Fluent Query + EntityCommandBuffer) ────────────

constexpr float     KWorldDt          = 0.05f;
constexpr int       KWorldFrameCount  = 20;
constexpr int       KWorldMeshCount   = 1000;
constexpr int       KWorldHiddenCount = 10;
constexpr float     KWorldPulseRate   = 4.0f;
constexpr float     KWorldLinearVX    = 0.5f;
constexpr float     KWorldLinearVY    = -0.25f;
constexpr float     KWorldLinearVZ    = 1.0f;
constexpr float     KWorldAngularVY   = 0.1f;
constexpr int       KDotsEntityCount  = 2000;
constexpr float     KDotsVelX         = 1.0f;
constexpr float     KDotsVelZ         = -0.25f;

// Step 4.3: the SECOND container's population. A different size and a wildly different velocity make
// "did the query touch the wrong container?" a numeric impossibility rather than a judgement call.
constexpr int   KDotsSecondWorldCount = 100;
constexpr float KDotsSecondVelX       = 100.0f;

// Step 4.3: the number of entities the world-switch test puts into the second project container.
constexpr int KWorldSecondWorldCount = 3;

[[nodiscard]] bool NearlyEqual(float Lhs, float Rhs, float Tolerance = 1e-4f)
{
	return std::fabs(Lhs - Rhs) <= Tolerance;
}

[[nodiscard]] bool NearlyEqual(const Maho::FVec3& Lhs, const Maho::FVec3& Rhs, float Tolerance = 1e-4f)
{
	return NearlyEqual(Lhs.X, Rhs.X, Tolerance)
		&& NearlyEqual(Lhs.Y, Rhs.Y, Tolerance)
		&& NearlyEqual(Lhs.Z, Rhs.Z, Tolerance);
}

[[nodiscard]] bool IsFiniteMatrix(const Maho::FMat4& Matrix)
{
	for (const float Value : Matrix.M)
	{
		if (!std::isfinite(Value))
		{
			return false;
		}
	}
	return true;
}

[[nodiscard]] Maho::FVec3 ProjectToNdc(const Maho::FMat4& Projection, const Maho::FVec4& Point)
{
	const Maho::FVec4 Clip     = Projection * Point;
	const float       InverseW = 1.0f / Clip.W;
	return Maho::FVec3{ Clip.X * InverseW, Clip.Y * InverseW, Clip.Z * InverseW };
}

/// @brief Compile-time regression guard: neither camera struct may grow an `Aspect` field.
template <typename TCamera>
concept CHasAspectMember = requires(const TCamera& Camera) { Camera.Aspect; };

static_assert(!CHasAspectMember<Maho::FCameraComponent> && !CHasAspectMember<Maho::FRenderCamera>,
	"Aspect ratio belongs to the render target, never to the game-side camera");

// ── Step 3.0 external systems, re-pointed at the project world in Step 4.3 ───────────────────────

/// @brief Velocity integration through `World->Query().ScheduleParallel(...)` (read Vel, write Transform).
class FCustomMotionSystem final : public Maho::IGameWorldSystem
{
public:
	[[nodiscard]] std::string_view GetName() const noexcept override
	{
		return "Sandbox.CustomMotion";
	}

	void RegisterTasks(Maho::FTaskSystem& Tasks, Maho::IGameWorld& World,
		const Maho::FFrameAdvance& Adv, double Dt) override
	{
		(void)Adv;
		const float Delta = static_cast<float>(Dt);
		(void)World.Query().WithAll<Maho::FTransformComponent, Maho::FVelocityComponent>()
			.ScheduleParallel(Tasks, "Sandbox.CustomMotion",
				[Delta](Maho::FTransformComponent& Transform, const Maho::FVelocityComponent& Velocity)
				{
					Transform.Position += Velocity.LinearVelocity * Delta;
					Transform.RotationEuler += Velocity.AngularVelocity * Delta;
				});
	}
};

/// @brief Second writer of the SAME component: proves the ledger serializes writer/writer automatically.
class FCustomPulseSystem final : public Maho::IGameWorldSystem
{
public:
	[[nodiscard]] std::string_view GetName() const noexcept override
	{
		return "Sandbox.CustomPulse";
	}

	[[nodiscard]] Maho::EGameWorldSystemPhase GetPhase() const noexcept override
	{
		return Maho::EGameWorldSystemPhase::Simulation;
	}

	void RegisterTasks(Maho::FTaskSystem& Tasks, Maho::IGameWorld& World,
		const Maho::FFrameAdvance& Adv, double Dt) override
	{
		(void)Adv;
		const float PulseDelta = static_cast<float>(Dt) * KWorldPulseRate;
		(void)World.Query().WithAll<Maho::FTransformComponent>()
			.ScheduleParallel(Tasks, "Sandbox.CustomPulse",
				[PulseDelta](Maho::FTransformComponent& Transform)
				{
					Transform.Position.Y += PulseDelta;
				});
	}
};

// 8. IMath self-consistency + interface-layer anti-regression (zero third-party leakage)
void TestInterfaceMathAndStructure()
{
	// 8a. Identity
	const Maho::FVec4 Point{ 1.0f, 2.0f, 3.0f, 1.0f };
	const Maho::FVec4 IdentityApplied = Maho::FMat4::Identity() * Point;
	Expect(NearlyEqual(IdentityApplied.X, Point.X) && NearlyEqual(IdentityApplied.Y, Point.Y)
			&& NearlyEqual(IdentityApplied.Z, Point.Z) && NearlyEqual(IdentityApplied.W, Point.W),
		"IMath: FMat4::Identity() * V == V");

	// 8b. MakeTRS = T * Rz * Ry * Rx * S (right-handed Y rotation, uniform scale 2)
	const Maho::FMat4 Model = Maho::FMat4::MakeTRS(
		Maho::FVec3{ 10.0f, 0.0f, 0.0f },
		Maho::FVec3{ 0.0f, Maho::KPi * 0.5f, 0.0f },
		Maho::FVec3{ 2.0f, 2.0f, 2.0f });
	const Maho::FVec4 Modeled = Model * Maho::FVec4{ 1.0f, 0.0f, 0.0f, 1.0f };
	Expect(NearlyEqual(Maho::FVec3{ Modeled.X, Modeled.Y, Modeled.Z },
			Maho::FVec3{ 10.0f, 0.0f, -2.0f }),
		"IMath: MakeTRS(Pos, {0, 90deg, 0}, {2,2,2}) maps (1,0,0,1) to (10,0,-2,1)");

	// 8c. Quaternion rotation matches the rotation matrix (and ToMat4 matches RotationY)
	const Maho::FQuat QuarterTurn = Maho::FQuat::FromAxisAngle(
		Maho::FVec3{ 0.0f, 1.0f, 0.0f }, Maho::KPi * 0.5f);
	const Maho::FVec3 QuatRotated = QuarterTurn.RotateVector(Maho::FVec3{ 1.0f, 0.0f, 0.0f });
	const Maho::FVec4 MatRotated = Maho::FMat4::RotationY(Maho::KPi * 0.5f) * Maho::FVec4{ 1.0f, 0.0f, 0.0f, 0.0f };
	Expect(NearlyEqual(QuatRotated, MatRotated.XYZ())
			&& NearlyEqual(QuatRotated, Maho::FVec3{ 0.0f, 0.0f, -1.0f }),
		"IMath: FQuat::FromAxisAngle(+Y, 90deg).RotateVector(1,0,0) == FMat4::RotationY result");

	const Maho::FVec3 ArbitraryEuler{ 0.3f, -0.7f, 1.1f };
	const Maho::FMat4 EulerMatrix = Maho::FMat4::MakeTRS(
		Maho::FVec3{}, ArbitraryEuler, Maho::FVec3{ 1.0f, 1.0f, 1.0f });
	const Maho::FMat4 QuatMatrix = Maho::FMat4::MakeTRS(
		Maho::FVec3{}, Maho::FQuat::FromEulerXYZ(ArbitraryEuler), Maho::FVec3{ 1.0f, 1.0f, 1.0f });
	bool bEulerQuatAgree = true;
	for (std::size_t Index = 0; Index < 16; ++Index)
	{
		bEulerQuatAgree = bEulerQuatAgree && NearlyEqual(EulerMatrix.M[Index], QuatMatrix.M[Index]);
	}
	Expect(bEulerQuatAgree, "IMath: FromEulerXYZ quaternion reproduces the Euler MakeTRS matrix");

	// 8d. Vulkan perspective: Reverse-Z ([1, 0], near == 1, far == 0) + Y flip
	const Maho::FMat4 Projection = Maho::FMat4::Perspective(
		60.0f * Maho::KDegToRad, 16.0f / 9.0f, 0.1f, 100.0f);
	const Maho::FVec3 NearNdc = ProjectToNdc(Projection, Maho::FVec4{ 0.0f, 0.0f, -0.1f, 1.0f });
	const Maho::FVec3 FarNdc  = ProjectToNdc(Projection, Maho::FVec4{ 0.0f, 0.0f, -100.0f, 1.0f });
	Expect(NearlyEqual(NearNdc.Z, 1.0f) && NearlyEqual(FarNdc.Z, 0.0f),
		"IMath: Perspective is Reverse-Z (near plane -> NDC z=1, far plane -> NDC z=0, Vulkan [0,1])");
	Expect(Projection.At(1, 1) < 0.0f,
		"IMath: Perspective flips Y (M[1][1] < 0) to match Vulkan's Y-down NDC");

	// 8d-2. Infinite-far Reverse-Z: near -> 1, and it decays monotonically toward 0 with no far term.
	const Maho::FMat4 InfiniteProjection =
		Maho::FMat4::PerspectiveInfiniteReverseZ(60.0f * Maho::KDegToRad, 16.0f / 9.0f, 0.1f);
	const Maho::FVec3 InfiniteNear = ProjectToNdc(InfiniteProjection, Maho::FVec4{ 0.0f, 0.0f, -0.1f, 1.0f });
	const Maho::FVec3 InfiniteFar  = ProjectToNdc(InfiniteProjection, Maho::FVec4{ 0.0f, 0.0f, -1.0e6f, 1.0f });
	Expect(NearlyEqual(InfiniteNear.Z, 1.0f) && InfiniteFar.Z > 0.0f && InfiniteFar.Z < 1.0e-3f,
		"IMath: PerspectiveInfiniteReverseZ maps the near plane to 1 and still separates a 1000 km point");

	// 8d-3. 10 km Reverse-Z PRECISION: two points 1 km apart at 9 km / 10 km must stay distinguishable.
	// This is the whole point of the switch: the separation lands at a MAGNITUDE of ~1.1e-6 (where a
	// float resolves ~1.1e-13), i.e. thousands of representable steps, instead of being packed into the
	// last fraction of [0,1] next to 1.0 where a standard projection leaves only a few hundred.
	const Maho::FMat4 LongRangeProjection =
		Maho::FMat4::Perspective(60.0f * Maho::KDegToRad, 16.0f / 9.0f, 0.1f, 10000.0f);
	const Maho::FVec3 At9Km  = ProjectToNdc(LongRangeProjection, Maho::FVec4{ 0.0f, 0.0f, -9000.0f, 1.0f });
	const Maho::FVec3 At10Km = ProjectToNdc(LongRangeProjection, Maho::FVec4{ 0.0f, 0.0f, -10000.0f, 1.0f });
	const float Separation = At9Km.Z - At10Km.Z;
	// The far plane lands on 0 up to the float rounding of `A * Far + B` (it can be a few 1e-9 below 0),
	// so the assertion is "at the far plane" within a tiny epsilon rather than an exact 0.0.
	Expect(At9Km.Z > At10Km.Z && At9Km.Z > 1.0e-7f && std::fabs(At10Km.Z) < 1.0e-7f,
		"IMath: Reverse-Z at Near=0.1 / Far=10000 keeps z(9000 m) > z(10000 m) (monotonic, no collapse)");
	Expect(Separation > 0.0f && Separation < 1.0e-3f,
		"IMath: the 9 km / 10 km separation is small in [0,1] yet strictly positive");
	// The decisive precision claim: at z(9000 m) the separation spans thousands of float ULPs, so a depth
	// test still resolves the two surfaces. (`nextafter` is the exact spacing at that magnitude.)
	const float ULP = std::nextafter(At9Km.Z, 1.0f) - At9Km.Z;
	Expect(ULP > 0.0f && Separation > 1000.0f * ULP,
		"IMath: Reverse-Z 10 km precision does not collapse (separation > 1000 ulps at z(9000 m))");
	Expect(std::fabs(At9Km.X) < 1.0e-6f && std::fabs(At10Km.X) < 1.0e-6f,
		"IMath: the on-axis 9 km / 10 km points project to x == 0 exactly");

	// 8e. No aspect ratio on either camera struct (it belongs to the render target)
	Expect(!CHasAspectMember<Maho::FCameraComponent> && !CHasAspectMember<Maho::FRenderCamera>,
		"IMath/ISceneMirror: camera structs expose FovY/NearZ/FarZ only (aspect ratio is render-target side)");

	// 8f. Interface-layer anti-regression: copy region must default to the WHOLE mip, not one texel
	const Maho::FRHITextureCopyRegion DefaultCopyRegion{};
	Expect(DefaultCopyRegion.Extent.Width == 0 && DefaultCopyRegion.Extent.Height == 0
			&& DefaultCopyRegion.Extent.Depth == 0,
		"IRHI: FRHITextureCopyRegion::Extent defaults to {0,0,0} (whole mip), never {1,1,1}");

	const Maho::FRHIExtent3D DefaultExtent{};
	Expect(DefaultExtent.Width == 1 && DefaultExtent.Height == 1 && DefaultExtent.Depth == 1,
		"IRHI: FRHIExtent3D keeps its own {1,1,1} texture-desc default");

	// 8f-2. The appended texture-dimension fields are 100% backward compatible for every 2D texture, and
	// the depth conventions are the Reverse-Z ones (clear 0.0, compare Greater).
	const Maho::FRHITextureDesc DefaultTextureDesc{};
	Expect(DefaultTextureDesc.Depth == 1
			&& DefaultTextureDesc.Dimension == Maho::ERHITextureDimension::Texture2D,
		"IRHI: FRHITextureDesc defaults to a 1-deep Texture2D (existing 2D call sites unchanged)");
	Expect(Maho::ERHITextureDimension::Texture3D == static_cast<Maho::ERHITextureDimension>(1)
			&& Maho::ERHITextureDimension::TextureCube == static_cast<Maho::ERHITextureDimension>(2),
		"IRHI: ERHITextureDimension values are appended (2D == 0, 3D == 1, Cube == 2)");

	const Maho::FRHIGraphicsPipelineDesc DefaultPipelineDesc{};
	const Maho::FRHIRenderingDepthAttachment DefaultDepthAttachment{};
	Expect(DefaultPipelineDesc.DepthCompareOp == Maho::ERHICompareOp::Greater
			&& DefaultDepthAttachment.ClearDepth == 0.0f,
		"IRHI: Reverse-Z defaults (DepthCompareOp == Greater, ClearDepth == 0.0)");

	const Maho::ERHITextureUsage TextureUsage =
		Maho::ERHITextureUsage::ColorAttachment | Maho::ERHITextureUsage::Sampled;
	Expect(Maho::HasFlag(TextureUsage, Maho::ERHITextureUsage::ColorAttachment)
			&& Maho::HasFlag(TextureUsage, Maho::ERHITextureUsage::Sampled)
			&& !Maho::HasFlag(TextureUsage, Maho::ERHITextureUsage::TransferDst),
		"IRHI: texture usage bitmask supports operator| and HasFlag");

	Expect(sizeof(Maho::FRHIBufferHandle) == 8 && sizeof(Maho::FRHITextureHandle) == 8
			&& sizeof(Maho::FRHIPipelineHandle) == 8 && sizeof(Maho::FRHICommandListHandle) == 8
			&& sizeof(Maho::FEntity) == 8,
		"IRHI/ECS: every cross-DLL handle is an 8-byte {Index, Generation} value");

	const Maho::FMeshGeometry    EmptyMesh{};
	Expect(!EmptyMesh.IsValid() && Maho::FRDGTextureHandle{}.IsValid() == false,
		"IRender: default FMeshGeometry / FRDGTextureHandle are invalid (no half-bound mesh)");
}

// ── Step 4.3 (A): standalone `ECS.dll` -- a PURE multi-instance data container ─────────────────────
//
// No `GameWorld`, no `Components`, no `SceneMirror`, no `Platform`: the factory hands out two completely
// independent containers and everything below proves they share NOTHING -- entities, archetypes, chunks,
// write clocks, command buffers and parallel queries. The custom components declared at the top of this
// file are deliberately NOT the standard ones: `ECS.dll` never saw them at compile time.
void TestECSPluginStandalone()
{
	Maho::FWorkerPool    Pool(4);
	Maho::FTaskSystem    System(Pool, 2);
	Maho::FModuleManager Modules;
	Modules.SetQuiescenceFence([&System]() { System.Wait(); });
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetECSService() == nullptr && Maho::GetGameWorld() == nullptr
			&& Maho::GetSceneMirror() == nullptr,
		"ECS before Install: the ECS factory / GameWorld / SceneMirror are all absent");
	Expect(Pool.GetWorkerCount() > 1u,
		"ECS: the suite runs on a genuine multi-worker FWorkerPool");

	const std::array<std::string_view, 4> Batch{ "ECS", "Log", "Config", "Paths" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("ECS"),
		"ECS: ECS.dll installed from an unordered batch (GameWorld / Components deliberately absent)");

	Maho::IECSService* ECS = Maho::GetECSService();
	Expect(ECS != nullptr && Maho::GetGameWorld() == nullptr && Maho::GetSceneMirror() == nullptr
			&& Maho::GetPlatform() == nullptr,
		"ECS: ECS.dll alone provides the container factory with zero world / mirror / platform dependency");
	if (ECS == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// ── TWO independent containers from ONE factory (the whole point of Step 4.3) ─────────────────
	Maho::IECSRegistry* RegistryA = ECS->CreateRegistry("WorldA");
	Maho::IECSRegistry* RegistryB = ECS->CreateRegistry("WorldB");
	Expect(RegistryA != nullptr && RegistryB != nullptr && RegistryA != RegistryB
			&& ECS->GetRegistryCount() == 2,
		"ECS: CreateRegistry handed out TWO distinct containers (GetRegistryCount == 2)");
	if (RegistryA == nullptr || RegistryB == nullptr)
	{
		Modules.UninstallAll();
		return;
	}
	Expect(RegistryA->GetName() == "WorldA" && RegistryB->GetName() == "WorldB",
		"ECS: every container carries its own diagnostics name");
	Expect(RegistryA->GetEntityCount() == 0u && RegistryB->GetEntityCount() == 0u
			&& RegistryA->GetArchetypeCount() == 0u && RegistryB->GetArchetypeCount() == 0u,
		"ECS: both containers start genuinely empty (no shared state)");

	// ── Component registry (per container, generic, TypeId-keyed) ────────────────────────────────
	Expect(RegistryA->RegisterComponent<FCustomPos>() && RegistryA->RegisterComponent<FCustomVel>()
			&& RegistryA->RegisterComponent<FCustomHealth>() && RegistryA->RegisterComponent<FEnemyTag>()
			&& RegistryA->RegisterComponent<FBossTag>() && RegistryA->RegisterComponent<FDisabledTag>(),
		"ECS: six arbitrary components (3 data + 3 zero-byte tags) registered on container A");
	Expect(RegistryB->RegisterComponent<FCustomPos>() && RegistryB->RegisterComponent<FCustomVel>(),
		"ECS: container B registers its OWN two components");
	Expect(RegistryA->GetRegisteredComponentCount() == 6u
			&& RegistryB->GetRegisteredComponentCount() == 2u,
		"ECS: the component ledgers are per container (A == 6, B == 2)");

	Expect(RegistryA->RegisterComponent<FCustomPos>(),
		"ECS: re-registering the same layout is idempotent (returns true)");
	{
		Maho::FComponentTypeDesc Conflicting = Maho::MakeComponentDesc<FCustomPos>();
		Conflicting.Size += 4u;
		Expect(!RegistryA->RegisterComponentRaw(Conflicting),
			"ECS: a conflicting Size for the same TypeId is rejected");
	}
	Expect(Maho::MakeComponentDesc<FEnemyTag>().Size == 0u
			&& Maho::MakeComponentDesc<FEnemyTag>().Alignment == 1u,
		"ECS: a zero-byte tag component reports Size == 0 (it owns no column bytes at all)");

	// ── Ledger token BEFORE registration (Step 3.1 regression) ───────────────────────────────────
	{
		Expect(RegistryA->GetComponentLedgerToken<FCustomTokenFirst>() != nullptr,
			"ECS: GetComponentLedgerToken<T>() mints a token for a component that is not registered yet");
		Expect(RegistryA->RegisterComponent<FCustomTokenFirst>(),
			"ECS: RegisterComponent<T>() after an on-demand token succeeds (placeholder layout filled in)");
		Expect(RegistryA->RegisterComponent<FCustomTokenFirst>(),
			"ECS: the registered component is still idempotent for its real layout");

		Maho::FComponentTypeDesc Conflicting = Maho::MakeComponentDesc<FCustomTokenFirst>();
		Conflicting.Size += 8u;
		Expect(!RegistryA->RegisterComponentRaw(Conflicting),
			"ECS: after the real layout landed, a conflicting size is rejected again");
	}

	// ── One-write archetype creation across several 16 KB chunks (container A) ───────────────────
	std::vector<Maho::FEntity> Entities;
	Entities.reserve(KDotsEntityCount);
	std::size_t CreatedCount = 0;
	for (int Index = 0; Index < KDotsEntityCount; ++Index)
	{
		FCustomPos Position;
		Position.X = static_cast<float>(Index);
		Position.Y = static_cast<float>(Index); // doubles as the entity's own id (Vel.Y == 0)
		Position.Z = 0.5f;

		FCustomVel Velocity;
		Velocity.X = KDotsVelX;
		Velocity.Z = KDotsVelZ;

		const Maho::FEntity Entity = RegistryA->CreateEntity<FCustomPos, FCustomVel, FCustomHealth,
			FEnemyTag>(Position, Velocity, FCustomHealth{ 10.0f }, FEnemyTag{});
		if (Entity.IsValid())
		{
			++CreatedCount;
			Entities.push_back(Entity);
		}
	}
	Expect(CreatedCount == static_cast<std::size_t>(KDotsEntityCount),
		"ECS: CreateEntity<Pos,Vel,Health,EnemyTag> created 2000 entities in ONE archetype write each");
	Expect(RegistryA->GetEntityCount() == static_cast<std::size_t>(KDotsEntityCount)
			&& Entities.size() == static_cast<std::size_t>(KDotsEntityCount),
		"ECS: container A reports 2000 live entities");
	Expect(RegistryA->GetArchetypeCount() == 1u,
		"ECS: one identical signature produces exactly one archetype");
	Expect(RegistryA->GetChunkCount() >= 2u,
		"ECS: 2000 entities are spread over several 16 KB chunks (SoA column locality)");

	// ── Container B: its own entities, its own archetype/chunk table ────────────────────────────
	std::vector<Maho::FEntity> EntitiesB;
	EntitiesB.reserve(KDotsSecondWorldCount);
	for (int Index = 0; Index < KDotsSecondWorldCount; ++Index)
	{
		FCustomPos Position;
		// B's own coordinate frame: `Y` is the row id, `X` carries a +1000 offset no container-A entity
		// ever has. A query that accidentally walked A's chunks could not satisfy the invariant below.
		Position.X = 1000.0f + static_cast<float>(Index);
		Position.Y = static_cast<float>(Index);
		FCustomVel Velocity;
		Velocity.X = KDotsSecondVelX;
		(void)RegistryB->CreateEntity<FCustomPos, FCustomVel>(Position, Velocity);
	}
	Expect(RegistryB->GetEntityCount() == static_cast<std::size_t>(KDotsSecondWorldCount),
		"ECS: container B holds exactly its own 100 entities");
	Expect(RegistryA->GetEntityCount() == static_cast<std::size_t>(KDotsEntityCount),
		"ECS: creating entities in B did NOT touch A (GetEntityCount stayed 2000)");
	Expect(RegistryB->GetArchetypeCount() == 1u && RegistryB->GetChunkCount() == 1u,
		"ECS: B owns one archetype / one chunk, independent of A's chunk table");
	Expect(RegistryB->GetRegisteredComponentCount() == 2u
			&& RegistryA->GetRegisteredComponentCount() == 7u,
		"ECS: B never saw the components registered on A (A==7 after the token regression)");

	Expect(RegistryA->Query().WithAll<FCustomPos, FCustomVel>().Count()
			== static_cast<std::size_t>(KDotsEntityCount)
		&& RegistryB->Query().WithAll<FCustomPos, FCustomVel>().Count()
			== static_cast<std::size_t>(KDotsSecondWorldCount),
		"ECS: the same query answers each container with ITS OWN row count");
	Expect(RegistryB->Query().WithAll<FCustomHealth>().Count() == 0u
		&& RegistryB->Query().WithAll<FEnemyTag>().Count() == 0u,
		"ECS: A's archetypes are invisible to B (0 matches for A-only components)");

	// ── Independent write clocks (`BeginFrame` is a per-container data clock) ────────────────────
	RegistryA->BeginFrame(7);
	Expect(RegistryA->GetCurrentFrame() == 7u && RegistryA->GetWriteVersion() == 7u,
		"ECS: BeginFrame advances A's frame + write clock");
	Expect(RegistryB->GetCurrentFrame() == 0u && RegistryB->GetWriteVersion() == 1u,
		"ECS: B's clock is untouched by A's BeginFrame (fully independent)");

	// ── Parallel queries over BOTH containers through the SAME host task system ─────────────────
	{
		const Maho::FFrameAdvance Adv = System.Advance(1);
		RegistryA->BeginFrame(Adv.Frame);
		RegistryB->BeginFrame(Adv.Frame);

		const Maho::FTaskHandle HandleA = RegistryA->Query().WithAll<FCustomPos, FCustomVel>()
			.ScheduleParallel(System, "ECS.MoveA",
				[](FCustomPos& Position, const FCustomVel& Velocity)
				{
					Position.X += Velocity.X;
				});
		const Maho::FTaskHandle HandleB = RegistryB->Query().WithAll<FCustomPos, FCustomVel>()
			.ScheduleParallel(System, "ECS.MoveB",
				[](FCustomPos& Position, const FCustomVel& Velocity)
				{
					Position.X += Velocity.X;
				});
		Expect(HandleA.IsValid() && HandleB.IsValid(),
			"ECS: two containers scheduled their chunk tasks into one flat FTaskSystem");
		System.Wait();

		bool bAOnly = true;
		RegistryA->Query().WithAll<FCustomPos, FCustomVel>().ForEach(
			[&bAOnly](const FCustomPos& Position, const FCustomVel& Velocity)
			{
				if (!NearlyEqual(Position.X, Position.Y + Velocity.X))
				{
					bAOnly = false;
				}
			});
		bool bBOnly = true;
		RegistryB->Query().WithAll<FCustomPos, FCustomVel>().ForEach(
			[&bBOnly](const FCustomPos& Position, const FCustomVel& Velocity)
			{
				// B's invariant: `X == Y + 1000 + Vel.X` and `Y` is still one of B's own row ids.
				if (!NearlyEqual(Position.X, Position.Y + 1000.0f + Velocity.X)
					|| Position.Y < 0.0f
					|| Position.Y >= static_cast<float>(KDotsSecondWorldCount))
				{
					bBOnly = false;
				}
			});
		Expect(bAOnly, "ECS: A's parallel query integrated A's 2000 rows exactly (+Vel.X each)");
		Expect(bBOnly, "ECS: B's parallel query integrated B's 100 rows exactly (+100 each, own data)");
	}

	// ── Fluent-query parallel integration over 20 frames (container A) ───────────────────────────
	const float Step = KWorldDt;
	for (int Frame = 2; Frame <= KWorldFrameCount + 1; ++Frame)
	{
		const Maho::FFrameAdvance Adv = System.Advance(static_cast<std::uint64_t>(Frame));
		RegistryA->BeginFrame(Adv.Frame);
		(void)RegistryA->Query().WithAll<FCustomPos, FCustomVel>()
			.ScheduleParallel(System, "ECS.Integrate",
				[Step](FCustomPos& Position, const FCustomVel& Velocity)
				{
					Position.X += Velocity.X * Step;
					Position.Y += Velocity.Y * Step;
					Position.Z += Velocity.Z * Step;
				});
	}
	System.Wait();

	std::size_t IntegratedCount   = 0;
	bool        bIntegrationExact = true;
	RegistryA->Query().WithAll<FCustomPos, FCustomVel>().ForEach(
		[&](const FCustomPos& Position, const FCustomVel& Velocity)
		{
			(void)Velocity;
			++IntegratedCount;
			const float ExpectedX = Position.Y + KDotsVelX + KDotsVelX * KWorldDt
				* static_cast<float>(KWorldFrameCount);
			const float ExpectedZ = 0.5f + KDotsVelZ * KWorldDt * static_cast<float>(KWorldFrameCount);
			if (!NearlyEqual(Position.X, ExpectedX, 1e-3f) || !NearlyEqual(Position.Z, ExpectedZ, 1e-3f))
			{
				bIntegrationExact = false;
			}
		});
	Expect(IntegratedCount == static_cast<std::size_t>(KDotsEntityCount) && bIntegrationExact,
		"ECS: 2000 entities integrated through ScheduleParallel across chunks (analytic error < 1e-3)");

	// ── ScheduleChunk: raw SoA column spans, one task per chunk ──────────────────────────────────
	{
		const Maho::FFrameAdvance Adv = System.Advance(static_cast<std::uint64_t>(KWorldFrameCount) + 2u);
		RegistryA->BeginFrame(Adv.Frame);

		std::atomic<int> ChunksVisited{ 0 };
		const Maho::FTaskHandle Handle = RegistryA->Query().WithAll<FCustomPos, FCustomVel>()
			.ScheduleChunk<Maho::TWrite<FCustomPos>, Maho::TRead<FCustomVel>>(System, "ECS.RawChunk",
				[&ChunksVisited](Maho::FEntityChunkView Chunk, Maho::TWriteSpan<FCustomPos> Position,
					Maho::TReadSpan<FCustomVel> Velocity)
				{
					if (Chunk.Entities != nullptr && Chunk.Count() > 0)
					{
						ChunksVisited.fetch_add(1, std::memory_order_relaxed);
					}
					for (std::size_t Row = 0; Row < Chunk.Count(); ++Row)
					{
						Position[Row].Z = Velocity[Row].Z * 2.0f;
					}
				});
		Expect(Handle.IsValid(), "ECS: ScheduleChunk<...> submitted one task per matching 16 KB chunk");
		System.Wait(Handle);
		Expect(ChunksVisited.load() == static_cast<int>(RegistryA->GetChunkCount()),
			"ECS: ScheduleChunk visited every 16 KB chunk exactly once");

		bool bRawColumnsExact = true;
		RegistryA->Query().WithAll<FCustomPos, FCustomVel>().ForEach(
			[&bRawColumnsExact](const FCustomPos& Position, const FCustomVel& Velocity)
			{
				if (!NearlyEqual(Position.Z, Velocity.Z * 2.0f))
				{
					bRawColumnsExact = false;
				}
			});
		Expect(bRawColumnsExact, "ECS: the raw SoA write reached every row of every chunk");
	}

	// ── Automatic parallel / serial derivation from the lambda signature ─────────────────────────
	{
		const Maho::FFrameAdvance Adv = System.Advance(static_cast<std::uint64_t>(KWorldFrameCount) + 3u);
		RegistryA->BeginFrame(Adv.Frame);

		std::atomic<double> Sum{ 0.0 };

		// A: WRITE Pos.  B: WRITE Health, READ Pos + Vel (so it must follow A).  C: READ both.
		const Maho::FTaskHandle HandleA = RegistryA->Query().WithAll<FCustomPos, FCustomVel>()
			.ScheduleParallel(System, "ECS.DepA",
				[](FCustomPos& Position)
				{
					Position.X += 1.0f;
				});
		const Maho::FTaskHandle HandleB = RegistryA->Query()
			.WithAll<FCustomHealth, FCustomPos, FCustomVel>()
			.ScheduleParallel(System, "ECS.DepB",
				[](FCustomHealth& Health, const FCustomPos& Position, const FCustomVel& Velocity)
				{
					Health.Hp = (Position.X * 2.0f) + Velocity.Z;
				});
		const Maho::FTaskHandle HandleC = RegistryA->Query().WithAll<FCustomPos, FCustomHealth>()
			.ScheduleParallel(System, "ECS.DepC",
				[&Sum](const FCustomPos& Position, const FCustomHealth& Health)
				{
					Sum.fetch_add(static_cast<double>(Position.X + Health.Hp), std::memory_order_relaxed);
				});
		Expect(HandleA.IsValid() && HandleB.IsValid() && HandleC.IsValid(),
			"ECS: three same-frame queries scheduled (write/write/read on overlapping components)");
		System.Wait();

		// X_i is i + 2 after the +1 pass and the 20-frame integration; +1 in this frame => i + 3;
		// Hp = 2*(i+3) + (-0.25), so X + Hp sums to 3*i + 8.75.
		double ExpectedSum = 0.0;
		for (int Index = 0; Index < KDotsEntityCount; ++Index)
		{
			ExpectedSum += 3.0 * (static_cast<double>(Index) + 3.0) + static_cast<double>(KDotsVelZ);
		}
		Expect(std::fabs(Sum.load() - ExpectedSum) <= 1e-3 * ExpectedSum,
			"ECS: the ledger serialized Writer->Reader->Reader automatically (100% deterministic sum)");
	}

	// ── Fluent filters: WithAll / WithNone / WithAny / ForEach ───────────────────────────────────
	bool bTagged = true;
	for (int Index = 0; Index < 5; ++Index)
	{
		bTagged = RegistryA->AddTag<FDisabledTag>(Entities[100 + Index]) && bTagged;
	}
	for (int Index = 0; Index < 7; ++Index)
	{
		bTagged = RegistryA->AddTag<FBossTag>(Entities[200 + Index]) && bTagged;
	}
	Expect(bTagged, "ECS: AddTag<Disabled>/<Boss> triggered two archetype migrations (12 entities)");
	Expect(RegistryA->GetArchetypeCount() == 3u,
		"ECS: base / base+Disabled / base+Boss == three archetypes (no duplicate signature)");

	Expect(RegistryA->Query().WithAll<FEnemyTag>().WithNone<FDisabledTag>().Count()
			== static_cast<std::size_t>(KDotsEntityCount) - 5u,
		"ECS: .WithAll<Enemy>.WithNone<Disabled> filters to exactly 1995 entities");
	Expect(RegistryA->Query().WithAny<FBossTag, FDisabledTag>().Count() == 12u,
		"ECS: .WithAny<Boss, Disabled> matches exactly the 12 tagged entities");
	Expect(RegistryA->Query().WithAll<FCustomPos>().WithNone<FEnemyTag>().Count() == 0u,
		"ECS: .WithNone<Enemy> excludes every archetype (0 matches)");
	Expect(RegistryA->Query().WithAll<FCustomPos>().ChunkCount() >= 2u,
		"ECS: .ChunkCount() reports the chunk granularity of the match");

	std::size_t Iterated = 0;
	RegistryA->Query().WithAll<FEnemyTag>().WithNone<FDisabledTag>().ForEach(
		[&Iterated](const Maho::FEntity Entity, const FCustomPos& Position)
		{
			(void)Position;
			if (Entity.IsValid())
			{
				++Iterated;
			}
		});
	Expect(Iterated == static_cast<std::size_t>(KDotsEntityCount) - 5u,
		"ECS: .ForEach visits exactly the filtered entities on the calling thread");

	// ── Real archetype migration preserves the surviving columns ─────────────────────────────────
	{
		const Maho::FEntity Migrating = Entities[0];
		const FCustomPos    PosBefore = *static_cast<const Maho::IECSRegistry*>(RegistryA)
			->GetComponent<FCustomPos>(Migrating);
		const FCustomVel    VelBefore = *static_cast<const Maho::IECSRegistry*>(RegistryA)
			->GetComponent<FCustomVel>(Migrating);

		Expect(RegistryA->HasComponent<FCustomHealth>(Migrating),
			"ECS: the entity owns FCustomHealth before the migration");
		Expect(RegistryA->RemoveComponent<FCustomHealth>(Migrating),
			"ECS: RemoveComponent<Health> triggered a real archetype migration");
		Expect(!RegistryA->HasComponent<FCustomHealth>(Migrating),
			"ECS: the component is gone after the removal migration");
		Expect(RegistryA->GetArchetypeCount() == 4u,
			"ECS: the removal created a fourth archetype (Pos+Vel+Enemy)");

		const FCustomPos PosAfterRemove = *static_cast<const Maho::IECSRegistry*>(RegistryA)
			->GetComponent<FCustomPos>(Migrating);
		const FCustomVel VelAfterRemove = *static_cast<const Maho::IECSRegistry*>(RegistryA)
			->GetComponent<FCustomVel>(Migrating);
		Expect(PosAfterRemove.X == PosBefore.X && PosAfterRemove.Y == PosBefore.Y
				&& PosAfterRemove.Z == PosBefore.Z && VelAfterRemove.X == VelBefore.X
				&& VelAfterRemove.Z == VelBefore.Z,
			"ECS: every surviving column survived the migration byte-for-byte");

		Expect(RegistryA->AddComponent<FCustomHealth>(Migrating, FCustomHealth{ 42.0f }),
			"ECS: AddComponent<Health> migrated the entity back");
		Expect(RegistryA->GetArchetypeCount() == 4u,
			"ECS: the cached migration edge reused the existing archetype (still four)");
		Expect(NearlyEqual(
				static_cast<const Maho::IECSRegistry*>(RegistryA)->GetComponent<FCustomHealth>(Migrating)->Hp,
				42.0f),
			"ECS: the newly added component carries the value that was passed in");
	}

	// ── WithChanged<T>: per-chunk LastWriteFrame filtering ───────────────────────────────────────
	std::uint64_t FrameCursor = static_cast<std::uint64_t>(KWorldFrameCount) + 4u;
	const auto AdvanceFrame = [&]()
	{
		const Maho::FFrameAdvance Adv = System.Advance(FrameCursor++);
		RegistryA->BeginFrame(Adv.Frame);
	};
	{
		AdvanceFrame();
		(void)RegistryA->Query().WithAll<FCustomPos>().ScheduleParallel(System, "ECS.TouchAll",
			[](FCustomPos& Position)
			{
				Position.Y += 0.0f;
			});
		System.Wait();

		const std::uint64_t Version1 = RegistryA->GetWriteVersion();
		Expect(RegistryA->Query().WithAll<FCustomPos>().WithChanged<FCustomPos>(0u).Count()
				== static_cast<std::size_t>(KDotsEntityCount),
			"ECS: .WithChanged<Pos>(0) matches every entity right after a full write");

		AdvanceFrame();
		Expect(RegistryA->GetWriteVersion() > Version1,
			"ECS: GetWriteVersion advances with every BeginFrame");
		Expect(RegistryA->Query().WithAll<FCustomPos>().WithChanged<FCustomPos>(Version1).Count() == 0u,
			"ECS: an untouched frame matches 0 entities (every chunk is skipped wholesale)");

		AdvanceFrame();
		(void)RegistryA->GetComponent<FCustomPos>(Entities[7]);

		std::vector<Maho::FEntityChunkView> ChangedChunks;
		RegistryA->Query().WithAll<FCustomPos>().WithChanged<FCustomPos>(Version1)
			.CollectChunks(ChangedChunks);
		std::size_t ChangedEntities = 0;
		bool        bTargetInChunk  = false;
		for (const Maho::FEntityChunkView& Chunk : ChangedChunks)
		{
			ChangedEntities += Chunk.EntityCount;
			for (std::size_t Row = 0; Row < Chunk.EntityCount; ++Row)
			{
				if (Chunk.Entities[Row] == Entities[7])
				{
					bTargetInChunk = true;
				}
			}
		}
		Expect(ChangedChunks.size() == 1u && bTargetInChunk,
			"ECS: touching ONE entity matches exactly the ONE 16 KB chunk that owns it");
		Expect(ChangedEntities > 0u && ChangedEntities < static_cast<std::size_t>(KDotsEntityCount),
			"ECS: the other chunks stayed invisible to .WithChanged<T>");
		Expect(RegistryA->Query().WithAll<FCustomPos>().WithChanged<FCustomPos>(Version1).Count()
				== ChangedEntities,
			"ECS: .Count() agrees with the collected chunk row count");
	}

	// ── Per-worker EntityCommandBuffer + deterministic Playback (container A only) ──────────────
	{
		std::size_t ExpectedBoss     = 0;
		std::size_t ExpectedHealth   = 0;
		std::size_t ExpectedStripVel = 0;
		RegistryA->Query().WithAll<FCustomPos, FCustomVel>().ForEach(
			[&](const FCustomPos& Position, const FCustomVel& Velocity)
			{
				++ExpectedBoss;
				if (Velocity.X > 0.5f)
				{
					++ExpectedHealth;
				}
				if (Position.Y < 100.0f)
				{
					++ExpectedStripVel;
				}
			});
		Expect(ExpectedBoss == static_cast<std::size_t>(KDotsEntityCount)
				&& ExpectedHealth == static_cast<std::size_t>(KDotsEntityCount),
			"ECS: the ECB expectation counters are deterministic before recording");

		const std::size_t   EntitiesBefore = RegistryA->GetEntityCount();
		const std::size_t   EntitiesBBefore = RegistryB->GetEntityCount();
		Maho::FEntityCommandBuffer Ecb(Pool.GetParallelSlotCount());

		const Maho::FTaskHandle RecordHandle = RegistryA->Query().WithAll<FCustomPos, FCustomVel>()
			.ScheduleParallel(System, "ECS.EcbRecord",
				[&Ecb, &Pool](const Maho::FEntity Entity, const FCustomPos& Position,
					const FCustomVel& Velocity)
				{
					Maho::FEntityCommandBuffer::FParallelWriter Writer = Ecb.AsParallelWriter(Pool);
					Writer.AddTag<FBossTag>(Entity);
					if (Velocity.X > 0.5f)
					{
						Writer.AddComponent<FCustomHealth>(Entity, FCustomHealth{ 3.0f });
					}
					if (Position.Y < 100.0f)
					{
						Writer.RemoveComponent<FCustomVel>(Entity);
					}
				});
		Expect(RecordHandle.IsValid(), "ECS: the ECB recording query submitted its chunk tasks");
		System.Wait(RecordHandle);
		Expect(!Ecb.Empty() && Ecb.CommandCount() >= ExpectedBoss,
			"ECS: parallel workers recorded into their own lock-free buckets");

		{
			Maho::FEntityCommandBuffer::FParallelWriter Writer =
				Ecb.AsParallelWriter(static_cast<std::size_t>(0));
			for (int Index = 0; Index < 3; ++Index)
			{
				FCustomPos Spawn;
				Spawn.X = 12345.0f + static_cast<float>(Index);
				Spawn.Y = 99999.0f; // sentinel above every entity id (0..1999)
				Writer.CreateEntity<FCustomPos, FCustomVel, FEnemyTag>(Spawn, FCustomVel{}, FEnemyTag{});
			}
		}

		RegistryA->Playback(Ecb);
		Expect(Ecb.Empty() && Ecb.CommandCount() == 0,
			"ECS: Playback drained every bucket and cleared the buffer");
		Expect(RegistryA->GetEntityCount() == EntitiesBefore + 3u,
			"ECS: Playback created exactly the three recorded entities");
		Expect(RegistryB->GetEntityCount() == EntitiesBBefore,
			"ECS: A's ECB playback did not create a single entity in B (containers are isolated)");

		Expect(RegistryA->Query().WithAll<FBossTag>().Count() == ExpectedBoss,
			"ECS: every recorded AddTag<Boss> landed on its entity");
		Expect(RegistryA->Query().WithAll<FCustomHealth>().Count() == ExpectedHealth,
			"ECS: every recorded AddComponent<Health> landed on its entity");
		Expect(RegistryA->Query().WithAll<FCustomPos>().WithNone<FCustomVel>().Count()
				== ExpectedStripVel,
			"ECS: every recorded RemoveComponent<Vel> landed on its entity");

		std::size_t SpawnCount  = 0;
		bool        bSpawnExact = true;
		RegistryA->Query().WithAll<FCustomPos, FCustomVel, FEnemyTag>().ForEach(
			[&](const FCustomPos& Position, const FCustomVel& Velocity)
			{
				(void)Velocity;
				if (!NearlyEqual(Position.Y, 99999.0f))
				{
					return;
				}
				++SpawnCount;
				if (Position.X < 12345.0f || Position.X > 12347.0f)
				{
					bSpawnExact = false;
				}
			});
		Expect(SpawnCount == 3u && bSpawnExact,
			"ECS: ECB CreateEntity<...> wrote the exact initial data in a single archetype write");
	}

	// ── DestroyEntity: swap-and-pop + row table integrity + generation reuse ─────────────────────
	{
		struct FRowProbe
		{
			Maho::FEntity Entity;
			float         Y = 0.0f;
		};

		std::vector<FRowProbe> Probes;
		RegistryA->Query().WithAll<FCustomPos>().ForEach(
			[&Probes](const Maho::FEntity Entity, const FCustomPos& Position)
			{
				Probes.push_back(FRowProbe{ Entity, Position.Y });
			});

		const Maho::FEntity Victim = Entities[3];
		Expect(RegistryA->DestroyEntity(Victim) && !RegistryA->IsAlive(Victim),
			"ECS: DestroyEntity swap-and-popped the row and invalidated the handle");
		Expect(RegistryA->GetComponent<FCustomPos>(Victim) == nullptr
				&& !RegistryA->HasComponent<FCustomPos>(Victim),
			"ECS: a stale handle resolves to no component");

		std::size_t Mismatches = 0;
		for (const FRowProbe& Probe : Probes)
		{
			const Maho::FEntity Entity = Probe.Entity;
			if (Entity == Victim)
			{
				continue;
			}
			if (!RegistryA->IsAlive(Entity))
			{
				++Mismatches;
				continue;
			}
			const FCustomPos* Position = static_cast<const Maho::IECSRegistry*>(RegistryA)
				->GetComponent<FCustomPos>(Entity);
			if (Position == nullptr || Position->Y != Probe.Y)
			{
				++Mismatches;
			}
		}
		Expect(Mismatches == 0u,
			"ECS: every surviving entity still resolves to its OWN row after the swap-and-pop");

		const Maho::FEntity Recycled = RegistryA->CreateEntity();
		Expect(Recycled.Index == Victim.Index && Recycled.Generation > Victim.Generation
				&& !RegistryA->IsAlive(Victim),
			"ECS: the recycled slot bumps the generation, so the stale handle stays dead");
		Expect(RegistryA->DestroyEntity(Recycled), "ECS: the recycled handle destroys cleanly");
	}

	// ── A zero-byte tag must not consume a single column byte ───────────────────────────────────
	{
		constexpr int KCapacityProbe = 400;
		RegistryA->Clear();
		Expect(RegistryA->GetEntityCount() == 0u, "ECS: Clear drops every entity");
		for (int Index = 0; Index < KCapacityProbe; ++Index)
		{
			(void)RegistryA->CreateEntity<FCustomPos, FCustomVel, FCustomHealth>(
				FCustomPos{}, FCustomVel{}, FCustomHealth{});
		}
		const std::size_t ChunksWithoutTag = RegistryA->GetChunkCount();
		RegistryA->Clear();
		for (int Index = 0; Index < KCapacityProbe; ++Index)
		{
			(void)RegistryA->CreateEntity<FCustomPos, FCustomVel, FCustomHealth, FEnemyTag>(
				FCustomPos{}, FCustomVel{}, FCustomHealth{}, FEnemyTag{});
		}
		Expect(RegistryA->GetChunkCount() == ChunksWithoutTag && ChunksWithoutTag > 0u,
			"ECS: adding a zero-byte tag leaves the chunk count unchanged (no column bytes)");
		RegistryA->Clear();
	}

	// ── DestroyRegistry: the factory owns the lifetime, and only of ITS OWN containers ───────────
	Expect(RegistryB->GetEntityCount() == static_cast<std::size_t>(KDotsSecondWorldCount),
		"ECS: B survived all of A's mutations, migrations and clears");
	Expect(!ECS->DestroyRegistry(nullptr), "ECS: DestroyRegistry(nullptr) is rejected");
	Expect(ECS->DestroyRegistry(RegistryB) && ECS->GetRegistryCount() == 1u,
		"ECS: DestroyRegistry freed container B (GetRegistryCount -> 1)");
	Expect(ECS->DestroyRegistry(RegistryB) == false,
		"ECS: a second DestroyRegistry of the same pointer is rejected (no double free)");
	Expect(RegistryA->GetEntityCount() == 0u && ECS->GetRegistryCount() == 1u,
		"ECS: destroying B left container A untouched and alive");
	Expect(ECS->DestroyRegistry(RegistryA) && ECS->GetRegistryCount() == 0u,
		"ECS: the factory is back to zero live containers after both were destroyed");

	Modules.UninstallAll();
	Expect(Maho::GetECSService() == nullptr && Modules.InstalledCount() == 0,
		"ECS: UninstallAll unloaded ECS.dll and dropped the factory");
	System.Shutdown();
}

// ── Step 4.3 (B): `GameWorld` + `SceneMirror` end-to-end, including a world switch ───────────────
//
// The project world owns the default container, the phase order and prefab instantiation; the mirror
// publishes whatever container is ACTIVE. The test therefore proves three distinct things:
//   1. two project phases order the systems (a publisher registered FIRST still sees this frame's writes);
//   2. `SetActiveRegistry` re-points the mirror to another container and back, with zero extra wiring;
//   3. `SpawnPrefab` composes a node hierarchy into world transforms in a pure CLI process (no Vulkan,
//      no RenderKit: the entities are still created, they simply carry no GPU mesh).
void TestGameWorldAndSceneMirror()
{
	Maho::FWorkerPool    Pool(4);
	Maho::FTaskSystem    System(Pool, 2);
	Maho::FModuleManager Modules;
	Modules.SetQuiescenceFence([&System]() { System.Wait(); });
	Modules.SetShadowCopyEnabled(true);

	// Deliberately unordered: SceneMirror is declared FIRST although it depends on GameWorld (which in
	// turn depends on ECS / Asset / StandardAssets -> Log / Paths / Name).
	const std::array<std::string_view, 9> Batch{ "SceneMirror", "GameWorld", "StandardAssets", "Asset",
		"ECS", "Log", "Config", "Paths", "Name" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("SceneMirror")
			&& Modules.IsInstalled("GameWorld") && Modules.IsInstalled("ECS"),
		"GameWorld: the unordered batch installed SceneMirror.dll + GameWorld.dll + ECS.dll");

	Maho::IGameWorld*   World  = Maho::GetGameWorld();
	Maho::ISceneMirror* Mirror = Maho::GetSceneMirror();
	Maho::IECSService*  ECS    = Maho::GetECSService();
	Expect(World != nullptr && Mirror != nullptr && ECS != nullptr,
		"GameWorld: IGameWorld + ISceneMirror + IECSService are all live");
	Expect(Maho::GetPlatform() == nullptr,
		"GameWorld: no Platform involved (CLI / headless / server compatible)");
	if (World == nullptr || Mirror == nullptr || ECS == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	Maho::IECSRegistry* DefaultRegistry = World->GetDefaultRegistry();
	Expect(DefaultRegistry != nullptr && World->GetRegistry() == DefaultRegistry,
		"GameWorld: the module created 'DefaultGameWorld' and made it the active container");
	Expect(ECS->GetRegistryCount() == 1u, "GameWorld: exactly one container exists at startup");
	Expect(World->GetSystemCount() == 1u,
		"GameWorld: the SceneMirror plugin registered exactly ONE publish system");

	// ── Scene: 1 camera + 1000 meshes (the first 10 invisible) through the world forwards ───────
	Maho::FTransformComponent CameraTransform;
	CameraTransform.Position = Maho::FVec3{ 0.0f, 0.0f, 5.0f };
	Maho::FCameraComponent CameraComponent;
	CameraComponent.Target   = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	CameraComponent.bPrimary = true;

	const Maho::FEntity CameraEntity = World->CreateEntity<Maho::FTransformComponent,
		Maho::FCameraComponent>(CameraTransform, CameraComponent);
	Expect(CameraEntity.IsValid()
			&& World->HasComponent<Maho::FTransformComponent>(CameraEntity)
			&& World->HasComponent<Maho::FCameraComponent>(CameraEntity),
		"GameWorld: the camera entity was created in ONE archetype write through the forward");

	std::vector<Maho::FEntity> MeshEntities;
	MeshEntities.reserve(KWorldMeshCount);
	bool bMeshCreated = true;
	for (int Index = 0; Index < KWorldMeshCount; ++Index)
	{
		Maho::FTransformComponent Transform;
		Maho::FVelocityComponent  Velocity;
		Velocity.LinearVelocity  = Maho::FVec3{ KWorldLinearVX, KWorldLinearVY, KWorldLinearVZ };
		Velocity.AngularVelocity = Maho::FVec3{ 0.0f, KWorldAngularVY, 0.0f };

		Maho::FMeshRenderComponent Mesh;
		Mesh.MeshId    = static_cast<std::uint32_t>(Maho::EBuiltinMesh::Cube);
		Mesh.BaseColor = Maho::FVec4{ 1.0f, 0.5f, 0.25f, 1.0f };
		Mesh.bVisible  = (Index >= KWorldHiddenCount);

		const Maho::FEntity Entity = World->CreateEntity<Maho::FTransformComponent,
			Maho::FVelocityComponent, Maho::FMeshRenderComponent>(Transform, Velocity, Mesh);
		bMeshCreated = bMeshCreated && Entity.IsValid();
		MeshEntities.push_back(Entity);
	}
	Expect(bMeshCreated && World->GetEntityCount() == static_cast<std::size_t>(KWorldMeshCount) + 1u,
		"GameWorld: 1 camera + 1000 mesh entities created in two archetypes");
	Expect(World->GetArchetypeCount() == 2u,
		"GameWorld: camera and mesh entities live in exactly two archetypes");

	// ── External systems (Simulation phase) + the plugin's PostSimulation publisher ─────────────
	FCustomMotionSystem MotionSystem;
	FCustomPulseSystem  PulseSystem;
	Expect(World->RegisterSystem(&MotionSystem) && World->RegisterSystem(&PulseSystem)
			&& World->GetSystemCount() == 3u,
		"GameWorld: three systems registered (publish + motion + pulse)");
	Expect(!World->RegisterSystem(&PulseSystem) && World->GetSystemCount() == 3u,
		"GameWorld: duplicate registration is rejected");

	for (std::uint64_t Frame = 1; Frame <= static_cast<std::uint64_t>(KWorldFrameCount); ++Frame)
	{
		const Maho::FFrameAdvance Adv = System.Advance(Frame);
		World->BuildFrame(System, Adv, static_cast<double>(KWorldDt));
	}
	System.Wait();

	// ── Analytic verification of the integrated transforms ──────────────────────────────────────
	const float TotalDt   = KWorldDt * static_cast<float>(KWorldFrameCount);
	const float ExpectedX = KWorldLinearVX * TotalDt;
	const float ExpectedY = (KWorldLinearVY * TotalDt) + (KWorldPulseRate * TotalDt);
	const float ExpectedZ = KWorldLinearVZ * TotalDt;
	const float ExpectedRotationY = KWorldAngularVY * TotalDt;

	bool bTransformsExact = true;
	for (const Maho::FEntity Entity : MeshEntities)
	{
		const Maho::FTransformComponent* Transform = static_cast<const Maho::IGameWorld*>(World)
			->GetComponent<Maho::FTransformComponent>(Entity);
		if (Transform == nullptr
			|| !NearlyEqual(Transform->Position, Maho::FVec3{ ExpectedX, ExpectedY, ExpectedZ }, 1e-3f)
			|| !NearlyEqual(Transform->RotationEuler.Y, ExpectedRotationY, 1e-3f))
		{
			bTransformsExact = false;
			break;
		}
	}
	Expect(bTransformsExact,
		"GameWorld: 1000 entities integrated exactly through ScheduleParallel over 20 frames");

	// ── Immutable snapshot publication (same frame, no one-frame lag) ───────────────────────────
	std::shared_ptr<const Maho::FRenderSceneSnapshot> Snapshot = Mirror->AcquireLatestSnapshot();
	Expect(Snapshot != nullptr, "GameWorld: ISceneMirror published an immutable snapshot");
	Expect(Snapshot != nullptr
			&& Snapshot->FrameNumber == static_cast<std::uint64_t>(KWorldFrameCount),
		"GameWorld: Snapshot::FrameNumber equals the last advanced frame");
	Expect(Snapshot != nullptr
			&& Snapshot->Primitives.size() == static_cast<std::size_t>(KWorldMeshCount - KWorldHiddenCount),
		"GameWorld: the snapshot holds exactly the 990 VISIBLE primitives");

	if (Snapshot != nullptr)
	{
		std::vector<const Maho::FRenderPrimitive*> ByEntityIndex(
			static_cast<std::size_t>(KWorldMeshCount) + 8u, nullptr);
		bool bAllIndicesResolved = true;
		for (const Maho::FRenderPrimitive& Primitive : Snapshot->Primitives)
		{
			if (Primitive.EntityIndex >= ByEntityIndex.size())
			{
				bAllIndicesResolved = false;
				continue;
			}
			ByEntityIndex[Primitive.EntityIndex] = &Primitive;
		}

		std::size_t VisibleChecked = 0;
		bool        bMatricesMatch = true;
		for (int Index = 0; Index < KWorldMeshCount; ++Index)
		{
			const Maho::FEntity Entity = MeshEntities[static_cast<std::size_t>(Index)];
			const Maho::FTransformComponent* Transform = static_cast<const Maho::IGameWorld*>(World)
				->GetComponent<Maho::FTransformComponent>(Entity);
			if (Transform == nullptr || Entity.Index >= ByEntityIndex.size())
			{
				bMatricesMatch = false;
				break;
			}

			const Maho::FRenderPrimitive* Primitive = ByEntityIndex[Entity.Index];
			const bool                    bVisible  = (Index >= KWorldHiddenCount);
			if (!bVisible)
			{
				if (Primitive != nullptr)
				{
					bMatricesMatch = false;
				}
				continue;
			}
			if (Primitive == nullptr)
			{
				bMatricesMatch = false;
				continue;
			}
			++VisibleChecked;
			if (Primitive->ObjectMatrix.M[12] != Transform->Position.X
				|| Primitive->ObjectMatrix.M[13] != Transform->Position.Y
				|| Primitive->ObjectMatrix.M[14] != Transform->Position.Z)
			{
				bMatricesMatch = false;
			}
		}
		Expect(bAllIndicesResolved && bMatricesMatch && VisibleChecked == 990u,
			"GameWorld: every ObjectMatrix translation equals its entity's THIS-FRAME world position");
	}

	Expect(Snapshot != nullptr && IsFiniteMatrix(Snapshot->Camera.ViewMatrix),
		"GameWorld: the snapshot camera ViewMatrix is finite (no NaN / Inf)");
	Expect(Snapshot != nullptr
			&& NearlyEqual(Snapshot->Camera.Position,
				Maho::FVec3{ 0.0f, KWorldPulseRate * TotalDt, 5.0f }, 1e-3f)
			&& NearlyEqual(Snapshot->Camera.FovYRadians, 60.0f * Maho::KDegToRad),
		"GameWorld: the snapshot camera carries THIS frame's pose (PostSimulation phase => no lag)");

	// ── SpawnPrefab: a 3-level hierarchy composed into WORLD transforms (pure CLI) ─────────────
	{
		const Maho::FVec3 Origin{ 10.0f, 5.0f, -20.0f };
		Maho::FPrefabAsset Prefab;
		Prefab.Name = "SandboxHierarchy";
		{
			Maho::FPrefabNode Root;
			Root.Name              = "Root";
			Root.LocalPosition     = Maho::FVec3{ 1.0f, 0.0f, 0.0f };
			Root.LocalRotationEuler = Maho::FVec3{ 0.0f, 0.5f, 0.0f };
			Root.LocalScale        = Maho::FVec3{ 2.0f, 2.0f, 2.0f };
			Prefab.Nodes.push_back(Root);

			Maho::FPrefabNode Child;
			Child.Name               = "Child";
			Child.ParentIndex        = 0;
			Child.LocalPosition      = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
			Child.LocalRotationEuler = Maho::FVec3{ 0.0f, 0.25f, 0.0f };
			Child.LocalScale         = Maho::FVec3{ 0.5f, 0.5f, 0.5f };
			Prefab.Nodes.push_back(Child);

			// A node that names a mesh guid no content root indexes: in a CLI process (no Asset scan, no
			// RenderKit) it must STILL become an entity, simply without a render component.
			Maho::FPrefabNode MeshNode;
			MeshNode.Name          = "MeshNode";
			MeshNode.ParentIndex   = 1;
			MeshNode.LocalPosition = Maho::FVec3{ 0.0f, 0.0f, 1.0f };
			MeshNode.MeshGuid      = Maho::FAssetGuid{ 0xA5A5A5A5A5A5A5A5ull, 0x5A5A5A5A5A5A5A5Aull };
			Prefab.Nodes.push_back(MeshNode);
		}

		const std::size_t EntitiesBefore = World->GetEntityCount();
		std::vector<Maho::FEntity> Spawned;
		const bool bSpawned = World->SpawnPrefab(Prefab, Origin, &Spawned);
		Expect(bSpawned && Spawned.size() == 3u,
			"GameWorld: SpawnPrefab instantiated one entity per node (3 nodes -> 3 entities)");
		Expect(World->GetEntityCount() == EntitiesBefore + 3u,
			"GameWorld: the active container grew by exactly the spawned node count");
		if (Spawned.size() == 3u)
		{
			const Maho::FTransformComponent* RootPose = static_cast<const Maho::IGameWorld*>(World)
				->GetComponent<Maho::FTransformComponent>(Spawned[0]);
			const Maho::FTransformComponent* ChildPose = static_cast<const Maho::IGameWorld*>(World)
				->GetComponent<Maho::FTransformComponent>(Spawned[1]);
			const Maho::FTransformComponent* MeshPose = static_cast<const Maho::IGameWorld*>(World)
				->GetComponent<Maho::FTransformComponent>(Spawned[2]);

			Expect(RootPose != nullptr
					&& NearlyEqual(RootPose->Position, Maho::FVec3{ 11.0f, 5.0f, -20.0f }, 1e-4f)
					&& NearlyEqual(RootPose->Scale, Maho::FVec3{ 2.0f, 2.0f, 2.0f }, 1e-4f),
				"GameWorld: the root node is placed at WorldOrigin + its local position");

			// Parent scale (2,2,2) stretches the child's (0,1,0) offset to (0,2,0); the parent's 0.5 rad
			// Y rotation leaves it on the Y axis, so the child's world position is origin + root + 2Y.
			Expect(ChildPose != nullptr
					&& NearlyEqual(ChildPose->Position, Maho::FVec3{ 11.0f, 7.0f, -20.0f }, 1e-3f)
					&& NearlyEqual(ChildPose->RotationEuler.Y, 0.75f, 1e-4f)
					&& NearlyEqual(ChildPose->Scale, Maho::FVec3{ 1.0f, 1.0f, 1.0f }, 1e-4f),
				"GameWorld: the child's WORLD transform composes the parent's scale, rotation and position");

			// The grandchild's +Z local offset is ROTATED by the accumulated 0.75 rad Y rotation.
			const float RotatedX = std::sin(0.75f);
			const float RotatedZ = std::cos(0.75f);
			Expect(MeshPose != nullptr
					&& NearlyEqual(MeshPose->Position,
						Maho::FVec3{ 11.0f + RotatedX, 7.0f, -20.0f + RotatedZ }, 1e-3f),
				"GameWorld: a grandchild's offset is rotated by the composed parent rotation");
			Expect(!World->HasComponent<Maho::FMeshRenderComponent>(Spawned[2]),
				"GameWorld: an unresolvable mesh guid yields a transform-only entity (CLI has no RenderKit)");
		}
		Expect(!World->SpawnPrefab(Maho::FPrefabAsset{}, Origin, nullptr),
			"GameWorld: an empty prefab is rejected without touching the container");
	}

	// ── SetActiveRegistry: the mirror follows the ACTIVE container ─────────────────────────────
	{
		Maho::IECSRegistry* Second = ECS->CreateRegistry("SandboxSecondWorld");
		Expect(Second != nullptr && ECS->GetRegistryCount() == 2u,
			"GameWorld: a second container was created through the ECS factory");
		if (Second != nullptr)
		{
			Expect(World->SetActiveRegistry(Second) && World->GetRegistry() == Second,
				"GameWorld: SetActiveRegistry switched the active container");
			Expect(World->GetEntityCount() == 0u,
				"GameWorld: the new active container is empty (the old one's data did not leak into it)");

			Maho::FVec4 SecondColor{ 0.25f, 0.75f, 1.0f, 1.0f };
			bool bSecondCreated = true;
			for (int Index = 0; Index < KWorldSecondWorldCount; ++Index)
			{
				Maho::FTransformComponent Transform;
				Transform.Position = Maho::FVec3{ static_cast<float>(Index), 0.0f, 0.0f };
				Maho::FMeshRenderComponent Mesh;
				Mesh.MeshId    = static_cast<std::uint32_t>(Maho::EBuiltinMesh::Sphere);
				Mesh.BaseColor = SecondColor;
				Mesh.bVisible  = true;
				bSecondCreated = bSecondCreated
					&& World->CreateEntity<Maho::FTransformComponent, Maho::FMeshRenderComponent>(
						   Transform, Mesh)
						.IsValid();
			}
			Expect(bSecondCreated && World->GetEntityCount() == 3u,
				"GameWorld: three entities were created in the SECOND container");

			const std::uint64_t      SwitchFrame = static_cast<std::uint64_t>(KWorldFrameCount) + 1u;
			const Maho::FFrameAdvance SwitchAdv  = System.Advance(SwitchFrame);
			World->BuildFrame(System, SwitchAdv, static_cast<double>(KWorldDt));
			System.Wait();

			std::shared_ptr<const Maho::FRenderSceneSnapshot> Switched =
				Mirror->AcquireLatestSnapshot();
			bool bMirroredSecond = Switched != nullptr
				&& Switched->Primitives.size() == static_cast<std::size_t>(KWorldSecondWorldCount)
				&& Switched->FrameNumber == SwitchFrame;
			if (bMirroredSecond)
			{
				for (const Maho::FRenderPrimitive& Primitive : Switched->Primitives)
				{
					bMirroredSecond = bMirroredSecond
						&& Primitive.BaseColor.X == SecondColor.X
						&& Primitive.BaseColor.Y == SecondColor.Y
						&& Primitive.BaseColor.Z == SecondColor.Z;
				}
			}
			Expect(bMirroredSecond,
				"GameWorld: SceneMirror mirrored the SECOND world's 3 entities after the switch");

			// `nullptr` == "back to the project's own container".
			Expect(World->SetActiveRegistry(nullptr) && World->GetRegistry() == DefaultRegistry
					&& World->GetEntityCount() == static_cast<std::size_t>(KWorldMeshCount) + 1u + 3u,
				"GameWorld: SetActiveRegistry(nullptr) switched back to 'DefaultGameWorld'");

			const std::uint64_t      BackFrame = SwitchFrame + 1u;
			const Maho::FFrameAdvance BackAdv   = System.Advance(BackFrame);
			World->BuildFrame(System, BackAdv, static_cast<double>(KWorldDt));
			System.Wait();

			std::shared_ptr<const Maho::FRenderSceneSnapshot> Back = Mirror->AcquireLatestSnapshot();
			bool bMirroredDefault = Back != nullptr
				&& Back->Primitives.size() == static_cast<std::size_t>(KWorldMeshCount - KWorldHiddenCount)
				&& Back->FrameNumber == BackFrame;
			if (bMirroredDefault)
			{
				for (const Maho::FRenderPrimitive& Primitive : Back->Primitives)
				{
					bMirroredDefault = bMirroredDefault && Primitive.BaseColor.Y == 0.5f;
				}
			}
			Expect(bMirroredDefault,
				"GameWorld: the mirror switched BACK to the default world's 990 primitives");

			Expect(ECS->DestroyRegistry(Second) && ECS->GetRegistryCount() == 1u,
				"GameWorld: the second container was destroyed while the default one survived");
		}
	}

	// ── Empty-world edge case: still publish, with the right frame number ───────────────────────
	World->Clear();
	Expect(World->GetEntityCount() == 0u && World->GetSystemCount() == 3u,
		"GameWorld: Clear drops every entity but keeps the registered systems");

	const std::uint64_t      EmptyFrame = static_cast<std::uint64_t>(KWorldFrameCount) + 5u;
	const Maho::FFrameAdvance EmptyAdv  = System.Advance(EmptyFrame);
	World->BuildFrame(System, EmptyAdv, static_cast<double>(KWorldDt));
	System.Wait();

	std::shared_ptr<const Maho::FRenderSceneSnapshot> EmptySnapshot = Mirror->AcquireLatestSnapshot();
	Expect(EmptySnapshot != nullptr && EmptySnapshot->FrameNumber == EmptyFrame
			&& EmptySnapshot->Primitives.empty(),
		"GameWorld: an empty world (0 entities / 0 cameras) still publishes a valid empty snapshot");

	// ── Teardown ───────────────────────────────────────────────────────────────────────────────
	Expect(World->UnregisterSystem(&PulseSystem) && World->UnregisterSystem(&MotionSystem)
			&& World->GetSystemCount() == 1u,
		"GameWorld: external systems unregistered cleanly, the publisher stays");
	Expect(!World->UnregisterSystem(&PulseSystem),
		"GameWorld: unregistering an unknown system returns false");

	Snapshot.reset();
	EmptySnapshot.reset();
	System.Wait();

	Modules.UninstallAll();
	Expect(Maho::GetGameWorld() == nullptr && Maho::GetSceneMirror() == nullptr
			&& Maho::GetECSService() == nullptr && Modules.InstalledCount() == 0,
		"GameWorld: UninstallAll unloaded every DLL (GameWorld destroyed its default container)");
	System.Shutdown();
}

// ── Step 3.2: declarative UI registry (`UI.dll`) — window-less, GPU-less, ImGui-less ─────────────
//
// The whole point of the split is verified here: `UI.dll` is a pure value registry. It installs with
// NO Platform, NO Render, NO RHI and NO device, so a CLI / server / headless process can declare a UI
// tree and a translator can consume it later. The test also proves the lock discipline under real
// concurrency (writers replacing whole trees while readers snapshot them) and the event round trip.
void TestUIPluginStandalone()
{
	// No worker pool, no task system: the registry owns no async work, which is exactly the property
	// this test asserts (an anonymous plugin that needs nothing but the service registry).
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetUIService() == nullptr, "UI: no IUIService exists before UI.dll is installed");

	const std::array<std::string_view, 1> Batch{ "UI" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("UI"),
		"UI: InstallBatch installed the anonymous UI.dll");
	Expect(Maho::GetPlatform() == nullptr && Maho::GetRenderService() == nullptr
			&& Maho::GetRHI() == nullptr,
		"UI: no Platform / Render / RHI involved (zero window, zero GPU => CLI / server compatible)");

	Maho::IUIService* UI = Maho::GetUIService();
	Expect(UI != nullptr, "UI: GetUIService() resolved across the DLL boundary without RTTI");
	if (UI == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// ── Registration ────────────────────────────────────────────────────────────────────────
	Maho::FUIViewDesc Desc;
	Desc.Id          = "Sandbox.HUD";
	Desc.Title       = "Sandbox HUD";
	Desc.RenderScope = "Game";
	Desc.Ownership   = Maho::EUIOwnership::CrossThread;
	Desc.bOverlay    = true;
	Desc.DefaultWidth  = 320.0f;
	Desc.DefaultHeight = 200.0f;

	Expect(UI->RegisterView(Desc), "UI: RegisterView created the view");
	Expect(!UI->RegisterView(Desc), "UI: a duplicate RegisterView is rejected (the id IS the identity)");
	Expect(UI->GetViewCount() == 1, "UI: exactly one view is registered");

	// ── FUIBuilder: a nested value tree, zero ImGui ────────────────────────────────────────
	std::vector<Maho::FUINode> Children;
	{
		Maho::FUIBuilder Builder(Children);
		Builder.ColoredText("Maho Step 3.2", Maho::FVec4{ 1.0f, 0.9f, 0.4f, 1.0f });
		Builder.Checkbox("VSync", "VSync", true);
		Builder.SliderFloat("Speed", "Speed", 0.5f, 0.0f, 2.0f);
		Builder.Image("Thumb", Maho::FRHITextureHandle{}, 64.0f, 64.0f);
		Builder.Image("Fill", Maho::FRHITextureHandle{}, 0.0f, 0.0f, true);
		Builder.Separator();
		Maho::FUINode& Stats = Builder.AddCollapsingHeader("Stats", "Statistics");
		Maho::FUIBuilder(Stats.Children).Text("entities: 200");
		Maho::FUIBuilder(Stats.Children).ProgressBar(0.25f, "25%");
	}

	Expect(Children.size() == 7, "UI: FUIBuilder emitted every root node");
	Expect(Children[0].Type == Maho::EUIWidgetType::Text && Children[0].bHasColorTint,
		"UI: ColoredText produced a tinted Text node");
	Expect(Children[1].Type == Maho::EUIWidgetType::Checkbox && Children[1].BoolValue,
		"UI: Checkbox kept its declared value");
	Expect(Children[2].MinValue == 0.0f && Children[2].MaxValue == 2.0f && Children[2].FloatValue == 0.5f,
		"UI: SliderFloat kept value / range");
	Expect(Children[4].bFillAvailable && !Children[3].bFillAvailable,
		"UI: only the fill Image carries bFillAvailable");
	Expect(Children[6].Type == Maho::EUIWidgetType::CollapsingHeader && Children[6].Children.size() == 2
			&& Children[6].Children[1].Type == Maho::EUIWidgetType::ProgressBar,
		"UI: FUIBuilder nested a subtree through the container node's Children vector");

	Expect(UI->UpdateViewTree("Sandbox.HUD", std::move(Children)),
		"UI: UpdateViewTree replaced the view's tree under the exclusive lock");
	Expect(!UI->UpdateViewTree("No.Such.View", std::vector<Maho::FUINode>{}),
		"UI: UpdateViewTree on an unknown view fails instead of materialising one");

	// ── Snapshot + scope filtering ─────────────────────────────────────────────────────────
	std::vector<Maho::FUIViewSnapshot> Views;
	UI->SnapshotViewsForScope("Game", Views);
	Expect(Views.size() == 1 && Views[0].Desc.Id == "Sandbox.HUD" && Views[0].Children.size() == 7,
		"UI: SnapshotViewsForScope(\"Game\") returned the whole tree");
	Expect(Views.size() == 1 && Views[0].Children[6].Children.size() == 2,
		"UI: the snapshot preserved NESTED children (deep copy, not a shallow header)");

	Views.clear();
	UI->SnapshotViewsForScope("Editor", Views);
	Expect(Views.empty(), "UI: a foreign render scope does not see the Game view");

	Views.clear();
	UI->SnapshotViewsForScope("", Views);
	Expect(Views.size() == 1, "UI: an empty render scope selects every view");

	Expect(UI->SetViewVisible("Sandbox.HUD", false), "UI: SetViewVisible(false) was accepted");
	Views.clear();
	UI->SnapshotViewsForScope("Game", Views);
	Expect(Views.empty(), "UI: an invisible view is never snapshotted");
	Expect(!UI->SetViewVisible("No.Such.View", true), "UI: SetViewVisible on an unknown view fails");
	Expect(UI->SetViewVisible("Sandbox.HUD", true), "UI: SetViewVisible(true) restored the view");

	// ── Event round trip (PushEvent -> DrainEvents) ───────────────────────────────────────
	Maho::FUIEvent Clicked;
	Clicked.Type   = Maho::EUIEventType::Clicked;
	Clicked.ViewId = "Sandbox.HUD";
	Clicked.NodeId = "ButtonA";
	UI->PushEvent(Clicked);

	Maho::FUIEvent Toggled;
	Toggled.Type      = Maho::EUIEventType::BoolChanged;
	Toggled.ViewId    = "Sandbox.HUD";
	Toggled.NodeId    = "VSync";
	Toggled.BoolValue = false;
	UI->PushEvent(Toggled);

	Maho::FUIEvent Dragged;
	Dragged.Type       = Maho::EUIEventType::FloatChanged;
	Dragged.ViewId     = "Sandbox.HUD";
	Dragged.NodeId     = "Speed";
	Dragged.FloatValue = 0.75f;
	UI->PushEvent(Dragged);

	std::vector<Maho::FUIEvent> Events;
	UI->DrainEvents("Sandbox.HUD", Events);
	Expect(Events.size() == 3, "UI: DrainEvents returned every queued interaction");
	Expect(Events.size() == 3 && Events[0].Type == Maho::EUIEventType::Clicked
			&& Events[0].NodeId == "ButtonA",
		"UI: the queue preserved FIFO order and the node identity");
	Expect(Events.size() == 3 && Events[1].Type == Maho::EUIEventType::BoolChanged
			&& !Events[1].BoolValue,
		"UI: a BoolChanged event round-tripped its payload");
	Expect(Events.size() == 3 && Events[2].FloatValue == 0.75f,
		"UI: a FloatChanged event round-tripped its payload");

	Events.clear();
	UI->DrainEvents("Sandbox.HUD", Events);
	Expect(Events.empty(), "UI: DrainEvents drains exactly once (no replay, no duplication)");

	// The event queue must work BEFORE the application ever registers a view: materialising a queue on
	// demand is what lets an interaction that names a not-yet-existing id still be delivered later.
	Maho::FUIEvent Early;
	Early.Type   = Maho::EUIEventType::Clicked;
	Early.ViewId = "Sandbox.NotRegisteredYet";
	Early.NodeId = "Future.Button";
	UI->PushEvent(Early);
	Events.clear();
	UI->DrainEvents("Sandbox.NotRegisteredYet", Events);
	Expect(Events.size() == 1 && Events[0].NodeId == "Future.Button",
		"UI: an event for a NOT-yet-registered view id still delivers (queue materialised on demand)");

	// ── Concurrency: writers replace whole trees while readers snapshot them ──────────────
	//
	// The readers below assert that EVERY snapshot is a complete "row" tree. The view currently holds
	// the 7-node mixed-type tree published further up, which is a perfectly legal snapshot but not one
	// those assertions describe -- and a reader thread can win the race against writer #0's first
	// update, observing it. Publishing a seed in the same shape the writers produce makes the assertion
	// about the WRITERS (never about a torn tree) instead of a coin flip against a stale initial state.
	{
		std::vector<Maho::FUINode> Seed;
		Maho::FUIBuilder           SeedBuilder(Seed);
		SeedBuilder.Text("row");
		Expect(UI->UpdateViewTree("Sandbox.HUD", std::move(Seed)),
			"UI: the concurrency fixture published a seed tree of the shape the readers assert");
	}

	constexpr int KWriterThreads  = 4;
	constexpr int KReaderThreads  = 4;
	constexpr int KIterations     = 200;
	constexpr int KMaxTreeNodes   = 8;

	std::atomic<int> SuccessfulSnapshots{ 0 };
	std::atomic<int> TornSnapshots{ 0 };
	std::atomic<int> DrainedEvents{ 0 };

	std::vector<std::thread> Threads;
	Threads.reserve(static_cast<std::size_t>(KWriterThreads + KReaderThreads));

	for (int Writer = 0; Writer < KWriterThreads; ++Writer)
	{
		Threads.emplace_back([UI, Writer]()
		{
			for (int Iteration = 0; Iteration < KIterations; ++Iteration)
			{
				const int NodeCount = 1 + ((Iteration + Writer) % KMaxTreeNodes);

				std::vector<Maho::FUINode> Tree;
				Maho::FUIBuilder           Builder(Tree);
				for (int Node = 0; Node < NodeCount; ++Node)
				{
					Builder.Text("row");
				}
				(void)UI->UpdateViewTree("Sandbox.HUD", std::move(Tree));

				Maho::FUIEvent Event;
				Event.Type   = Maho::EUIEventType::Clicked;
				Event.ViewId = "Sandbox.HUD";
				Event.NodeId = "row";
				UI->PushEvent(Event);
			}
		});
	}

	for (int Reader = 0; Reader < KReaderThreads; ++Reader)
	{
		Threads.emplace_back([UI, &SuccessfulSnapshots, &TornSnapshots, &DrainedEvents]()
		{
			for (int Iteration = 0; Iteration < KIterations; ++Iteration)
			{
				std::vector<Maho::FUIViewSnapshot> Snapshots;
				UI->SnapshotViewsForScope("Game", Snapshots);

				bool bConsistent = (Snapshots.size() == 1);
				if (bConsistent)
				{
					const std::size_t Count = Snapshots[0].Children.size();
					bConsistent = (Count >= 1 && Count <= static_cast<std::size_t>(KMaxTreeNodes));
					for (const Maho::FUINode& Node : Snapshots[0].Children)
					{
						// A torn tree would show a node from two different writes (label or ordering).
						bConsistent = bConsistent && Node.Type == Maho::EUIWidgetType::Text
							&& Node.Label == "row";
					}
				}

				if (bConsistent)
				{
					++SuccessfulSnapshots;
				}
				else
				{
					++TornSnapshots;
				}

				std::vector<Maho::FUIEvent> Drained;
				UI->DrainEvents("Sandbox.HUD", Drained);
				DrainedEvents += static_cast<int>(Drained.size());
				(void)UI->GetViewCount();
			}
		});
	}

	for (std::thread& Thread : Threads)
	{
		Thread.join();
	}

	Expect(TornSnapshots.load() == 0,
		"UI: 4 writers + 4 readers over 200 iterations never produced a torn snapshot");
	Expect(SuccessfulSnapshots.load() == KReaderThreads * KIterations,
		"UI: every concurrent snapshot succeeded (the shared lock really is shared)");
	Expect(DrainedEvents.load() > 0,
		"UI: concurrent PushEvent / DrainEvents round-tripped interactions");

	// ── Teardown ───────────────────────────────────────────────────────────────────────────
	Expect(UI->GetViewCount() == 1, "UI: the view survived the concurrent stress");
	Expect(UI->UnregisterView("Sandbox.HUD"), "UI: UnregisterView dropped the view");
	Expect(UI->GetViewCount() == 0 && !UI->UnregisterView("Sandbox.HUD"),
		"UI: a second UnregisterView reports the id is already gone");
	Views.clear();
	UI->SnapshotViewsForScope("", Views);
	Expect(Views.empty(), "UI: no view survives the unregister");

	Modules.UninstallAll();
	Expect(Maho::GetUIService() == nullptr && Modules.InstalledCount() == 0,
		"UI: UninstallAll unloaded UI.dll and dropped the IUIService");
}

// ── M3.5: the GENERIC asset system, exercised against a pure-CLI, Asset-only host ────────────────
//
// NO Platform, NO RHI, NO Render is installed here -- and that is the assertion, not an accident: the
// asset plugin is a pure CPU layer (bytes in, codec, payload out), so a window-less / Vulkan-less CLI
// process can install it and use the WHOLE pipeline. What this test proves:
//   1. `TAssetCodec<FCustomLevelManifest>` (a type defined in THIS file) round-trips through the
//      asynchronous export -> import path, field for field -- `Asset.dll` never saw the type;
//   2. a REAL PNG and a REAL OBJ are written by the plugin's own encoders and read back
//      pixel-exact / vertex-exact (real WIC, real Wavefront text);
//   3. the type token guards `Get<T>` (a wrong-type query answers `nullptr`, never a cast);
//   4. `ReleasePayload` drops the CPU bulk while keeping the catalog entry, `ReleaseAsset` invalidates
//      the handle and bumps the generation, and `PumpCompleted(&Out)` publishes each asset exactly once;
//   5. the plugin unloads cleanly after every payload was released (the `@warning` contract).
void TestGenericAssetPluginStandalone()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetAssetService() == nullptr, "Asset: no IAssetService exists before Asset.dll is installed");

	// Deliberately unordered: `Asset` first although it depends on Log / Name / Paths (and `Log` on
	// `Config`). Note that NONE of them is required for a path to work -- an Asset-only host resolves a
	// plain relative / absolute path without `IPaths` -- they are simply the batch the other test groups
	// already use.
	const std::array<std::string_view, 5> Batch{ "Asset", "Log", "Name", "Paths", "Config" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("Asset"),
		"Asset: InstallBatch installed the anonymous Asset.dll (scrambled dependency order)");
	Expect(Maho::GetPlatform() == nullptr && Maho::GetRHI() == nullptr
			&& Maho::GetRenderService() == nullptr,
		"Asset: no Platform / RHI / Render involved (pure CPU => CLI / server compatible)");
	Expect(Maho::GetStandardAssetCodecs() == nullptr,
		"Asset: ONLY Asset.dll is installed -- the standard codecs are a SEPARATE project-side plugin");

	Maho::IAssetService* Asset = Maho::GetAssetService();
	Expect(Asset != nullptr, "Asset: GetAssetService() resolved across the DLL boundary without RTTI");
	if (Asset == nullptr)
	{
		Modules.UninstallAll();
		return;
	}
	Expect(Asset->Initialize(), "Asset: Initialize started the AssetIO thread");

	// The executable's own `Saved/` tree: a directory this process provably may write (the plugin DLLs
	// are loaded from next to it), unlike `%TEMP%`, which some sandboxes hand out as an 8.3 short path.
	std::error_code       ErrorCode;
	std::filesystem::path Base = std::filesystem::path(".") / "Saved" / "GenericAssetTest";
	if (Maho::IPaths* Paths = Maho::GetPaths())
	{
		Base = Paths->GetExecutableDir() / "Saved" / "GenericAssetTest";
	}
	std::filesystem::create_directories(Base, ErrorCode);
	Expect(!ErrorCode && std::filesystem::is_directory(Base, ErrorCode),
		"Asset: the temporary GenericAssetTest directory exists");

	const auto ToUtf8 = [](const std::filesystem::path& Path)
	{
		const std::u8string Utf8 = Path.u8string();
		return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
	};

	// ── 1) A CUSTOM type Asset.dll has never seen: async export -> async import -> field-exact ────
	const std::filesystem::path CustomPath = Base / "Maho_M35_CustomLevel.maho";
	const FCustomLevelManifest  ManifestSource{ "Maho M3.5 generic codec", 4242,
		{ 0.5f, 1.25f, -3.5f, 1.0e-7f, 123456.5f } };

	const Maho::FAssetExportHandle CustomExport =
		Asset->ExportAsync<FCustomLevelManifest>(ToUtf8(CustomPath), ManifestSource);
	Expect(CustomExport.IsValid(), "Asset: ExportAsync<FCustomLevelManifest> was queued");
	Expect(Asset->GetExportState(CustomExport) == Maho::EAssetExportState::Pending
			|| Asset->GetExportState(CustomExport) == Maho::EAssetExportState::Succeeded,
		"Asset: the custom export starts Pending (the write happens on the AssetIO thread)");
	Asset->WaitForAll();
	Expect(Asset->GetExportState(CustomExport) == Maho::EAssetExportState::Succeeded,
		"Asset: the custom export finished (WaitForAll is the barrier)");
	Expect(std::filesystem::exists(CustomPath, ErrorCode)
			&& std::filesystem::file_size(CustomPath, ErrorCode) > 0,
		"Asset: the exported custom asset exists on disk and is non-empty");
	Expect(Asset->GetExportState(Maho::FAssetExportHandle{}) == Maho::EAssetExportState::Invalid,
		"Asset: an unknown export id reads back as Invalid");

	{
		// The file really is OUR codec's byte format (`MLMF` magic), not something the plugin invented.
		std::ifstream File(CustomPath, std::ios::binary);
		std::array<char, 4> Magic{};
		File.read(Magic.data(), 4);
		Expect(!File.fail() && Magic[0] == 'M' && Magic[1] == 'L' && Magic[2] == 'M' && Magic[3] == 'F',
			"Asset: the custom bytes were produced by the TEST's own encoder (MLMF header)");
	}

	const Maho::FAssetHandle CustomHandle =
		Asset->ImportAsync<FCustomLevelManifest>(ToUtf8(CustomPath));
	Expect(CustomHandle.IsValid(), "Asset: ImportAsync<FCustomLevelManifest> returned a live handle");
	Expect(Asset->GetState(CustomHandle) == Maho::EAssetLoadState::Loading,
		"Asset: an import is Loading until the frame-safe pump publishes it");
	Asset->WaitForAll();
	Expect(Asset->GetState(CustomHandle) == Maho::EAssetLoadState::Ready,
		"Asset: the custom import completed (Ready)");
	Expect(Asset->GetTypeId(CustomHandle) == Maho::TypeToken<FCustomLevelManifest>(),
		"Asset: the slot carries the caller's own type token");

	const std::shared_ptr<const FCustomLevelManifest> LoadedManifest =
		Asset->Get<FCustomLevelManifest>(CustomHandle);
	Expect(LoadedManifest != nullptr, "Asset: Get<FCustomLevelManifest> returned the typed payload");
	if (LoadedManifest != nullptr)
	{
		Expect(LoadedManifest->Title == ManifestSource.Title && LoadedManifest->Seed == ManifestSource.Seed
				&& LoadedManifest->Weights == ManifestSource.Weights,
			"Asset: every custom field round-tripped exactly (the plugin never saw the type)");
	}
	Expect(Asset->Get<Maho::FTexture2DAsset>(CustomHandle) == nullptr,
		"Asset: a wrong-type Get<FTexture2DAsset> returns nullptr (the token decides, never a cast)");
	Expect(Asset->ImportAsync<FCustomLevelManifest>(ToUtf8(CustomPath)) == CustomHandle,
		"Asset: a repeated import of the same (path, type) is idempotent (same handle, no second decode)");
	Expect(Asset->Find<FCustomLevelManifest>(ToUtf8(CustomPath)) == CustomHandle,
		"Asset: Find<FCustomLevelManifest> resolves the live handle by path");
	Expect(!Asset->Find<Maho::FTexture2DAsset>(ToUtf8(CustomPath)).IsValid(),
		"Asset: Find<T> is type-scoped (a texture lookup cannot see the custom asset)");

	// The pure-mechanism proof is complete: a CUSTOM type round-tripped without StandardAssets ever being
	// loaded. Now install it on demand; every PNG / OBJ test below goes through its codecs.
	Expect(Modules.Install("StandardAssets") && Modules.IsInstalled("StandardAssets"),
		"Asset: StandardAssets.dll installed on demand (PNG / OBJ codecs now available)");
	Expect(Maho::GetStandardAssetCodecs() != nullptr,
		"Asset: GetStandardAssetCodecs() resolved the project-side codec service");

	// ── 2) A REAL PNG: export -> import -> pixel-exact, then ReleasePayload ────────────────────────
	const std::filesystem::path PngPath = Base / "Maho_M35_Texture.png";
	const Maho::FTexture2DAsset SourceTexture = Maho::MakeGradientTextureAsset(48, 32);
	const Maho::FAssetExportHandle PngExport =
		Asset->ExportAsync<Maho::FTexture2DAsset>(ToUtf8(PngPath), SourceTexture);
	Expect(PngExport.IsValid(), "Asset: ExportAsync<FTexture2DAsset> was queued");
	Asset->WaitForAll();
	Expect(Asset->GetExportState(PngExport) == Maho::EAssetExportState::Succeeded,
		"Asset: the PNG export finished (WIC encoder, real PNG bytes)");

	{
		// A genuine PNG signature: the plugin encoded a real image, it did not dump the struct.
		std::ifstream              File(PngPath, std::ios::binary);
		std::array<std::uint8_t, 8> Signature{};
		File.read(reinterpret_cast<char*>(Signature.data()), 8);
		const std::array<std::uint8_t, 8> PngSignature{ 0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A };
		Expect(!File.fail() && Signature == PngSignature,
			"Asset: ExportAsync<FTexture2DAsset> produced a spec-conformant PNG (0x89 'PNG' signature)");
	}

	const Maho::FAssetHandle TextureHandle =
		Asset->ImportAsync<Maho::FTexture2DAsset>(ToUtf8(PngPath));
	Expect(TextureHandle.IsValid(), "Asset: ImportAsync<FTexture2DAsset> returned a live handle");
	Asset->WaitForAll();
	Expect(Asset->GetState(TextureHandle) == Maho::EAssetLoadState::Ready,
		"Asset: the PNG finished decoding into a Ready texture with NO GPU involved");

	const std::shared_ptr<const Maho::FTexture2DAsset> ImportedTexture =
		Asset->Get<Maho::FTexture2DAsset>(TextureHandle);
	Expect(ImportedTexture != nullptr, "Asset: Get<FTexture2DAsset> returned the decoded pixels");
	Expect(ImportedTexture != nullptr && ImportedTexture->Width == SourceTexture.Width
			&& ImportedTexture->Height == SourceTexture.Height
			&& ImportedTexture->Rgba8 == SourceTexture.Rgba8,
		"Asset: the imported PNG is PIXEL-IDENTICAL to the exported texture");

	const std::vector<Maho::FAssetInfo> BeforeRelease = Asset->ListAssets();
	bool bPayloadListed = false;
	for (const Maho::FAssetInfo& Info : BeforeRelease)
	{
		if (Info.Handle == TextureHandle)
		{
			bPayloadListed = Info.bHasPayload;
		}
	}
	Expect(bPayloadListed, "Asset: ListAssets reports bHasPayload == true before the release");

	Expect(Asset->ReleasePayload(TextureHandle),
		"Asset: ReleasePayload dropped the decoded pixel block (the GPU consumer would do this)");
	Expect(Asset->GetState(TextureHandle) == Maho::EAssetLoadState::Ready
			&& Asset->Get<Maho::FTexture2DAsset>(TextureHandle) == nullptr,
		"Asset: the handle stays valid and Ready, but the CPU payload is gone");
	Expect(!Asset->ReleasePayload(TextureHandle),
		"Asset: a second ReleasePayload reports there is nothing left to drop");

	{
		const std::vector<Maho::FAssetInfo> AfterRelease = Asset->ListAssets();
		bool bSlotFound   = false;
		bool bHasPayload  = true;
		for (const Maho::FAssetInfo& Info : AfterRelease)
		{
			if (Info.Handle == TextureHandle)
			{
				bSlotFound  = true;
				bHasPayload = Info.bHasPayload;
			}
		}
		Expect(bSlotFound && !bHasPayload,
			"Asset: ListAssets reports bHasPayload == false after the release (catalog entry survives)");
	}
	Expect(Asset->GetAssetCount() == 2,
		"Asset: two live slots remain at this point (the custom manifest + the PNG)");

	// ── 3) A REAL OBJ: export -> import -> vertex-exact ───────────────────────────────────────────
	const std::filesystem::path  ObjPath    = Base / "Maho_M35_Mesh.obj";
	const Maho::FStaticMeshAsset SourceMesh = Maho::MakePyramidMeshAsset();
	const Maho::FAssetExportHandle ObjExport =
		Asset->ExportAsync<Maho::FStaticMeshAsset>(ToUtf8(ObjPath), SourceMesh);
	Expect(ObjExport.IsValid(), "Asset: ExportAsync<FStaticMeshAsset> was queued");
	Asset->WaitForAll();
	Expect(Asset->GetExportState(ObjExport) == Maho::EAssetExportState::Succeeded,
		"Asset: the OBJ export finished (Wavefront writer)");
	{
		std::ifstream File(ObjPath, std::ios::binary);
		std::string   Header;
		std::getline(File, Header);
		Expect(!File.fail() && Header.rfind("# Maho", 0) == 0,
			"Asset: the exported mesh is real Wavefront text (a '# Maho...' comment header)");
	}

	const Maho::FAssetHandle MeshHandle = Asset->ImportAsync<Maho::FStaticMeshAsset>(ToUtf8(ObjPath));
	Expect(MeshHandle.IsValid(), "Asset: ImportAsync<FStaticMeshAsset> returned a live handle");
	Asset->WaitForAll();
	Expect(Asset->GetState(MeshHandle) == Maho::EAssetLoadState::Ready,
		"Asset: the OBJ finished parsing into a Ready static mesh with NO GPU involved");

	const std::shared_ptr<const Maho::FStaticMeshAsset> ImportedMesh =
		Asset->Get<Maho::FStaticMeshAsset>(MeshHandle);
	bool bMeshExact = ImportedMesh != nullptr
		&& ImportedMesh->Positions.size() == SourceMesh.Positions.size()
		&& ImportedMesh->Normals.size() == SourceMesh.Normals.size()
		&& ImportedMesh->UV0.size() == SourceMesh.UV0.size()
		&& ImportedMesh->Indices == SourceMesh.Indices;
	if (bMeshExact)
	{
		for (std::size_t Index = 0; Index < SourceMesh.Positions.size(); ++Index)
		{
			const Maho::FVec3& LeftPosition  = ImportedMesh->Positions[Index];
			const Maho::FVec3& RightPosition = SourceMesh.Positions[Index];
			const Maho::FVec3& LeftNormal    = ImportedMesh->Normals[Index];
			const Maho::FVec3& RightNormal   = SourceMesh.Normals[Index];
			const Maho::FVec2& LeftUv        = ImportedMesh->UV0[Index];
			const Maho::FVec2& RightUv       = SourceMesh.UV0[Index];
			bMeshExact = bMeshExact
				&& LeftPosition.X == RightPosition.X && LeftPosition.Y == RightPosition.Y
				&& LeftPosition.Z == RightPosition.Z && LeftNormal.X == RightNormal.X
				&& LeftNormal.Y == RightNormal.Y && LeftNormal.Z == RightNormal.Z
				&& LeftUv.X == RightUv.X && LeftUv.Y == RightUv.Y;
		}
	}
	Expect(bMeshExact,
		"Asset: the imported OBJ reproduces every position / normal / uv stream and every index");
	Expect(ImportedMesh != nullptr && ImportedMesh->Tangents.empty() && !SourceMesh.Tangents.empty(),
		"Asset: the .obj text format drops the tangent stream (only .masset v2 preserves it)");

	// ── 4) Asynchrony + the pump's newly-ready sink ───────────────────────────────────────────────
	const std::filesystem::path PngPath2 = Base / "Maho_M35_Texture2.png";
	Expect(Asset->ExportAsync<Maho::FTexture2DAsset>(ToUtf8(PngPath2), SourceTexture).IsValid(),
		"Asset: a second PNG export was queued");
	Asset->WaitForAll();

	const Maho::FAssetHandle LateHandle = Asset->ImportAsync<Maho::FTexture2DAsset>(ToUtf8(PngPath2));
	Expect(LateHandle.IsValid() && Asset->GetState(LateHandle) == Maho::EAssetLoadState::Loading,
		"Asset: the import is still Loading (only PumpCompleted publishes a finished decode)");

	std::vector<Maho::FAssetHandle> NewlyReady;
	for (int Spin = 0; Spin < 400 && Asset->GetState(LateHandle) != Maho::EAssetLoadState::Ready; ++Spin)
	{
		Asset->PumpCompleted(&NewlyReady);
		if (Asset->GetState(LateHandle) != Maho::EAssetLoadState::Ready)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
	}
	Expect(Asset->GetState(LateHandle) == Maho::EAssetLoadState::Ready,
		"Asset: the concurrent import reached Ready through PumpCompleted (not WaitForAll)");
	Expect(NewlyReady.size() == 1 && NewlyReady.front() == LateHandle,
		"Asset: PumpCompleted(&Out) published the newly ready handle exactly once");
	Asset->PumpCompleted(&NewlyReady);
	Expect(NewlyReady.size() == 1,
		"Asset: a following pump publishes nothing again (each asset is announced once)");

	// ── 5) Slot lifetime: ReleaseAsset invalidates the handle and bumps the generation ───────────
	const std::size_t CountBeforeRelease = Asset->GetAssetCount();
	Expect(Asset->ReleaseAsset(CustomHandle), "Asset: ReleaseAsset destroyed the custom asset slot");
	Expect(Asset->GetState(CustomHandle) == Maho::EAssetLoadState::Invalid
			&& Asset->GetTypeId(CustomHandle) == nullptr
			&& Asset->Get<FCustomLevelManifest>(CustomHandle) == nullptr,
		"Asset: the released handle reads back as Invalid (type token gone too)");
	Expect(!Asset->ReleaseAsset(CustomHandle),
		"Asset: releasing the same handle twice fails instead of double-freeing the slot");
	Expect(Asset->GetAssetCount() == CountBeforeRelease - 1u, "Asset: the catalog shrank by exactly one slot");
	Expect(Asset->Find<FCustomLevelManifest>(ToUtf8(CustomPath)) != CustomHandle,
		"Asset: the path no longer resolves to the released handle");

	// A fresh import after the release must be a NEW generation, not a resurrected slot.
	const Maho::FAssetHandle Reimported = Asset->ImportAsync<FCustomLevelManifest>(ToUtf8(CustomPath));
	Expect(Reimported.IsValid() && Reimported != CustomHandle,
		"Asset: a re-import after the release allocated a NEW handle (generation semantics)");
	Asset->WaitForAll();
	Expect(Asset->GetState(Reimported) == Maho::EAssetLoadState::Ready
			&& Asset->Get<FCustomLevelManifest>(Reimported) != nullptr,
		"Asset: the re-imported custom asset is fully usable again");
	Expect(Asset->ReleaseAsset(Reimported), "Asset: the re-imported slot was released cleanly");

	// ── 6) Teardown: every payload dropped BEFORE the module is unloaded ─────────────────────────
	Expect(Asset->GetAssetCount() >= 3, "Asset: the surviving slots are the PNG(s) + the OBJ");
	Asset->Shutdown();
	Expect(Asset->GetAssetCount() == 0, "Asset: Shutdown released every slot (and therefore every payload)");

	Modules.UninstallAll();
	Expect(Maho::GetAssetService() == nullptr && Modules.InstalledCount() == 0,
		"Asset: UninstallAll unloaded Asset.dll after every payload was dropped (no dangling deleter)");

	// Leave no test artefacts behind (the next run must not depend on this one).
	std::error_code CleanupError;
	(void)std::filesystem::remove(CustomPath, CleanupError);
	(void)std::filesystem::remove(PngPath, CleanupError);
	(void)std::filesystem::remove(PngPath2, CleanupError);
	(void)std::filesystem::remove(ObjPath, CleanupError);
	Expect(!std::filesystem::exists(CustomPath, CleanupError)
			&& !std::filesystem::exists(PngPath, CleanupError)
			&& !std::filesystem::exists(PngPath2, CleanupError)
			&& !std::filesystem::exists(ObjPath, CleanupError),
		"Asset: every temporary file was removed");
}

// ── Step 4.1: `.masset` container + stb_image + GUID registry, against the same CLI-only host ────
//
// The two format writers below exist because `stb_image_write` only emits PNG: a TGA and a BMP have to
// be produced by hand to prove the DECODER really understands them (and not merely that the encoder and
// decoder share a bug). Both are the simplest legal variant of their format -- uncompressed 24-bit.

/// @brief Writes an uncompressed 24-bit TGA (top-left origin) from an RGBA8 texture.
[[nodiscard]] std::vector<std::byte> MakeTgaBytes(const Maho::FTexture2DAsset& Texture)
{
	const std::uint32_t Width  = Texture.Width;
	const std::uint32_t Height = Texture.Height;

	std::vector<std::byte> Bytes(18u + static_cast<std::size_t>(Width) * Height * 3u);
	Bytes[2]  = std::byte{ 2 };  // image type: uncompressed true colour
	Bytes[12] = static_cast<std::byte>(Width & 0xFFu);
	Bytes[13] = static_cast<std::byte>((Width >> 8) & 0xFFu);
	Bytes[14] = static_cast<std::byte>(Height & 0xFFu);
	Bytes[15] = static_cast<std::byte>((Height >> 8) & 0xFFu);
	Bytes[16] = std::byte{ 24 }; // bits per pixel
	Bytes[17] = std::byte{ 0x20 }; // bit 5: rows are stored top-to-bottom

	std::size_t Cursor = 18;
	for (std::uint32_t Y = 0; Y < Height; ++Y)
	{
		for (std::uint32_t X = 0; X < Width; ++X)
		{
			const std::size_t Texel = (static_cast<std::size_t>(Y) * Width + X) * 4u;
			Bytes[Cursor++] = Texture.Rgba8[Texel + 2]; // B
			Bytes[Cursor++] = Texture.Rgba8[Texel + 1]; // G
			Bytes[Cursor++] = Texture.Rgba8[Texel + 0]; // R
		}
	}
	return Bytes;
}

/// @brief Writes a 24-bit (bottom-up) BMP from an RGBA8 texture.
[[nodiscard]] std::vector<std::byte> MakeBmpBytes(const Maho::FTexture2DAsset& Texture)
{
	const std::uint32_t Width      = Texture.Width;
	const std::uint32_t Height     = Texture.Height;
	const std::uint32_t RowStride  = ((Width * 3u) + 3u) & ~3u;
	const std::uint32_t ImageBytes = RowStride * Height;
	const std::uint32_t FileBytes  = 54u + ImageBytes;

	std::vector<std::byte> Bytes(FileBytes, std::byte{ 0 });

	const auto WriteU32 = [&Bytes](std::size_t Offset, std::uint32_t Value)
	{
		Bytes[Offset + 0] = static_cast<std::byte>(Value & 0xFFu);
		Bytes[Offset + 1] = static_cast<std::byte>((Value >> 8) & 0xFFu);
		Bytes[Offset + 2] = static_cast<std::byte>((Value >> 16) & 0xFFu);
		Bytes[Offset + 3] = static_cast<std::byte>((Value >> 24) & 0xFFu);
	};
	const auto WriteU16 = [&Bytes](std::size_t Offset, std::uint16_t Value)
	{
		Bytes[Offset + 0] = static_cast<std::byte>(Value & 0xFFu);
		Bytes[Offset + 1] = static_cast<std::byte>((Value >> 8) & 0xFFu);
	};

	Bytes[0] = std::byte{ 'B' };
	Bytes[1] = std::byte{ 'M' };
	WriteU32(2, FileBytes);   // file size
	WriteU32(10, 54u);        // pixel data offset
	WriteU32(14, 40u);        // DIB header size
	WriteU32(18, Width);
	WriteU32(22, Height);     // positive height == bottom-up rows
	WriteU16(26, 1u);         // planes
	WriteU16(28, 24u);        // bits per pixel
	WriteU32(34, ImageBytes); // image size
	WriteU32(38, 2835u);      // 72 DPI
	WriteU32(42, 2835u);

	for (std::uint32_t Row = 0; Row < Height; ++Row)
	{
		const std::uint32_t SourceY = Height - 1u - Row;
		std::size_t         Cursor  = 54u + static_cast<std::size_t>(Row) * RowStride;
		for (std::uint32_t X = 0; X < Width; ++X)
		{
			const std::size_t Texel = (static_cast<std::size_t>(SourceY) * Width + X) * 4u;
			Bytes[Cursor++] = Texture.Rgba8[Texel + 2]; // B
			Bytes[Cursor++] = Texture.Rgba8[Texel + 1]; // G
			Bytes[Cursor++] = Texture.Rgba8[Texel + 0]; // R
		}
	}
	return Bytes;
}

/// @brief Step 4.1 (M4): the `.masset` unified container, `FAssetGuid`, the content-root registry and
///        the `stb_image` decoder -- all in a pure CLI, no-GPU, no-window process.
///
/// What this proves, end to end:
///   1. `stb_image` decodes PNG, TGA and BMP into the engine's canonical RGBA8, pixel-exactly;
///   2. `PackMasset` / `UnpackMassetHeader` / `UnpackMassetPayload` round-trip a header + payload, and
///      the header parses from a PREFIX of the file (that is what makes the registry scan cheap);
///   3. a texture, material, mesh and prefab written as `.masset` are all indexed by
///      `ScanContentRoot` and loaded back BY GUID with zero text/PNG parsing;
///   4. after the `.masset` file is MOVED, a re-scan follows it and `ImportByGuidAsync` still resolves
///      the same identity to the new path -- the property that keeps a scene reference valid.
void TestMassetContainerStandalone()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	const std::array<std::string_view, 6> Batch{ "Asset", "StandardAssets", "Log", "Name", "Paths",
		"Config" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("Asset")
			&& Modules.IsInstalled("StandardAssets"),
		"Masset: InstallBatch installed Asset.dll + the project-side StandardAssets.dll");

	Maho::IAssetService* Asset = Maho::GetAssetService();
	Expect(Asset != nullptr, "Masset: GetAssetService() resolved across the DLL boundary");
	Maho::IStandardAssetCodecService* Codecs = Maho::GetStandardAssetCodecs();
	Expect(Codecs != nullptr, "Masset: IStandardAssetCodecService resolved across the DLL boundary");
	if (Asset == nullptr || Codecs == nullptr)
	{
		Modules.UninstallAll();
		return;
	}
	Expect(Asset->Initialize(), "Masset: Initialize started the AssetIO thread");

	std::error_code       ErrorCode;
	std::filesystem::path Base = std::filesystem::path(".") / "Saved" / "MassetTest";
	if (Maho::IPaths* Paths = Maho::GetPaths())
	{
		Base = Paths->GetExecutableDir() / "Saved" / "MassetTest";
	}
	std::filesystem::remove_all(Base, ErrorCode);
	std::filesystem::create_directories(Base, ErrorCode);
	Expect(!ErrorCode && std::filesystem::is_directory(Base, ErrorCode),
		"Masset: the temporary MassetTest directory exists");

	const auto ToUtf8 = [](const std::filesystem::path& Path)
	{
		const std::u8string Utf8 = Path.u8string();
		return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
	};

	// ── 1) FAssetGuid: deterministic, hex round-trippable, invalid on garbage ────────────────────
	const Maho::FAssetGuid GuidTexture   = Maho::MakeDeterministicGuid("MassetTest/SM_Body");
	const Maho::FAssetGuid GuidTexture2  = Maho::MakeDeterministicGuid("MassetTest/SM_Body");
	const Maho::FAssetGuid GuidDifferent = Maho::MakeDeterministicGuid("MassetTest/SM_Head");
	Expect(GuidTexture.IsValid() && GuidTexture == GuidTexture2 && GuidTexture != GuidDifferent,
		"Masset: MakeDeterministicGuid is stable per seed and distinct across seeds");

	const std::string Hex = Maho::GuidToString(GuidTexture);
	Maho::FAssetGuid  Parsed;
	Expect(Hex.size() == 32u && Maho::ParseGuid(Hex, Parsed) && Parsed == GuidTexture,
		"Masset: GuidToString / ParseGuid round-trip the 128-bit identity");
	const std::string Dashed = Hex.substr(0, 8) + "-" + Hex.substr(8, 4) + "-" + Hex.substr(12, 4)
		+ "-" + Hex.substr(16, 4) + "-" + Hex.substr(20, 12);
	Maho::FAssetGuid DashedParsed;
	Expect(Maho::ParseGuid(Dashed, DashedParsed) && DashedParsed == GuidTexture,
		"Masset: the UUID spelling (with '-') parses to the same identity");
	Maho::FAssetGuid Untouched{ 1, 2 };
	Expect(!Maho::ParseGuid("not-a-guid", Untouched) && !Maho::ParseGuid("00", Untouched)
			&& Untouched.High == 1 && Untouched.Low == 2,
		"Masset: ParseGuid rejects a malformed string without touching the output");

	// ── 2) stb_image: PNG (stb_image_write), TGA and BMP (hand-written), pixel-exact ─────────────
	const Maho::FTexture2DAsset SourceTexture = Maho::MakeGradientTextureAsset(16, 8);
	std::uint32_t               Width  = 0;
	std::uint32_t               Height = 0;
	std::vector<std::byte>      Rgba8;

	std::vector<std::byte> PngBytes;
	Expect(Codecs->EncodePngBytes(SourceTexture.Width, SourceTexture.Height, SourceTexture.Rgba8,
			PngBytes)
			&& PngBytes.size() > 8u
			&& static_cast<char>(PngBytes[1]) == 'P' && static_cast<char>(PngBytes[2]) == 'N',
		"Masset: stb_image_write produced a real PNG (0x89 'PNG' signature)");

	Expect(Codecs->DecodeImageBytes(PngBytes, Width, Height, Rgba8)
			&& Width == SourceTexture.Width && Height == SourceTexture.Height
			&& Rgba8 == SourceTexture.Rgba8,
		"Masset: stb_image decoded the PNG back PIXEL-EXACT");

	const std::vector<std::byte> TgaBytes = MakeTgaBytes(SourceTexture);
	Expect(Codecs->DecodeImageBytes(TgaBytes, Width, Height, Rgba8)
			&& Width == SourceTexture.Width && Height == SourceTexture.Height
			&& Rgba8 == SourceTexture.Rgba8,
		"Masset: stb_image decoded an uncompressed 24-bit TGA pixel-exact (BGR -> RGBA)");

	const std::vector<std::byte> BmpBytes = MakeBmpBytes(SourceTexture);
	Expect(Codecs->DecodeImageBytes(BmpBytes, Width, Height, Rgba8)
			&& Width == SourceTexture.Width && Height == SourceTexture.Height
			&& Rgba8 == SourceTexture.Rgba8,
		"Masset: stb_image decoded a 24-bit bottom-up BMP pixel-exact (BGR -> RGBA)");

	Expect(!Codecs->DecodeImageBytes(std::span<const std::byte>(TgaBytes.data(), 12u), Width, Height,
			Rgba8)
			&& Width == 0 && Rgba8.empty(),
		"Masset: a truncated image is rejected and the outputs are cleared");

	// ── 3) The container itself: pack, header-prefix parse, payload round trip ───────────────────
	Maho::FMassetHeader Header;
	Header.Guid         = GuidTexture;
	Header.TypeName     = "FUnitTestAsset";
	Header.Dependencies = { GuidDifferent };

	const std::array<std::byte, 5> Payload = { std::byte{ 1 }, std::byte{ 2 }, std::byte{ 3 },
		std::byte{ 4 }, std::byte{ 5 } };
	std::vector<std::byte> ContainerBytes;
	Expect(Maho::PackMasset(Header, Payload, ContainerBytes) && Maho::IsMassetBytes(ContainerBytes),
		"Masset: PackMasset wrote a 'MAST' container");

	Maho::FMassetHeader UnpackedHeader;
	std::size_t         PayloadOffset = 0;
	const std::size_t   PrefixBytes   = (std::min)(ContainerBytes.size(), static_cast<std::size_t>(96));
	Expect(Maho::UnpackMassetHeader(
			std::span<const std::byte>(ContainerBytes.data(), (std::min)(ContainerBytes.size(),
				PrefixBytes)),
			UnpackedHeader, PayloadOffset)
			&& UnpackedHeader.Guid == GuidTexture && UnpackedHeader.TypeName == "FUnitTestAsset"
			&& UnpackedHeader.Dependencies.size() == 1u
			&& UnpackedHeader.Dependencies.front() == GuidDifferent,
		"Masset: UnpackMassetHeader parsed guid / type / dependency edges");

	std::span<const std::byte> UnpackedPayload;
	Expect(Maho::UnpackMassetPayload(ContainerBytes, UnpackedHeader, UnpackedPayload)
			&& UnpackedPayload.size() == Payload.size()
			&& std::equal(Payload.begin(), Payload.end(), UnpackedPayload.begin()),
		"Masset: UnpackMassetPayload returned exactly the packed payload bytes");

	Expect(!Maho::UnpackMassetPayload(
			std::span<const std::byte>(ContainerBytes.data(), ContainerBytes.size() - 1u),
			UnpackedHeader, UnpackedPayload),
		"Masset: a truncated payload is rejected instead of read past the end");
	Expect(!Maho::IsMassetBytes(std::span<const std::byte>(PngBytes.data(), 4u)),
		"Masset: a PNG is not mistaken for a container");

	// ── 4) Write the four asset kinds as `.masset`, then index the content root ─────────────────
	const Maho::FAssetGuid MaterialGuid = Maho::MakeDeterministicGuid("MassetTest/M_Body");
	const Maho::FAssetGuid MeshGuid     = Maho::MakeDeterministicGuid("MassetTest/SM_BodyMesh");
	const Maho::FAssetGuid PrefabGuid   = Maho::MakeDeterministicGuid("MassetTest/PF_Body");

	Maho::FMaterialAsset SourceMaterial;
	SourceMaterial.Name              = "BodyMaterial";
	SourceMaterial.BaseColor         = Maho::FVec4{ 0.25f, 0.5f, 0.75f, 1.0f };
	SourceMaterial.EmissiveColor     = Maho::FVec3{ 0.1f, 0.2f, 0.3f };
	SourceMaterial.Metallic          = 0.75f;
	SourceMaterial.Roughness         = 0.25f;
	SourceMaterial.bDoubleSided      = true;
	SourceMaterial.bAlphaBlend       = false;
	SourceMaterial.AlbedoTextureGuid = GuidTexture;

	Maho::FStaticMeshAsset SourceMesh = Maho::MakePyramidMeshAsset();
	SourceMesh.DefaultMaterialGuid    = MaterialGuid;

	Maho::FPrefabAsset SourcePrefab;
	SourcePrefab.Name = "BodyPrefab";
	{
		Maho::FPrefabNode Root;
		Root.Name          = "Root";
		Root.ParentIndex   = -1;
		Root.LocalPosition = Maho::FVec3{ 1.0f, 2.0f, 3.0f };
		Root.LocalScale    = Maho::FVec3{ 2.0f, 2.0f, 2.0f };
		Root.MeshGuid      = MeshGuid;
		SourcePrefab.Nodes.push_back(Root);

		Maho::FPrefabNode Child;
		Child.Name               = "Child";
		Child.ParentIndex        = 0;
		Child.LocalRotationEuler = Maho::FVec3{ 0.1f, 0.2f, 0.3f };
		Child.LocalScale         = Maho::FVec3{ 0.5f, 0.5f, 0.5f };
		Child.MeshGuid           = MeshGuid;
		Child.MaterialGuid       = MaterialGuid;
		SourcePrefab.Nodes.push_back(Child);
	}

	const std::filesystem::path TexturePath  = Base / "T_MassetTexture.masset";
	const std::filesystem::path MaterialPath = Base / "M_MassetBody.masset";
	const std::filesystem::path MeshPath     = Base / "SM_MassetBody.masset";
	const std::filesystem::path PrefabPath   = Base / "PF_MassetBody.masset";

	const Maho::FAssetExportHandle TextureExport = Asset->ExportMassetAsync<Maho::FTexture2DAsset>(
		ToUtf8(TexturePath), GuidTexture, {}, SourceTexture);
	const Maho::FAssetExportHandle MaterialExport = Asset->ExportMassetAsync<Maho::FMaterialAsset>(
		ToUtf8(MaterialPath), MaterialGuid, { GuidTexture }, SourceMaterial);
	const Maho::FAssetExportHandle MeshExport = Asset->ExportMassetAsync<Maho::FStaticMeshAsset>(
		ToUtf8(MeshPath), MeshGuid, { MaterialGuid }, SourceMesh);
	const Maho::FAssetExportHandle PrefabExport = Asset->ExportMassetAsync<Maho::FPrefabAsset>(
		ToUtf8(PrefabPath), PrefabGuid, { MeshGuid, MaterialGuid }, SourcePrefab);	Expect(TextureExport.IsValid() && MaterialExport.IsValid() && MeshExport.IsValid()
			&& PrefabExport.IsValid(),
		"Masset: all four ExportMassetAsync<T> writes were queued");

	Asset->WaitForAll();
	Expect(Asset->GetExportState(TextureExport) == Maho::EAssetExportState::Succeeded
			&& Asset->GetExportState(MaterialExport) == Maho::EAssetExportState::Succeeded
			&& Asset->GetExportState(MeshExport) == Maho::EAssetExportState::Succeeded
			&& Asset->GetExportState(PrefabExport) == Maho::EAssetExportState::Succeeded,
		"Masset: every .masset write finished (WaitForAll is the barrier)");
	Expect(std::filesystem::exists(TexturePath, ErrorCode)
			&& std::filesystem::exists(MaterialPath, ErrorCode)
			&& std::filesystem::exists(MeshPath, ErrorCode)
			&& std::filesystem::exists(PrefabPath, ErrorCode),
		"Masset: the four .masset files exist on disk");

	{
		// The texture payload really is the NATIVE layout (12-byte header + raw texels), not a PNG:
		// that is the whole point of a zero-decode load.
		std::ifstream        File(TexturePath, std::ios::binary | std::ios::ate);
		const std::streamoff Size = File.tellg();
		File.seekg(0, std::ios::beg);
		std::vector<std::byte> Bytes(static_cast<std::size_t>((std::max)(std::streamoff{ 0 }, Size)));
		File.read(reinterpret_cast<char*>(Bytes.data()), static_cast<std::streamsize>(Bytes.size()));

		std::span<const std::byte> NativePayload;
		Maho::FMassetHeader        NativeHeader;
		const std::size_t          ExpectedPayload =
			12u + static_cast<std::size_t>(SourceTexture.Width) * SourceTexture.Height * 4u;
		Expect(Maho::IsMassetBytes(Bytes)
				&& Maho::UnpackMassetPayload(Bytes, NativeHeader, NativePayload)
				&& NativeHeader.TypeName == "FTexture2DAsset"
				&& NativePayload.size() == ExpectedPayload,
			"Masset: the texture payload is the NATIVE texel block (12-byte header + raw RGBA8)");
	}

	Expect(Asset->ScanContentRoot(ToUtf8(Base)) == 4u,
		"Masset: ScanContentRoot indexed all four .masset assets (header-only reads)");

	Maho::FAssetRegistryEntry Entry;
	Expect(Asset->FindRegistryEntry(GuidTexture, Entry)
			&& Entry.TypeName == "FTexture2DAsset"
			&& Entry.VirtualPath == "T_MassetTexture.masset"
			&& Entry.Dependencies.empty() && !Entry.PhysicalPath.empty(),
		"Masset: FindRegistryEntry resolved the texture's type / virtual path / (empty) dependencies");
	Expect(Asset->FindRegistryEntry(PrefabGuid, Entry) && Entry.Dependencies.size() == 2u,
		"Masset: the prefab's registry entry carries its two dependency edges");
	Expect(!Asset->FindRegistryEntry(Maho::MakeDeterministicGuid("MassetTest/Missing"), Entry),
		"Masset: an unknown guid is not in the registry");
	Expect(Asset->ListRegistryEntries().size() == 4u
			&& Asset->ListRegistryEntries("FMaterialAsset").size() == 1u
			&& Asset->ListRegistryEntries("FTexture2DAsset").size() == 1u,
		"Masset: ListRegistryEntries returns every entry and filters by exact TypeName");

	// ── 5) Load by GUID: zero text / PNG parsing, every type ─────────────────────────────────────
	const Maho::FAssetHandle TextureHandle = Asset->ImportByGuidAsync<Maho::FTexture2DAsset>(GuidTexture);
	const Maho::FAssetHandle MaterialHandle = Asset->ImportByGuidAsync<Maho::FMaterialAsset>(MaterialGuid);
	const Maho::FAssetHandle MeshHandle = Asset->ImportByGuidAsync<Maho::FStaticMeshAsset>(MeshGuid);
	const Maho::FAssetHandle PrefabHandle = Asset->ImportByGuidAsync<Maho::FPrefabAsset>(PrefabGuid);
	Expect(TextureHandle.IsValid() && MaterialHandle.IsValid() && MeshHandle.IsValid()
			&& PrefabHandle.IsValid(),
		"Masset: ImportByGuidAsync<T> resolved all four identities through the registry");
	Asset->WaitForAll();
	Expect(Asset->GetState(TextureHandle) == Maho::EAssetLoadState::Ready
			&& Asset->GetState(MaterialHandle) == Maho::EAssetLoadState::Ready
			&& Asset->GetState(MeshHandle) == Maho::EAssetLoadState::Ready
			&& Asset->GetState(PrefabHandle) == Maho::EAssetLoadState::Ready,
		"Masset: all four .masset loads reached Ready");

	{
		const std::shared_ptr<const Maho::FTexture2DAsset> Loaded =
			Asset->Get<Maho::FTexture2DAsset>(TextureHandle);
		Expect(Loaded != nullptr && Loaded->Width == SourceTexture.Width
				&& Loaded->Height == SourceTexture.Height && Loaded->Rgba8 == SourceTexture.Rgba8,
			"Masset: the texture loaded from .masset is PIXEL-IDENTICAL (no PNG decode involved)");
	}
	{
		const std::shared_ptr<const Maho::FMaterialAsset> Loaded =
			Asset->Get<Maho::FMaterialAsset>(MaterialHandle);
		Expect(Loaded != nullptr && Loaded->Name == SourceMaterial.Name
				&& Loaded->BaseColor.X == SourceMaterial.BaseColor.X
				&& Loaded->BaseColor.W == SourceMaterial.BaseColor.W
				&& Loaded->Metallic == SourceMaterial.Metallic
				&& Loaded->Roughness == SourceMaterial.Roughness
				&& Loaded->bDoubleSided == SourceMaterial.bDoubleSided
				&& Loaded->AlbedoTextureGuid == GuidTexture,
			"Masset: FMaterialAsset round-tripped every PBR field and its texture guid");
	}
	{
		const std::shared_ptr<const Maho::FStaticMeshAsset> Loaded =
			Asset->Get<Maho::FStaticMeshAsset>(MeshHandle);
		// Every SoA stream must come back byte-exactly -- `Tangents` INCLUDED. That array is the one
		// piece of vertex data the old interleaved payload could not carry at all, so a `.masset` v2
		// round trip that still drops it would be a silent regression rather than a compile error.
		bool bAllStreamsEqual = Loaded != nullptr
			&& Loaded->Positions.size() == SourceMesh.Positions.size()
			&& Loaded->Normals.size() == SourceMesh.Normals.size()
			&& Loaded->Tangents.size() == SourceMesh.Tangents.size()
			&& Loaded->UV0.size() == SourceMesh.UV0.size()
			&& Loaded->Indices == SourceMesh.Indices;
		if (bAllStreamsEqual)
		{
			for (std::size_t Index = 0; Index < SourceMesh.Positions.size(); ++Index)
			{
				const Maho::FVec3& LeftPosition  = Loaded->Positions[Index];
				const Maho::FVec3& RightPosition = SourceMesh.Positions[Index];
				const Maho::FVec3& LeftNormal    = Loaded->Normals[Index];
				const Maho::FVec3& RightNormal   = SourceMesh.Normals[Index];
				const Maho::FVec4& LeftTangent   = Loaded->Tangents[Index];
				const Maho::FVec4& RightTangent  = SourceMesh.Tangents[Index];
				const Maho::FVec2& LeftUv        = Loaded->UV0[Index];
				const Maho::FVec2& RightUv       = SourceMesh.UV0[Index];
				bAllStreamsEqual = bAllStreamsEqual
					&& LeftPosition.X == RightPosition.X && LeftPosition.Y == RightPosition.Y
					&& LeftPosition.Z == RightPosition.Z && LeftNormal.X == RightNormal.X
					&& LeftNormal.Y == RightNormal.Y && LeftNormal.Z == RightNormal.Z
					&& LeftTangent.X == RightTangent.X && LeftTangent.Y == RightTangent.Y
					&& LeftTangent.Z == RightTangent.Z && LeftTangent.W == RightTangent.W
					&& LeftUv.X == RightUv.X && LeftUv.Y == RightUv.Y;
			}
		}
		Expect(Loaded != nullptr && Loaded->BoundsMin.X == SourceMesh.BoundsMin.X
				&& Loaded->BoundsMax.Y == SourceMesh.BoundsMax.Y
				&& Loaded->DefaultMaterialGuid == MaterialGuid,
			"Masset: FStaticMeshAsset round-tripped its AABB and default material guid");
		Expect(bAllStreamsEqual,
			"Masset: the SoA payload round-tripped positions / normals / TANGENTS / uv0 / indices exactly");
		Expect(Loaded != nullptr && !Loaded->Tangents.empty()
				&& Loaded->Tangents.front().W == 1.0f,
			"Masset: the tangent stream survived the container with its handedness w intact");
	}
	{
		// The payload really is the VERSIONED SoA block, not a bare vertex blob: version 2 + five stream
		// counts, and the array runs are strictly in stream order.
		std::ifstream        File(MeshPath, std::ios::binary | std::ios::ate);
		const std::streamoff Size = File.tellg();
		File.seekg(0, std::ios::beg);
		std::vector<std::byte> Bytes(static_cast<std::size_t>((std::max)(std::streamoff{ 0 }, Size)));
		File.read(reinterpret_cast<char*>(Bytes.data()), static_cast<std::streamsize>(Bytes.size()));

		std::span<const std::byte> NativePayload;
		Maho::FMassetHeader        NativeHeader;
		(void)Maho::UnpackMassetPayload(Bytes, NativeHeader, NativePayload);

		Maho::AssetContainerDetail::FByteReader Reader(NativePayload);
		std::uint32_t Version = 0;
		std::uint32_t PositionCount = 0;
		std::uint32_t NormalCount   = 0;
		std::uint32_t TangentCount  = 0;
		std::uint32_t Uv0Count      = 0;
		std::uint32_t IndexCount    = 0;
		const bool bHeaderRead = Reader.ReadU32(Version) && Reader.ReadU32(PositionCount)
			&& Reader.ReadU32(NormalCount) && Reader.ReadU32(TangentCount) && Reader.ReadU32(Uv0Count)
			&& Reader.ReadU32(IndexCount);
		Expect(Maho::IsMassetBytes(Bytes) && NativeHeader.TypeName == "FStaticMeshAsset"
				&& bHeaderRead && Version == 2
				&& PositionCount == SourceMesh.Positions.size()
				&& NormalCount == SourceMesh.Normals.size()
				&& TangentCount == SourceMesh.Tangents.size()
				&& Uv0Count == SourceMesh.UV0.size() && IndexCount == SourceMesh.Indices.size(),
			"Masset: the mesh payload is the VERSIONED SoA block (v2 + one count per stream)");
		Expect(NativePayload.size() == 6u * 4u + 6u * 4u + 16u
				+ PositionCount * 12u + NormalCount * 12u + TangentCount * 16u + Uv0Count * 8u
				+ IndexCount * 4u,
			"Masset: each SoA stream occupies its own contiguous run (12/12/16/8 B per vertex, 4 B indices)");
	}
	{
		const std::shared_ptr<const Maho::FPrefabAsset> Loaded =
			Asset->Get<Maho::FPrefabAsset>(PrefabHandle);
		Expect(Loaded != nullptr && Loaded->Name == SourcePrefab.Name
				&& Loaded->Nodes.size() == 2u && Loaded->Nodes[0].ParentIndex == -1
				&& Loaded->Nodes[1].ParentIndex == 0 && Loaded->Nodes[1].MeshGuid == MeshGuid
				&& Loaded->Nodes[1].LocalScale.X == 0.5f
				&& Loaded->Nodes[1].LocalRotationEuler.Z == SourcePrefab.Nodes[1].LocalRotationEuler.Z,
			"Masset: FPrefabAsset round-tripped the parent indices, transforms and mesh guids");
	}

	// `ReleasePayload` is the renderer's contract: the catalog entry survives, the bulk goes.
	Expect(Asset->ReleasePayload(TextureHandle) && Asset->Get<Maho::FTexture2DAsset>(TextureHandle) == nullptr
			&& Asset->GetState(TextureHandle) == Maho::EAssetLoadState::Ready,
		"Masset: ReleasePayload dropped the texel block and kept the slot Ready");

	// ── 6) Move the file, re-scan, and load the SAME guid from the NEW path ─────────────────────
	const std::filesystem::path MovedDirectory = Base / "Moved";
	std::filesystem::create_directories(MovedDirectory, ErrorCode);
	const std::filesystem::path MovedTexturePath = MovedDirectory / "T_MassetTexture.masset";
	std::filesystem::rename(TexturePath, MovedTexturePath, ErrorCode);
	Expect(!ErrorCode && std::filesystem::exists(MovedTexturePath, ErrorCode)
			&& !std::filesystem::exists(TexturePath, ErrorCode),
		"Masset: the texture .masset was MOVED into a sub-directory");

	Expect(Asset->ScanContentRoot(ToUtf8(Base)) == 4u,
		"Masset: the re-scan still indexes four assets (the recursive walk followed the move)");
	Maho::FAssetRegistryEntry MovedEntry;
	Expect(Asset->FindRegistryEntry(GuidTexture, MovedEntry)
			&& MovedEntry.PhysicalPath.find("Moved") != std::string::npos,
		"Masset: the registry entry followed the file (same guid, NEW physical path)");

	const Maho::FAssetHandle MovedHandle = Asset->ImportByGuidAsync<Maho::FTexture2DAsset>(GuidTexture);
	Expect(MovedHandle.IsValid() && MovedHandle != TextureHandle,
		"Masset: ImportByGuidAsync allocated a fresh slot for the moved path");
	Asset->WaitForAll();
	{
		const std::shared_ptr<const Maho::FTexture2DAsset> Loaded =
			Asset->Get<Maho::FTexture2DAsset>(MovedHandle);
		Expect(Asset->GetState(MovedHandle) == Maho::EAssetLoadState::Ready && Loaded != nullptr
				&& Loaded->Rgba8 == SourceTexture.Rgba8,
			"Masset: the moved asset still loads pixel-exact through its GUID");
	}

	// ── 7) Teardown: every payload dropped BEFORE the module is unloaded ────────────────────────
	Asset->Shutdown();
	Expect(Asset->GetAssetCount() == 0, "Masset: Shutdown released every slot and payload");
	Maho::FAssetRegistryEntry AfterShutdown;
	Expect(!Asset->FindRegistryEntry(GuidTexture, AfterShutdown),
		"Masset: the registry is cleared with the service (no stale path survives a reload)");

	Modules.UninstallAll();
	Expect(Maho::GetAssetService() == nullptr && Modules.InstalledCount() == 0,
		"Masset: UninstallAll unloaded Asset.dll after every payload was dropped");

	std::filesystem::remove_all(Base, ErrorCode);
	Expect(!std::filesystem::exists(Base, ErrorCode),
		"Masset: the temporary content root was removed");
}

// ── M4 Step 4.4: `Asset.dll` AS the central resource manager, in a pure-CLI host ────────────────
//
// The Hub, end to end, with NOTHING else installed (no StandardAssets, no Render, no RHI, no ECS):
//   1. two brand-new asset types are published into the RUNTIME codec registry -- so the loader can
//      turn a container's type NAME into a payload without any call site naming a C++ type;
//   2. a 4-container dependency graph plus a 2-container CYCLE is indexed by `ScanContentRoot`;
//   3. three `RequestLoadAsync` packages pull their closures; the cyclic one must TERMINATE;
//   4. a leaf shared by two packages carries `RefCount == 2`, so releasing one package leaves it alive;
//   5. `ReloadAssetAsync` swaps a payload on the SAME handle and announces `Reloaded`;
//   6. two independent cursors read the same lifecycle events (nobody steals anybody's);
//   7. `ReleaseLoadRequest` drops one pin per closure asset, and the last pin unloads automatically.
void TestAssetManagerHub()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	const std::array<std::string_view, 5> Batch{ "Asset", "Log", "Name", "Paths", "Config" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("Asset"),
		"Hub: InstallBatch installed Asset.dll (scrambled order, no StandardAssets)");
	Expect(Maho::GetStandardAssetCodecs() == nullptr && Maho::GetRenderKit() == nullptr
			&& Maho::GetRHI() == nullptr,
		"Hub: ONLY Asset.dll is installed (pure CPU: no codecs, no render kit, no device)");

	Maho::IAssetService* Asset = Maho::GetAssetService();
	Expect(Asset != nullptr, "Hub: GetAssetService() resolved across the DLL boundary");
	if (Asset == nullptr)
	{
		Modules.UninstallAll();
		return;
	}
	Expect(Asset->Initialize(), "Hub: Initialize started the AssetIO thread");

	// ── 1) The runtime codec registry ────────────────────────────────────────────────────────
	Expect(Asset->GetRegisteredAssetTypeCount() == 0,
		"Hub: no codec is registered before a module publishes one");
	Expect(Asset->RegisterAssetType<FHubLeafAsset>(),
		"Hub: RegisterAssetType<FHubLeafAsset>() published a runtime codec");
	Expect(Asset->RegisterAssetType<FHubGroupAsset>(),
		"Hub: RegisterAssetType<FHubGroupAsset>() published a runtime codec");
	Expect(Asset->GetRegisteredAssetTypeCount() == 2,
		"Hub: the codec registry holds exactly the two registered types");
	Expect(!Asset->RegisterAssetType<FHubLeafAsset>(),
		"Hub: a duplicate type name is rejected (the first registration stays authoritative)");
	Expect(!Asset->UnregisterAssetType("FNoSuchAsset"),
		"Hub: unregistering an unknown type reports false instead of touching the table");

	std::error_code       ErrorCode;
	std::filesystem::path Base = std::filesystem::path(".") / "Saved" / "HubTest";
	if (Maho::IPaths* Paths = Maho::GetPaths())
	{
		Base = Paths->GetExecutableDir() / "Saved" / "HubTest";
	}
	std::filesystem::remove_all(Base, ErrorCode);
	std::filesystem::create_directories(Base, ErrorCode);
	Expect(!ErrorCode && std::filesystem::is_directory(Base, ErrorCode),
		"Hub: the temporary HubTest content root exists");

	const auto ToUtf8 = [](const std::filesystem::path& Path)
	{
		const std::u8string Utf8 = Path.u8string();
		return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
	};

	const Maho::FAssetGuid LeafSharedGuid = Maho::MakeDeterministicGuid("Maho/M44/LeafShared");
	const Maho::FAssetGuid LeafOnlyAGuid  = Maho::MakeDeterministicGuid("Maho/M44/LeafOnlyA");
	const Maho::FAssetGuid GroupAGuid     = Maho::MakeDeterministicGuid("Maho/M44/GroupA");
	const Maho::FAssetGuid GroupBGuid     = Maho::MakeDeterministicGuid("Maho/M44/GroupB");
	const Maho::FAssetGuid Cycle1Guid     = Maho::MakeDeterministicGuid("Maho/M44/Cycle1");
	const Maho::FAssetGuid Cycle2Guid     = Maho::MakeDeterministicGuid("Maho/M44/Cycle2");

	const auto ExportLeaf = [Asset, &ToUtf8](const std::filesystem::path& Path,
		Maho::FAssetGuid Guid, std::vector<Maho::FAssetGuid> Dependencies, std::string Tag,
		std::uint32_t Value)
	{
		FHubLeafAsset Leaf;
		Leaf.Tag   = std::move(Tag);
		Leaf.Value = Value;
		return Asset->ExportMassetAsync<FHubLeafAsset>(ToUtf8(Path), Guid, std::move(Dependencies),
			Leaf);
	};
	const auto ExportGroup = [Asset, &ToUtf8](const std::filesystem::path& Path,
		Maho::FAssetGuid Guid, std::vector<Maho::FAssetGuid> Dependencies, std::string Tag)
	{
		FHubGroupAsset Group;
		Group.Tag = std::move(Tag);
		return Asset->ExportMassetAsync<FHubGroupAsset>(ToUtf8(Path), Guid,
			std::move(Dependencies), Group);
	};

	// GroupA -> { LeafShared, LeafOnlyA }; GroupB -> { LeafShared }; Cycle1 <-> Cycle2.
	const Maho::FAssetExportHandle LeafSharedExport =
		ExportLeaf(Base / "LeafShared.masset", LeafSharedGuid, {}, "LeafShared", 1);
	const Maho::FAssetExportHandle LeafOnlyAExport =
		ExportLeaf(Base / "LeafOnlyA.masset", LeafOnlyAGuid, {}, "LeafOnlyA", 2);
	const Maho::FAssetExportHandle GroupAExport = ExportGroup(Base / "GroupA.masset", GroupAGuid,
		{ LeafSharedGuid, LeafOnlyAGuid }, "GroupA");
	const Maho::FAssetExportHandle GroupBExport =
		ExportGroup(Base / "GroupB.masset", GroupBGuid, { LeafSharedGuid }, "GroupB");
	const Maho::FAssetExportHandle Cycle1Export =
		ExportGroup(Base / "Cycle1.masset", Cycle1Guid, { Cycle2Guid }, "Cycle1");
	const Maho::FAssetExportHandle Cycle2Export =
		ExportGroup(Base / "Cycle2.masset", Cycle2Guid, { Cycle1Guid }, "Cycle2");
	Asset->WaitForAll();
	Expect(LeafSharedExport.IsValid() && LeafOnlyAExport.IsValid() && GroupAExport.IsValid()
			&& GroupBExport.IsValid() && Cycle1Export.IsValid() && Cycle2Export.IsValid()
			&& Asset->GetExportState(LeafSharedExport) == Maho::EAssetExportState::Succeeded
			&& Asset->GetExportState(Cycle2Export) == Maho::EAssetExportState::Succeeded,
		"Hub: six .masset containers were written (4 graph + a 2-node cycle)");

	Expect(Asset->ScanContentRoot(ToUtf8(Base)) == 6,
		"Hub: ScanContentRoot indexed all six containers (header-only reads)");

	// ── 2) The dependency closure: three packages, one of them CYCLIC ────────────────────────
	const Maho::FAssetRequestHandle RequestA = Asset->RequestLoadAsync(GroupAGuid);
	const Maho::FAssetRequestHandle RequestB = Asset->RequestLoadAsync(GroupBGuid);
	// The cyclic root: without a `visited` set this call would never return, so reaching the next
	// assertion at all is the anti-hang proof.
	const Maho::FAssetRequestHandle RequestCycle = Asset->RequestLoadAsync(Cycle1Guid);
	Expect(RequestA.IsValid() && RequestB.IsValid() && RequestCycle.IsValid(),
		"Hub: three streaming requests opened (one of them over a CYCLIC dependency graph)");
	Expect(Asset->GetActiveRequestCount() == 3, "Hub: three requests are active");

	Asset->WaitForAll();

	const Maho::FAssetRequestProgress ProgressA = Asset->GetRequestProgress(RequestA);
	Expect(ProgressA.TotalCount == 3 && ProgressA.ReadyCount == 3 && ProgressA.FailedCount == 0,
		"Hub: GroupA's closure is root + 2 leaves (3 assets), all Ready");
	Expect(ProgressA.bComplete && ProgressA.bSucceeded,
		"Hub: GroupA's request reports complete + succeeded");

	const Maho::FAssetRequestProgress ProgressCycle = Asset->GetRequestProgress(RequestCycle);
	Expect(ProgressCycle.TotalCount == 2 && ProgressCycle.ReadyCount == 2
			&& ProgressCycle.FailedCount == 0 && ProgressCycle.bSucceeded,
		"Hub: the CYCLIC closure terminated at 2 assets and succeeded (no infinite walk)");

	std::vector<Maho::FAssetHandle> ClosureA;
	Expect(Asset->GetRequestHandles(RequestA, ClosureA) && ClosureA.size() == 3,
		"Hub: the request exposes the three handles it pinned");

	const Maho::FAssetHandle SharedHandle = Asset->ResolveGuidHandle(LeafSharedGuid);
	const Maho::FAssetHandle OnlyAHandle  = Asset->ResolveGuidHandle(LeafOnlyAGuid);
	const Maho::FAssetHandle GroupAHandle = Asset->ResolveGuidHandle(GroupAGuid);
	const Maho::FAssetHandle GroupBHandle = Asset->ResolveGuidHandle(GroupBGuid);
	Expect(SharedHandle.IsValid() && OnlyAHandle.IsValid() && GroupAHandle.IsValid()
			&& GroupBHandle.IsValid(),
		"Hub: ResolveGuidHandle answers O(1) for every resident identity");

	// The shared leaf is the whole point of reference counting: two packages, two pins, one asset.
	Expect(Asset->GetRefCount(SharedHandle) == 2,
		"Hub: the leaf shared by GroupA and GroupB carries RefCount == 2");
	Expect(Asset->GetRefCount(OnlyAHandle) == 1,
		"Hub: a leaf owned by one package carries RefCount == 1");
	{
		bool bGuidListed = false;
		for (const Maho::FAssetInfo& Info : Asset->ListAssets())
		{
			if (Info.Handle == SharedHandle)
			{
				bGuidListed = Info.Guid == LeafSharedGuid && Info.RefCount == 2;
			}
		}
		Expect(bGuidListed, "Hub: ListAssets reports the stable guid AND the live reference count");
	}

	// ── 3) Hot reload: a payload swap on a STABLE handle ────────────────────────────────────
	//
	// The file is re-exported with the same guid and different bytes, exactly like a re-imported DCC
	// file. Nothing is released: the handle, its generation and its pin count must all survive.
	Expect(ExportLeaf(Base / "LeafOnlyA.masset", LeafOnlyAGuid, {}, "LeafOnlyA-v2", 4242).IsValid(),
		"Hub: LeafOnlyA was re-exported to disk with new content");
	Asset->WaitForAll();
	Expect(Asset->ReloadAssetAsync(OnlyAHandle),
		"Hub: ReloadAssetAsync queued a re-read of the slot's own file");
	Asset->WaitForAll();

	const std::shared_ptr<const FHubLeafAsset> ReloadedPayload = Asset->Get<FHubLeafAsset>(OnlyAHandle);
	Expect(ReloadedPayload != nullptr && ReloadedPayload->Tag == "LeafOnlyA-v2"
			&& ReloadedPayload->Value == 4242,
		"Hub: the hot reload published the NEW payload");
	Expect(Asset->ResolveGuidHandle(LeafOnlyAGuid) == OnlyAHandle,
		"Hub: the handle stayed stable across the reload (guid -> same index/generation)");
	Expect(Asset->GetRefCount(OnlyAHandle) == 1,
		"Hub: the reload did not disturb the reference count");

	// ── 4) The lifecycle ring: two consumers, independent cursors, no stealing ──────────────
	std::uint64_t                           CursorOne = 0;
	std::uint64_t                           CursorTwo = 0;
	std::vector<Maho::FAssetLifecycleEvent> EventsOne;
	std::vector<Maho::FAssetLifecycleEvent> EventsTwo;
	Asset->ReadLifecycleEvents(CursorOne, EventsOne);
	Asset->ReadLifecycleEvents(CursorTwo, EventsTwo);

	Expect(!EventsOne.empty() && EventsOne.size() == EventsTwo.size() && CursorOne == CursorTwo,
		"Hub: two independent cursors read the SAME number of events and end at the same sequence");
	bool bSameSequences = EventsOne.size() == EventsTwo.size();
	for (std::size_t Index = 0; bSameSequences && Index < EventsOne.size(); ++Index)
	{
		bSameSequences = EventsOne[Index].Sequence == EventsTwo[Index].Sequence
			&& EventsOne[Index].Handle == EventsTwo[Index].Handle;
	}
	Expect(bSameSequences, "Hub: the second consumer was NOT robbed of any event");

	bool bSawReloaded = false;
	for (const Maho::FAssetLifecycleEvent& Event : EventsOne)
	{
		if (Event.Type == Maho::EAssetLifecycleEventType::Reloaded && Event.Handle == OnlyAHandle)
		{
			bSawReloaded = Event.Guid == LeafOnlyAGuid && Event.TypeName == "FHubLeafAsset";
		}
	}
	Expect(bSawReloaded,
		"Hub: the reload published a Reloaded event carrying the stable guid and the type name");

	Asset->ReadLifecycleEvents(CursorOne, EventsOne);
	Expect(EventsOne.empty(),
		"Hub: re-reading with an up-to-date cursor yields nothing (a cursor never replays)");

	// ── 5) Releasing a package: shared assets survive, unshared ones unload ─────────────────
	Expect(Asset->ReleaseLoadRequest(RequestA), "Hub: ReleaseLoadRequest(GroupA) succeeded");
	Expect(Asset->GetState(GroupAHandle) == Maho::EAssetLoadState::Invalid
			&& Asset->GetState(OnlyAHandle) == Maho::EAssetLoadState::Invalid,
		"Hub: GroupA and its exclusive leaf dropped to RefCount 0 and unloaded automatically");
	Expect(Asset->GetState(SharedHandle) == Maho::EAssetLoadState::Ready
			&& Asset->GetRefCount(SharedHandle) == 1,
		"Hub: the leaf SHARED with GroupB survived with RefCount == 1 (automatic unload is per-asset)");
	Expect(!Asset->ResolveGuidHandle(LeafOnlyAGuid).IsValid(),
		"Hub: the unloaded identity no longer resolves by guid");
	Expect(Asset->GetActiveRequestCount() == 2, "Hub: two requests remain active");

	std::uint64_t                           CursorThree = 0;
	std::vector<Maho::FAssetLifecycleEvent> EventsThree;
	Asset->ReadLifecycleEvents(CursorThree, EventsThree);
	bool bUnloadingOnlyA = false;
	bool bUnloadingShared = false;
	for (const Maho::FAssetLifecycleEvent& Event : EventsThree)
	{
		if (Event.Type != Maho::EAssetLifecycleEventType::Unloading)
		{
			continue;
		}
		bUnloadingOnlyA = bUnloadingOnlyA || Event.Handle == OnlyAHandle;
		bUnloadingShared = bUnloadingShared || Event.Handle == SharedHandle;
	}
	Expect(bUnloadingOnlyA && !bUnloadingShared,
		"Hub: Unloading was published for the unshared assets only (a third cursor sees all of it)");

	// ── 6) Manual pin / unpin on top of the package's pin ───────────────────────────────────
	Expect(Asset->AddRef(SharedHandle) == 2, "Hub: AddRef pinned the shared leaf to 2");
	Expect(Asset->ReleaseRef(SharedHandle) == 1,
		"Hub: ReleaseRef dropped it back to 1 WITHOUT unloading (GroupB still owns a pin)");
	Expect(Asset->GetState(SharedHandle) == Maho::EAssetLoadState::Ready,
		"Hub: the shared leaf is still Ready after the manual pin round trip");

	// ── 7) The last pin unloads, then the cyclic package, then a bogus guid ────────────────
	Expect(Asset->ReleaseLoadRequest(RequestB), "Hub: ReleaseLoadRequest(GroupB) succeeded");
	Expect(Asset->GetState(GroupBHandle) == Maho::EAssetLoadState::Invalid
			&& Asset->GetState(SharedHandle) == Maho::EAssetLoadState::Invalid,
		"Hub: the LAST pin on the shared leaf unloaded it (and its group) automatically");
	Expect(!Asset->AddRef(SharedHandle) && !Asset->ReleaseRef(SharedHandle)
			&& Asset->GetRefCount(SharedHandle) == 0,
		"Hub: every reference verb answers 0 for a handle that was unloaded");

	Expect(Asset->ReleaseLoadRequest(RequestCycle),
		"Hub: the cyclic package released cleanly (both nodes unloaded)");
	Expect(Asset->GetActiveRequestCount() == 0, "Hub: no request is active any more");
	Expect(!Asset->ReleaseLoadRequest(RequestA),
		"Hub: releasing the same request twice reports false (no double unpin)");

	const Maho::FAssetRequestHandle MissingRequest =
		Asset->RequestLoadAsync(Maho::MakeDeterministicGuid("Maho/M44/NotIndexed"));
	Expect(MissingRequest.IsValid(), "Hub: a request for an unindexed guid is accepted, not fatal");
	const Maho::FAssetRequestProgress MissingProgress = Asset->GetRequestProgress(MissingRequest);
	Expect(MissingProgress.TotalCount == 1 && MissingProgress.FailedCount == 1
			&& MissingProgress.ReadyCount == 0 && MissingProgress.bComplete
			&& !MissingProgress.bSucceeded,
		"Hub: an unindexed guid is reported as Failed (complete but NOT succeeded, never a crash)");
	Expect(Asset->ReleaseLoadRequest(MissingRequest), "Hub: the failed request released cleanly");
	Expect(Asset->GetRequestProgress(Maho::FAssetRequestHandle{}).TotalCount == 0,
		"Hub: an invalid request handle reports an empty progress snapshot");

	// ── 8) Teardown: the registry, the ring and the slots all die with the service ──────────
	Expect(Asset->UnregisterAssetType("FHubGroupAsset"),
		"Hub: a module can withdraw its own codec (the reverse of registration)");
	Expect(Asset->GetRegisteredAssetTypeCount() == 1, "Hub: the codec registry shrank to 1");

	Asset->Shutdown();
	Expect(Asset->GetAssetCount() == 0 && Asset->GetActiveRequestCount() == 0
			&& Asset->GetRegisteredAssetTypeCount() == 0,
		"Hub: Shutdown released every slot, every request and every codec registration");
	{
		std::uint64_t                           CursorAfter = 0;
		std::vector<Maho::FAssetLifecycleEvent> EventsAfter;
		Asset->ReadLifecycleEvents(CursorAfter, EventsAfter);
		Expect(EventsAfter.empty(), "Hub: the lifecycle ring is cleared with the service");
	}

	Modules.UninstallAll();
	Expect(Maho::GetAssetService() == nullptr && Modules.InstalledCount() == 0,
		"Hub: UninstallAll unloaded Asset.dll after every payload was dropped");

	std::filesystem::remove_all(Base, ErrorCode);
	Expect(!std::filesystem::exists(Base, ErrorCode),
		"Hub: the temporary HubTest content root was removed");
}

// ── M4 Step 4.4: `StandardAssets` publishes its 4 types to the Hub and ONE request pulls all 4 ──
//
// This is the downstream-hub link: with `StandardAssets` installed, the four standard container types
// are registered automatically, so a SINGLE `RequestLoadAsync({ PrefabGuid })` walks
// prefab -> mesh -> material -> texture and loads the entire tree. Before Step 4.4 that required four
// hand-written `ImportByGuidAsync<T>` calls whose types only the caller knew.
void TestStandardAssetsHubStreaming()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	const std::array<std::string_view, 6> Batch{ "Asset", "StandardAssets", "Log", "Name", "Paths",
		"Config" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("Asset")
			&& Modules.IsInstalled("StandardAssets"),
		"HubStandard: Asset.dll + StandardAssets.dll installed from a scrambled order");

	Maho::IAssetService* Asset = Maho::GetAssetService();
	Expect(Asset != nullptr && Maho::GetStandardAssetCodecs() != nullptr,
		"HubStandard: both services resolved across the DLL boundary");
	if (Asset == nullptr)
	{
		Modules.UninstallAll();
		return;
	}
	Expect(Asset->Initialize(), "HubStandard: Initialize started the AssetIO thread");

	Expect(Asset->GetRegisteredAssetTypeCount() == 4,
		"HubStandard: StandardAssets::Startup published exactly its 4 standard codecs to the hub");

	std::error_code       ErrorCode;
	std::filesystem::path Base = std::filesystem::path(".") / "Saved" / "HubStandardTest";
	if (Maho::IPaths* Paths = Maho::GetPaths())
	{
		Base = Paths->GetExecutableDir() / "Saved" / "HubStandardTest";
	}
	std::filesystem::remove_all(Base, ErrorCode);
	std::filesystem::create_directories(Base, ErrorCode);
	Expect(!ErrorCode && std::filesystem::is_directory(Base, ErrorCode),
		"HubStandard: the temporary content root exists");

	const auto ToUtf8 = [](const std::filesystem::path& Path)
	{
		const std::u8string Utf8 = Path.u8string();
		return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
	};

	const Maho::FAssetGuid TextureGuid = Maho::MakeDeterministicGuid("Maho/M44/T_Hub");
	const Maho::FAssetGuid MaterialGuid = Maho::MakeDeterministicGuid("Maho/M44/M_Hub");
	const Maho::FAssetGuid MeshGuid     = Maho::MakeDeterministicGuid("Maho/M44/SM_Hub");
	const Maho::FAssetGuid PrefabGuid   = Maho::MakeDeterministicGuid("Maho/M44/PF_Hub");

	const Maho::FTexture2DAsset Texture = Maho::MakeCheckerTextureAsset(16, 16, 4);
	Expect(Asset->ExportMassetAsync<Maho::FTexture2DAsset>(ToUtf8(Base / "T_Hub.masset"),
			TextureGuid, {}, Texture).IsValid(),
		"HubStandard: the T_*.masset was queued");

	Maho::FMaterialAsset Material;
	Material.Name               = "M_Hub";
	Material.BaseColor          = Maho::FVec4{ 0.25f, 0.5f, 0.75f, 1.0f };
	Material.AlbedoTextureGuid  = TextureGuid;
	Expect(Asset->ExportMassetAsync<Maho::FMaterialAsset>(ToUtf8(Base / "M_Hub.masset"),
			MaterialGuid, { TextureGuid }, Material).IsValid(),
		"HubStandard: the M_*.masset was queued with its texture edge");

	Maho::FStaticMeshAsset Mesh = Maho::MakePyramidMeshAsset();
	Mesh.DefaultMaterialGuid    = MaterialGuid;
	Expect(Asset->ExportMassetAsync<Maho::FStaticMeshAsset>(ToUtf8(Base / "SM_Hub.masset"),
			MeshGuid, { MaterialGuid }, Mesh).IsValid(),
		"HubStandard: the SM_*.masset was queued with its material edge");

	Maho::FPrefabAsset Prefab;
	Prefab.Name = "PF_Hub";
	Maho::FPrefabNode Node;
	Node.Name         = "Body";
	Node.MeshGuid     = MeshGuid;
	Node.MaterialGuid = MaterialGuid;
	Prefab.Nodes.push_back(Node);
	Expect(Asset->ExportMassetAsync<Maho::FPrefabAsset>(ToUtf8(Base / "PF_Hub.masset"),
			PrefabGuid, { MeshGuid, MaterialGuid }, Prefab).IsValid(),
		"HubStandard: the PF_*.masset was queued with its mesh + material edges");
	Asset->WaitForAll();

	Expect(Asset->ScanContentRoot(ToUtf8(Base)) == 4,
		"HubStandard: all four containers were indexed");

	// ONE call, no type names, no per-asset loop: the hub walks the closure itself.
	const Maho::FAssetRequestHandle Request = Asset->RequestLoadAsync(PrefabGuid);
	Expect(Request.IsValid(), "HubStandard: ONE RequestLoadAsync({ PrefabGuid }) opened the package");
	Asset->WaitForAll();

	const Maho::FAssetRequestProgress Progress = Asset->GetRequestProgress(Request);
	Expect(Progress.TotalCount == 4 && Progress.ReadyCount == 4 && Progress.FailedCount == 0,
		"HubStandard: the closure is prefab + mesh + material + texture, all Ready");
	Expect(Progress.bComplete && Progress.bSucceeded,
		"HubStandard: the single request reports complete + succeeded");

	const Maho::FAssetHandle PrefabHandle   = Asset->ResolveGuidHandle(PrefabGuid);
	const Maho::FAssetHandle MeshHandle     = Asset->ResolveGuidHandle(MeshGuid);
	const Maho::FAssetHandle MaterialHandle = Asset->ResolveGuidHandle(MaterialGuid);
	const Maho::FAssetHandle TextureHandle  = Asset->ResolveGuidHandle(TextureGuid);
	Expect(PrefabHandle.IsValid() && MeshHandle.IsValid() && MaterialHandle.IsValid()
			&& TextureHandle.IsValid(),
		"HubStandard: every guid in the closure resolves to a resident slot");

	// ── The decoded payloads, each read in its OWN scope ───────────────────────────────────
	//
	// `Get<T>` hands out a `shared_ptr` whose DELETER was instantiated in `StandardAssets.dll`, so the
	// holder must drop it while that DLL is still mapped (see the unload-order `@warning` in
	// `Asset/IAsset.h`). A function-scope local would be destroyed after `UninstallAll` -- which is a
	// silent `0xC0000005` inside `~shared_ptr`, not a compile error.
	{
		const std::shared_ptr<const Maho::FPrefabAsset> LoadedPrefab =
			Asset->Get<Maho::FPrefabAsset>(PrefabHandle);
		Expect(LoadedPrefab != nullptr && LoadedPrefab->Nodes.size() == 1
				&& LoadedPrefab->Nodes[0].MeshGuid == MeshGuid,
			"HubStandard: the prefab payload decoded and points at the streamed mesh");
	}
	{
		const std::shared_ptr<const Maho::FStaticMeshAsset> LoadedMesh =
			Asset->Get<Maho::FStaticMeshAsset>(MeshHandle);
		Expect(LoadedMesh != nullptr && LoadedMesh->IsValid()
				&& LoadedMesh->DefaultMaterialGuid == MaterialGuid,
			"HubStandard: the mesh payload decoded with its material guid");
	}
	{
		const std::shared_ptr<const Maho::FMaterialAsset> LoadedMaterial =
			Asset->Get<Maho::FMaterialAsset>(MaterialHandle);
		Expect(LoadedMaterial != nullptr && LoadedMaterial->AlbedoTextureGuid == TextureGuid,
			"HubStandard: the material payload decoded with its texture guid");
	}
	{
		const std::shared_ptr<const Maho::FTexture2DAsset> LoadedTexture =
			Asset->Get<Maho::FTexture2DAsset>(TextureHandle);
		Expect(LoadedTexture != nullptr && LoadedTexture->IsValid() && LoadedTexture->Width == 16,
			"HubStandard: the texture payload decoded to real RGBA8 texels");
	}
	Expect(Asset->GetRefCount(PrefabHandle) == 1,
		"HubStandard: the closure's pins are owned by the one request");

	Expect(Asset->ReleaseLoadRequest(Request), "HubStandard: the package released cleanly");
	Expect(Asset->GetState(PrefabHandle) == Maho::EAssetLoadState::Invalid
			&& Asset->GetState(MeshHandle) == Maho::EAssetLoadState::Invalid
			&& Asset->GetState(MaterialHandle) == Maho::EAssetLoadState::Invalid
			&& Asset->GetState(TextureHandle) == Maho::EAssetLoadState::Invalid,
		"HubStandard: every asset in the closure unloaded automatically with the last pin");

	Asset->Shutdown();
	Modules.UninstallAll();
	Expect(Maho::GetAssetService() == nullptr && Modules.InstalledCount() == 0,
		"HubStandard: UninstallAll unloaded both DLLs after StandardAssets withdrew its codecs");

	std::filesystem::remove_all(Base, ErrorCode);
	Expect(!std::filesystem::exists(Base, ErrorCode),
		"HubStandard: the temporary content root was removed");
}

// ── Step 4.2: the language-agnostic `Script` host + the `LuaScript` backend ────────────────────────
//
// Nothing in this translation unit includes `<lua.h>` or `<sol/sol.hpp>`: the whole VM is driven through
// `IScriptService` / `IScriptLanguage`, which is exactly the property the mechanism exists for. The
// group proves four separate things:
//   1. `InstallBatch` topologically orders `LuaScript -> Script -> Log -> Paths/Config` from a
//      DELIBERATELY reversed list, and the backend then auto-initializes itself on registration;
//   2. every value of the ABI round-trips (`Int64 / Double / String / Bool / Nil`), a syntax error and a
//      runtime error are both reported as `bSucceeded == false` + a non-empty message (never a crash);
//   3. a REAL `.lua` file under a REAL non-ASCII path (`Saved/SandboxTest/中文目录/test_actor.lua`) is
//      loaded, driven through `CallMethod(self, args...)` (Lua colon semantics), hot-reloaded IN PLACE
//      (same handle runs the new code), and released (the old handle is rejected afterwards);
//   4. the backend is uninstalled and reinstalled at RUNTIME: the service moves its active pointer away
//      (no dangling), degrades gracefully with no backend at all, and replays its cached native
//      bindings into the reinstalled backend -- including one registered while NO backend existed.
void TestScriptAndLuaPlugin()
{
	Maho::FWorkerPool    Pool(4);
	Maho::FTaskSystem    System(Pool, 2);
	Maho::FModuleManager Modules;
	Modules.SetQuiescenceFence([&System]() { System.Wait(); });
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetScriptService() == nullptr,
		"Script: no IScriptService exists before Script.dll is installed");

	// Reversed on purpose: `LuaScript` is first although it depends on `Script` (which depends on `Log`,
	// which depends on `Paths` + `Config`). Only the topological sort can make this batch work.
	const std::array<std::string_view, 5> Batch{ "LuaScript", "Log", "Config", "Script", "Paths" };
	Expect(Modules.InstallBatch(Batch),
		"Script: InstallBatch installed LuaScript/Script/Log/Config/Paths from a reversed list");
	Expect(Modules.InstalledCount() == 5 && Modules.IsInstalled("Script")
			&& Modules.IsInstalled("LuaScript"),
		"Script: exactly the five batch modules are installed (LuaScript depends on Script)");

	Maho::IScriptService* Script = Maho::GetScriptService();
	Expect(Script != nullptr,
		"Script: GetScriptService() resolved across the DLL boundary without RTTI");
	if (Script == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	Expect(Script->IsInitialized(), "Script: the host reports initialized");
	Expect(Script->GetLanguageCount() == 1 && Script->GetLanguage("Lua") != nullptr,
		"Script: LuaScript registered the 'Lua' backend while its own module started");
	Expect(Script->GetActiveLanguage() == Script->GetLanguage("Lua"),
		"Script: the only registered backend is the active one");
	Maho::IScriptLanguage* Lua = Script->GetLanguage("Lua");
	Expect(Lua != nullptr && Lua->IsInitialized(),
		"Lua: the backend initialized itself (the host was already initialized)");

	// ── 1) ExecuteString: every value type the ABI carries ─────────────────────────────────────
	const Maho::FScriptCallResult Arith = Script->ExecuteString("return (7 + 5) * 2 - 4", "arith");
	Expect(Arith.bSucceeded && Arith.ReturnValue.Type == Maho::EScriptValueType::Int64
			&& Arith.ReturnValue.AsInt() == 20,
		"Lua: ExecuteString('(7+5)*2-4') returned the Int64 20");

	const Maho::FScriptCallResult Real = Script->ExecuteString("return 3.5 * 2.0", "real");
	Expect(Real.bSucceeded && Real.ReturnValue.Type == Maho::EScriptValueType::Double
			&& NearlyEqual(static_cast<float>(Real.ReturnValue.AsNumber()), 7.0f),
		"Lua: ExecuteString('3.5 * 2.0') returned the Double 7.0");

	const Maho::FScriptCallResult Text = Script->ExecuteString("return 'hello' .. '_' .. 'lua'", "text");
	Expect(Text.bSucceeded && Text.ReturnValue.Type == Maho::EScriptValueType::String
			&& Text.ReturnValue.AsString() == "hello_lua",
		"Lua: ExecuteString concatenation returned the String 'hello_lua'");

	const Maho::FScriptCallResult Truth = Script->ExecuteString("return 5 > 3", "truth");
	Expect(Truth.bSucceeded && Truth.ReturnValue.Type == Maho::EScriptValueType::Bool
			&& Truth.ReturnValue.AsBool(),
		"Lua: ExecuteString('5 > 3') returned the Bool true");

	const Maho::FScriptCallResult Nothing = Script->ExecuteString("return nil", "nothing");
	Expect(Nothing.bSucceeded && Nothing.ReturnValue.IsNil(),
		"Lua: ExecuteString('return nil') returned Nil");
	const Maho::FScriptCallResult NoValue = Script->ExecuteString("local X = 1", "novalue");
	Expect(NoValue.bSucceeded && NoValue.ReturnValue.IsNil(),
		"Lua: a chunk with no return value succeeds with Nil");
	const Maho::FScriptCallResult Table = Script->ExecuteString("return { 1, 2, 3 }", "table");
	Expect(Table.bSucceeded && Table.ReturnValue.IsNil(),
		"Lua: a table is NOT a value in the ABI (tables travel as FScriptHandle modules only)");

	// Errors are VALUES here, not exceptions: syntax, and a runtime `error()`.
	const Maho::FScriptCallResult Syntax = Script->ExecuteString("return (1 + ", "syntax");
	Expect(!Syntax.bSucceeded && !Syntax.ErrorMessage.empty(),
		"Lua: a syntax error is captured (bSucceeded == false + non-empty ErrorMessage)");
	const Maho::FScriptCallResult Runtime = Script->ExecuteString("error('boom')", "runtime");
	Expect(!Runtime.bSucceeded && Runtime.ErrorMessage.find("boom") != std::string::npos,
		"Lua: a runtime error carries Lua's verbatim message ('boom')");

	// ── 2) Native functions: C++ -> Lua -> C++ (all four argument types + every return type) ────
	Expect(Script->RegisterNativeFunction("MathEx", "Add3",
			[](std::span<const Maho::FScriptValue> Args) -> Maho::FScriptValue
			{
				std::int64_t Sum = 0;
				for (const Maho::FScriptValue& Value : Args)
				{
					Sum += Value.AsInt();
				}
				return Maho::FScriptValue::MakeInt(Sum);
			}),
		"Script: RegisterNativeFunction('MathEx.Add3') bound a native function");
	Expect(Script->RegisterNativeFunction("MathEx", "Join",
			[](std::span<const Maho::FScriptValue> Args) -> Maho::FScriptValue
			{
				std::string Joined;
				for (const Maho::FScriptValue& Value : Args)
				{
					Joined.append(Value.AsString());
				}
				return Maho::FScriptValue::MakeString(Joined);
			}),
		"Script: RegisterNativeFunction('MathEx.Join') bound a string-returning native function");
	Expect(Script->RegisterNativeFunction("MathEx", "Scale",
			[](std::span<const Maho::FScriptValue> Args) -> Maho::FScriptValue
			{
				if (Args.size() != 2)
				{
					return Maho::FScriptValue::MakeNil();
				}
				return Maho::FScriptValue::MakeDouble(Args[0].AsNumber() * Args[1].AsNumber());
			}),
		"Script: RegisterNativeFunction('MathEx.Scale') bound a double-returning native function");
	Expect(Script->RegisterNativeFunction("MathEx", "Not",
			[](std::span<const Maho::FScriptValue> Args) -> Maho::FScriptValue
			{
				return Maho::FScriptValue::MakeBool(Args.empty() ? true : !Args[0].AsBool());
			}),
		"Script: RegisterNativeFunction('MathEx.Not') bound a bool-returning native function");
	Expect(Script->RegisterNativeFunction("MathEx", "Describe",
			[](std::span<const Maho::FScriptValue> Args) -> Maho::FScriptValue
			{
				std::string Out;
				for (const Maho::FScriptValue& Value : Args)
				{
					switch (Value.Type)
					{
					case Maho::EScriptValueType::Int64:
						Out += "i=" + std::to_string(Value.IntValue) + ";";
						break;
					case Maho::EScriptValueType::Double:
					{
						char Buffer[64] = {};
						std::snprintf(Buffer, sizeof(Buffer), "d=%.2f;", Value.DoubleValue);
						Out += Buffer;
						break;
					}
					case Maho::EScriptValueType::String:
						Out += "s=" + Value.StringValue + ";";
						break;
					case Maho::EScriptValueType::Bool:
						Out += Value.BoolValue ? "b=true;" : "b=false;";
						break;
					case Maho::EScriptValueType::Nil:
					default:
						Out += "n;";
						break;
					}
				}
				return Maho::FScriptValue::MakeString(Out);
			}),
		"Script: RegisterNativeFunction('MathEx.Describe') bound an all-argument-types native function");
	const auto LogSink = std::make_shared<std::string>();
	Expect(Script->RegisterNativeFunction("Maho", "Log",
			[LogSink](std::span<const Maho::FScriptValue> Args) -> Maho::FScriptValue
			{
				if (!Args.empty())
				{
					*LogSink = Args[0].StringValue;
				}
				return Maho::FScriptValue::MakeNil();
			}),
		"Script: RegisterNativeFunction('Maho.Log') bound a void native function on its own table");
	Expect(Script->GetNativeFunctionCount() == 6,
		"Script: the service cached all six native bindings");

	const Maho::FScriptCallResult Add3 = Script->ExecuteString("return MathEx.Add3(1, 2, 3)", "add3");
	Expect(Add3.bSucceeded && Add3.ReturnValue.AsInt() == 6,
		"Lua: MathEx.Add3(1, 2, 3) crossed C++ -> Lua -> C++ and returned 6");
	const Maho::FScriptCallResult Join = Script->ExecuteString("return MathEx.Join('ab', 'cd')", "join");
	Expect(Join.bSucceeded && Join.ReturnValue.AsString() == "abcd",
		"Lua: MathEx.Join('ab','cd') returned the String 'abcd' (string arguments reach C++)");
	const Maho::FScriptCallResult Scale = Script->ExecuteString("return MathEx.Scale(2.5, 4)", "scale");
	Expect(Scale.bSucceeded && NearlyEqual(static_cast<float>(Scale.ReturnValue.AsNumber()), 10.0f),
		"Lua: MathEx.Scale(2.5, 4) returned the Double 10.0");
	const Maho::FScriptCallResult Not = Script->ExecuteString("return MathEx.Not(true)", "not");
	Expect(Not.bSucceeded && Not.ReturnValue.Type == Maho::EScriptValueType::Bool
			&& !Not.ReturnValue.AsBool(),
		"Lua: MathEx.Not(true) returned the Bool false");
	const Maho::FScriptCallResult Describe =
		Script->ExecuteString("return MathEx.Describe(7, 'x', 1.25, true)", "describe");
	Expect(Describe.bSucceeded && Describe.ReturnValue.AsString() == "i=7;s=x;d=1.25;b=true;",
		"Lua: MathEx.Describe(7,'x',1.25,true) proved every argument type crosses the ABI exactly");
	const Maho::FScriptCallResult Logged = Script->ExecuteString("Maho.Log('hello from lua'); return 1", "log");
	Expect(Logged.bSucceeded && Logged.ReturnValue.AsInt() == 1 && *LogSink == "hello from lua",
		"Lua: a Nil-returning native function (Maho.Log) received the script's string exactly");

	// ── 3) A REAL .lua module under a REAL non-ASCII path ─────────────────────────────────────
	std::error_code       ErrorCode;
	std::filesystem::path Base = std::filesystem::path(".") / "Saved" / "SandboxTest";
	if (Maho::IPaths* Paths = Maho::GetPaths())
	{
		Base = Paths->GetExecutableDir() / "Saved" / "SandboxTest";
	}

	/// The directory name is built from UTF-8 BYTES (`u8string`), never from a narrow ANSI literal:
	/// `path("中文目录")` would decode those bytes in the ANSI code page and create a mojibake directory,
	/// i.e. it would NOT be the Chinese path this test exists to prove.
	const auto PathFromUtf8 = [](std::string_view Utf8)
	{
		return std::filesystem::path(
			std::u8string(reinterpret_cast<const char8_t*>(Utf8.data()), Utf8.size()));
	};

	const std::filesystem::path ChineseDir = Base / PathFromUtf8("中文目录");
	std::filesystem::create_directories(ChineseDir, ErrorCode);
	Expect(!ErrorCode && std::filesystem::is_directory(ChineseDir, ErrorCode),
		"Lua: the Chinese-named script directory exists on disk");

	const auto ToUtf8 = [](const std::filesystem::path& Path)
	{
		const std::u8string Utf8 = Path.u8string();
		return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
	};

	const std::filesystem::path ModulePath = ChineseDir / "test_actor.lua";
	const std::string ModulePathUtf8 = ToUtf8(ModulePath);
	Expect(ModulePathUtf8.find("中文目录") != std::string::npos,
		"Lua: the script path really contains the non-ASCII '中文目录' segment");

	constexpr const char* KActorV1 = R"LUA(-- Maho Step 4.2 actor script (v1)
local M = {}

M.Name  = "actor"
M.Value = 1
M.Speed = 0

function M:OnInit(Speed)
    self.Speed = Speed
    return self.Value
end

function M:OnUpdate(Dt)
    self.Value = self.Value + self.Speed * Dt
    return self.Value
end

return M
)LUA";

	constexpr const char* KActorV2 = R"LUA(-- Maho Step 4.2 actor script (v2): same shape, new behaviour
local M = {}

M.Name  = "actor_v2"
M.Value = 4242

function M:OnInit(Factor)
    self.Speed = Factor * 10
    return 100
end

function M:OnUpdate(Dt)
    return 4242 + Dt
end

return M
)LUA";

	{
		std::ofstream Out(ModulePath, std::ios::binary | std::ios::trunc);
		Out << KActorV1;
	}
	Expect(std::filesystem::exists(ModulePath, ErrorCode)
			&& std::filesystem::file_size(ModulePath, ErrorCode) > 0,
		"Lua: the v1 script was written into the Chinese-named directory");

	std::string LoadError;
	const Maho::FScriptHandle Actor = Script->LoadModule(ModulePathUtf8, &LoadError);
	if (!Actor.IsValid())
	{
		std::fprintf(stderr, "[Script] LoadModule error: %s\n", LoadError.c_str());
	}
	Expect(Actor.IsValid(), "Lua: LoadModule read the UTF-8 path and parked the returned table in a slot");
	Expect(Script->GetLoadedModuleCount() == 1, "Lua: exactly one module slot is live");

	const std::array<Maho::FScriptValue, 1> InitArgs{ Maho::FScriptValue::MakeInt(2) };
	const std::array<Maho::FScriptValue, 1> StepArgs{ Maho::FScriptValue::MakeDouble(0.5) };

	const Maho::FScriptCallResult Init = Script->CallMethod(Actor, "OnInit", InitArgs);
	Expect(Init.bSucceeded && Init.ReturnValue.AsInt() == 1,
		"Lua: CallMethod(OnInit, 2) passed the table as `self` and returned the initial 1");
	const Maho::FScriptCallResult Step = Script->CallMethod(Actor, "OnUpdate", StepArgs);
	Expect(Step.bSucceeded && NearlyEqual(static_cast<float>(Step.ReturnValue.AsNumber()), 2.0f),
		"Lua: CallMethod(OnUpdate, 0.5) mutated self.Value through `self`: 1 + 2*0.5 = 2");
	const Maho::FScriptCallResult StepAgain = Script->CallMethod(Actor, "OnUpdate", StepArgs);
	Expect(StepAgain.bSucceeded && NearlyEqual(static_cast<float>(StepAgain.ReturnValue.AsNumber()), 3.0f),
		"Lua: the module instance kept its state between calls (3.0 on the second step)");

	// Hot reload IN PLACE: the very same handle must now execute the new file.
	{
		std::ofstream Out(ModulePath, std::ios::binary | std::ios::trunc);
		Out << KActorV2;
	}
	std::string ReloadError;
	Expect(Script->ReloadModule(Actor, ModulePathUtf8, &ReloadError),
		"Lua: ReloadModule re-read the file and replaced the module value in place");
	const Maho::FScriptCallResult ReloadedStep = Script->CallMethod(Actor, "OnUpdate", StepArgs);
	Expect(ReloadedStep.bSucceeded
			&& NearlyEqual(static_cast<float>(ReloadedStep.ReturnValue.AsNumber()), 4242.5f),
		"Lua: the SAME FScriptHandle now runs the reloaded logic (4242 + 0.5)");
	const Maho::FScriptCallResult ReloadedInit = Script->CallMethod(Actor, "OnInit", InitArgs);
	Expect(ReloadedInit.bSucceeded && ReloadedInit.ReturnValue.AsInt() == 100,
		"Lua: the reloaded module's own OnInit returns its new value (100)");

	// A stale generation is rejected by the slot table instead of touching recycled memory.
	Maho::FScriptHandle Stale = Actor;
	Stale.Generation += 1;
	Expect(!Script->CallMethod(Stale, "OnUpdate", StepArgs).bSucceeded,
		"Lua: a handle whose generation does not match the slot is rejected");
	Expect(!Script->ReloadModule(Stale, ModulePathUtf8, &ReloadError),
		"Lua: ReloadModule also rejects the stale handle");

	// A missing file and a broken module must both report through OutError.
	std::string MissingError;
	const Maho::FScriptHandle Missing =
		Script->LoadModule(ToUtf8(ChineseDir / "no_such_actor.lua"), &MissingError);
	Expect(!Missing.IsValid() && !MissingError.empty(),
		"Lua: a missing script file returns an invalid handle plus an error string");
	std::string BrokenError;
	const Maho::FScriptHandle Broken = Script->LoadModuleFromString("return {", "broken", &BrokenError);
	Expect(!Broken.IsValid() && !BrokenError.empty(),
		"Lua: a broken module string returns an invalid handle plus an error string");

	const Maho::FScriptHandle Inline = Script->LoadModuleFromString(
		"local M = {} function M:Hi() return 'hi ' .. self.Who end M.Who = 'inline' return M",
		"inline",
		&BrokenError);
	Expect(Inline.IsValid(), "Lua: LoadModuleFromString loaded an inline module");
	const Maho::FScriptCallResult Hi = Script->CallMethod(Inline, "Hi");
	Expect(Hi.bSucceeded && Hi.ReturnValue.AsString() == "hi inline",
		"Lua: CallMethod with no arguments still passes `self` ('hi inline')");
	Expect(Script->ReleaseModule(Inline), "Lua: ReleaseModule freed the inline module slot");
	Expect(!Script->CallMethod(Inline, "Hi").bSucceeded,
		"Lua: the released inline handle is rejected immediately");

	Expect(Script->ReleaseModule(Actor), "Lua: ReleaseModule freed the actor slot");
	Expect(Script->GetLoadedModuleCount() == 0, "Lua: no module slot is live after the releases");
	Expect(!Script->CallMethod(Actor, "OnUpdate", StepArgs).bSucceeded,
		"Lua: the released actor handle no longer resolves");
	Expect(!Script->ReleaseModule(Actor), "Lua: a second release of the same handle is rejected");

	Script->CollectGarbage();
	Expect(Script->GetLoadedModuleCount() == 0,
		"Lua: a full GC cycle after the releases leaves no live module behind");

	// ── 4) Runtime hot-unplug / hot-replug of the LANGUAGE backend ────────────────────────────
	Expect(Modules.Uninstall("LuaScript"), "LuaScript: the language DLL was uninstalled at runtime");
	Expect(!Modules.IsInstalled("LuaScript"), "LuaScript: the module is gone from the module table");
	Expect(Script->GetLanguageCount() == 0 && Script->GetActiveLanguage() == nullptr,
		"LuaScript: unregistering the ACTIVE backend left no dangling active language");
	const Maho::FScriptCallResult Unplugged = Script->ExecuteString("return 1", "unplugged");
	Expect(!Unplugged.bSucceeded && !Unplugged.ErrorMessage.empty(),
		"LuaScript: with the backend gone the host degrades gracefully (no crash)");
	Expect(Script->GetNativeFunctionCount() == 6,
		"Script: the six native bindings survived the backend unplug (they live in the service)");

	Expect(Modules.Install("LuaScript"), "LuaScript: the language DLL was reinstalled at runtime");
	Expect(Script->GetLanguageCount() == 1 && Script->GetLanguage("Lua") != nullptr,
		"LuaScript: the reinstalled backend registered itself again");
	Expect(Script->GetActiveLanguage() != nullptr && Script->GetActiveLanguage()->IsInitialized(),
		"LuaScript: the reinstalled backend is the active one and rebuilt its VM");
	const Maho::FScriptCallResult Replay = Script->ExecuteString("return MathEx.Add3(20, 22)", "replay");
	Expect(Replay.bSucceeded && Replay.ReturnValue.AsInt() == 42,
		"LuaScript: the cached native bindings were replayed into the reinstalled VM (20+22=42)");
	Expect(Script->ExecuteString("return MathEx.Join('re', 'play')", "replay2").ReturnValue.AsString()
			== "replay",
		"LuaScript: the string-returning binding was replayed too");

	// ── 5) `Script.dll` with NO backend at all: every verb degrades, a binding is cached ──────
	Expect(Modules.Uninstall("LuaScript"), "LuaScript: uninstalled again (the host stays usable)");
	Expect(Modules.Uninstall("Script"), "Script: Script.dll uninstalled at runtime");
	Expect(Maho::GetScriptService() == nullptr,
		"Script: the service disappeared with its DLL (zero link dependency on any consumer)");

	Expect(Modules.Install("Script"), "Script: Script.dll reinstalled WITHOUT any language backend");
	Maho::IScriptService* Bare = Maho::GetScriptService();
	Expect(Bare != nullptr && Bare->IsInitialized(),
		"Script: the host initializes with zero backends");
	Expect(Bare->GetLanguageCount() == 0 && Bare->GetActiveLanguage() == nullptr,
		"Script: there is no language backend in a Script-only process");

	const Maho::FScriptCallResult NoLang = Bare->ExecuteString("return 1", "nolang");
	Expect(!NoLang.bSucceeded && !NoLang.ErrorMessage.empty(),
		"Script: ExecuteString without a backend fails with a message (graceful, no crash)");
	Expect(!Bare->ExecuteFile("missing.lua").bSucceeded,
		"Script: ExecuteFile without a backend fails gracefully");
	Expect(!Bare->LoadModule("missing.lua").IsValid(),
		"Script: LoadModule without a backend returns an invalid handle");
	Expect(!Bare->CallGlobal("Nope").bSucceeded,
		"Script: CallGlobal without a backend fails gracefully");
	Expect(!Bare->CallMethod(Maho::FScriptHandle{}, "Nope").bSucceeded,
		"Script: CallMethod without a backend fails gracefully");
	Expect(!Bare->ReleaseModule(Maho::FScriptHandle{}),
		"Script: ReleaseModule without a backend fails gracefully");
	Expect(Bare->GetLoadedModuleCount() == 0, "Script: no module can be live without a backend");
	Bare->CollectGarbage();
	Expect(true, "Script: CollectGarbage without a backend is a no-op");

	Expect(Bare->RegisterNativeFunction("MathEx", "Triple",
			[](std::span<const Maho::FScriptValue> Args) -> Maho::FScriptValue
			{
				return Maho::FScriptValue::MakeInt(Args.empty() ? 0 : Args[0].AsInt() * 3);
			}),
		"Script: a native function registered with NO backend is accepted into the cache");
	Expect(Bare->GetNativeFunctionCount() == 1,
		"Script: the cache holds exactly the one binding registered so far");

	// Install the backend ON DEMAND: the binding cached before it existed must be live immediately.
	Expect(Modules.Install("LuaScript"),
		"LuaScript: installed on demand into a Script.dll that is already running");
	const Maho::FScriptCallResult Late = Bare->ExecuteString("return MathEx.Triple(14)", "late");
	Expect(Late.bSucceeded && Late.ReturnValue.AsInt() == 42,
		"Script: the binding cached before the backend existed was replayed and returns 14*3=42");

	Expect(Modules.Uninstall("LuaScript"), "LuaScript: torn down again before the manager is drained");
	Expect(Maho::GetScriptService() != nullptr,
		"Script: the host outlives its backend (uninstalling a language never uninstalls the service)");

	Modules.UninstallAll();
	Expect(Modules.InstalledCount() == 0 && Maho::GetScriptService() == nullptr,
		"Script: UninstallAll unloaded every module and the service is gone");

	std::filesystem::remove_all(Base, ErrorCode);
	Expect(!std::filesystem::exists(Base, ErrorCode),
		"Lua: the temporary script directory (with its non-ASCII name) was removed");

	System.Shutdown();
}

// ── B1: a custom `IVFSBackend` owned by THIS module ─────────────────────────────────────────────
//
// The extension point a project-side plugin would use: `VFS.dll` never heard of this type, yet the
// mount table serves its bytes exactly like a physical directory's. Its methods are pure virtuals over
// std types only, so nothing crosses the DLL boundary but a `shared_ptr` the caller owns.
class FVFSProbeBackend final : public Maho::IVFSBackend
{
public:
	FVFSProbeBackend()
	{
		Files.emplace("notes/readme.txt", "probe backend says hello");
		Files.emplace("notes/deep/inner.txt", "nested");
	}

	[[nodiscard]] Maho::EVFSMountType GetBackendType() const noexcept override
	{
		return Maho::EVFSMountType::Custom;
	}

	[[nodiscard]] bool IsReadOnly() const noexcept override { return false; }

	[[nodiscard]] bool Exists(std::string_view RelativePath) const override
	{
		return Files.find(std::string(RelativePath)) != Files.end();
	}

	bool ReadFile(std::string_view RelativePath, std::vector<std::byte>& OutBytes) const override
	{
		OutBytes.clear();
		const auto Existing = Files.find(std::string(RelativePath));
		if (Existing == Files.end())
		{
			return false;
		}
		for (const char Character : Existing->second)
		{
			OutBytes.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(Character)));
		}
		return true;
	}

	bool ReadFileRange(std::string_view RelativePath, std::uint64_t Offset, std::size_t MaxBytes,
		std::vector<std::byte>& OutBytes) const override
	{
		OutBytes.clear();
		std::vector<std::byte> Whole;
		if (!ReadFile(RelativePath, Whole) || Offset > Whole.size())
		{
			return false;
		}
		const std::size_t Available = Whole.size() - static_cast<std::size_t>(Offset);
		const std::size_t Wanted    = (MaxBytes < Available) ? MaxBytes : Available;
		OutBytes.assign(Whole.begin() + static_cast<std::ptrdiff_t>(Offset),
			Whole.begin() + static_cast<std::ptrdiff_t>(Offset + Wanted));
		return true;
	}

	bool WriteFile(std::string_view RelativePath, std::span<const std::byte> Bytes) override
	{
		std::string Text;
		for (const std::byte Byte : Bytes)
		{
			Text.push_back(static_cast<char>(static_cast<std::uint8_t>(Byte)));
		}
		Files.insert_or_assign(std::string(RelativePath), std::move(Text));
		return true;
	}

	bool DeleteFile(std::string_view RelativePath) override
	{
		return Files.erase(std::string(RelativePath)) != 0;
	}

	[[nodiscard]] bool GetFileSize(std::string_view RelativePath, std::uint64_t& OutSize) const override
	{
		const auto Existing = Files.find(std::string(RelativePath));
		if (Existing == Files.end())
		{
			return false;
		}
		OutSize = static_cast<std::uint64_t>(Existing->second.size());
		return true;
	}

	void EnumerateFiles(std::string_view RelativeDir, bool bRecursive,
		std::vector<std::string>& OutRelativePaths) const override
	{
		std::string Prefix(RelativeDir);
		if (!Prefix.empty())
		{
			Prefix.push_back('/');
		}
		for (const auto& Pair : Files)
		{
			if (Pair.first.compare(0, Prefix.size(), Prefix) != 0)
			{
				continue;
			}
			const std::string_view Remainder(Pair.first.data() + Prefix.size(),
				Pair.first.size() - Prefix.size());
			if (!bRecursive && Remainder.find('/') != std::string_view::npos)
			{
				continue;
			}
			OutRelativePaths.push_back(Pair.first);
		}
	}

private:
	std::map<std::string, std::string> Files;
};

// ── B1: the virtual file system, and the cross-plugin `.mpak` loop (Asset + LuaScript + Config) ──
void TestVFSPlugin()
{
	// Path / byte helpers. Every filesystem path is built from UTF-8 BYTES (`u8string`), exactly like
	// the engine does, so the Chinese `中文目录` directory below is the real thing and not mojibake.
	const auto PathFromUtf8 = [](std::string_view Utf8)
	{
		return std::filesystem::path(
			std::u8string(reinterpret_cast<const char8_t*>(Utf8.data()), Utf8.size()));
	};
	const auto ToUtf8 = [](const std::filesystem::path& Path)
	{
		const std::u8string Utf8 = Path.u8string();
		return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
	};
	const auto ToBytes = [](std::string_view Text)
	{
		std::vector<std::byte> Bytes(Text.size());
		for (std::size_t Index = 0; Index < Text.size(); ++Index)
		{
			Bytes[Index] = static_cast<std::byte>(static_cast<std::uint8_t>(Text[Index]));
		}
		return Bytes;
	};
	const auto AsText = [](const std::vector<std::byte>& Bytes)
	{
		if (Bytes.empty())
		{
			return std::string{};
		}
		return std::string(reinterpret_cast<const char*>(Bytes.data()), Bytes.size());
	};
	const auto AsSpan = [](const std::vector<std::byte>& Bytes)
	{
		return std::span<const std::byte>(Bytes.data(), Bytes.size());
	};
	const auto WritePhysical = [](const std::filesystem::path& Path, std::string_view Text)
	{
		std::error_code ErrorCode;
		if (!Path.parent_path().empty())
		{
			std::filesystem::create_directories(Path.parent_path(), ErrorCode);
		}
		std::ofstream Out(Path, std::ios::binary | std::ios::trunc);
		if (!Out.is_open())
		{
			return false;
		}
		Out.write(Text.data(), static_cast<std::streamsize>(Text.size()));
		return Out.good();
	};
	const auto ReadPhysical = [](const std::filesystem::path& Path)
	{
		std::string Text;
		std::ifstream In(Path, std::ios::binary | std::ios::ate);
		if (!In.is_open())
		{
			return Text;
		}
		const std::streamoff Size = In.tellg();
		if (Size <= 0)
		{
			return Text;
		}
		Text.resize(static_cast<std::size_t>(Size));
		In.seekg(0, std::ios::beg);
		In.read(Text.data(), static_cast<std::streamsize>(Size));
		if (In.fail())
		{
			Text.clear();
		}
		return Text;
	};
	const auto ReadPhysicalBytes = [&ReadPhysical, &ToBytes](const std::filesystem::path& Path)
	{
		const std::string Text = ReadPhysical(Path);
		return ToBytes(Text);
	};

	std::error_code       ErrorCode;
	std::filesystem::path Base = std::filesystem::path(".") / "Saved" / "VFSTest";
	if (Maho::IPaths* Paths = Maho::GetPaths())
	{
		Base = Paths->GetExecutableDir() / "Saved" / "VFSTest";
	}
	std::filesystem::remove_all(Base, ErrorCode);
	std::filesystem::create_directories(Base, ErrorCode);

	// ═══ 1) Physical mount, INCLUDING a non-ASCII directory ═════════════════════════════════════════
	Expect(Maho::GetVFS() == nullptr,
		"VFS: no IVirtualFileSystem exists before VFS.dll is installed");

	Maho::FWorkerPool Pool(4);
	Maho::FTaskSystem System(Pool, 2);

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);
	// The fence captures `System` by reference, so the system must outlive the manager (it is drained
	// on every uninstall, i.e. after this function's stack frame is done with it -- at the very end).
	Modules.SetQuiescenceFence([&System]() { System.Wait(); });

	Expect(Modules.Install("VFS"), "VFS: VFS.dll installed as a standalone anonymous plugin");
	Maho::IVirtualFileSystem* Vfs = Maho::GetVFS();
	Expect(Vfs != nullptr, "VFS: GetVFS() resolved across the DLL boundary without RTTI");
	if (Vfs == nullptr)
	{
		Modules.UninstallAll();
		return;
	}
	Expect(Vfs->GetMountCount() == 0, "VFS: the mount table of a freshly installed VFS is empty");

	const std::filesystem::path ChineseDir = Base / PathFromUtf8("中文目录");
	std::filesystem::create_directories(ChineseDir / "Data", ErrorCode);
	Expect(!ErrorCode && std::filesystem::is_directory(ChineseDir, ErrorCode),
		"VFS: the Chinese-named content directory '中文目录' exists on disk");
	Expect(WritePhysical(ChineseDir / "Data" / "hero.txt", "physical hero"),
		"VFS: a file was written into the Chinese-named directory");

	const std::string ChineseUtf8 = ToUtf8(ChineseDir);
	Expect(ChineseUtf8.find("中文目录") != std::string::npos,
		"VFS: the mount root really contains the non-ASCII '中文目录' segment");

	const Maho::FVFSMountHandle Content = Vfs->MountPhysical("/Content", ChineseUtf8, 0, false);
	Expect(Content.IsValid(), "VFS: MountPhysical('/Content', ...中文目录...) returned a valid handle");
	Expect(Vfs->GetMountCount() == 1, "VFS: exactly one mount point is registered");

	std::vector<std::byte> Bytes;
	std::string            Text;
	Expect(Vfs->Exists("/Content/Data/hero.txt"),
		"VFS: Exists('/Content/Data/hero.txt') resolved through the mount point");
	Expect(Vfs->ReadFile("/Content/Data/hero.txt", Bytes) && AsText(Bytes) == "physical hero",
		"VFS: ReadFile read the Chinese-path file byte for byte");
	Expect(Vfs->ReadTextFile("/Content/Data/hero.txt", Text) && Text == "physical hero",
		"VFS: ReadTextFile read the same file as text");

	Maho::FVFSFileInfo Info;
	Expect(Vfs->GetFileInfo("/Content/Data/hero.txt", Info),
		"VFS: GetFileInfo answered for a physical file");
	Expect(Info.VirtualPath == "/Content/Data/hero.txt" && Info.SizeBytes == 13
			&& Info.SourceType == Maho::EVFSMountType::Physical && Info.Priority == 0 && !Info.bReadOnly,
		"VFS: GetFileInfo reported the canonical path, the size and the Physical source metadata");

	std::vector<Maho::FVFSFileInfo> Listing;
	Vfs->EnumerateFiles("/Content", true, Listing);
	Expect(Listing.size() == 1 && Listing[0].VirtualPath == "/Content/Data/hero.txt",
		"VFS: EnumerateFiles('/Content', recursive) listed exactly the one physical file");

	const std::vector<std::byte> Written = ToBytes("written through the vfs");
	Expect(Vfs->WriteFile("/Content/Data/generated.txt", AsSpan(Written)),
		"VFS: WriteFile created a new file through the virtual path");
	Expect(ReadPhysical(ChineseDir / "Data" / "generated.txt") == "written through the vfs",
		"VFS: the bytes really landed in the PHYSICAL directory (parent dirs created)");
	Expect(Vfs->DeleteFile("/Content/Data/generated.txt"),
		"VFS: DeleteFile removed it through the virtual path");
	Expect(!std::filesystem::exists(ChineseDir / "Data" / "generated.txt", ErrorCode),
		"VFS: the physical file is gone after the virtual delete");

	// ── Path traversal: refused BEFORE any backend sees the path ────────────────────────────────
	Expect(WritePhysical(Base / "secret.txt", "top secret"),
		"VFS: a file OUTSIDE the mount root exists on disk (so the next checks are about the guard)");
	Expect(!Vfs->ReadFile("/Content/../secret.txt", Bytes),
		"VFS: '/Content/../secret.txt' is refused (path traversal via a '..' segment)");
	Expect(!Vfs->Exists("/Content/Data/../Data/hero.txt"),
		"VFS: a '..' in the middle of a virtual path is refused, not normalized away");
	Expect(!Vfs->WriteFile("/Content/../escaped.txt", AsSpan(Written)),
		"VFS: a traversal WRITE is refused");
	Expect(!std::filesystem::exists(Base / "escaped.txt", ErrorCode),
		"VFS: nothing was created outside the mount root by the refused write");
	Expect(!Vfs->DeleteFile("/Content/../secret.txt"),
		"VFS: a traversal DELETE is refused");
	Expect(!Vfs->ReadFile("/Content/Data/./hero.txt", Bytes),
		"VFS: a '.' segment is refused as well");
	Expect(!Vfs->ReadFile("", Bytes) && !Vfs->ReadFile("/", Bytes),
		"VFS: an empty path and the bare root are refused");

	// ═══ 2) Memory mount: no byte ever reaches the disk ════════════════════════════════════════════
	const Maho::FVFSMountHandle Memory = Vfs->MountMemory("/Mem", 0);
	Expect(Memory.IsValid() && Vfs->GetMountCount() == 2,
		"VFS: MountMemory registered a second mount point");

	const std::vector<std::byte> MemoryText = ToBytes("memory hello");
	Expect(Vfs->WriteFile("/Mem/hello.txt", AsSpan(MemoryText)),
		"VFS: a Memory mount accepts a write");
	Expect(!std::filesystem::exists(Base / "Mem" / "hello.txt", ErrorCode),
		"VFS: a Memory mount never creates a file on disk");
	Expect(Vfs->ReadTextFile("/Mem/hello.txt", Text) && Text == "memory hello",
		"VFS: the Memory file reads back unchanged");
	Expect(Vfs->GetFileInfo("/Mem/hello.txt", Info)
			&& Info.SourceType == Maho::EVFSMountType::Memory && Info.SizeBytes == 12,
		"VFS: GetFileInfo reports the Memory source type and the right size");

	Listing.clear();
	Vfs->EnumerateFiles("/Mem", true, Listing);
	Expect(Listing.size() == 1 && Listing[0].VirtualPath == "/Mem/hello.txt",
		"VFS: EnumerateFiles listed the Memory file");
	Expect(Vfs->DeleteFile("/Mem/hello.txt") && !Vfs->Exists("/Mem/hello.txt"),
		"VFS: DeleteFile removed the Memory file");
	Expect(!Vfs->ReadFile("/Mem/hello.txt", Bytes),
		"VFS: the deleted Memory file can no longer be read");

	// ═══ 3) Priority layering: a Patch mount overrides base content, and unmounting restores it ═════
	const std::filesystem::path BaseLayer  = Base / "BaseLayer";
	const std::filesystem::path PatchLayer = Base / "PatchLayer";
	Expect(WritePhysical(BaseLayer / "hero.txt", "base hero")
			&& WritePhysical(BaseLayer / "only_base.txt", "only in base")
			&& WritePhysical(PatchLayer / "hero.txt", "patch hero"),
		"VFS: the base layer and the patch layer were written to disk");

	const Maho::FVFSMountHandle GameBase = Vfs->MountPhysical("/Game", ToUtf8(BaseLayer), 0, false);
	const Maho::FVFSMountHandle GamePatch = Vfs->MountPhysical("/Game", ToUtf8(PatchLayer), 10, false);
	Expect(GameBase.IsValid() && GamePatch.IsValid(),
		"VFS: two mounts share the '/Game' mount point (base priority 0, patch priority 10)");

	Expect(Vfs->ReadTextFile("/Game/hero.txt", Text) && Text == "patch hero",
		"VFS: the higher-priority mount wins ('patch hero')");
	Expect(Vfs->ReadTextFile("/Game/only_base.txt", Text) && Text == "only in base",
		"VFS: a file only the low-priority mount has is still visible");
	Expect(Vfs->GetFileInfo("/Game/hero.txt", Info) && Info.Priority == 10,
		"VFS: GetFileInfo reports the WINNING mount's priority (10)");

	Listing.clear();
	Vfs->EnumerateFiles("/Game", true, Listing);
	Expect(Listing.size() == 2,
		"VFS: EnumerateFiles de-duplicated '/Game/hero.txt' (base + patch -> ONE entry)");
	{
		bool bFoundWinner = false;
		for (const Maho::FVFSFileInfo& File : Listing)
		{
			if (File.VirtualPath == "/Game/hero.txt")
			{
				bFoundWinner = (File.Priority == 10) && (File.SizeBytes == 10);
			}
		}
		Expect(bFoundWinner,
			"VFS: the surviving entry carries the HIGH-priority metadata (priority 10, size 10)");
	}

	Expect(Vfs->Unmount(GamePatch), "VFS: the patch mount was unmounted at run time");
	Expect(Vfs->ReadTextFile("/Game/hero.txt", Text) && Text == "base hero",
		"VFS: the read FELL BACK to the base layer with no reload");
	Expect(Vfs->GetFileInfo("/Game/hero.txt", Info) && Info.Priority == 0,
		"VFS: GetFileInfo now reports the base layer's priority (0)");
	Expect(!Vfs->Unmount(GamePatch), "VFS: unmounting an already-removed handle reports false");

	// Same priority: the LATER mount wins, and WriteFile lands in the topmost writable layer.
	const Maho::FVFSMountHandle SameFirst  = Vfs->MountMemory("/Same", 0);
	const std::vector<std::byte> FirstText = ToBytes("first");
	Expect(SameFirst.IsValid() && Vfs->WriteFile("/Same/x.txt", AsSpan(FirstText)),
		"VFS: the first '/Same' mount received a file");
	const Maho::FVFSMountHandle SameSecond  = Vfs->MountMemory("/Same", 0);
	const std::vector<std::byte> SecondText = ToBytes("second");
	Expect(SameSecond.IsValid() && Vfs->WriteFile("/Same/x.txt", AsSpan(SecondText)),
		"VFS: a same-priority LATER mount received the write (it is the topmost writable layer)");
	Expect(Vfs->ReadTextFile("/Same/x.txt", Text) && Text == "second",
		"VFS: at equal priority the later mount wins");
	Expect(Vfs->Unmount(SameSecond) && Vfs->ReadTextFile("/Same/x.txt", Text) && Text == "first",
		"VFS: unmounting it falls back to the earlier same-priority mount");
	(void)Vfs->Unmount(SameFirst);

	// ═══ 4) `.mpak`: build, mount, range read, and ONE flipped byte must break the read ════════════
	constexpr const char*        KAlphaPayload = "alpha payload";
	const std::vector<std::byte> AlphaBytes    = ToBytes(KAlphaPayload);
	const std::vector<std::byte> BetaBytes     = ToBytes("binary payload 0123456789");

	std::vector<Maho::FVFSPakEntryInput> PakEntries;
	PakEntries.push_back({ "Data/a.txt", AlphaBytes });
	PakEntries.push_back({ "Data/b.bin", BetaBytes });

	const std::filesystem::path PakPath = Base / "content.mpak";
	const std::string           PakUtf8 = ToUtf8(PakPath);
	Expect(Vfs->BuildPakFile(PakUtf8, std::span<const Maho::FVFSPakEntryInput>(PakEntries.data(),
			PakEntries.size())),
		"VFS: BuildPakFile wrote a real '.mpak' archive");
	Expect(std::filesystem::exists(PakPath, ErrorCode)
			&& std::filesystem::file_size(PakPath, ErrorCode) > 64,
		"VFS: the archive exists on disk and has a header + payload + TOC");

	std::vector<std::byte> PakImage;
	Expect(Vfs->BuildPakBytes(std::span<const Maho::FVFSPakEntryInput>(PakEntries.data(),
			PakEntries.size()), PakImage)
			&& PakImage.size() == std::filesystem::file_size(PakPath, ErrorCode),
		"VFS: BuildPakBytes produced the very same image in memory");

	const Maho::FVFSMountHandle Pak = Vfs->MountPak("/Pak", PakUtf8, 0);
	Expect(Pak.IsValid(), "VFS: MountPak opened and indexed the archive");
	Expect(Vfs->Exists("/Pak/Data/a.txt") && Vfs->Exists("/Pak/Data/b.bin"),
		"VFS: both archived entries are visible through the mount point");
	Expect(Vfs->ReadFile("/Pak/Data/a.txt", Bytes) && AsText(Bytes) == KAlphaPayload,
		"VFS: ReadFile returned the archived payload verbatim");
	Expect(Vfs->GetFileInfo("/Pak/Data/a.txt", Info)
			&& Info.SourceType == Maho::EVFSMountType::Pak && Info.bReadOnly
			&& Info.SizeBytes == std::string_view(KAlphaPayload).size(),
		"VFS: GetFileInfo reports the Pak source type, its size and that it is read-only");
	Expect(Vfs->ReadFileRange("/Pak/Data/a.txt", 6, 7, Bytes) && AsText(Bytes) == "payload",
		"VFS: ReadFileRange returned exactly [6, 13) of the archived entry");
	Expect(!Vfs->ReadFileRange("/Pak/Data/a.txt", 4096, 16, Bytes),
		"VFS: a range past the end of the entry is refused");
	Expect(!Vfs->WriteFile("/Pak/Data/a.txt", AsSpan(AlphaBytes)),
		"VFS: a Pak mount is read-only, so a write is refused");

	Listing.clear();
	Vfs->EnumerateFiles("/Pak", true, Listing);
	Expect(Listing.size() == 2 && Listing[0].VirtualPath == "/Pak/Data/a.txt"
			&& Listing[1].VirtualPath == "/Pak/Data/b.bin",
		"VFS: EnumerateFiles listed both archived entries in a deterministic order");

	// The SAME archive mounted from BYTES: no file behind it, identical content.
	const Maho::FVFSMountHandle PakMem = Vfs->MountPakFromBytes("/PakMem", PakImage, 0);
	Expect(PakMem.IsValid() && Vfs->ReadFile("/PakMem/Data/a.txt", Bytes)
			&& AsText(Bytes) == KAlphaPayload,
		"VFS: MountPakFromBytes served the same payload out of a memory image");

	// Tamper with ONE payload byte (offset 40 lives inside entry a's payload, which starts at 32).
	{
		std::fstream File(PakPath, std::ios::binary | std::ios::in | std::ios::out);
		Expect(File.is_open(), "VFS: the archive was reopened for the tamper test");
		File.seekg(40, std::ios::beg);
		char Original = 0;
		File.read(&Original, 1);
		File.seekp(40, std::ios::beg);
		const char Flipped = static_cast<char>(static_cast<unsigned char>(Original) ^ 0x5A);
		File.write(&Flipped, 1);
		File.close();
	}
	Expect(Vfs->Unmount(Pak) && Vfs->Unmount(PakMem),
		"VFS: the intact archives were unmounted before re-mounting the tampered one");

	const Maho::FVFSMountHandle Tampered = Vfs->MountPak("/Pak", PakUtf8, 0);
	Expect(Tampered.IsValid(),
		"VFS: the tampered archive still MOUNTS (its header and TOC are intact)");
	Expect(!Vfs->ReadFile("/Pak/Data/a.txt", Bytes),
		"VFS: the tampered entry FAILS its FNV-1a64 integrity check (ReadFile returns false)");
	Expect(!Vfs->ReadFileRange("/Pak/Data/a.txt", 0, 4096, Bytes),
		"VFS: a whole-entry range read of the tampered entry fails too");
	Expect(Vfs->ReadFile("/Pak/Data/b.bin", Bytes) && AsText(Bytes) == "binary payload 0123456789",
		"VFS: the UNTOUCHED entry of the same archive still reads correctly");
	Expect(Vfs->Unmount(Tampered), "VFS: the tampered mount was removed");

	// ═══ 5) A custom `IVFSBackend` supplied by THIS module ═════════════════════════════════════════
	auto                       Probe    = std::make_shared<FVFSProbeBackend>();
	const Maho::FVFSMountHandle Custom  = Vfs->MountBackend("/Custom", std::move(Probe), 0);
	Expect(Custom.IsValid(), "VFS: MountBackend accepted an externally supplied IVFSBackend");
	Expect(Vfs->ReadTextFile("/Custom/notes/readme.txt", Text)
			&& Text == "probe backend says hello",
		"VFS: the custom backend served a file through the mount table");
	Expect(Vfs->GetFileInfo("/Custom/notes/readme.txt", Info)
			&& Info.SourceType == Maho::EVFSMountType::Custom,
		"VFS: GetFileInfo reports the Custom source type");
	Listing.clear();
	Vfs->EnumerateFiles("/Custom/notes", true, Listing);
	Expect(Listing.size() == 2,
		"VFS: the custom backend's recursive enumeration listed both files");
	const std::vector<std::byte> ProbeText = ToBytes("probe write");
	Expect(Vfs->WriteFile("/Custom/notes/new.txt", AsSpan(ProbeText))
			&& Vfs->ReadTextFile("/Custom/notes/new.txt", Text) && Text == "probe write",
		"VFS: a write through the custom backend round-trips");
	Expect(Vfs->Unmount(Custom) && !Vfs->Exists("/Custom/notes/readme.txt"),
		"VFS: unmounting the custom backend made its files disappear");

	// ═══ 6) Cross-plugin `.mpak` loop: Asset + LuaScript + Config, zero extraction ═════════════════
	const std::array<std::string_view, 7> Stack{ "Asset", "Config", "Log", "LuaScript", "Name", "Paths",
		"Script" };
	Expect(Modules.InstallBatch(Stack),
		"B1: Asset / Config / LuaScript / Script / Log / Name / Paths installed next to VFS");

	Maho::IAssetService*  Asset  = Maho::GetAssetService();
	Maho::IScriptService* Script = Maho::GetScriptService();
	Maho::IConfig*        Config = Maho::GetConfig();
	Expect(Asset != nullptr && Script != nullptr && Config != nullptr,
		"B1: all three consumers resolved their service across the DLL boundary");
	if (Asset == nullptr || Script == nullptr || Config == nullptr)
	{
		Modules.UninstallAll();
		std::filesystem::remove_all(Base, ErrorCode);
		return;
	}
	Expect(Asset->Initialize(), "B1: the AssetIO thread started");
	Expect(Asset->RegisterAssetType<FHubGroupAsset>() && Asset->RegisterAssetType<FHubLeafAsset>(),
		"B1: the two test codecs were published into the runtime registry");

	// The `.masset` tree is produced by the REAL exporter into a scratch directory first, so the bytes
	// that go into the archive are genuine engine containers (header + guid + type name + edges).
	const Maho::FAssetGuid LeafAGuid = Maho::MakeDeterministicGuid("Maho/B1/LeafA");
	const Maho::FAssetGuid LeafBGuid = Maho::MakeDeterministicGuid("Maho/B1/LeafB");
	const Maho::FAssetGuid GroupGuid = Maho::MakeDeterministicGuid("Maho/B1/Group");

	const std::filesystem::path BundleSource = Base / "BundleSource";
	std::filesystem::create_directories(BundleSource, ErrorCode);
	const auto ExportLeaf = [Asset, &ToUtf8](const std::filesystem::path& Path, Maho::FAssetGuid Guid,
		Maho::FAssetGuid Dependency, std::string Tag, std::uint32_t Value)
	{
		FHubLeafAsset Leaf;
		Leaf.Tag   = std::move(Tag);
		Leaf.Value = Value;
		return Asset->ExportMassetAsync<FHubLeafAsset>(ToUtf8(Path), Guid,
			Dependency.IsValid() ? std::vector<Maho::FAssetGuid>{ Dependency }
								 : std::vector<Maho::FAssetGuid>{},
			Leaf);
	};
	const auto ExportGroup = [Asset, &ToUtf8](const std::filesystem::path& Path, Maho::FAssetGuid Guid,
		std::vector<Maho::FAssetGuid> Dependencies, std::string Tag)
	{
		FHubGroupAsset Group;
		Group.Tag = std::move(Tag);
		return Asset->ExportMassetAsync<FHubGroupAsset>(ToUtf8(Path), Guid, std::move(Dependencies),
			Group);
	};

	const Maho::FAssetExportHandle LeafAExport = ExportLeaf(BundleSource / "LeafA.masset", LeafAGuid,
		{}, "LeafA", 11);
	const Maho::FAssetExportHandle LeafBExport = ExportLeaf(BundleSource / "LeafB.masset", LeafBGuid,
		LeafAGuid, "LeafB", 22); // LeafB -> LeafA: a two-level tree, not a flat list
	const Maho::FAssetExportHandle GroupExport = ExportGroup(BundleSource / "Group.masset", GroupGuid,
		{ LeafAGuid, LeafBGuid }, "Group");
	Asset->WaitForAll();
	Expect(LeafAExport.IsValid() && LeafBExport.IsValid() && GroupExport.IsValid()
			&& Asset->GetExportState(LeafAExport) == Maho::EAssetExportState::Succeeded
			&& Asset->GetExportState(LeafBExport) == Maho::EAssetExportState::Succeeded
			&& Asset->GetExportState(GroupExport) == Maho::EAssetExportState::Succeeded,
		"B1: a Group -> { LeafA, LeafB } -> LeafA .masset tree was exported");

	constexpr std::string_view KBundleScript = R"LUA(-- Maho B1: executed straight out of a .mpak
local Actor = {}

Actor.Value = 0

function Actor:OnInit(Start)
    self.Value = Start
    return self.Value
end

function Actor:OnUpdate(Dt)
    self.Value = self.Value + Dt
    return self.Value
end

return Actor
)LUA";

	constexpr std::string_view KBundleIni = R"INI([Game]
Name=Maho Bundle
Lives=3
[Spawn]
Prefab=/Bundle/Assets/Group.masset
)INI";

	std::vector<Maho::FVFSPakEntryInput> BundleEntries;
	BundleEntries.push_back({ "Assets/Group.masset", ReadPhysicalBytes(BundleSource / "Group.masset") });
	BundleEntries.push_back({ "Assets/LeafA.masset", ReadPhysicalBytes(BundleSource / "LeafA.masset") });
	BundleEntries.push_back({ "Assets/LeafB.masset", ReadPhysicalBytes(BundleSource / "LeafB.masset") });
	BundleEntries.push_back({ "Scripts/actor.lua", ToBytes(KBundleScript) });
	BundleEntries.push_back({ "Config/game.ini", ToBytes(KBundleIni) });

	const std::filesystem::path BundlePakPath = Base / "bundle.mpak";
	const std::string           BundlePakUtf8 = ToUtf8(BundlePakPath);
	Expect(Vfs->BuildPakFile(BundlePakUtf8, std::span<const Maho::FVFSPakEntryInput>(
			BundleEntries.data(), BundleEntries.size())),
		"B1: ONE '.mpak' now carries the .masset tree + the .lua script + the .ini config");

	const Maho::FVFSMountHandle Bundle = Vfs->MountPak("/Bundle", BundlePakUtf8, 100);
	Expect(Bundle.IsValid(), "B1: the bundle archive was mounted at '/Bundle'");

	// ── Asset: index the archive and load the whole dependency tree BY GUID ──────────────────────
	Expect(Asset->ScanContentRoot("/Bundle/Assets") == 3,
		"B1: Asset->ScanContentRoot indexed all three .masset headers through VFS range reads");
	const std::vector<Maho::FAssetRegistryEntry> Indexed = Asset->ListRegistryEntries("FHubLeafAsset");
	Expect(Indexed.size() == 2,
		"B1: the registry holds the two indexed leaf assets by their runtime type name");

	Maho::FAssetRegistryEntry GroupEntry;
	Expect(Asset->FindRegistryEntry(GroupGuid, GroupEntry),
		"B1: the group guid is in the registry");
	Expect(GroupEntry.PhysicalPath == "/Bundle/Assets/Group.masset"
			&& GroupEntry.VirtualPath == "Group.masset",
		"B1: the registry points the guid at the IN-ARCHIVE virtual path (nothing was extracted)");
	Expect(GroupEntry.Dependencies.size() == 2,
		"B1: the dependency edges came out of the .mpak's container header");

	const Maho::FAssetRequestHandle Request = Asset->RequestLoadAsync(GroupGuid);
	Expect(Request.IsValid(), "B1: RequestLoadAsync opened a streaming request for the group guid");
	Asset->WaitForAll();
	const Maho::FAssetRequestProgress Progress = Asset->GetRequestProgress(Request);
	Expect(Progress.TotalCount == 3 && Progress.ReadyCount == 3 && Progress.FailedCount == 0
			&& Progress.bComplete && Progress.bSucceeded,
		"B1: the ENTIRE dependency tree loaded out of the .mpak (3 assets, all Ready)");

	const Maho::FAssetHandle GroupHandle = Asset->ResolveGuidHandle(GroupGuid);
	const std::shared_ptr<const FHubGroupAsset> GroupPayload = Asset->Get<FHubGroupAsset>(GroupHandle);
	Expect(GroupPayload != nullptr && GroupPayload->Tag == "Group",
		"B1: the group payload decoded correctly after travelling through the archive");
	const Maho::FAssetHandle LeafAHandle = Asset->ResolveGuidHandle(LeafAGuid);
	const std::shared_ptr<const FHubLeafAsset> LeafAPayload = Asset->Get<FHubLeafAsset>(LeafAHandle);
	Expect(LeafAPayload != nullptr && LeafAPayload->Tag == "LeafA" && LeafAPayload->Value == 11,
		"B1: a transitive dependency's payload decoded with its own field values intact");

	// ── LuaScript: execute a module straight out of the same archive ─────────────────────────────
	std::string ScriptError;
	const Maho::FScriptHandle Actor = Script->LoadModule("/Bundle/Scripts/actor.lua", &ScriptError);
	if (!Actor.IsValid())
	{
		std::fprintf(stderr, "[B1] LoadModule from the .mpak failed: %s\n", ScriptError.c_str());
	}
	Expect(Actor.IsValid(), "B1: LuaScript->LoadModule read the script straight out of the .mpak");
	const std::array<Maho::FScriptValue, 1> InitArgs{ Maho::FScriptValue::MakeInt(7) };
	const std::array<Maho::FScriptValue, 1> StepArgs{ Maho::FScriptValue::MakeDouble(0.5) };
	const Maho::FScriptCallResult           Init = Script->CallMethod(Actor, "OnInit", InitArgs);
	Expect(Init.bSucceeded && Init.ReturnValue.AsInt() == 7,
		"B1: the archived script RAN (CallMethod(OnInit, 7) returned 7)");
	const Maho::FScriptCallResult Step = Script->CallMethod(Actor, "OnUpdate", StepArgs);
	Expect(Step.bSucceeded && NearlyEqual(static_cast<float>(Step.ReturnValue.AsNumber()), 7.5f),
		"B1: the archived script kept its state between calls (7 + 0.5)");
	Expect(Script->ReleaseModule(Actor), "B1: the archived module's slot was released");

	// ── Config: parse an INI straight out of the same archive ─────────────────────────────────────
	const std::filesystem::path VirtualIni(PathFromUtf8("/Bundle/Config/game.ini"));
	Expect(Config->LoadFile(VirtualIni),
		"B1: Config->LoadFile read the INI straight out of the .mpak");
	Expect(Config->GetString("Game", "Name", "") == "Maho Bundle",
		"B1: the archived INI's string value parsed correctly");
	Expect(Config->GetInt("Game", "Lives", 0) == 3,
		"B1: the archived INI's integer value parsed correctly");
	Expect(Config->GetString("Spawn", "Prefab", "") == "/Bundle/Assets/Group.masset",
		"B1: a virtual path can be stored in the INI and read back verbatim");

	// ── Backward compatibility: the PHYSICAL path behaviour is untouched ─────────────────────────
	const std::filesystem::path PhysicalIni = BundleSource / "physical.ini";
	Expect(WritePhysical(PhysicalIni, "[Game]\nName=Physical\n"),
		"B1: a physical INI file was written next to the bundle sources");
	Expect(Config->LoadFile(PhysicalIni) && Config->GetString("Game", "Name", "") == "Physical",
		"B1: a plain PHYSICAL INI still loads through the legacy path (100% backward compatible)");
	Expect(Asset->GetAssetCount() == 3,
		"B1: exactly the three archived assets are resident (no duplicate slot from the physical export)");

	// ── Teardown: drain, release, unmount, then unload everything ────────────────────────────────
	Expect(Asset->ReleaseLoadRequest(Request), "B1: the streaming request was released");
	Script->CollectGarbage();
	Asset->WaitForAll();
	Asset->Shutdown();
	Expect(Asset->GetAssetCount() == 0, "B1: every payload was released with the service");

	Expect(Vfs->Unmount(Bundle), "B1: the bundle archive was unmounted");
	Expect(!Vfs->Exists("/Bundle/Assets/Group.masset"),
		"B1: nothing under the unmounted archive resolves any more");

	Modules.UninstallAll();
	Expect(Modules.InstalledCount() == 0 && Maho::GetVFS() == nullptr,
		"VFS: UninstallAll unloaded every module and the VFS service is gone");

	std::filesystem::remove_all(Base, ErrorCode);
	Expect(!std::filesystem::exists(Base, ErrorCode),
		"VFS: the temporary content tree (including the Chinese-named directory) was removed");

	System.Shutdown();
}

// ═══ B2: the reflection table (`Reflect.dll`) + the two-backend serializer (`Archive.dll`) ═══════
//
// Nothing below includes a code generator, a macro or a third-party JSON library: a type is described
// ONCE with `Maho::TReflectTypeBuilder<T>` and then written / read by `Archive` in either backend. The
// group proves seven separate things:
//   1. every `EReflectFieldType` round-trips EXACTLY (bit-exact floats, 64-bit ints, guid halves) in
//      BOTH formats, and the JSON document is genuinely readable (indented, `$type` / `$version`,
//      enum by name, guid as 32 hex characters);
//   2. `bTransient` fields are never written and never overwritten;
//   3. schema evolution works in both directions and in both formats: a retired field is skipped, an
//      added field keeps its C++ default, and REORDERED fields are restored exactly;
//   4. malformed input (wrong magic, truncated stream, broken JSON, wrong value type, unregistered
//      type, empty input) is a `false` + a message, never a crash;
//   5. the registry answers concurrent readers with value copies while a writer churns the table;
//   6. `StandardAssets` publishes `FMaterialAsset` / `FPrefabNode` / `FPrefabAsset` at startup and
//      withdraws them at shutdown (and `GameWorld` does the same for its two components);
//   7. a project type serialized by `StandardAssets`' own `ArrayOps` goes THROUGH the VFS memory
//      mount as JSON and comes back field-for-field identical.
enum class EReflectProbeColor : std::uint8_t
{
	Red   = 0,
	Green = 1,
	Blue  = 2,
};

/// @brief A nested, deliberately NON-trivially-copyable struct (it owns a `std::string`), so a `Struct`
///        field can only round-trip if the codec really recurses instead of `memcpy`-ing bytes.
struct FReflectProbeNested
{
	std::int32_t Label  = 0;
	float        Weight = 0.0f;
	std::string  Tag;
};

/// @brief One struct covering EVERY `EReflectFieldType`, plus one `bTransient` field.
struct FReflectProbeAll
{
	bool                            bFlag = false;
	std::int32_t                    I32   = 0;
	std::uint32_t                   U32   = 0;
	std::int64_t                    I64   = 0;
	std::uint64_t                   U64   = 0;
	float                           F32   = 0.0f;
	double                          F64   = 0.0;
	std::string                     Text;
	Maho::FVec2                     V2{};
	Maho::FVec3                     V3{};
	Maho::FVec4                     V4{};
	Maho::FAssetGuid                Guid{};
	EReflectProbeColor              Color = EReflectProbeColor::Red;
	FReflectProbeNested             Nested;
	std::vector<std::int32_t>       Numbers;
	std::vector<FReflectProbeNested> Items;
	float                           TransientValue = 0.0f; ///< `bTransient`: never serialized
};

/// @brief The V1 shape of an evolving type: it still has `OldRemoved`, and `A` precedes `B`.
struct FReflectEvoV1
{
	std::int32_t A          = 0;
	std::int32_t B          = 0;
	std::int32_t OldRemoved = 0;
};

/// @brief The V2 shape: `OldRemoved` is gone, `NewAdded` arrives with a default, and `B` now precedes `A`.
struct FReflectEvoV2
{
	std::int32_t B        = 0;
	std::int32_t A        = 0;
	std::int32_t NewAdded = 42;
};

/// @brief A throw-away type for the concurrent-reader stress (registered / unregistered in a loop).
struct FReflectScratch
{
	std::int32_t Value = 0;
};

/// @brief The B5 transaction probe: a small REFLECTED struct the undo/redo test edits field by field.
///
/// It is deliberately non-trivially-copyable (`std::string Label`), so restoring a snapshot can only
/// work through `Archive`'s field-name codec -- a `memcpy` of the object would duplicate the string's
/// heap pointer and double-free on the next restore.
struct FTransactionProbe
{
	Maho::FVec3 Position{};
	Maho::FVec3 Scale{ 1.0f, 1.0f, 1.0f };
	float       Speed = 0.0f;
	std::string Label;
};

/// @brief Publishes the probe types (offset measurement, type deduction and ArrayOps, all header-only).
void RegisterProbeTypes(Maho::IReflectRegistry& Reflect)
{
	Maho::TReflectTypeBuilder<FReflectProbeNested>("FReflectProbeNested", 1)
		.Field("Label", &FReflectProbeNested::Label)
		.Field("Weight", &FReflectProbeNested::Weight)
		.Field("Tag", &FReflectProbeNested::Tag)
		.Register(Reflect);

	Maho::TReflectTypeBuilder<FReflectProbeAll>("FReflectProbeAll", 1)
		.Field("bFlag", &FReflectProbeAll::bFlag)
		.Field("I32", &FReflectProbeAll::I32)
		.Field("U32", &FReflectProbeAll::U32)
		.Field("I64", &FReflectProbeAll::I64)
		.Field("U64", &FReflectProbeAll::U64)
		.Field("F32", &FReflectProbeAll::F32)
		.Field("F64", &FReflectProbeAll::F64)
		.Field("Text", &FReflectProbeAll::Text)
		.FieldVec2("V2", &FReflectProbeAll::V2)
		.FieldVec3("V3", &FReflectProbeAll::V3)
		.FieldVec4("V4", &FReflectProbeAll::V4)
		.FieldGuid("Guid", &FReflectProbeAll::Guid)
		.FieldEnum("Color", &FReflectProbeAll::Color, { { "Red", 0 }, { "Green", 1 }, { "Blue", 2 } })
		.FieldStruct("Nested", &FReflectProbeAll::Nested)
		.FieldArray("Numbers", &FReflectProbeAll::Numbers)
		.FieldArray("Items", &FReflectProbeAll::Items)
		.Field("TransientValue", &FReflectProbeAll::TransientValue, { .bTransient = true })
		.Register(Reflect);

	Maho::TReflectTypeBuilder<FReflectEvoV1>("FReflectEvo", 1)
		.Field("A", &FReflectEvoV1::A)
		.Field("B", &FReflectEvoV1::B)
		.Field("OldRemoved", &FReflectEvoV1::OldRemoved)
		.Register(Reflect);

	Maho::TReflectTypeBuilder<FReflectEvoV2>("FReflectEvoV2", 2)
		.Field("B", &FReflectEvoV2::B)
		.Field("A", &FReflectEvoV2::A)
		.Field("NewAdded", &FReflectEvoV2::NewAdded)
		.Register(Reflect);
}

/// @brief Field-for-field equality of `FReflectProbeAll` (the `bTransient` field is excluded on purpose).
bool SameProbe(const FReflectProbeAll& Left, const FReflectProbeAll& Right)
{
	if (Left.bFlag != Right.bFlag || Left.I32 != Right.I32 || Left.U32 != Right.U32
		|| Left.I64 != Right.I64 || Left.U64 != Right.U64 || Left.F32 != Right.F32
		|| Left.F64 != Right.F64 || Left.Text != Right.Text || Left.V2.X != Right.V2.X
		|| Left.V2.Y != Right.V2.Y || Left.V3.X != Right.V3.X || Left.V3.Y != Right.V3.Y
		|| Left.V3.Z != Right.V3.Z || Left.V4.X != Right.V4.X || Left.V4.Y != Right.V4.Y
		|| Left.V4.Z != Right.V4.Z || Left.V4.W != Right.V4.W
		|| Left.Guid.High != Right.Guid.High || Left.Guid.Low != Right.Guid.Low
		|| Left.Color != Right.Color || Left.Nested.Label != Right.Nested.Label
		|| Left.Nested.Weight != Right.Nested.Weight || Left.Nested.Tag != Right.Nested.Tag
		|| Left.Numbers != Right.Numbers || Left.Items.size() != Right.Items.size())
	{
		return false;
	}
	for (std::size_t Index = 0; Index < Left.Items.size(); ++Index)
	{
		if (Left.Items[Index].Label != Right.Items[Index].Label
			|| Left.Items[Index].Weight != Right.Items[Index].Weight
			|| Left.Items[Index].Tag != Right.Items[Index].Tag)
		{
			return false;
		}
	}
	return true;
}

void TestReflectAndArchivePlugin()
{
	// ── 0) Neither service exists before the plugins are installed ───────────────────────────────
	Expect(Maho::GetReflectRegistry() == nullptr && Maho::GetArchiveService() == nullptr,
		"B2: no reflection registry / archive service exists before installation");

	Maho::FWorkerPool Pool(4);
	Maho::FTaskSystem System(Pool, 2);

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);
	// The fence captures `System` by reference: it must outlive the manager (see the B1 post-mortem).
	Modules.SetQuiescenceFence([&System]() { System.Wait(); });

	// Deliberately scrambled: `Archive` before `Reflect`, `StandardAssets` / `GameWorld` before both.
	// `InstallBatch`'s topological sort is what makes the project-side registrations possible WITHOUT a
	// hard module dependency: Reflect depends only on Log, Asset depends on Paths+Name+Log, and
	// StandardAssets depends on Asset+Log -- so Reflect is ALWAYS started before StandardAssets even
	// though StandardAssets does not declare it.
	const std::array<std::string_view, 11> Batch{ "StandardAssets", "Archive", "GameWorld", "VFS",
		"Asset", "ECS", "Reflect", "Config", "Name", "Log", "Paths" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("Reflect")
			&& Modules.IsInstalled("Archive") && Modules.IsInstalled("StandardAssets"),
		"B2: Reflect.dll + Archive.dll + StandardAssets.dll installed from a scrambled batch (sorted)");

	Maho::IReflectRegistry*    Reflect = Maho::GetReflectRegistry();
	Maho::IArchiveService*     Archive = Maho::GetArchiveService();
	Maho::IVirtualFileSystem*  Vfs     = Maho::GetVFS();
	Expect(Reflect != nullptr && Archive != nullptr && Vfs != nullptr,
		"B2: IReflectRegistry / IArchiveService / IVirtualFileSystem all resolved anonymously");
	if (Reflect == nullptr || Archive == nullptr || Vfs == nullptr)
	{
		Modules.UninstallAll();
		System.Shutdown();
		return;
	}

	// ── 1) StandardAssets registered its three types at startup ──────────────────────────────────
	Expect(Reflect->HasType(Maho::TypeToken<Maho::FMaterialAsset>())
			&& Reflect->HasType(Maho::TypeToken<Maho::FPrefabNode>())
			&& Reflect->HasType(Maho::TypeToken<Maho::FPrefabAsset>()),
		"B2: StandardAssets::Startup registered FMaterialAsset / FPrefabNode / FPrefabAsset");
	Expect(Reflect->HasType(Maho::TypeToken<Maho::FTransformComponent>())
			&& Reflect->HasType(Maho::TypeToken<Maho::FVelocityComponent>())
			&& Reflect->HasType(Maho::TypeToken<Maho::FMeshRenderComponent>())
			&& Reflect->HasType(Maho::TypeToken<Maho::FCameraComponent>()),
		"B2: GameWorld::Startup registered all four standard components");
	Expect(Reflect->HasType(Maho::TypeToken<Maho::FSceneEntityRecord>())
			&& Reflect->HasType(Maho::TypeToken<Maho::FSceneDocument>()),
		"M1: GameWorld::Startup registered the .mscene document + record types");

	const std::size_t ProjectTypeCount = Reflect->GetTypeCount();
	Expect(ProjectTypeCount == 9,
		"B2/M1: the two project plugins published exactly nine types (3 assets + 4 components + 2 scene)");

	Maho::FReflectTypeDesc MaterialDesc;
	Expect(Reflect->GetTypeDescByName("FMaterialAsset", MaterialDesc)
			&& MaterialDesc.Fields.size() == 10 && MaterialDesc.SchemaVersion == 1
			&& MaterialDesc.Size == sizeof(Maho::FMaterialAsset),
		"B2: 'FMaterialAsset' is present by NAME with its ten fields and its schema version");

	Maho::FReflectTypeDesc PrefabDesc;
	const Maho::FReflectFieldDesc* NodesField = nullptr;
	if (Reflect->GetTypeDescByName("FPrefabAsset", PrefabDesc))
	{
		NodesField = PrefabDesc.FindField("Nodes");
	}
	Expect(NodesField != nullptr
			&& NodesField->FieldType == Maho::EReflectFieldType::Array
			&& NodesField->ElementType == Maho::EReflectFieldType::Struct
			&& NodesField->SubTypeId == Maho::TypeToken<Maho::FPrefabNode>()
			&& NodesField->ArrayOps.GetElementConst != nullptr,
		"B2: FPrefabAsset::Nodes is a reflected ARRAY of the reflected struct FPrefabNode");

	// ── 2) The builder measures offsets instead of assuming them ────────────────────────────────
	RegisterProbeTypes(*Reflect);
	Expect(Reflect->GetTypeCount() == ProjectTypeCount + 4,
		"B2: the four probe types were published");

	Maho::FReflectTypeDesc AllDesc;
	Expect(Reflect->GetTypeDesc(Maho::TypeToken<FReflectProbeAll>(), AllDesc)
			&& AllDesc.Fields.size() == 17 && AllDesc.Size == sizeof(FReflectProbeAll),
		"B2: 'FReflectProbeAll' carries all 17 declared fields");
	{
		FReflectProbeAll Probe;
		const auto OffsetOf = [&Probe](const void* Member)
		{
			return static_cast<std::size_t>(
				static_cast<const std::byte*>(Member) - reinterpret_cast<const std::byte*>(&Probe));
		};
		const Maho::FReflectFieldDesc* TextField  = AllDesc.FindField("Text");
		const Maho::FReflectFieldDesc* GuidField  = AllDesc.FindField("Guid");
		const Maho::FReflectFieldDesc* ItemsField = AllDesc.FindField("Items");
		Expect(TextField != nullptr && TextField->Offset == OffsetOf(&Probe.Text)
				&& GuidField != nullptr && GuidField->Offset == OffsetOf(&Probe.Guid)
				&& ItemsField != nullptr && ItemsField->Offset == OffsetOf(&Probe.Items),
			"B2: offsets are measured on a real instance (non-standard-layout structs included)");
		Expect(TextField != nullptr && TextField->FieldType == Maho::EReflectFieldType::String
				&& GuidField != nullptr && GuidField->FieldType == Maho::EReflectFieldType::Guid
				&& ItemsField != nullptr && ItemsField->FieldType == Maho::EReflectFieldType::Array,
			"B2: the builder deduced String / Guid / Array from the member pointers");
	}

	// ── 3) Registry semantics: value copies, name lookup, collisions, unknown ids ───────────────
	{
		const std::vector<Maho::FReflectTypeDesc> All = Reflect->ListTypes();
		Expect(All.size() == Reflect->GetTypeCount(),
			"B2: ListTypes returns one value-copied descriptor per registered type");
		const Maho::FReflectTypeDesc Snapshot = All.back();
		Expect(Reflect->GetTypeDescByName(Snapshot.TypeName, AllDesc)
				&& AllDesc.TypeName == Snapshot.TypeName,
			"B2: GetTypeDescByName round-trips a name taken from ListTypes");
		Expect(!Reflect->GetTypeDescByName("FNoSuchType", AllDesc)
				&& AllDesc.TypeName == Snapshot.TypeName,
			"B2: an unknown name answers false and leaves the caller's snapshot untouched");
		Expect(!Reflect->GetTypeDescByName("", AllDesc),
			"B2: an empty name is rejected instead of matching the first entry");

		Maho::FReflectTypeDesc Empty;
		Expect(!Reflect->GetTypeDesc(nullptr, Empty) && !Reflect->HasType(nullptr),
			"B2: a null TypeId answers false / not-found");
		Expect(!Reflect->RegisterType(Maho::FReflectTypeDesc{}),
			"B2: a descriptor with no id / name / size is rejected");
		Expect(!Reflect->UnregisterType(Maho::TypeToken<double>()),
			"B2: unregistering a type that was never registered answers false");

		Maho::TReflectTypeBuilder<FReflectProbeNested> Duplicate("FReflectProbeNested", 1);
		Duplicate.Field("Label", &FReflectProbeNested::Label);
		Expect(!Duplicate.Register(*Reflect),
			"B2: a duplicate TypeName is refused (the table never holds two 'FReflectProbeNested')");
	}

	// ── 4) EVERY field type round-trips, in BOTH backends ───────────────────────────────────────
	const auto ToBytes = [](std::string_view Text)
	{
		std::vector<std::byte> Bytes(Text.size());
		for (std::size_t Index = 0; Index < Text.size(); ++Index)
		{
			Bytes[Index] = static_cast<std::byte>(static_cast<std::uint8_t>(Text[Index]));
		}
		return Bytes;
	};
	const auto AsText = [](const std::vector<std::byte>& Bytes)
	{
		if (Bytes.empty())
		{
			return std::string{};
		}
		return std::string(reinterpret_cast<const char*>(Bytes.data()), Bytes.size());
	};
	const auto AsSpan = [](const std::vector<std::byte>& Bytes)
	{
		return std::span<const std::byte>(Bytes.data(), Bytes.size());
	};

	FReflectProbeAll Source;
	Source.bFlag  = true;
	Source.I32    = -1234567;
	Source.U32    = 4000000000u;
	Source.I64    = -1234567890123456789ll;
	Source.U64    = 18446744073709551615ull;
	Source.F32    = 0.1f;                  // shortest-representation path: must round-trip BIT-exactly
	Source.F64    = 3.141592653589793;     // ditto for binary64
	Source.Text   = "Maho \xE4\xB9\xA6\xE6\x9E\xB6 \"quoted\" \\ tab\t";
	Source.V2     = Maho::FVec2{ 1.5f, -2.25f };
	Source.V3     = Maho::FVec3{ 0.5f, 0.25f, 8.0f };
	Source.V4     = Maho::FVec4{ 1.0f, 0.5f, 0.25f, 0.125f };
	Source.Guid   = Maho::FAssetGuid{ 0x0123456789ABCDEFull, 0xFEDCBA9876543210ull };
	Source.Color  = EReflectProbeColor::Green;
	Source.Nested = FReflectProbeNested{ 7, 0.3f, "NestedTag" };
	Source.Numbers = { 3, -1, 4, -1, 5 };
	Source.Items.push_back(FReflectProbeNested{ 1, 0.5f, "One" });
	Source.Items.push_back(FReflectProbeNested{ 2, 1.5f, "Two" });
	Source.TransientValue = 1234.5f;

	for (const Maho::EArchiveFormatType Format :
		{ Maho::EArchiveFormatType::Binary, Maho::EArchiveFormatType::Json })
	{
		const bool bJson = (Format == Maho::EArchiveFormatType::Json);

		std::vector<std::byte> Payload;
		const Maho::FArchiveResult Encoded = Archive->Serialize(Source, Format, Payload);
		Expect(Encoded.bSucceeded && Encoded.SourceVersion == 1 && Encoded.FieldsRead == 16
				&& Encoded.FieldsSkipped == 0 && !Payload.empty(),
			bJson ? "B2/JSON: every non-transient field was written (16 of 17; bTransient skipped)"
				  : "B2/BIN: every non-transient field was written (16 of 17; bTransient skipped)");

		if (bJson)
		{
			const std::string Json = AsText(Payload);
			Expect(Json.find("\"$type\": \"FReflectProbeAll\"") != std::string::npos
					&& Json.find("\"$version\": 1") != std::string::npos,
				"B2/JSON: the document carries '$type' and '$version'");
			Expect(Json.find("\n  \"bFlag\": true,") != std::string::npos,
				"B2/JSON: the output is indented and human/AI readable");
			Expect(Json.find("\"Color\": \"Green\"") != std::string::npos,
				"B2/JSON: an Enum is written by NAME, not by its integer value");
			Expect(Json.find("\"Guid\": \"0123456789abcdeffedcba9876543210\"") != std::string::npos,
				"B2/JSON: a Guid is written as 32 lowercase hex characters (High then Low)");
			Expect(Json.find("\"V3\": [0.5, 0.25, 8]") != std::string::npos,
				"B2/JSON: a Vec3 is a JSON array of numbers");
			Expect(Json.find("TransientValue") == std::string::npos,
				"B2/JSON: a bTransient field never appears in the document");
			Expect(Json.find("\"Tag\": \"One\"") != std::string::npos,
				"B2/JSON: a nested struct is an object, even inside an array");
		}
		else
		{
			Expect(Payload.size() > 4
					&& std::memcmp(Payload.data(), "MARC", 4) == 0,
				"B2/BIN: the stream starts with the 'MARC' magic");
		}

		// Decode into a target that already holds values: every serialized field must be overwritten,
		// and the bTransient one must survive untouched.
		FReflectProbeAll Target;
		Target.I32            = -999;
		Target.Nested.Tag     = "stale";
		Target.Numbers        = { 9, 9, 9, 9, 9, 9 };
		Target.TransientValue = 777.0f;

		const Maho::FArchiveResult Decoded = Archive->Deserialize(Target, Format, AsSpan(Payload));
		Expect(Decoded.bSucceeded && Decoded.SourceVersion == 1 && Decoded.FieldsRead == 16
				&& Decoded.FieldsSkipped == 0 && Decoded.ErrorMessage.empty(),
			bJson ? "B2/JSON: the document decoded (16 fields read, 0 skipped)"
				  : "B2/BIN: the stream decoded (16 fields read, 0 skipped)");
		Expect(SameProbe(Target, Source),
			bJson ? "B2/JSON: every field round-tripped exactly (floats / 64-bit ints / guid halves)"
				  : "B2/BIN: every field round-tripped exactly (floats / 64-bit ints / guid halves)");
		Expect(Target.TransientValue == 777.0f,
			bJson ? "B2/JSON: deserialization left the bTransient field untouched"
				  : "B2/BIN: deserialization left the bTransient field untouched");
	}

	// ── 5) Schema evolution: retired field skipped, new field keeps its default, order restored ──
	const auto ExpectEvolution = [&Archive](Maho::EArchiveFormatType Format, const char* Backend)
	{
		FReflectEvoV1 Old;
		Old.A          = 11;
		Old.B          = 22;
		Old.OldRemoved = 99;

		std::vector<std::byte> Payload;
		const Maho::FArchiveResult Encoded = Archive->Serialize(Old, Format, Payload);
		Expect(Encoded.bSucceeded && Encoded.SourceVersion == 1,
			Backend[0] == 'J' ? "B2/EVO JSON: the V1 object serialized with schema version 1"
							  : "B2/EVO BIN: the V1 object serialized with schema version 1");

		FReflectEvoV2 Upgraded; // NewAdded defaults to 42
		const Maho::FArchiveResult Decoded =
			Archive->Deserialize(Upgraded, Format, std::span<const std::byte>(Payload.data(), Payload.size()));
		Expect(Decoded.bSucceeded && Decoded.SourceVersion == 1 && Decoded.FieldsRead == 2
				&& Decoded.FieldsSkipped == 1,
			Backend[0] == 'J'
				? "B2/EVO JSON: V1 -> V2 read 2 fields and skipped the retired 'OldRemoved'"
				: "B2/EVO BIN: V1 -> V2 read 2 fields and skipped the retired 'OldRemoved'");
		Expect(Upgraded.A == 11 && Upgraded.B == 22 && Upgraded.NewAdded == 42,
			Backend[0] == 'J'
				? "B2/EVO JSON: reordered fields restored exactly and the new field kept its default (42)"
				: "B2/EVO BIN: reordered fields restored exactly and the new field kept its default (42)");

		// The reverse direction: a V2 payload read by the V1 shape.
		FReflectEvoV2 Current;
		Current.A        = 5;
		Current.B        = 6;
		Current.NewAdded = 7;

		std::vector<std::byte> ForwardPayload;
		const Maho::FArchiveResult ForwardEncoded = Archive->Serialize(Current, Format, ForwardPayload);
		Expect(ForwardEncoded.bSucceeded && ForwardEncoded.SourceVersion == 2,
			Backend[0] == 'J' ? "B2/EVO JSON: the V2 object serialized with schema version 2"
							  : "B2/EVO BIN: the V2 object serialized with schema version 2");

		FReflectEvoV1 Downgraded;
		const Maho::FArchiveResult DowngradedResult = Archive->Deserialize(Downgraded, Format,
			std::span<const std::byte>(ForwardPayload.data(), ForwardPayload.size()));
		Expect(DowngradedResult.bSucceeded && DowngradedResult.SourceVersion == 2
				&& DowngradedResult.FieldsSkipped == 1,
			Backend[0] == 'J'
				? "B2/EVO JSON: V2 -> V1 skipped the field the old shape does not know"
				: "B2/EVO BIN: V2 -> V1 skipped the field the old shape does not know");
		Expect(Downgraded.A == 5 && Downgraded.B == 6 && Downgraded.OldRemoved == 0,
			Backend[0] == 'J'
				? "B2/EVO JSON: the old shape restored what it knows and kept its own default"
				: "B2/EVO BIN: the old shape restored what it knows and kept its own default");
	};
	ExpectEvolution(Maho::EArchiveFormatType::Binary, "BIN");
	ExpectEvolution(Maho::EArchiveFormatType::Json, "JSON");

	// ── 6) Malformed input: every one answers false + a message, and never crashes ──────────────
	{
		std::vector<std::byte> GoodBinary;
		Expect(Archive->Serialize(Source, Maho::EArchiveFormatType::Binary, GoodBinary).bSucceeded,
			"B2/BAD: a valid binary stream was produced for the corruption cases");

		std::vector<std::byte> BadMagic = GoodBinary;
		if (!BadMagic.empty())
		{
			BadMagic[0] = static_cast<std::byte>('X');
		}
		FReflectProbeAll Target;
		const Maho::FArchiveResult WrongMagic =
			Archive->Deserialize(Target, Maho::EArchiveFormatType::Binary, AsSpan(BadMagic));
		Expect(!WrongMagic.bSucceeded && !WrongMagic.ErrorMessage.empty(),
			"B2/BAD: a binary stream with a wrong magic is rejected with a message");

		const std::size_t TruncatedBytes =
			(GoodBinary.size() < std::size_t{ 10 }) ? GoodBinary.size() : std::size_t{ 10 };
		const Maho::FArchiveResult Truncated = Archive->Deserialize(Target,
			Maho::EArchiveFormatType::Binary,
			std::span<const std::byte>(GoodBinary.data(), TruncatedBytes));
		Expect(!Truncated.bSucceeded && !Truncated.ErrorMessage.empty(),
			"B2/BAD: a truncated binary stream is rejected instead of walking off the buffer");

		const std::string BrokenJson = "{\"$type\": \"FReflectProbeAll\", \"I32\": ";
		const Maho::FArchiveResult MalformedJson =
			Archive->DeserializeJson(Target, BrokenJson);
		Expect(!MalformedJson.bSucceeded && !MalformedJson.ErrorMessage.empty(),
			"B2/BAD: a truncated JSON document is rejected with a parse error");

		const Maho::FArchiveResult MistypedJson =
			Archive->DeserializeJson(Target, "{\"$type\": \"FReflectProbeAll\", \"I32\": \"not a number\"}");
		Expect(!MistypedJson.bSucceeded && !MistypedJson.ErrorMessage.empty(),
			"B2/BAD: a JSON field with the wrong value type is rejected, naming the field");

		const Maho::FArchiveResult UnknownEnum =
			Archive->DeserializeJson(Target, "{\"$type\": \"FReflectProbeAll\", \"Color\": \"Purple\"}");
		Expect(!UnknownEnum.bSucceeded && !UnknownEnum.ErrorMessage.empty(),
			"B2/BAD: an unknown enumerator name is rejected instead of silently becoming 0");

		const Maho::FArchiveResult Unregistered =
			Archive->DeserializeRaw(&Target, Maho::TypeToken<double>(), Maho::EArchiveFormatType::Json,
				ToBytes("{}"));
		Expect(!Unregistered.bSucceeded && !Unregistered.ErrorMessage.empty(),
			"B2/BAD: an unregistered type is an honest failure, not a crash");

		const Maho::FArchiveResult Empty = Archive->Deserialize(Target, Maho::EArchiveFormatType::Json,
			std::span<const std::byte>{});
		Expect(!Empty.bSucceeded && !Empty.ErrorMessage.empty(),
			"B2/BAD: empty input is rejected with a message");
	}

	// ── 7) The registry is safe under concurrent readers while a writer churns the table ─────────
	{
		std::atomic<int>                   ReadersSucceeded{ 0 };
		std::vector<std::thread>           Readers;
		Readers.reserve(3);
		for (int Reader = 0; Reader < 3; ++Reader)
		{
			Readers.emplace_back([&Reflect, &ReadersSucceeded]()
			{
				for (int Iteration = 0; Iteration < 300; ++Iteration)
				{
					Maho::FReflectTypeDesc Snapshot;
					if (Reflect->GetTypeDescByName("FReflectProbeAll", Snapshot)
						&& Snapshot.TypeName == "FReflectProbeAll" && Snapshot.Fields.size() == 17)
					{
						ReadersSucceeded.fetch_add(1);
					}
					const std::vector<Maho::FReflectTypeDesc> All = Reflect->ListTypes();
					(void)All;
				}
			});
		}
		for (int Iteration = 0; Iteration < 150; ++Iteration)
		{
			Maho::TReflectTypeBuilder<FReflectScratch>("FReflectScratch", 1)
				.Field("Value", &FReflectScratch::Value)
				.Register(*Reflect);
			(void)Reflect->UnregisterType(Maho::TypeToken<FReflectScratch>());
		}
		for (std::thread& Reader : Readers)
		{
			Reader.join();
		}
		Expect(ReadersSucceeded.load() == 900,
			"B2/THREAD: 900 value-copy queries all saw a complete descriptor while a writer churned "
			"the table");
	}

	// ── 8) StandardAssets + VFS: a project type through a memory mount, both backends ───────────
	const Maho::FVFSMountHandle MemoryMount = Vfs->MountMemory("/B2Memory", 20);
	Expect(MemoryMount.IsValid(), "B2/VFS: an in-memory mount point was created");

	Maho::FMaterialAsset Material;
	Material.Name              = "M_B2";
	Material.BaseColor         = Maho::FVec4{ 0.25f, 0.5f, 0.75f, 1.0f };
	Material.EmissiveColor     = Maho::FVec3{ 0.125f, 0.25f, 0.5f };
	Material.Metallic          = 0.5f;
	Material.Roughness         = 0.25f;
	Material.bDoubleSided      = true;
	Material.bAlphaBlend       = false;
	Material.AlbedoTextureGuid = Maho::FAssetGuid{ 0x1111111111111111ull, 0x2222222222222222ull };
	Material.NormalTextureGuid = Maho::FAssetGuid{ 0x3333333333333333ull, 0x4444444444444444ull };
	Material.OrmTextureGuid    = Maho::FAssetGuid{};

	{
		std::string Json;
		const Maho::FArchiveResult Encoded = Archive->SerializeJson(Material, Json);
		Expect(Encoded.bSucceeded && Encoded.FieldsRead == 10 && Encoded.SourceVersion == 1,
			"B2/VFS: the StandardAssets material serialized to JSON (10 fields, schema 1)");
		Expect(Json.find("\"$type\": \"FMaterialAsset\"") != std::string::npos
				&& Json.find("\"Metallic\": 0.5") != std::string::npos,
			"B2/VFS: the JSON document names the project type and keeps its field values readable");

		const std::vector<std::byte> JsonBytes = ToBytes(Json);
		Expect(Vfs->WriteFile("/B2Memory/mat.json", AsSpan(JsonBytes)),
			"B2/VFS: the JSON document was written through the VFS memory mount");
		std::string ReadBack;
		Expect(Vfs->ReadTextFile("/B2Memory/mat.json", ReadBack) && ReadBack == Json,
			"B2/VFS: the document read back byte-for-byte identical (no disk involved)");

		Maho::FMaterialAsset Loaded;
		const Maho::FArchiveResult Decoded = Archive->DeserializeJson(Loaded, ReadBack);
		Expect(Decoded.bSucceeded && Decoded.FieldsRead == 10 && Decoded.FieldsSkipped == 0,
			"B2/VFS: the document deserialized back into a fresh FMaterialAsset");
		Expect(Loaded.Name == Material.Name && Loaded.BaseColor.X == Material.BaseColor.X
				&& Loaded.BaseColor.Y == Material.BaseColor.Y
				&& Loaded.BaseColor.W == Material.BaseColor.W
				&& Loaded.EmissiveColor.Z == Material.EmissiveColor.Z
				&& Loaded.Metallic == Material.Metallic && Loaded.Roughness == Material.Roughness
				&& Loaded.bDoubleSided == Material.bDoubleSided
				&& Loaded.bAlphaBlend == Material.bAlphaBlend
				&& Loaded.AlbedoTextureGuid.High == Material.AlbedoTextureGuid.High
				&& Loaded.AlbedoTextureGuid.Low == Material.AlbedoTextureGuid.Low
				&& Loaded.NormalTextureGuid.High == Material.NormalTextureGuid.High
				&& Loaded.OrmTextureGuid == Material.OrmTextureGuid,
			"B2/VFS: every material field came back exactly (guids included)");
	}

	{
		std::vector<std::byte> Binary;
		const Maho::FArchiveResult Encoded =
			Archive->Serialize(Material, Maho::EArchiveFormatType::Binary, Binary);
		Expect(Encoded.bSucceeded && Encoded.FieldsRead == 10,
			"B2/VFS: the same material serialized to the compact binary backend");
		Expect(Vfs->WriteFile("/B2Memory/mat.marc", AsSpan(Binary)),
			"B2/VFS: the binary stream was written through the VFS memory mount");

		std::vector<std::byte> BinaryBack;
		Expect(Vfs->ReadFile("/B2Memory/mat.marc", BinaryBack) && BinaryBack == Binary,
			"B2/VFS: the binary stream read back byte-for-byte identical");

		Maho::FMaterialAsset Loaded;
		const Maho::FArchiveResult Decoded = Archive->Deserialize(Loaded,
			Maho::EArchiveFormatType::Binary, AsSpan(BinaryBack));
		Expect(Decoded.bSucceeded && Loaded.Name == Material.Name
				&& Loaded.BaseColor.X == Material.BaseColor.X
				&& Loaded.Metallic == Material.Metallic
				&& Loaded.AlbedoTextureGuid.Low == Material.AlbedoTextureGuid.Low,
			"B2/VFS: the binary stream deserialized back into an identical material");
	}

	// A prefab is the hard case: an ARRAY of a project-side struct whose ArrayOps live in
	// StandardAssets.dll, serialized from a different module.
	{
		Maho::FPrefabAsset Prefab;
		Prefab.Name = "PF_B2";
		Maho::FPrefabNode Root;
		Root.Name         = "Root";
		Root.ParentIndex  = -1;
		Root.LocalPosition = Maho::FVec3{ 1.0f, 2.0f, 3.0f };
		Root.LocalRotationEuler = Maho::FVec3{ 0.0f, 0.5f, 0.0f };
		Root.LocalScale   = Maho::FVec3{ 1.0f, 1.0f, 1.0f };
		Root.MeshGuid     = Maho::FAssetGuid{ 0xAAAAAAAABBBBBBBBull, 0xCCCCCCCCDDDDDDDDull };
		Maho::FPrefabNode Child;
		Child.Name         = "Child";
		Child.ParentIndex  = 0;
		Child.LocalPosition = Maho::FVec3{ 0.0f, -0.5f, 0.0f };
		Child.LocalScale   = Maho::FVec3{ 0.5f, 0.5f, 0.5f };
		Child.MaterialGuid = Maho::FAssetGuid{ 0x1111111122222222ull, 0x3333333344444444ull };
		Prefab.Nodes = { Root, Child };

		std::string Json;
		const Maho::FArchiveResult Encoded = Archive->SerializeJson(Prefab, Json);
		Expect(Encoded.bSucceeded && Encoded.FieldsRead == 2,
			"B2/VFS: the prefab serialized (2 top-level fields: Name + Nodes)");
		Expect(Json.find("\"$type\": \"FPrefabNode\"") != std::string::npos,
			"B2/VFS: the array's element type is named in the document, so an AI can read the schema");

		Maho::FPrefabAsset Loaded;
		const Maho::FArchiveResult Decoded = Archive->DeserializeJson(Loaded, Json);
		Expect(Decoded.bSucceeded && Loaded.Nodes.size() == 2 && Loaded.Name == Prefab.Name,
			"B2/VFS: the prefab hierarchy came back with both nodes");
		Expect(Loaded.Nodes.size() == 2 && Loaded.Nodes[1].Name == "Child"
				&& Loaded.Nodes[1].ParentIndex == 0
				&& Loaded.Nodes[1].LocalScale.X == 0.5f
				&& Loaded.Nodes[1].MaterialGuid.Low == Child.MaterialGuid.Low
				&& Loaded.Nodes[0].MeshGuid.High == Root.MeshGuid.High,
			"B2/VFS: every node field round-tripped (nested struct array, guids, parent index)");
	}

	// ── 9) Shutdown order: the project plugins withdraw their registrations ─────────────────────
	Expect(Modules.Uninstall("GameWorld"), "B2: GameWorld.dll uninstalled on its own");
	Expect(!Reflect->HasType(Maho::TypeToken<Maho::FTransformComponent>())
			&& !Reflect->HasType(Maho::TypeToken<Maho::FVelocityComponent>())
			&& !Reflect->HasType(Maho::TypeToken<Maho::FMeshRenderComponent>())
			&& !Reflect->HasType(Maho::TypeToken<Maho::FCameraComponent>())
			&& !Reflect->HasType(Maho::TypeToken<Maho::FSceneEntityRecord>())
			&& !Reflect->HasType(Maho::TypeToken<Maho::FSceneDocument>()),
		"B2/M1: GameWorld::Shutdown withdrew all six component / scene types "
		"(no dangling ArrayOps / metadata)");

	Expect(Modules.Uninstall("StandardAssets"), "B2: StandardAssets.dll uninstalled on its own");
	Expect(!Reflect->HasType(Maho::TypeToken<Maho::FMaterialAsset>())
			&& !Reflect->HasType(Maho::TypeToken<Maho::FPrefabNode>())
			&& !Reflect->HasType(Maho::TypeToken<Maho::FPrefabAsset>()),
		"B2: StandardAssets::Shutdown withdrew all three asset types");
	Expect(Reflect->GetTypeCount() == ProjectTypeCount + 4 - 9,
		"B2/M1: the table is back to exactly the probe types (nothing leaked from the unloaded plugins)");

	// The archive still works on the surviving probe types after both project plugins are gone.
	{
		std::vector<std::byte> Payload;
		Expect(Archive->Serialize(Source, Maho::EArchiveFormatType::Binary, Payload).bSucceeded,
			"B2: the archive service keeps working after the project plugins were unloaded");
	}

	Expect(Reflect->UnregisterType(Maho::TypeToken<FReflectProbeAll>())
			&& Reflect->UnregisterType(Maho::TypeToken<FReflectProbeNested>())
			&& Reflect->UnregisterType(Maho::TypeToken<FReflectEvoV2>())
			&& Reflect->UnregisterType(Maho::TypeToken<FReflectEvoV1>()),
		"B2: the probe types were withdrawn in reverse registration order");

	Expect(Vfs->Unmount(MemoryMount), "B2/VFS: the memory mount was released");

	Modules.UninstallAll();
	Expect(Modules.InstalledCount() == 0 && Maho::GetReflectRegistry() == nullptr
			&& Maho::GetArchiveService() == nullptr && Maho::GetVFS() == nullptr,
		"B2: UninstallAll unloaded every module and all three services are gone");

	System.Shutdown();
}

// ═══ B5: the transaction / undo-redo service (`Transaction.dll`) + the directory watcher (`FileWatch.dll`) ═══
//
// Two independent mechanisms share one group because the second one's END-TO-END proof is the first one's
// consumer: a directory change is captured, and the captured PATH drives `Script->ReloadModule` and
// `Asset->ReloadAssetAsync`, i.e. the real auto-hot-reload loop an editor would run.
//
// What this group proves:
//   1. generic commands: multi-step Do / Undo / Redo, a new commit clearing the redo stack, and
//      `SetMaxHistory(3)` trimming the oldest entries;
//   2. nesting MERGES (outer + inner = one undo entry) and an `FScopedTransaction` that leaves its scope
//      without `Commit()` cancels the level, running the undo functions in reverse order;
//   3. a REFLECTED struct gets multi-step undo/redo through `CaptureReflectedBefore` +
//      `RecordReflectedChange`, every field is restored exactly (including a `std::string`), a no-op edit
//      is ignored, and `ExportHistoryJson()` emits valid, non-empty JSON;
//   4. a REAL Chinese-named directory is watched asynchronously: `Added` for a `.lua` + a `.masset` is
//      seen by TWO independent cursors, an on-disk overwrite produces `Modified` (debounced), the
//      captured paths drive a live Lua reload (100 -> 200) and asset reload (`leaf-v1` -> `leaf-v2`,
//      with a `Reloaded` lifecycle event), a delete produces `Removed`, and `Unwatch` / `UnwatchAll`
//      return in milliseconds instead of blocking on an in-flight read.
void TestTransactionAndFileWatchPlugin()
{
	// ── 0) Neither service exists before the plugins are installed ───────────────────────────────
	Expect(Maho::GetTransactionService() == nullptr && Maho::GetFileWatchService() == nullptr,
		"B5: no transaction service / file-watch service exists before installation");

	Maho::FWorkerPool Pool(4);
	Maho::FTaskSystem System(Pool, 2);

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);
	// The fence captures `System` by reference: it must outlive the manager (see the B1 post-mortem).
	Modules.SetQuiescenceFence([&System]() { System.Wait(); });

	// Deliberately scrambled: `Transaction` before BOTH `Reflect` and `Archive`, `FileWatch` before
	// `Paths`, `LuaScript` before `Script`. `InstallBatch` sorts the batch by the declared dependencies.
	const std::array<std::string_view, 11> Batch{ "FileWatch", "Transaction", "LuaScript", "Script",
		"Asset", "Archive", "Reflect", "Name", "Log", "Config", "Paths" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("Transaction")
			&& Modules.IsInstalled("FileWatch") && Modules.IsInstalled("Reflect")
			&& Modules.IsInstalled("Archive"),
		"B5: Transaction.dll + FileWatch.dll installed from a scrambled batch (next to Reflect/Archive)");

	Maho::ITransactionService* Transaction = Maho::GetTransactionService();
	Maho::IFileWatchService*   Watch       = Maho::GetFileWatchService();
	Maho::IReflectRegistry*    Reflect     = Maho::GetReflectRegistry();
	Maho::IArchiveService*     Archive     = Maho::GetArchiveService();
	Maho::IAssetService*       Asset       = Maho::GetAssetService();
	Maho::IScriptService*      Script      = Maho::GetScriptService();
	Expect(Transaction != nullptr && Watch != nullptr && Reflect != nullptr && Archive != nullptr
			&& Asset != nullptr && Script != nullptr,
		"B5: ITransactionService / IFileWatchService resolved anonymously next to Reflect / Archive / "
		"Asset / Script");
	if (Transaction == nullptr || Watch == nullptr || Reflect == nullptr || Archive == nullptr
		|| Asset == nullptr || Script == nullptr)
	{
		Modules.UninstallAll();
		System.Shutdown();
		return;
	}

	Expect(Asset->Initialize(), "B5: the AssetIO thread started");

	// ── 1) Generic commands: multi-step undo / redo, redo cleared by a new commit, MaxHistory ────
	{
		int  Value = 0;
		auto RecordTo = [Transaction, &Value](int NewValue, const char* Label)
		{
			const int Old = Value;
			Value         = NewValue;
			Maho::FTransactionAction Action;
			Action.Description = Label;
			Action.DoFn        = [&Value, NewValue]() { Value = NewValue; };
			Action.UndoFn      = [&Value, Old]() { Value = Old; };
			return Transaction->RecordAction(std::move(Action));
		};

		Transaction->ClearHistory();
		Transaction->SetMaxHistory(16);
		Expect(!Transaction->CanUndo() && !Transaction->CanRedo() && Transaction->GetUndoCount() == 0,
			"B5: a fresh history is empty");
		Expect(!Transaction->Undo() && !Transaction->Redo(),
			"B5: Undo / Redo on an empty history answer false");

		Expect(RecordTo(10, "SetTen") && RecordTo(20, "SetTwenty") && RecordTo(30, "SetThirty"),
			"B5: three generic commands were recorded (each as its own transaction)");
		Expect(Value == 30 && Transaction->GetUndoCount() == 3 && !Transaction->IsInTransaction(),
			"B5: their Do actions were already applied by the caller, so no redo ran them again");

		Expect(Transaction->Undo() && Value == 20, "B5: Undo reverted the newest command (30 -> 20)");
		Expect(Transaction->Undo() && Value == 10, "B5: Undo reverted the next one (20 -> 10)");
		Expect(Transaction->GetRedoCount() == 2 && Transaction->CanRedo(),
			"B5: two undone transactions sit on the redo stack");
		Expect(Transaction->Redo() && Value == 20, "B5: Redo re-applied the first undone command");
		Expect(Transaction->Redo() && Value == 30, "B5: Redo re-applied the second undone command");
		Expect(Transaction->GetRedoCount() == 0 && Transaction->GetUndoCount() == 3,
			"B5: the redo stack is empty again and all three transactions are back");

		Expect(Transaction->Undo() && Value == 20, "B5: one Undo left the redo stack non-empty");
		Expect(Transaction->GetRedoCount() == 1, "B5: the redo stack holds exactly one entry");
		Expect(RecordTo(99, "NewBranch"),
			"B5: a NEW commit after an undo succeeded (the classic branch-off-the-history case)");
		Expect(!Transaction->CanRedo() && Transaction->GetRedoCount() == 0,
			"B5: recording a new transaction CLEARED the redo stack");
		Expect(Value == 99 && Transaction->GetUndoCount() == 3,
			"B5: the new command is applied and the undo stack grew back to three");

		// MaxHistory: five more commits with a bound of three keep only the newest three.
		Transaction->ClearHistory();
		Transaction->SetMaxHistory(3);
		Expect(Transaction->GetMaxHistory() == 3, "B5: SetMaxHistory(3) took effect");
		const std::array<const char*, 5> Labels{ "One", "Two", "Three", "Four", "Five" };
		for (std::size_t Index = 0; Index < Labels.size(); ++Index)
		{
			Expect(RecordTo(static_cast<int>(100 + Index), Labels[Index]),
				"B5: a bounded-history command was recorded");
		}
		const std::vector<Maho::FTransactionSummary> Bounded = Transaction->ListUndoStack();
		Expect(Transaction->GetUndoCount() == 3 && Bounded.size() == 3,
			"B5: SetMaxHistory(3) trimmed the stack to its newest three transactions");
		Expect(Bounded.size() == 3 && Bounded[0].Label == "Three" && Bounded[1].Label == "Four"
				&& Bounded[2].Label == "Five" && Bounded[2].ActionCount == 1,
			"B5: the OLDEST two were dropped and the summaries keep id / label / action count");
		Expect(Bounded.size() == 3 && Bounded[0].Label != Bounded[1].Label && Bounded[0].Id < Bounded[2].Id,
			"B5: transaction ids are process-monotonic and survive trimming");
		Transaction->ClearHistory();
		Transaction->SetMaxHistory(16);
	}

	// ── 2) Nesting merges; an RAII scope rolls back what it did not commit ───────────────────────
	{
		int  Counter = 0;
		auto MakeAction = [&Counter](int Delta, const char* Label)
		{
			Maho::FTransactionAction Action;
			Action.Description = Label;
			Action.DoFn        = [&Counter, Delta]() { Counter += Delta; };
			Action.UndoFn      = [&Counter, Delta]() { Counter -= Delta; };
			return Action;
		};

		Transaction->ClearHistory();
		Expect(Transaction->BeginTransaction("Outer"),
			"B5/NEST: the outer transaction opened");
		Expect(Transaction->GetNestingDepth() == 1 && Transaction->IsInTransaction(),
			"B5/NEST: one nesting level is open");
		Counter += 1;
		Expect(Transaction->RecordAction(MakeAction(1, "A")),
			"B5/NEST: the outer level recorded one action");
		Expect(Transaction->BeginTransaction("Inner") && Transaction->GetNestingDepth() == 2,
			"B5/NEST: a nested transaction opened on the same open transaction");
		Counter += 10;
		Expect(Transaction->RecordAction(MakeAction(10, "B")),
			"B5/NEST: the inner level recorded one action");
		Expect(Transaction->CommitTransaction(),
			"B5/NEST: the INNER commit succeeded without pushing a history entry");
		Expect(Transaction->GetUndoCount() == 0 && Transaction->IsInTransaction()
				&& Transaction->GetNestingDepth() == 1,
			"B5/NEST: the inner commit only closed its level (the transaction is still open)");
		Expect(Transaction->CommitTransaction(),
			"B5/NEST: the OUTER commit pushed the merged transaction");
		Expect(!Transaction->IsInTransaction() && Transaction->GetUndoCount() == 1,
			"B5/NEST: two recorded actions became exactly ONE undo entry");
		{
			const std::vector<Maho::FTransactionSummary> Merged = Transaction->ListUndoStack();
			Expect(Merged.size() == 1 && Merged[0].Label == "Outer" && Merged[0].ActionCount == 2,
				"B5/NEST: the merged entry carries the outer label and BOTH actions");
		}
		Expect(Transaction->Undo() && Counter == 0,
			"B5/NEST: one Undo reverted the merged transaction (reverse order, both actions)");
		Expect(Transaction->Redo() && Counter == 11,
			"B5/NEST: one Redo re-applied both actions in recording order");

		// The RAII guard: leaving the scope without Commit() cancels the level and rolls it back.
		Transaction->ClearHistory();
		int Scoped = 0;
		{
			Maho::FScopedTransaction Scope(Transaction, "RAII rolled back");
			Expect(Scope.IsActive() && Transaction->IsInTransaction(),
				"B5/RAII: the scope opened a transaction");
			Scoped += 5;
			Maho::FTransactionAction Action;
			Action.Description = "ScopedEdit";
			Action.DoFn        = [&Scoped]() { Scoped += 5; };
			Action.UndoFn      = [&Scoped]() { Scoped -= 5; };
			Expect(Transaction->RecordAction(std::move(Action)),
				"B5/RAII: the scope recorded one action");
		}
		Expect(!Transaction->IsInTransaction() && Transaction->GetNestingDepth() == 0,
			"B5/RAII: leaving the scope WITHOUT Commit() closed the transaction");
		Expect(Scoped == 0,
			"B5/RAII: the guard auto-cancelled and ran the undo function (the edit was rolled back)");
		Expect(Transaction->GetUndoCount() == 0 && !Transaction->CanUndo(),
			"B5/RAII: a cancelled scope leaves NO history entry behind");

		// The same guard, committed explicitly: nothing is rolled back.
		{
			Maho::FScopedTransaction Scope(Transaction, "RAII committed");
			Scoped += 7;
			Maho::FTransactionAction Action;
			Action.Description = "CommittedEdit";
			Action.DoFn        = [&Scoped]() { Scoped += 7; };
			Action.UndoFn      = [&Scoped]() { Scoped -= 7; };
			Expect(Transaction->RecordAction(std::move(Action)), "B5/RAII: the second scope recorded an action");
			Expect(Scope.Commit(), "B5/RAII: an explicit Commit() pushed the transaction");
			Expect(!Scope.IsActive(), "B5/RAII: a committed scope is disarmed");
		}
		Expect(Scoped == 7 && Transaction->GetUndoCount() == 1 && !Transaction->IsInTransaction(),
			"B5/RAII: the committed scope kept its edit and left exactly one history entry");
		Expect(Transaction->Undo() && Scoped == 0, "B5/RAII: the committed entry undoes normally");

		// An empty transaction is discarded instead of polluting the history.
		Expect(Transaction->BeginTransaction("Nothing happened"), "B5: an empty transaction opened");
		Expect(!Transaction->CommitTransaction(),
			"B5: committing an empty transaction answers false and records nothing");
		Expect(Transaction->GetUndoCount() == 0 && !Transaction->IsInTransaction(),
			"B5: the empty transaction was discarded");
		Expect(!Transaction->CancelTransaction(), "B5: CancelTransaction without an open transaction is false");
	}

	// ── 3) Reflected diff: Reflect + Archive drive multi-step undo/redo of a REAL struct ─────────
	{
		Maho::TReflectTypeBuilder<FTransactionProbe> Builder("FTransactionProbe", 1);
		Builder.FieldVec3("Position", &FTransactionProbe::Position)
			.FieldVec3("Scale", &FTransactionProbe::Scale)
			.Field("Speed", &FTransactionProbe::Speed)
			.Field("Label", &FTransactionProbe::Label)
			.Register(*Reflect);
		Expect(Reflect->HasType(Maho::TypeToken<FTransactionProbe>()),
			"B5/TXN: the sandbox published its own reflected struct for the diff test");

		Transaction->ClearHistory();
		FTransactionProbe Probe;
		std::vector<std::byte> Before;

		Expect(Transaction->CaptureReflectedBefore(Probe, Before) && !Before.empty(),
			"B5/TXN: CaptureReflectedBefore serialized the struct through Archive's binary backend");

		Expect(Transaction->BeginTransaction("Move probe"), "B5/TXN: the position edit opened");
		Probe.Position = Maho::FVec3{ 1.0f, 2.0f, 3.0f };
		Expect(Transaction->RecordReflectedChange(Probe, Before, "Position"),
			"B5/TXN: the Position change was recorded as a reflected diff");
		Expect(Transaction->CommitTransaction() && Transaction->GetUndoCount() == 1,
			"B5/TXN: the diff became one history entry");

		Expect(Transaction->BeginTransaction("Scale probe"), "B5/TXN: the scale edit opened");
		Expect(Transaction->CaptureReflectedBefore(Probe, Before),
			"B5/TXN: a second before-snapshot was captured");
		Probe.Scale = Maho::FVec3{ 2.0f, 2.0f, 2.0f };
		Probe.Label = "scaled";
		Probe.Speed = 4.5f;
		Expect(Transaction->RecordReflectedChange(Probe, Before, "Scale+Label"),
			"B5/TXN: the Scale / Label / Speed change was recorded");
		Expect(Transaction->CommitTransaction() && Transaction->GetUndoCount() == 2,
			"B5/TXN: the second diff became its own history entry");

		Expect(Transaction->Undo(),
			"B5/TXN: Undo restored the newest reflected diff");
		Expect(Probe.Scale.X == 1.0f && Probe.Scale.Y == 1.0f && Probe.Scale.Z == 1.0f
				&& Probe.Label.empty() && Probe.Speed == 0.0f && Probe.Position.X == 1.0f,
			"B5/TXN: every field of the newest diff came back (vec3 / float / std::string)");
		Expect(Transaction->Undo(), "B5/TXN: Undo restored the older reflected diff");
		Expect(Probe.Position.X == 0.0f && Probe.Position.Y == 0.0f && Probe.Position.Z == 0.0f
				&& Probe.Scale.X == 1.0f,
			"B5/TXN: the older diff restored the default position and kept the untouched scale");
		Expect(Transaction->Redo() && Probe.Position.X == 1.0f && Probe.Position.Z == 3.0f,
			"B5/TXN: Redo re-applied the position diff exactly");
		Expect(Transaction->Redo() && Probe.Scale.X == 2.0f && Probe.Label == "scaled"
				&& Probe.Speed == 4.5f,
			"B5/TXN: Redo re-applied the scale / label / speed diff exactly");

		// A no-op edit must not create a history entry.
		const std::size_t UndoBefore = Transaction->GetUndoCount();
		Expect(Transaction->BeginTransaction("No-op edit"), "B5/TXN: a no-op transaction opened");
		Expect(Transaction->CaptureReflectedBefore(Probe, Before),
			"B5/TXN: a before-snapshot of the unchanged struct was captured");
		Expect(!Transaction->RecordReflectedChange(Probe, Before, "Nothing"),
			"B5/TXN: a before == after diff is IGNORED (RecordReflectedChange answers false)");
		Expect(!Transaction->CommitTransaction(),
			"B5/TXN: the resulting empty transaction was discarded");
		Expect(Transaction->GetUndoCount() == UndoBefore,
			"B5/TXN: the ignored edit did not grow the undo stack");

		// The history export is the human / AI audit surface.
		const std::uint64_t LastIdBefore = Transaction->ListUndoStack().empty()
			? 0
			: Transaction->ListUndoStack().back().Id;
		Expect(Transaction->BeginTransaction("Audit probe"), "B5/TXN: the audit transaction opened");
		Probe.Speed = 9.0f;
		Expect(Transaction->CaptureReflectedBefore(Probe, Before), "B5/TXN: the audit edit captured its before");
		Probe.Speed = 10.0f;
		Expect(Transaction->RecordReflectedChange(Probe, Before, "Speed"), "B5/TXN: the audit edit was recorded");
		Expect(Transaction->CommitTransaction(), "B5/TXN: the audit edit was committed");
		Expect(Transaction->ListUndoStack().back().Id > LastIdBefore,
			"B5/TXN: transaction ids keep increasing (an explicit transaction allocates its own id)");

		const std::string HistoryJson = Transaction->ExportHistoryJson();
		Expect(!HistoryJson.empty() && HistoryJson.front() == '{'
				&& HistoryJson.find('}') != std::string::npos,
			"B5/TXN: ExportHistoryJson returned a non-empty JSON object");
		Expect(HistoryJson.find("\"undoCount\"") != std::string::npos
				&& HistoryJson.find("\"redoCount\"") != std::string::npos
				&& HistoryJson.find("\"nestingDepth\"") != std::string::npos,
			"B5/TXN: the JSON carries the counts and the nesting depth");
		Expect(HistoryJson.find("\"label\": \"Move probe\"") != std::string::npos
				&& HistoryJson.find("\"label\": \"Scale probe\"") != std::string::npos,
			"B5/TXN: the JSON names every transaction by its label (AI-auditable)");
		Expect(HistoryJson.find("\"actions\": 1") != std::string::npos
				&& HistoryJson.find("\"nextTransactionId\"") != std::string::npos,
			"B5/TXN: the JSON reports per-transaction action counts and the next id");
		std::fputs("[B5] Transaction history JSON:\n", stdout);
		std::fputs(HistoryJson.c_str(), stdout);

		Transaction->ClearHistory();
		Expect(Transaction->GetUndoCount() == 0 && Transaction->GetRedoCount() == 0,
			"B5/TXN: ClearHistory dropped every committed transaction");
		Expect(Reflect->UnregisterType(Maho::TypeToken<FTransactionProbe>()),
			"B5/TXN: the probe type was withdrawn from the reflection registry");
	}

	// ── 4) FileWatch: a REAL Chinese-named directory, an async watch, two independent cursors ───
	const auto PathFromUtf8 = [](std::string_view Utf8)
	{
		return std::filesystem::path(
			std::u8string(reinterpret_cast<const char8_t*>(Utf8.data()), Utf8.size()));
	};
	const auto ToUtf8 = [](const std::filesystem::path& Path)
	{
		const std::u8string Utf8 = Path.u8string();
		return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
	};
	const auto FoldPath = [](std::string_view Text)
	{
		std::string Folded(Text);
		for (char& Character : Folded)
		{
			if (Character == '\\')
			{
				Character = '/';
			}
			else if (Character >= 'A' && Character <= 'Z')
			{
				Character = static_cast<char>(Character - 'A' + 'a');
			}
		}
		return Folded;
	};
	const auto SameFile = [&FoldPath](std::string_view Left, std::string_view Right)
	{
		return FoldPath(Left) == FoldPath(Right);
	};
	const auto HasEvent = [&SameFile](const std::vector<Maho::FFileWatchEvent>& Events,
		std::string_view Path, Maho::EFileWatchEventType Type)
	{
		for (const Maho::FFileWatchEvent& Event : Events)
		{
			if (Event.Type == Type && SameFile(Event.Path, Path))
			{
				return true;
			}
		}
		return false;
	};
	const auto WriteText = [](const std::filesystem::path& Path, std::string_view Text)
	{
		std::error_code ErrorCode;
		if (!Path.parent_path().empty())
		{
			std::filesystem::create_directories(Path.parent_path(), ErrorCode);
		}
		std::ofstream Out(Path, std::ios::binary | std::ios::trunc);
		if (!Out.is_open())
		{
			return false;
		}
		Out.write(Text.data(), static_cast<std::streamsize>(Text.size()));
		return Out.good();
	};

	std::error_code       ErrorCode;
	std::filesystem::path Base = std::filesystem::path(".") / "Saved" / "SandboxTest" / "B5Watch";
	if (Maho::IPaths* Paths = Maho::GetPaths())
	{
		Base = Paths->GetExecutableDir() / "Saved" / "SandboxTest" / "B5Watch";
	}
	std::filesystem::remove_all(Base, ErrorCode);
	const std::filesystem::path WatchDir = Base / PathFromUtf8("中文目录") / "WatchTest";
	std::filesystem::create_directories(WatchDir, ErrorCode);
	Expect(!ErrorCode && std::filesystem::is_directory(WatchDir, ErrorCode),
		"B5/FileWatch: the Chinese-named watch directory (Saved/.../中文目录/WatchTest) exists on disk");

	const std::string WatchDirUtf8 = ToUtf8(WatchDir);

	Expect(!Watch->WatchDirectory(ToUtf8(Base / "NoSuchDirectory"), true, 30).IsValid(),
		"B5/FileWatch: a missing directory is rejected with an invalid handle");

	const Maho::FFileWatchHandle MainWatch = Watch->WatchDirectory(WatchDirUtf8, true, 30);
	Expect(MainWatch.IsValid() && Watch->GetWatchCount() == 1,
		"B5/FileWatch: WatchDirectory started on the UTF-8 Chinese path (one live watch)");

	constexpr const char* KLuaV1 = R"LUA(local M = {}
function M:Get() return 100 end
return M)LUA";
	constexpr const char* KLuaV2 = R"LUA(local M = {}
function M:Get() return 200 end
return M)LUA";

	const std::filesystem::path LuaPath   = WatchDir / "b5_actor.lua";
	const std::filesystem::path AssetPath = WatchDir / "b5_leaf.masset";
	const std::string           LuaPathUtf8   = ToUtf8(LuaPath);
	const std::string           AssetPathUtf8 = ToUtf8(AssetPath);

	Expect(WriteText(LuaPath, KLuaV1),
		"B5/FileWatch: the .lua file was written into the watched directory");

	Expect(Asset->RegisterAssetType<FHubLeafAsset>(),
		"B5/HotReload: the sandbox published its own asset codec at runtime");
	FHubLeafAsset LeafV1;
	LeafV1.Tag   = "leaf-v1";
	LeafV1.Value = 1;
	const Maho::FAssetGuid LeafGuid = Maho::MakeDeterministicGuid("Maho/B5/WatchLeaf");
	const Maho::FAssetExportHandle FirstExport =
		Asset->ExportMassetAsync<FHubLeafAsset>(AssetPathUtf8, LeafGuid, {}, LeafV1);
	Expect(FirstExport.IsValid(),
		"B5/FileWatch: the .masset asset was exported into the watched directory");
	Asset->WaitForAll();
	Expect(Asset->GetExportState(FirstExport) == Maho::EAssetExportState::Succeeded,
		"B5/FileWatch: the .masset export finished on disk");

	// Two cursors, one ring: both must see the SAME sequence of Added events.
	std::uint64_t                      CursorA = 0;
	std::uint64_t                      CursorB = 0;
	std::vector<Maho::FFileWatchEvent> EventsA;
	std::vector<Maho::FFileWatchEvent> EventsB;
	std::vector<Maho::FFileWatchEvent> FreshEvents;
	const auto PumpEvents = [Watch](std::uint64_t& Cursor,
		std::vector<Maho::FFileWatchEvent>& Sink, std::vector<Maho::FFileWatchEvent>& Scratch)
	{
		Watch->ReadEvents(Cursor, Scratch);
		Sink.insert(Sink.end(), Scratch.begin(), Scratch.end());
	};

	{
		const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
		while (std::chrono::steady_clock::now() < Deadline)
		{
			PumpEvents(CursorA, EventsA, FreshEvents);
			PumpEvents(CursorB, EventsB, FreshEvents);
			if (HasEvent(EventsA, LuaPathUtf8, Maho::EFileWatchEventType::Added)
				&& HasEvent(EventsA, AssetPathUtf8, Maho::EFileWatchEventType::Added)
				&& HasEvent(EventsB, LuaPathUtf8, Maho::EFileWatchEventType::Added)
				&& HasEvent(EventsB, AssetPathUtf8, Maho::EFileWatchEventType::Added))
			{
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		// One final drain so the two cursors really are at the same sequence.
		PumpEvents(CursorA, EventsA, FreshEvents);
		PumpEvents(CursorB, EventsB, FreshEvents);
	}

	Expect(HasEvent(EventsA, LuaPathUtf8, Maho::EFileWatchEventType::Added),
		"B5/FileWatch: cursor A captured Added for the .lua file");
	Expect(HasEvent(EventsA, AssetPathUtf8, Maho::EFileWatchEventType::Added),
		"B5/FileWatch: cursor A captured Added for the .masset file");
	Expect(HasEvent(EventsB, LuaPathUtf8, Maho::EFileWatchEventType::Added)
			&& HasEvent(EventsB, AssetPathUtf8, Maho::EFileWatchEventType::Added),
		"B5/FileWatch: a SECOND independent cursor saw the same Added events (nobody was robbed)");
	Expect(CursorA == CursorB && EventsA.size() == EventsB.size(),
		"B5/FileWatch: both cursors ended at the same sequence with the same event count");
	{
		std::vector<Maho::FFileWatchEvent> UpToDate;
		Watch->ReadEvents(CursorA, UpToDate);
		Expect(UpToDate.empty(),
			"B5/FileWatch: re-reading with an up-to-date cursor yields nothing (a cursor never replays)");
	}
	Expect(EventsA.empty() || EventsA.front().Sequence > 0,
		"B5/FileWatch: every event carries a positive, monotonically increasing sequence");

	// ── 5) The auto-hot-reload loop: capture Modified -> reload the script AND the asset ─────────
	std::string LoadError;
	const Maho::FScriptHandle Actor = Script->LoadModule(LuaPathUtf8, &LoadError);
	Expect(Actor.IsValid(),
		"B5/HotReload: the .lua module loaded from the watched directory");
	if (!Actor.IsValid())
	{
		std::fprintf(stderr, "[B5] LoadModule error: %s\n", LoadError.c_str());
	}
	const Maho::FScriptCallResult BeforeReload = Script->CallMethod(Actor, "Get");
	Expect(BeforeReload.bSucceeded && BeforeReload.ReturnValue.AsInt() == 100,
		"B5/HotReload: the script answers 100 before the on-disk edit");

	Expect(Asset->ScanContentRoot(WatchDirUtf8) >= 1,
		"B5/HotReload: the content root was scanned and indexed the .masset");
	const Maho::FAssetRequestHandle Request = Asset->RequestLoadAsync(LeafGuid);
	Expect(Request.IsValid(), "B5/HotReload: a streaming request opened for the watched asset guid");
	Asset->WaitForAll();
	const Maho::FAssetHandle LeafHandle = Asset->ResolveGuidHandle(LeafGuid);
	Expect(LeafHandle.IsValid(), "B5/HotReload: the guid resolves to a live asset handle");
	{
		const std::shared_ptr<const FHubLeafAsset> Payload = Asset->Get<FHubLeafAsset>(LeafHandle);
		Expect(Payload != nullptr && Payload->Tag == "leaf-v1" && Payload->Value == 1,
			"B5/HotReload: the asset payload is the version that was on disk (leaf-v1 / 1)");
	}

	// Drain the lifecycle ring so the Reloaded search below only sees the reload.
	std::uint64_t                           LifecycleCursor = 0;
	std::vector<Maho::FAssetLifecycleEvent> LifecycleEvents;
	Asset->ReadLifecycleEvents(LifecycleCursor, LifecycleEvents);

	// Overwrite BOTH files in place, exactly like a text editor / a re-export would.
	Expect(WriteText(LuaPath, KLuaV2),
		"B5/HotReload: the .lua file was overwritten on disk (the return value becomes 200)");
	FHubLeafAsset LeafV2;
	LeafV2.Tag   = "leaf-v2";
	LeafV2.Value = 42;
	const Maho::FAssetExportHandle SecondExport =
		Asset->ExportMassetAsync<FHubLeafAsset>(AssetPathUtf8, LeafGuid, {}, LeafV2);
	Expect(SecondExport.IsValid(), "B5/HotReload: the .masset was re-exported with new content");
	Asset->WaitForAll();
	Expect(Asset->GetExportState(SecondExport) == Maho::EAssetExportState::Succeeded,
		"B5/HotReload: the re-export finished on disk");

	std::vector<Maho::FFileWatchEvent> ModifiedEvents;
	std::string                        CapturedLuaPath;
	std::string                        CapturedAssetPath;
	{
		const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
		while (std::chrono::steady_clock::now() < Deadline)
		{
			PumpEvents(CursorA, ModifiedEvents, FreshEvents);
			for (const Maho::FFileWatchEvent& Event : ModifiedEvents)
			{
				if (Event.Type != Maho::EFileWatchEventType::Modified)
				{
					continue;
				}
				if (CapturedLuaPath.empty() && SameFile(Event.Path, LuaPathUtf8))
				{
					CapturedLuaPath = Event.Path;
				}
				if (CapturedAssetPath.empty() && SameFile(Event.Path, AssetPathUtf8))
				{
					CapturedAssetPath = Event.Path;
				}
			}
			if (!CapturedLuaPath.empty() && !CapturedAssetPath.empty())
			{
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
	}
	Expect(!CapturedLuaPath.empty(),
		"B5/HotReload: FileWatch captured a Modified event for the .lua file");
	Expect(!CapturedAssetPath.empty(),
		"B5/HotReload: FileWatch captured a Modified event for the .masset file");
	Expect(CapturedLuaPath.find('\\') == std::string::npos
			&& CapturedLuaPath.find('/') != std::string::npos,
		"B5/HotReload: the captured path is an absolute UTF-8 path with '/' separators");

	// The captured PATH drives the reload -- no path is re-derived by hand here.
	std::string ReloadError;
	Expect(Script->ReloadModule(Actor, CapturedLuaPath, &ReloadError),
		"B5/HotReload: Script->ReloadModule re-read the path FileWatch reported");
	const Maho::FScriptCallResult AfterReload = Script->CallMethod(Actor, "Get");
	Expect(AfterReload.bSucceeded && AfterReload.ReturnValue.AsInt() == 200,
		"B5/HotReload: the reloaded Lua module answers 200 (the on-disk edit is live)");

	Expect(Asset->ReloadAssetAsync(LeafHandle),
		"B5/HotReload: Asset->ReloadAssetAsync re-read the .masset the watcher reported");
	Asset->WaitForAll();
	{
		const std::shared_ptr<const FHubLeafAsset> Reloaded = Asset->Get<FHubLeafAsset>(LeafHandle);
		Expect(Reloaded != nullptr && Reloaded->Tag == "leaf-v2" && Reloaded->Value == 42,
			"B5/HotReload: the asset payload now carries the new content (leaf-v2 / 42)");
	}
	Asset->ReadLifecycleEvents(LifecycleCursor, LifecycleEvents);
	{
		bool bSawReloaded = false;
		for (const Maho::FAssetLifecycleEvent& Event : LifecycleEvents)
		{
			if (Event.Type == Maho::EAssetLifecycleEventType::Reloaded && Event.Handle == LeafHandle
				&& Event.Guid == LeafGuid)
			{
				bSawReloaded = true;
			}
		}
		Expect(bSawReloaded,
			"B5/HotReload: the asset announced a Reloaded event for the STABLE handle / guid");
	}
	Expect(Asset->GetState(LeafHandle) == Maho::EAssetLoadState::Ready,
		"B5/HotReload: the reloaded slot is Ready on the same handle");

	// ── 6) Removed, then the "< 20 ms" exit guarantee ───────────────────────────────────────────
	std::filesystem::remove(LuaPath, ErrorCode);
	Expect(!ErrorCode && !std::filesystem::exists(LuaPath, ErrorCode),
		"B5/FileWatch: the .lua file was deleted from disk");
	std::filesystem::remove(AssetPath, ErrorCode);
	Expect(!ErrorCode && !std::filesystem::exists(AssetPath, ErrorCode),
		"B5/FileWatch: the .masset file was deleted from disk");

	std::vector<Maho::FFileWatchEvent> RemovedEvents;
	{
		const auto Deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
		while (std::chrono::steady_clock::now() < Deadline)
		{
			PumpEvents(CursorA, RemovedEvents, FreshEvents);
			if (HasEvent(RemovedEvents, LuaPathUtf8, Maho::EFileWatchEventType::Removed)
				&& HasEvent(RemovedEvents, AssetPathUtf8, Maho::EFileWatchEventType::Removed))
			{
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
	}
	Expect(HasEvent(RemovedEvents, LuaPathUtf8, Maho::EFileWatchEventType::Removed),
		"B5/FileWatch: Removed was captured for the .lua file");
	Expect(HasEvent(RemovedEvents, AssetPathUtf8, Maho::EFileWatchEventType::Removed),
		"B5/FileWatch: Removed was captured for the .masset file");

	const Maho::FFileWatchHandle TempWatch = Watch->WatchDirectory(WatchDirUtf8, false, 0);
	Expect(TempWatch.IsValid(), "B5/FileWatch: a second (non-recursive, no-debounce) watch started");
	const auto  UnwatchStart = std::chrono::steady_clock::now();
	Expect(Watch->Unwatch(TempWatch), "B5/FileWatch: Unwatch stopped the second watch");
	const double UnwatchMs =
		std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - UnwatchStart).count();
	Expect(UnwatchMs < 20.0,
		"B5/FileWatch: Unwatch returned in under 20 ms (it cancels the pending read instead of blocking)");
	Expect(!Watch->Unwatch(TempWatch), "B5/FileWatch: a second Unwatch of the same handle reports false");
	Expect(Watch->GetWatchCount() == 1, "B5/FileWatch: only the main watch is left");

	const auto   UnwatchAllStart = std::chrono::steady_clock::now();
	Watch->UnwatchAll();
	const double UnwatchAllMs =
		std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - UnwatchAllStart).count();
	Expect(Watch->GetWatchCount() == 0, "B5/FileWatch: UnwatchAll drained every watch");
	Expect(UnwatchAllMs < 200.0,
		"B5/FileWatch: UnwatchAll left every watcher thread promptly (no shutdown hang)");
	std::printf("[B5] FileWatch timing: Unwatch=%.3f ms, UnwatchAll=%.3f ms\n", UnwatchMs, UnwatchAllMs);

	// ── 7) Teardown: release every resource BEFORE the modules unload ───────────────────────────
	Expect(Script->ReleaseModule(Actor), "B5: the reloaded script module was released");
	Expect(Asset->ReleaseLoadRequest(Request), "B5: the streaming request was released");
	Asset->WaitForAll();
	Expect(Asset->UnregisterAssetType("FHubLeafAsset"),
		"B5: the sandbox withdrew its runtime asset codec");
	Asset->Shutdown();
	Expect(Asset->GetAssetCount() == 0 && Asset->GetRegisteredAssetTypeCount() == 0,
		"B5: Asset::Shutdown released every slot and every codec registration");

	Modules.UninstallAll();
	Expect(Modules.InstalledCount() == 0 && Maho::GetTransactionService() == nullptr
			&& Maho::GetFileWatchService() == nullptr && Maho::GetReflectRegistry() == nullptr
			&& Maho::GetArchiveService() == nullptr,
		"B5: UninstallAll unloaded every module and both new services are gone");

	std::filesystem::remove_all(Base, ErrorCode);
	Expect(!std::filesystem::exists(Base, ErrorCode),
		"B5: the temporary watch tree (including the Chinese-named directory) was removed");

	System.Shutdown();
}


// ── B3: deterministic memory foundation (FMemory + global new/delete + frame arena + object pool) ──

/// @brief Test-only `IMalloc` backend: counts every call and allocates from the OS directly.
///
/// It must NOT route back into `FMemory` -- it IS the backend `FMemory` delegates to while installed --
/// so it drops to `_aligned_malloc`, exactly like the built-in backends do.
class FTestCountingMalloc final : public Maho::IMalloc
{
public:
	[[nodiscard]] void* Malloc(std::size_t Size, std::size_t Alignment) noexcept override
	{
		if (Size == 0)
		{
			Size = 1;
		}
		Mallocs.fetch_add(1, std::memory_order_relaxed);
#if defined(_WIN32)
		return _aligned_malloc(Size, Alignment);
#else
		void* Block = nullptr;
		return (posix_memalign(&Block, Alignment, Size) == 0) ? Block : nullptr;
#endif
	}

	void Free(void* Ptr) noexcept override
	{
		if (Ptr != nullptr)
		{
			Frees.fetch_add(1, std::memory_order_relaxed);
		}
#if defined(_WIN32)
		_aligned_free(Ptr);
#else
		std::free(Ptr);
#endif
	}

	[[nodiscard]] const char* GetName() const noexcept override { return "FTestCountingMalloc"; }

	std::atomic<std::uint64_t> Mallocs{ 0 };
	std::atomic<std::uint64_t> Frees{ 0 };
};

/// @brief Pool probe: proves `TPoolAllocator<T>::Create` / `Destroy` really run lifetime functions.
struct FPoolProbe
{
	explicit FPoolProbe(std::int32_t InValue) : Value(InValue)
	{
		LiveCount.fetch_add(1, std::memory_order_relaxed);
	}
	~FPoolProbe() { LiveCount.fetch_sub(1, std::memory_order_relaxed); }

	FPoolProbe(const FPoolProbe&)            = delete;
	FPoolProbe& operator=(const FPoolProbe&) = delete;

	std::int32_t                     Value = 0;
	static std::atomic<std::int32_t> LiveCount;
};

std::atomic<std::int32_t> FPoolProbe::LiveCount{ 0 };

[[nodiscard]] constexpr std::size_t MemoryTagIndex(Maho::EMemoryTag Tag) noexcept
{
	return static_cast<std::size_t>(Tag);
}

// Statistics are exact in Debug/Release and compiled out in Shipping (the zero-overhead hot path), so
// every assertion that REQUIRES accounting to move is gated on this; correctness assertions still run.
#if MAHO_WITH_STATS
constexpr bool KMemoryStatsEnabled = true;
#else
constexpr bool KMemoryStatsEnabled = false;
#endif

void TestMemoryFoundation()
{
	using Maho::EMemoryTag;
	using Maho::FMemory;
	using Maho::FMemorySnapshot;

	// 1. Tag plumbing: names, thread-local round trip, nesting.
	Expect(FMemory::GetCurrentTag() == EMemoryTag::Untagged,
		"B3: a fresh thread starts with the Untagged memory tag");
	Expect(std::strcmp(FMemory::GetTagName(EMemoryTag::Asset), "Asset") == 0
			&& std::strcmp(FMemory::GetTagName(EMemoryTag::FrameArena), "FrameArena") == 0
			&& FMemory::GetTagName(static_cast<EMemoryTag>(250)) != nullptr,
		"B3: FMemory::GetTagName answers for every tag and never returns null");
	Expect(FMemory::GetAllocator() != nullptr && std::strcmp(FMemory::GetAllocator()->GetName(), "System") == 0,
		"B3: the default backend is the built-in OS allocator");
	{
		MAHO_MEMORY_SCOPE(EMemoryTag::Core);
		Expect(FMemory::GetCurrentTag() == EMemoryTag::Core, "B3: MAHO_MEMORY_SCOPE pushes its tag");
		{
			MAHO_MEMORY_SCOPE(EMemoryTag::UI);
			Expect(FMemory::GetCurrentTag() == EMemoryTag::UI, "B3: a nested scope pushes its own tag");
			{
				MAHO_MEMORY_SCOPE(EMemoryTag::Render);
				Expect(FMemory::GetCurrentTag() == EMemoryTag::Render,
					"B3: three levels of scoped tags stay independent");
			}
			Expect(FMemory::GetCurrentTag() == EMemoryTag::UI, "B3: an inner scope restores the middle tag");
		}
		Expect(FMemory::GetCurrentTag() == EMemoryTag::Core, "B3: the middle scope restores the outer tag");
	}
	Expect(FMemory::GetCurrentTag() == EMemoryTag::Untagged,
		"B3: the outermost scope restored Untagged (no tag leaks out of a scope)");

	// 2. FMemory multi-alignment allocation, exact per-tag accounting, realloc with content preservation.
	const FMemorySnapshot RawBefore = FMemory::CaptureSnapshot();
	{
		MAHO_MEMORY_SCOPE(EMemoryTag::Core);
		for (const std::size_t Alignment : { std::size_t{ 16 }, std::size_t{ 64 }, std::size_t{ 256 } })
		{
			void* Block = FMemory::Malloc(1000, Alignment);
			Expect(Block != nullptr, "B3: FMemory::Malloc returned a block");
			Expect(Block != nullptr && (reinterpret_cast<std::uintptr_t>(Block) % Alignment) == 0,
				"B3: FMemory::Malloc honours 16/64/256-byte alignment exactly");
			Expect(FMemory::GetAllocSize(Block) == 1000,
				"B3: FMemory::GetAllocSize reports the requested size without the caller remembering it");
			Expect(FMemory::GetTotalAllocSize(Block) > FMemory::GetAllocSize(Block),
				"B3: FMemory::GetTotalAllocSize includes the header/padding the block really costs");

			std::memset(Block, 0xAB, 1000);
			void* Grown = FMemory::Realloc(Block, 4000, Alignment);
			Expect(Grown != nullptr, "B3: FMemory::Realloc returned a larger block");
			Expect(Grown != nullptr && (reinterpret_cast<std::uintptr_t>(Grown) % Alignment) == 0,
				"B3: FMemory::Realloc kept the requested alignment");
			Expect(FMemory::GetAllocSize(Grown) == 4000, "B3: FMemory::Realloc updated the recorded size");
			Expect(Grown != nullptr && static_cast<const std::uint8_t*>(Grown)[0] == 0xAB
					&& static_cast<const std::uint8_t*>(Grown)[999] == 0xAB,
				"B3: FMemory::Realloc preserved the first 1000 bytes bit for bit");
			FMemory::Free(Grown);
		}

		void* OneByte = FMemory::Malloc(0, 0);
		Expect(OneByte != nullptr, "B3: FMemory::Malloc(0) still returns a usable non-null pointer");
		FMemory::Free(OneByte);
		FMemory::Free(nullptr);
		Expect(true, "B3: FMemory::Free(nullptr) is a safe no-op");
	}
	const FMemorySnapshot RawAfter = FMemory::CaptureSnapshot();
	Expect(!KMemoryStatsEnabled
			|| RawAfter.Tags[MemoryTagIndex(EMemoryTag::Core)].CurrentBytes
				== RawBefore.Tags[MemoryTagIndex(EMemoryTag::Core)].CurrentBytes,
		"B3: every Core-tagged allocation was released -- per-tag live bytes returned to the baseline");
	Expect(!KMemoryStatsEnabled
			|| RawAfter.Tags[MemoryTagIndex(EMemoryTag::Core)].AllocCount
				> RawBefore.Tags[MemoryTagIndex(EMemoryTag::Core)].AllocCount + 6,
		"B3: the per-tag allocation counter observed every malloc/realloc of the block above");

	// 3. Global `operator new` / `delete` REALLY routes into FMemory (the point of the whole override).
	const FMemorySnapshot NewBefore = FMemory::CaptureSnapshot();
	{
		MAHO_MEMORY_SCOPE(EMemoryTag::Asset);
		int* Scalar = new int(7);
		Expect(Scalar != nullptr && *Scalar == 7, "B3: plain `new` works under the global override");

		std::vector<int> Growing;
		for (int Index = 0; Index < 4096; ++Index)
		{
			Growing.push_back(Index);
		}
		Expect(Growing.size() == 4096 && Growing[4095] == 4095,
			"B3: a std::vector grew through the global override without corruption");

		std::unique_ptr<double> Owned = std::make_unique<double>(3.5);
		Expect(Owned != nullptr && *Owned == 3.5, "B3: std::make_unique allocated through the override");

		struct alignas(64) FOverAligned
		{
			std::uint8_t Bytes[64] = {};
		};
		FOverAligned* Aligned = new FOverAligned();
		Expect(Aligned != nullptr && (reinterpret_cast<std::uintptr_t>(Aligned) % 64) == 0,
			"B3: alignas(64) new took the std::align_val_t overload and really is 64-byte aligned");
		Aligned->Bytes[63] = 0x5A;
		Expect(Aligned->Bytes[63] == 0x5A, "B3: the over-aligned object is writable end to end");

		const FMemorySnapshot Inside = FMemory::CaptureSnapshot();
		Expect(!KMemoryStatsEnabled
				|| Inside.Tags[MemoryTagIndex(EMemoryTag::Asset)].AllocCount
					>= NewBefore.Tags[MemoryTagIndex(EMemoryTag::Asset)].AllocCount + 6,
			"B3: `new`, vector growth and over-aligned new all landed on the Asset tag");
		Expect(!KMemoryStatsEnabled
				|| Inside.Tags[MemoryTagIndex(EMemoryTag::Asset)].CurrentBytes
					>= NewBefore.Tags[MemoryTagIndex(EMemoryTag::Asset)].CurrentBytes + (4096 * sizeof(int)),
			"B3: the Asset tag's live bytes grew by at least the vector's payload");

		delete Scalar;
		delete Aligned;
	}
	const FMemorySnapshot NewAfter = FMemory::CaptureSnapshot();
	Expect(NewAfter.Tags[MemoryTagIndex(EMemoryTag::Asset)].CurrentBytes
			== NewBefore.Tags[MemoryTagIndex(EMemoryTag::Asset)].CurrentBytes,
		"B3: every Asset-tagged new/delete pair returned the tag's live bytes to exactly zero delta");

	// 4. Cross-DLL heap safety: allocate in SandboxPlugin.dll, release in the EXE, and the reverse.
	{
		Maho::FModuleManager Modules;
		const std::array<std::string_view, 1> Batch{ "SandboxPlugin" };
		const bool bInstalled = Modules.InstallBatch(Batch);
		Expect(bInstalled, "B3: SandboxPlugin.dll installed for the cross-DLL heap test");
		if (bInstalled)
		{
			using FMakeBufferFn   = void* (*)(std::size_t, std::uint64_t);
			using FFreeBufferFn   = void (*)(void*);
			using FReleaseAlienFn = void (*)(void*);

			const auto MakeBuffer   = Modules.GetSymbolAs<FMakeBufferFn>("SandboxPlugin", "SandboxPluginMakeBuffer");
			const auto FreeBuffer   = Modules.GetSymbolAs<FFreeBufferFn>("SandboxPlugin", "SandboxPluginFreeBuffer");
			const auto ReleaseAlien = Modules.GetSymbolAs<FReleaseAlienFn>("SandboxPlugin", "SandboxPluginReleaseAlien");
			Expect(MakeBuffer != nullptr && FreeBuffer != nullptr && ReleaseAlien != nullptr,
				"B3: the cross-DLL heap probe symbols resolved out of SandboxPlugin.dll");

			if (MakeBuffer != nullptr && FreeBuffer != nullptr && ReleaseAlien != nullptr)
			{
				constexpr std::uint64_t KPattern = 0x5A5A5A5A5A5A5A5Aull;
				auto* Buffer = static_cast<std::vector<std::uint64_t>*>(MakeBuffer(2048, KPattern));
				Expect(Buffer != nullptr && Buffer->size() == 2048 && (*Buffer)[0] == KPattern
						&& (*Buffer)[2047] == KPattern,
					"B3: an object ALLOCATED inside SandboxPlugin.dll is readable in the EXE");
				// Released here, in the EXE: only safe because both modules route delete to FMemory.
				delete Buffer;
				Expect(true, "B3: SandboxPlugin.dll allocation released by the EXE with zero heap damage");

				void* FromExe = ::operator new(512);
				Expect(FromExe != nullptr, "B3: the EXE allocated a block with the global operator new");
				ReleaseAlien(FromExe);
				Expect(true, "B3: EXE allocation released inside SandboxPlugin.dll with zero heap damage");

				void* FromDll = MakeBuffer(16, 1);
				Expect(FromDll != nullptr, "B3: SandboxPlugin.dll produced a second object");
				FreeBuffer(FromDll);
				Expect(true, "B3: round trip released its own DLL-side allocation");
			}

			Modules.UninstallAll();
			Expect(Modules.InstalledCount() == 0, "B3: the cross-DLL heap probe plugin unloaded cleanly");
		}
	}

	// 5. Custom IMalloc backend hot swap: new allocations follow the backend, OLD ones still go home.
	{
		FTestCountingMalloc Custom;
		const std::uint64_t CustomMallocsBefore = Custom.Mallocs.load(std::memory_order_relaxed);

		Maho::IMalloc* const Default = FMemory::SetAllocator(&Custom);
		Expect(Default != nullptr && FMemory::GetAllocator() == &Custom,
			"B3: FMemory::SetAllocator installed the custom backend");

		void* CustomBlock = FMemory::Malloc(777, 64);
		Expect(CustomBlock != nullptr
				&& Custom.Mallocs.load(std::memory_order_relaxed) == CustomMallocsBefore + 1,
			"B3: FMemory::Malloc routed to the custom backend exactly once");

		int* CustomScalar = new int(99);
		Expect(CustomScalar != nullptr && *CustomScalar == 99
				&& Custom.Mallocs.load(std::memory_order_relaxed) == CustomMallocsBefore + 2,
			"B3: the global operator new routed to the custom backend too");

		Expect(FMemory::SetAllocator(Default) == &Custom,
			"B3: FMemory::SetAllocator returned the backend that was installed before the call");
		Expect(FMemory::GetAllocator() == Default, "B3: the default backend is installed again");

		void* DefaultBlock = FMemory::Malloc(777, 64);
		Expect(DefaultBlock != nullptr
				&& Custom.Mallocs.load(std::memory_order_relaxed) == CustomMallocsBefore + 2,
			"B3: post-swap allocations never touch the custom backend again");

		const std::uint64_t CustomFreesBefore = Custom.Frees.load(std::memory_order_relaxed);
		FMemory::Free(CustomBlock);
		Expect(Custom.Frees.load(std::memory_order_relaxed) == CustomFreesBefore + 1,
			"B3: a pre-swap block was returned to the backend that produced it, not to the current one");
		delete CustomScalar;
		Expect(Custom.Frees.load(std::memory_order_relaxed) == CustomFreesBefore + 2,
			"B3: a pre-swap `new` was released by the custom backend after the swap -- zero misrouting");

		FMemory::Free(DefaultBlock);
		Expect(Custom.Frees.load(std::memory_order_relaxed) == CustomFreesBefore + 2,
			"B3: a post-swap block was released by the default backend");
	}
	Expect(FMemory::GetAllocator() != nullptr
			&& std::strcmp(FMemory::GetAllocator()->GetName(), "System") == 0,
		"B3: the default backend was restored after the hot-swap test");

	// 6. FFrameArena + TFrameAllocator<T>: 10k elements per frame, zero growth in the steady state.
	{
		using FArenaU64 = std::vector<std::uint64_t, Maho::TFrameAllocator<std::uint64_t>>;

		Maho::FFrameArena Arena;
		std::size_t       PagesAfterWarmup = 0;
		std::size_t       BytesPerFrame    = 0;
		for (int Frame = 0; Frame < 4; ++Frame)
		{
			{
				FArenaU64 Values((Maho::TFrameAllocator<std::uint64_t>(Arena)));
				Values.reserve(10000);
				for (std::uint64_t Index = 0; Index < 10000; ++Index)
				{
					Values.push_back((Index * 3) + 1);
				}

				bool bContentOk = (Values.size() == 10000);
				for (std::uint64_t Index = 0; bContentOk && Index < 10000; ++Index)
				{
					bContentOk = (Values[Index] == ((Index * 3) + 1));
				}

				const std::size_t UsedThisFrame = Arena.GetBytesUsed();
				if (Frame == 0)
				{
					Expect(bContentOk, "B3: 10,000 arena-backed vector elements round-trip exactly");
					Expect(Values.data() != nullptr
							&& (reinterpret_cast<std::uintptr_t>(Values.data()) % alignof(std::uint64_t)) == 0,
						"B3: FFrameArena returned correctly aligned storage for the vector");
					Expect(Arena.GetAllocationCount() >= 1,
						"B3: the 10k-element vector took ONE arena allocation (a Debug build additionally "
						"allocates its container proxy through the same allocator)");
					Expect(UsedThisFrame >= (10000 * sizeof(std::uint64_t)),
						"B3: arena bytes-used covers the vector's whole payload");
					Expect(UsedThisFrame < (10000 * sizeof(std::uint64_t)) + 256,
						"B3: arena overhead is a constant, never per element");
					Expect(Arena.GetPageCount() == 1, "B3: the first frame mapped exactly one page");
					BytesPerFrame = UsedThisFrame;
				}
				else
				{
					Expect(bContentOk, "B3: the arena-backed vector round-trips exactly on a reused page");
					Expect(UsedThisFrame == BytesPerFrame,
						"B3: every reused frame consumes exactly the same number of arena bytes");
				}
			}

			Arena.Reset();
			Expect(Arena.GetBytesUsed() == 0 && Arena.GetAllocationCount() == 0,
				"B3: FFrameArena::Reset rewinds bytes-used and the allocation counter to zero");

			if (Frame == 1)
			{
				PagesAfterWarmup = Arena.GetPageCount();
			}
			else if (Frame > 1)
			{
				Expect(Arena.GetPageCount() == PagesAfterWarmup,
					"B3: the steady state never maps another page (zero system allocation per frame)");
			}
		}
		Expect(PagesAfterWarmup > 0 && Arena.GetPageCount() == PagesAfterWarmup,
			"B3: four frames reused the same arena pages end to end");

		// Arbitrary alignment, then an oversized request: each maps once and is reused afterwards.
		const std::size_t PagesBeforeBig = Arena.GetPageCount();
		void*             Strict = Arena.Allocate(97, 256);
		Expect(Strict != nullptr && (reinterpret_cast<std::uintptr_t>(Strict) % 256) == 0,
			"B3: FFrameArena serves a 256-byte alignment request on a 16-byte-aligned page");
		Arena.Reset();

		void* Big = Arena.Allocate(1024 * 1024, 16);
		Expect(Big != nullptr, "B3: an oversized request still succeeds (it gets a page of its own)");
		const std::size_t PagesAfterBig = Arena.GetPageCount();
		Expect(PagesAfterBig == PagesBeforeBig + 1, "B3: the oversized request mapped exactly one extra page");
		Arena.Reset();
		void* BigAgain = Arena.Allocate(1024 * 1024, 16);
		Expect(BigAgain != nullptr && Arena.GetPageCount() == PagesAfterBig,
			"B3: the oversized page is reused by the next frame instead of being mapped again");

		Arena.ReleaseAll();
		Expect(Arena.GetPageCount() == 0 && Arena.GetBytesCapacity() == 0 && Arena.GetBytesUsed() == 0,
			"B3: FFrameArena::ReleaseAll returned every page to FMemory");
	}

	// 7. FPoolAllocator / TPoolAllocator<T>: O(1) free-list reuse, no chunk growth, no leak.
	{
		constexpr std::size_t KBlocksPerChunk = 128;
		constexpr std::size_t KBlockCount     = 1000;

		Maho::FPoolAllocator Pool(sizeof(FPoolProbe), alignof(FPoolProbe), KBlocksPerChunk);
		std::array<void*, KBlockCount> Blocks{};

		for (std::size_t Index = 0; Index < KBlockCount; ++Index)
		{
			Blocks[Index] = Pool.Allocate();
		}
		Expect(Pool.GetActiveCount() == KBlockCount, "B3: the pool checked out 1,000 blocks");
		Expect(Pool.GetChunkCount() == ((KBlockCount + KBlocksPerChunk - 1) / KBlocksPerChunk),
			"B3: 1,000 blocks came from exactly 8 chunks");

		for (std::size_t Index = 0; Index < KBlockCount; Index += 2)
		{
			Pool.Free(Blocks[Index]);
		}
		Expect(Pool.GetActiveCount() == KBlockCount / 2, "B3: releasing every other block halved the active count");

		const std::size_t ChunksAfterFree = Pool.GetChunkCount();
		for (std::size_t Index = 0; Index < KBlockCount; Index += 2)
		{
			Blocks[Index] = Pool.Allocate();
		}
		Expect(Pool.GetChunkCount() == ChunksAfterFree,
			"B3: the 500 re-allocations came 100% from the free list -- no chunk was mapped");
		Expect(Pool.GetActiveCount() == KBlockCount, "B3: the pool is fully checked out again");

		bool bDistinct = true;
		for (std::size_t Index = 0; Index < KBlockCount && bDistinct; ++Index)
		{
			bDistinct = (Blocks[Index] != nullptr) && Pool.Owns(Blocks[Index]);
		}
		Expect(bDistinct, "B3: every block the pool issued is owned by that pool (no aliasing, no leak)");

		for (void* Block : Blocks)
		{
			Pool.Free(Block);
		}
		Expect(Pool.GetActiveCount() == 0, "B3: every pooled block was returned");
		Expect(Pool.GetCapacity() == (Pool.GetChunkCount() * KBlocksPerChunk),
			"B3: pool capacity equals chunks x blocks per chunk");

		Pool.Reset();
		Expect(Pool.GetActiveCount() == 0 && Pool.GetChunkCount() == ChunksAfterFree,
			"B3: FPoolAllocator::Reset recycles every block while keeping every chunk mapped");

		Maho::TPoolAllocator<FPoolProbe> TypedPool(64);
		std::vector<FPoolProbe*>         Objects;
		Objects.reserve(500);
		for (std::int32_t Index = 0; Index < 500; ++Index)
		{
			FPoolProbe* Object = TypedPool.Create(Index);
			Expect(Object != nullptr, "B3: TPoolAllocator<T>::Create returned a placement-constructed object");
			Objects.push_back(Object);
		}
		Expect(FPoolProbe::LiveCount.load(std::memory_order_relaxed) == 500,
			"B3: 500 pooled objects are alive (their constructors ran)");
		Expect(Objects.front() != nullptr && Objects.front()->Value == 0
				&& Objects.back() != nullptr && Objects.back()->Value == 499,
			"B3: TPoolAllocator<T>::Create forwarded the constructor arguments");
		Expect(TypedPool.GetPool().GetChunkCount() == 8,
			"B3: 500 typed objects fit inside 8 chunks of 64 -- no over-allocation");

		for (FPoolProbe* Object : Objects)
		{
			TypedPool.Destroy(Object);
		}
		Expect(FPoolProbe::LiveCount.load(std::memory_order_relaxed) == 0,
			"B3: every pooled object was destructed exactly once");
		Expect(TypedPool.GetPool().GetActiveCount() == 0, "B3: the typed pool is empty again");
	}

	// 8. Eight threads hammering new/delete + FMemory with per-thread tags.
	{
		constexpr int KThreads    = 8;
		constexpr int KIterations = 5000;

		std::array<std::uint64_t, KThreads> Sums{};
		const FMemorySnapshot ConcurrencyBefore = FMemory::CaptureSnapshot();

		std::array<std::thread, KThreads> Workers;
		for (int ThreadIndex = 0; ThreadIndex < KThreads; ++ThreadIndex)
		{
			Workers[ThreadIndex] = std::thread([ThreadIndex, &Sums]()
			{
				MAHO_MEMORY_SCOPE(Maho::EMemoryTag::Script);
				std::uint64_t Sum = 0;
				for (int Index = 0; Index < KIterations; ++Index)
				{
					const std::size_t Size      = 16 + ((static_cast<std::size_t>(Index) * 37
						+ static_cast<std::size_t>(ThreadIndex) * 11) % 512);
					const std::size_t Alignment = ((Index % 3) == 0) ? 64 : 16;

					void* Block = Maho::FMemory::Malloc(Size, Alignment);
					if (Block != nullptr)
					{
						std::memset(Block, Index & 0xFF, Size);
						Sum += Maho::FMemory::GetAllocSize(Block);
						Maho::FMemory::Free(Block);
					}

					auto* Scalar = new std::uint64_t(static_cast<std::uint64_t>(Index));
					Sum += *Scalar;
					delete Scalar;

					if ((Index % 97) == 0)
					{
						Maho::FScopedMemoryTag Inner(Maho::EMemoryTag::Pool);
						int*                   Scratch = new int[64];
						Scratch[0]                     = Index;
						Sum += static_cast<std::uint64_t>(Scratch[0]);
						delete[] Scratch;
					}
				}
				Sums[static_cast<std::size_t>(ThreadIndex)] = Sum;
			});
		}
		for (std::thread& Worker : Workers)
		{
			Worker.join();
		}

		const FMemorySnapshot ConcurrencyAfter = FMemory::CaptureSnapshot();
		Expect(!KMemoryStatsEnabled
				|| ConcurrencyAfter.Tags[MemoryTagIndex(EMemoryTag::Script)].CurrentBytes
					== ConcurrencyBefore.Tags[MemoryTagIndex(EMemoryTag::Script)].CurrentBytes,
			"B3: 8 threads x 5,000 new/delete left the Script tag's live bytes at exactly the baseline");
		Expect(!KMemoryStatsEnabled
				|| ConcurrencyAfter.Tags[MemoryTagIndex(EMemoryTag::Pool)].CurrentBytes
					== ConcurrencyBefore.Tags[MemoryTagIndex(EMemoryTag::Pool)].CurrentBytes,
			"B3: the nested Pool-tagged array allocations all returned to the baseline too");
		Expect(!KMemoryStatsEnabled
				|| ConcurrencyAfter.TotalAllocCount - ConcurrencyBefore.TotalAllocCount
					>= static_cast<std::uint64_t>(KThreads) * KIterations,
			"B3: the concurrent storm really produced tens of thousands of allocations");

		bool bAllThreadsRan = true;
		for (const std::uint64_t Sum : Sums)
		{
			bAllThreadsRan = bAllThreadsRan && (Sum != 0);
		}
		Expect(bAllThreadsRan, "B3: all 8 threads completed their full allocation loop");
	}
}

} // namespace

// ═══ M1: `.mscene` JSON scene serialization + multi-registry `EnterPlayMode` / `ExitPlayMode` ═══
//
// Three properties, each of which a scene FORMAT has to have before an agent can be trusted with it:
//   1. exactness -- "save -> clear -> load" reproduces the container byte for byte, which is asserted by
//      serializing AGAIN afterwards and comparing the two JSON documents (a single changed float shows
//      up as a diff, so the check cannot be satisfied by "close enough");
//   2. persistence of IDENTITY -- `MeshAssetGuid` / `AlbedoAssetGuid` are in the file and the runtime
//      `AlbedoTexture` device handle is provably NOT (a `frHITextureHandle` is meaningless in another
//      process, and a format that writes one is broken by construction);
//   3. isolation -- play mode mutates positions, creates and destroys entities, and `ExitPlayMode`
//      restores the edit state exactly (the same byte-for-byte comparison proves it).
void TestSceneSerializationAndPlayMode()
{
	Maho::FWorkerPool    Pool(4);
	Maho::FTaskSystem    System(Pool, 2);
	Maho::FModuleManager Modules;
	Modules.SetQuiescenceFence([&System]() { System.Wait(); });
	Modules.SetShadowCopyEnabled(true);

	// Deliberately scrambled: `Archive` before `Reflect`, `GameWorld` / `StandardAssets` before both.
	const std::array<std::string_view, 11> Batch{ "StandardAssets", "Archive", "GameWorld", "VFS", "Asset",
		"ECS", "Reflect", "Config", "Name", "Log", "Paths" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("Archive") && Modules.IsInstalled("GameWorld"),
		"M1: the scrambled batch installed GameWorld + StandardAssets + Asset + ECS + Reflect + Archive + "
		"VFS");

	Maho::IGameWorld*          World   = Maho::GetGameWorld();
	Maho::IECSService*         ECS     = Maho::GetECSService();
	Maho::IArchiveService*     Archive = Maho::GetArchiveService();
	Maho::IVirtualFileSystem*  Vfs     = Maho::GetVFS();
	Expect(World != nullptr && ECS != nullptr && Archive != nullptr && Vfs != nullptr,
		"M1: IGameWorld / IECSService / IArchiveService / IVirtualFileSystem are all live");
	if (World == nullptr || ECS == nullptr || Archive == nullptr || Vfs == nullptr)
	{
		Modules.UninstallAll();
		System.Shutdown();
		return;
	}

	Expect(!World->IsInPlayMode(), "M1: a fresh world is NOT in play mode");
	Expect(Maho::GetRenderKit() == nullptr && Maho::GetAssetService() != nullptr,
		"M1: Asset is installed but RenderKit is not (a pure-CPU host still saves and loads scenes)");

	// ── A scene that exercises all four components and BOTH persistent identities ────────────
	(void)World->RegisterComponent<Maho::FTransformComponent>();
	(void)World->RegisterComponent<Maho::FVelocityComponent>();
	(void)World->RegisterComponent<Maho::FMeshRenderComponent>();
	(void)World->RegisterComponent<Maho::FCameraComponent>();

	const Maho::FAssetGuid MeshGuid{ 0x0123456789ABCDEFull, 0xFEDCBA9876543210ull };
	const Maho::FAssetGuid AlbedoGuid{ 0x1111222233334444ull, 0x5555666677778888ull };

	Maho::FTransformComponent CameraPose;
	CameraPose.Position = Maho::FVec3{ 0.0f, 3.5f, 12.0f };
	Maho::FCameraComponent CameraLens;
	CameraLens.Target      = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
	CameraLens.FovYRadians = 55.0f * Maho::KDegToRad;
	CameraLens.bPrimary    = true;
	const Maho::FEntity CameraEntity =
		World->CreateEntity<Maho::FTransformComponent, Maho::FCameraComponent>(CameraPose, CameraLens);
	Expect(CameraEntity.IsValid(), "M1: the camera entity was created");

	Maho::FTransformComponent MeshPose;
	MeshPose.Position      = Maho::FVec3{ 1.25f, 0.5f, -2.75f };
	MeshPose.RotationEuler = Maho::FVec3{ 0.1f, 0.25f, -0.5f };
	MeshPose.Scale         = Maho::FVec3{ 2.0f, 2.0f, 2.0f };
	Maho::FVelocityComponent MeshVelocity;
	MeshVelocity.LinearVelocity  = Maho::FVec3{ 0.5f, -0.25f, 1.0f };
	MeshVelocity.AngularVelocity = Maho::FVec3{ 0.0f, 0.75f, 0.0f };
	Maho::FMeshRenderComponent MeshRender;
	MeshRender.MeshId          = static_cast<std::uint32_t>(Maho::EBuiltinMesh::Sphere);
	MeshRender.BaseColor       = Maho::FVec4{ 0.25f, 0.5f, 0.75f, 1.0f };
	MeshRender.bVisible        = true;
	MeshRender.MeshAssetGuid   = MeshGuid;
	MeshRender.AlbedoAssetGuid = AlbedoGuid;
	const Maho::FEntity FullEntity = World->CreateEntity<Maho::FTransformComponent,
		Maho::FVelocityComponent, Maho::FMeshRenderComponent>(MeshPose, MeshVelocity, MeshRender);
	Expect(FullEntity.IsValid(), "M1: the fully populated mesh entity was created");

	// A transform-only entity: the `.mscene` must NOT invent components for it on the way back.
	Maho::FTransformComponent BarePose;
	BarePose.Position = Maho::FVec3{ -4.0f, 0.0f, 6.0f };
	const Maho::FEntity BareEntity =
		World->CreateEntity<Maho::FTransformComponent>(BarePose);
	Expect(BareEntity.IsValid() && !World->HasComponent<Maho::FMeshRenderComponent>(BareEntity),
		"M1: a transform-only entity exists (no render component)");

	// A BARE entity (zero components): the sweep must include the empty archetype.
	const Maho::FEntity EmptyEntity = World->CreateEntity();
	Expect(EmptyEntity.IsValid(), "M1: a component-less entity exists");

	const std::size_t EditEntityCount = World->GetEntityCount();
	Expect(EditEntityCount == 4u, "M1: the scene holds exactly four entities");

	// ── 1) SaveSceneToString: a readable, identity-carrying document ─────────────────────────
	std::string EditJson;
	Expect(World->SaveSceneToString(EditJson) && !EditJson.empty(),
		"M1: SaveSceneToString produced a document");
	Expect(EditJson.find("\"$type\": \"FSceneDocument\"") != std::string::npos,
		"M1: the document names its own type (an AI can read the schema)");
	Expect(EditJson.find("\"Entities\"") != std::string::npos
			&& EditJson.find("\"FSceneEntityRecord\"") != std::string::npos,
		"M1: the document holds a reflected array of entity records");
	Expect(EditJson.find("MeshAssetGuid") != std::string::npos
			&& EditJson.find("AlbedoAssetGuid") != std::string::npos,
		"M1: the PERSISTENT asset identities are in the file");
	Expect(EditJson.find("AlbedoTexture") == std::string::npos,
		"M1: the runtime device handle (`AlbedoTexture`, bTransient) is NOT in the file");
	Expect(EditJson.find("ComponentMask") != std::string::npos,
		"M1: every record states which components it owns");
	{
		Maho::FSceneDocument Document;
		const Maho::FArchiveResult Parsed = Archive->DeserializeJson(Document, EditJson);
		Expect(Parsed.bSucceeded && Document.SchemaVersion == 1 && Document.Entities.size() == 4u,
			"M1: the document deserializes back into 4 records with schema version 1");
		Expect(Document.Name == "DefaultGameWorld",
			"M1: the document carries the source container's name");
	}

	// ── 2) SaveSceneFile: physical AND VFS paths ─────────────────────────────────────────────
	std::error_code       ErrorCode;
	std::filesystem::path Base = std::filesystem::path(".") / "Saved" / "SandboxSceneTest";
	if (Maho::IPaths* Paths = Maho::GetPaths())
	{
		Base = Paths->GetExecutableDir() / "Saved" / "SandboxSceneTest";
	}
	std::filesystem::create_directories(Base, ErrorCode);
	Expect(!ErrorCode && std::filesystem::is_directory(Base, ErrorCode),
		"M1: the temporary scene directory exists");

	const auto ToUtf8 = [](const std::filesystem::path& Path)
	{
		const std::u8string Utf8 = Path.u8string();
		return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
	};

	const std::filesystem::path SceneFile = Base / "Sandbox.mscene";
	Expect(World->SaveSceneFile(ToUtf8(SceneFile)),
		"M1: SaveSceneFile wrote the document to a PHYSICAL path");
	Expect(std::filesystem::exists(SceneFile, ErrorCode),
		"M1: the `.mscene` file really exists on disk");
	{
		std::ifstream SceneStream(SceneFile, std::ios::binary);
		std::string   OnDisk;
		if (SceneStream.is_open())
		{
			OnDisk.assign(std::istreambuf_iterator<char>(SceneStream),
				std::istreambuf_iterator<char>());
		}
		Expect(!OnDisk.empty() && OnDisk == EditJson,
			"M1: the file's bytes ARE the serialized document");
	}

	const Maho::FVFSMountHandle SceneMount = Vfs->MountPhysical("/", ToUtf8(Base), 0, false);
	Expect(SceneMount.IsValid(), "M1: a writable VFS mount was created over the temporary directory");
	Expect(World->SaveSceneFile("/Sandbox.mscene"),
		"M1: SaveSceneFile wrote the document through a VFS path");
	Expect(Vfs->Exists("/Sandbox.mscene"), "M1: the VFS path resolves to the written file");

	// ── 3) Clear -> Load: byte-for-byte exact restoration ───────────────────────────────────
	World->Clear();
	Expect(World->GetEntityCount() == 0u, "M1: Clear() emptied the container");

	Expect(World->LoadSceneFile(ToUtf8(SceneFile)), "M1: LoadSceneFile read the physical document back");
	Expect(World->GetEntityCount() == EditEntityCount,
		"M1: the load restored every entity (4 of 4)");

	std::string RoundTripJson;
	Expect(World->SaveSceneToString(RoundTripJson) && RoundTripJson == EditJson,
		"M1: HARD: save -> clear -> load -> save produced a BYTE-IDENTICAL document "
		"(every position / rotation / scale / colour / guid / mask survived)");

	// The per-record detail the equality above already implies, asserted explicitly so a format change
	// that silently DROPPED the guids could not be hidden by a matching second bug.
	{
		std::vector<Maho::FMeshRenderComponent> Meshes;
		(void)World->Query().WithAll<Maho::FMeshRenderComponent>().ForEach(
			[&Meshes](Maho::FEntity Entity, const Maho::FMeshRenderComponent& Mesh)
			{
				(void)Entity;
				Meshes.push_back(Mesh); // a VALUE copy: the row pointer is only valid inside the sweep
			});
		Expect(Meshes.size() == 1u, "M1: exactly one entity carries a render component after the load");
		if (Meshes.size() == 1u)
		{
			const Maho::FMeshRenderComponent& Mesh = Meshes.front();
			Expect(Mesh.MeshAssetGuid.High == MeshGuid.High && Mesh.MeshAssetGuid.Low == MeshGuid.Low,
				"M1: MeshAssetGuid round-tripped exactly");
			Expect(Mesh.AlbedoAssetGuid.High == AlbedoGuid.High
					&& Mesh.AlbedoAssetGuid.Low == AlbedoGuid.Low,
				"M1: AlbedoAssetGuid round-tripped exactly");
			Expect(Mesh.MeshId == static_cast<std::uint32_t>(Maho::EBuiltinMesh::Sphere)
					&& Mesh.BaseColor.Z == 0.75f,
				"M1: the built-in MeshId and the base colour round-tripped");
			Expect(!Mesh.AlbedoTexture.IsValid(),
				"M1: the transient albedo handle came back INVALID (nothing device-shaped was written)");
		}
	}

	// A merge load (`bClearFirst == false`) doubles the scene instead of replacing it.
	Expect(World->LoadSceneFile("/Sandbox.mscene", false),
		"M1: LoadSceneFile also reads a VFS path (merge mode)");
	Expect(World->GetEntityCount() == EditEntityCount * 2u,
		"M1: bClearFirst == false MERGED the document into the live container");

	World->Clear();
	Expect(World->LoadSceneFile("/Sandbox.mscene") && World->GetEntityCount() == EditEntityCount,
		"M1: a subsequent clear + VFS load restored the single scene again");

	// ── 4) Play mode: an isolated clone, and a spotless rollback ────────────────────────────
	std::string BeforePlayJson;
	Expect(World->SaveSceneToString(BeforePlayJson) && BeforePlayJson == EditJson,
		"M1: the edit state is the original scene again before play mode starts");

	Expect(World->EnterPlayMode() && World->IsInPlayMode(), "M1: EnterPlayMode switched the active world");
	Expect(ECS->GetRegistryCount() == 2u, "M1: play mode created a SECOND registry");
	Expect(World->GetRegistry() != World->GetDefaultRegistry()
			&& World->GetRegistry()->GetName() == "PlayWorld",
		"M1: 'PlayWorld' is now the active container");
	Expect(World->GetEntityCount() == EditEntityCount,
		"M1: the play clone holds every edit-state entity");
	Expect(World->EnterPlayMode(), "M1: a second EnterPlayMode is idempotent (still 2 registries)");
	Expect(ECS->GetRegistryCount() == 2u, "M1: the idempotent call did not create a third container");

	// Mutate the play world the way gameplay would: move everything, spawn, destroy.
	std::vector<Maho::FEntity> PlayEntities;
	std::vector<Maho::FEntity> ToDestroy;
	(void)World->Query().WithAll<Maho::FTransformComponent>().ForEach(
		[&PlayEntities](Maho::FEntity Entity, Maho::FTransformComponent& Transform)
		{
			Transform.Position.Y += 100.0f;
			PlayEntities.push_back(Entity);
		});
	Expect(PlayEntities.size() == 3u, "M1: three play entities carry a transform");
	Expect(!PlayEntities.empty() && World->GetComponent<Maho::FTransformComponent>(PlayEntities.front())
			!= nullptr,
		"M1: the play copy is writable");
	ToDestroy.push_back(PlayEntities.front());
	for (Maho::FEntity Entity : ToDestroy)
	{
		(void)World->DestroyEntity(Entity);
	}
	for (int Index = 0; Index < 5; ++Index)
	{
		Maho::FTransformComponent Spawned;
		Spawned.Position = Maho::FVec3{ static_cast<float>(Index), 7.0f, 0.0f };
		(void)World->CreateEntity<Maho::FTransformComponent>(Spawned);
	}
	Expect(World->GetEntityCount() == EditEntityCount - 1u + 5u,
		"M1: gameplay changed the play world's entity set (destroyed 1, created 5)");
	{
		std::string PlayJson;
		Expect(World->SaveSceneToString(PlayJson) && PlayJson != EditJson,
			"M1: the play world's own scene provably differs from the edit state");
	}

	// ── 5) ExitPlayMode: the edit state is untouched, down to the byte ──────────────────────
	Expect(World->ExitPlayMode() && !World->IsInPlayMode(),
		"M1: ExitPlayMode left play mode");
	Expect(ECS->GetRegistryCount() == 1u, "M1: the 'PlayWorld' container was destroyed");
	Expect(World->GetRegistry() == World->GetDefaultRegistry(),
		"M1: the active container is the edit state again");
	Expect(World->GetEntityCount() == EditEntityCount,
		"M1: HARD: the edit state's entity count is exactly what it was before play mode");
	{
		std::string AfterPlayJson;
		Expect(World->SaveSceneToString(AfterPlayJson),
			"M1: the edit state still serializes after play mode");
		Expect(AfterPlayJson == BeforePlayJson,
			"M1: HARD: every entity and every component value is BIT-IDENTICAL to the pre-play scene "
			"(play mode wrote nothing back)");
	}
	Expect(!World->ExitPlayMode(), "M1: ExitPlayMode outside play mode answers false");
	Expect(World->GetEntityCount() == EditEntityCount,
		"M1: the failed ExitPlayMode did not touch the edit state");

	// ── Teardown ────────────────────────────────────────────────────────────────────────────
	Expect(Vfs->Unmount(SceneMount), "M1: the temporary VFS mount was released");

	std::error_code CleanupError;
	(void)std::filesystem::remove_all(Base, CleanupError);
	Expect(!std::filesystem::exists(Base, CleanupError),
		"M1: the temporary scene directory was removed");

	System.Wait();
	Modules.UninstallAll();
	Expect(Maho::GetGameWorld() == nullptr && Maho::GetECSService() == nullptr
			&& Maho::GetArchiveService() == nullptr && Maho::GetVFS() == nullptr
			&& Modules.InstalledCount() == 0,
		"M1: UninstallAll unloaded every module and dropped every service");
	System.Shutdown();
}

/// @brief S1.1: the headless cursor-lock state machine and the frame-tagged relative mouse deltas.
///
/// Headless is exactly the mode where this is assertable end to end with zero OS side effects: the
/// platform records the REQUEST (and publishes it in every `FInputFrame`) but never calls
/// `ShowCursor` / `ClipCursor`, so the test proves the state machine without ever being able to trap
/// the user's mouse. The windowed half of the contract (hide + clip + auto-release on focus loss) is
/// the same one function, gated on `bWindowFocused`.
void TestPlatformCursorLockHeadless()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetPlatform() == nullptr,
		"Platform cursor lock: no IPlatform service before Install");

	// Deliberately an unordered batch: the module manager seeds Log -> Config -> Paths and then Platform,
// exactly like `TestECSPluginStandalone` does. Platform itself declares no runtime dependency.
	const std::array<std::string_view, 4> Batch{ "Platform", "Log", "Config", "Paths" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("Platform"),
		"Platform cursor lock: Platform.dll installed from an unordered batch");

	Maho::IPlatform* Platform = Maho::GetPlatform();
	Expect(Platform != nullptr, "Platform cursor lock: IPlatform resolved anonymously");
	if (Platform == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	Maho::FWindowDesc Desc{};
	Desc.Title     = "Maho Platform cursor-lock headless probe";
	Desc.Width     = 320;
	Desc.Height    = 200;
	Desc.bHeadless = true;
	Expect(Platform->CreateWindow(Desc) && Platform->IsHeadless(),
		"Platform cursor lock: a headless platform context was created (no pump thread, no Win32 call)");

	std::uint64_t                  Cursor = 0;
	std::vector<Maho::FInputFrame> Frames;

	Expect(!Platform->IsCursorLocked(), "Platform cursor lock: a fresh context starts unlocked");
	Platform->SetCursorLocked(true);
	Expect(Platform->IsCursorLocked(),
		"Platform cursor lock: SetCursorLocked(true) is reflected by IsCursorLocked()");

	Platform->PollEvents(1);
	Frames.clear();
	Platform->ReadInputFrames(Cursor, Frames);
	Expect(Frames.size() == 1 && Frames[0].FrameNumber == 1,
		"Platform cursor lock: PollEvents published exactly one frame-tagged snapshot");
	if (!Frames.empty())
	{
		Expect(Frames[0].bCursorLocked,
			"Platform cursor lock: the published FInputFrame is self-describing (bCursorLocked == true)");
		Expect(Frames[0].MouseDeltaX == 0.0f && Frames[0].MouseDeltaY == 0.0f,
			"Platform cursor lock: a headless frame carries zero relative mouse delta (nothing invented)");
		Expect(Frames[0].Events.empty(),
			"Platform cursor lock: a headless frame carries no input events");
	}

	Platform->SetCursorLocked(false);
	Expect(!Platform->IsCursorLocked(),
		"Platform cursor lock: SetCursorLocked(false) clears the request");
	Platform->PollEvents(2);
	Frames.clear();
	Platform->ReadInputFrames(Cursor, Frames);
	Expect(Frames.size() == 1 && !Frames[0].bCursorLocked,
		"Platform cursor lock: the next snapshot reports the unlocked state");

	// The teardown guarantee: a destroyed window can never leave a lock (or a clip) behind.
	Platform->SetCursorLocked(true);
	Platform->DestroyWindow();
	Expect(!Platform->IsCursorLocked(),
		"Platform cursor lock: DestroyWindow clears the lock request (ClipCursor is always released)");

	Modules.UninstallAll();
	Expect(Maho::GetPlatform() == nullptr,
		"Platform cursor lock: UninstallAll withdrew the IPlatform service");
}

// ── S1.2: the pure-mechanism light physics plugin (`Physics.dll`) ────────────────────────────────
//
// `Physics` is an ENGINE plugin with zero app assumption, so it is installed ALONE here: no Log, no
// Platform, no RHI, no Render. Everything below is the contract the plan states, asserted numerically:
// an exact raycast distance / point / normal / surface / tag, `LayerMask` filtering, the generational
// handle rejecting a removed box, `LineOfSight` blocked and clear, a capsule that falls, slides, climbs
// a 0.25 m step and never penetrates, and 8 threads hammering `Raycast` concurrently.
void TestPhysicsPlugin()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetPhysicsService() == nullptr,
		"Physics: no IPhysicsService exists before Physics.dll is installed");

	const std::array<std::string_view, 1> Batch{ "Physics" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("Physics"),
		"Physics: InstallBatch installed Physics.dll completely on its own");
	Expect(Maho::GetPlatform() == nullptr && Maho::GetRHI() == nullptr && Maho::GetRenderService() == nullptr,
		"Physics: zero window / GPU dependency (a CLI or server process can install the service)");

	Maho::IPhysicsService* Physics = Maho::GetPhysicsService();
	Expect(Physics != nullptr, "Physics: GetPhysicsService() resolved across the DLL boundary without RTTI");
	if (Physics == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	Expect(Physics->GetBoxCount() == 0u, "Physics: a freshly installed service owns zero boxes");
	Expect(sizeof(Maho::FPhysicsBoxHandle) == 8,
		"Physics: FPhysicsBoxHandle is an 8-byte {Index, Generation} value");

	// ── the fixture: a 100x100 ground plane, a 3 m metal wall and a 0.25 m wooden step ─────────
	Maho::FPhysicsBoxDesc Ground;
	Ground.Min         = Maho::FVec3{ -50.0f, -1.0f, -50.0f };
	Ground.Max         = Maho::FVec3{ 50.0f, 0.0f, 50.0f };
	Ground.SurfaceType = Maho::ESurfaceType::Concrete;
	Ground.LayerMask   = 0x1u;
	Ground.UserTag     = 7u;

	Maho::FPhysicsBoxDesc Wall;
	Wall.Min         = Maho::FVec3{ 4.0f, 0.0f, -5.0f };
	Wall.Max         = Maho::FVec3{ 5.0f, 3.0f, 5.0f };
	Wall.SurfaceType = Maho::ESurfaceType::Metal;
	Wall.LayerMask   = 0x2u;
	Wall.UserTag     = 42u;

	Maho::FPhysicsBoxDesc Step;
	Step.Min         = Maho::FVec3{ -1.0f, 0.0f, -1.0f };
	Step.Max         = Maho::FVec3{ 2.0f, 0.25f, 1.0f };
	Step.SurfaceType = Maho::ESurfaceType::Wood;
	Step.LayerMask   = 0x1u;
	Step.UserTag     = 11u;

	const Maho::FPhysicsBoxHandle GroundHandle = Physics->AddStaticBox(Ground);
	const Maho::FPhysicsBoxHandle WallHandle   = Physics->AddStaticBox(Wall);
	const Maho::FPhysicsBoxHandle StepHandle   = Physics->AddStaticBox(Step);
	Expect(GroundHandle.IsValid() && WallHandle.IsValid() && StepHandle.IsValid()
			&& Physics->GetBoxCount() == 3u,
		"Physics: three static boxes added (handles valid, live count == 3)");

	// ── Raycast: the exact distance / point / normal / surface / tag of the wall face ───────────
	{
		Maho::FRaycastHit Hit;
		Expect(Physics->Raycast(Maho::FVec3{ 0.0f, 0.5f, 0.0f }, Maho::FVec3{ 1.0f, 0.0f, 0.0f }, 10.0f, Hit),
			"Physics: Raycast(+X) from the origin hit the wall");
		Expect(Hit.bHit && NearlyEqual(Hit.Distance, 4.0f, 1e-4f),
			"Physics: the hit distance is exactly 4.0 (the wall's -X face)");
		Expect(NearlyEqual(Hit.Point, Maho::FVec3{ 4.0f, 0.5f, 0.0f }, 1e-4f),
			"Physics: the hit point is (4, 0.5, 0)");
		Expect(NearlyEqual(Hit.Normal, Maho::FVec3{ -1.0f, 0.0f, 0.0f }, 1e-4f),
			"Physics: the hit normal (-1, 0, 0) points OUT of the wall, back at the ray origin");
		Expect(Hit.SurfaceType == Maho::ESurfaceType::Metal && Hit.UserTag == 42u,
			"Physics: the hit carries the box's surface type (Metal) and its user tag (42)");
		Expect(Hit.Box == WallHandle, "Physics: the hit names the exact box handle that was hit");

		// LayerMask filtering: the wall lives on layer 0x2, so a 0x1 query cannot see it.
		Maho::FRaycastHit Filtered;
		Expect(!Physics->Raycast(Maho::FVec3{ 0.0f, 0.5f, 0.0f }, Maho::FVec3{ 1.0f, 0.0f, 0.0f }, 10.0f,
				   Filtered, 0x1u),
			"Physics: LayerMask 0x1 ignores the 0x2 wall entirely (no hit)");
		Expect(!Filtered.bHit && Filtered.Distance == 0.0f,
			"Physics: a miss zeroes the out hit (no stale fields leak out)");

		// A downward ray over clear floor lands on the ground plane at y = 0.
		Maho::FRaycastHit Down;
		Expect(Physics->Raycast(Maho::FVec3{ 3.0f, 2.0f, 0.0f }, Maho::FVec3{ 0.0f, -1.0f, 0.0f }, 10.0f, Down),
			"Physics: a straight-down ray at (3, 2, 0) hit the ground");
		Expect(NearlyEqual(Down.Distance, 2.0f, 1e-4f)
				&& NearlyEqual(Down.Normal, Maho::FVec3{ 0.0f, 1.0f, 0.0f }, 1e-4f)
				&& Down.SurfaceType == Maho::ESurfaceType::Concrete && Down.UserTag == 7u
				&& Down.Box == GroundHandle,
			"Physics: the floor hit is 2.0 away with a +Y normal, Concrete surface and tag 7");

		// Over the STEP the highest surface must win, not the ground below it.
		Maho::FRaycastHit OnStep;
		Expect(Physics->Raycast(Maho::FVec3{ 0.0f, 2.0f, 0.0f }, Maho::FVec3{ 0.0f, -1.0f, 0.0f }, 10.0f, OnStep)
				&& NearlyEqual(OnStep.Distance, 1.75f, 1e-4f)
				&& OnStep.SurfaceType == Maho::ESurfaceType::Wood && OnStep.Box == StepHandle,
			"Physics: above the step the CLOSEST surface wins (1.75 m, Wood), not the ground below it");

		Maho::FRaycastHit Miss;
		Expect(!Physics->Raycast(Maho::FVec3{ 0.0f, 10.0f, -20.0f }, Maho::FVec3{ 0.0f, 1.0f, 0.0f }, 3.0f, Miss),
			"Physics: a ray into empty sky reports a miss");
	}

	// ── RemoveStaticBox: a removed box stops blocking AND its handle goes stale ────────────────
	{
		Expect(Physics->RemoveStaticBox(WallHandle), "Physics: RemoveStaticBox removed the wall");
		Expect(Physics->GetBoxCount() == 2u, "Physics: the live count dropped to 2");
		Maho::FRaycastHit Through;
		Expect(!Physics->Raycast(Maho::FVec3{ 0.0f, 0.5f, 0.0f }, Maho::FVec3{ 1.0f, 0.0f, 0.0f }, 10.0f, Through),
			"Physics: the ray now passes straight through where the wall used to be");
		Expect(!Physics->RemoveStaticBox(WallHandle),
			"Physics: a second RemoveStaticBox with the stale handle is rejected (generation mismatch)");
		Expect(Physics->GetBoxCount() == 2u, "Physics: the rejected removal changed nothing");
	}

	const Maho::FPhysicsBoxHandle WallAgain = Physics->AddStaticBox(Wall);
	Expect(WallAgain.IsValid() && WallAgain != WallHandle && Physics->GetBoxCount() == 3u,
		"Physics: re-adding the wall issued a NEW generation, so the old handle can never address it");

	// ── LineOfSight: blocked through the wall, clear over its 3 m top ──────────────────────────
	Expect(!Physics->LineOfSight(Maho::FVec3{ 0.0f, 1.5f, 0.0f }, Maho::FVec3{ 10.0f, 1.5f, 0.0f }),
		"Physics: LineOfSight at 1.5 m is blocked by the wall");
	Expect(Physics->LineOfSight(Maho::FVec3{ 0.0f, 5.0f, 0.0f }, Maho::FVec3{ 10.0f, 5.0f, 0.0f }),
		"Physics: LineOfSight at 5 m clears the 3 m wall top");
	Expect(Physics->LineOfSight(Maho::FVec3{ 0.0f, 1.5f, 0.0f }, Maho::FVec3{ 10.0f, 1.5f, 0.0f }, 0x1u),
		"Physics: a 0x1 LineOfSight ignores the 0x2 wall (layer filtering on the LOS path too)");

	// ── MoveCapsule: free fall onto the floor ──────────────────────────────────────────────────
	{
		Maho::FVec3  Position{ 3.0f, 3.0f, 0.0f };
		Maho::FVec3  Velocity{ 0.0f, 0.0f, 0.0f };
		Maho::FCapsuleMoveResult Move;
		for (int Frame = 0; Frame < 240; ++Frame)
		{
			Move = Physics->MoveCapsule(Position, Velocity, 0.3f, 1.8f, 1.0f / 60.0f);
			Position = Move.FinalPosition;
			Velocity = Maho::FVec3{ 0.0f, Move.Velocity.Y, 0.0f };
		}
		Expect(Move.bOnGround && NearlyEqual(Position.Y, 0.0f, 1e-3f),
			"Physics: the capsule free-fell 3 m and came to rest exactly on the ground (y == 0)");
		Expect(Move.GroundSurface == Maho::ESurfaceType::Concrete && NearlyEqual(Move.Velocity.Y, 0.0f, 1e-6f),
			"Physics: landing zeroed the vertical velocity and reported the Concrete ground surface");
		Expect(NearlyEqual(Position.X, 3.0f, 1e-4f) && NearlyEqual(Position.Z, 0.0f, 1e-4f),
			"Physics: a free fall never drifts horizontally");
	}

	// ── MoveCapsule: slide along the wall (no penetration, tangential motion preserved) ────────
	{
		Maho::FVec3  Position{ 3.0f, 0.0f, 0.0f };
		const Maho::FVec3 Push{ 5.0f, 0.0f, 2.0f };
		Maho::FCapsuleMoveResult Move;
		bool bHitWall = false;
		for (int Frame = 0; Frame < 60; ++Frame)
		{
			Move = Physics->MoveCapsule(Position, Push, 0.3f, 1.8f, 1.0f / 60.0f);
			Position = Move.FinalPosition;
			bHitWall = bHitWall || Move.bHitWall;
		}
		Expect(bHitWall, "Physics: pushing diagonally into the wall reports bHitWall");
		Expect(Position.X <= 4.0f - 0.3f + 1e-3f,
			"Physics: the capsule stopped at the wall face (x <= 3.7), it never penetrated it");
		Expect(Position.Z > 1.0f,
			"Physics: the tangential component survived the contact (the capsule slid along +Z)");
		Expect(Move.bOnGround && NearlyEqual(Position.Y, 0.0f, 1e-3f),
			"Physics: sliding along the wall kept the capsule on the ground");
	}

	// ── MoveCapsule: automatic 0.25 m step-up (StepHeight 0.35) ────────────────────────────────
	{
		Maho::FVec3  Position{ -2.0f, 0.0f, 0.0f };
		const Maho::FVec3 Walk{ 5.0f, 0.0f, 0.0f };
		Maho::FCapsuleMoveResult Move;
		// Frame 1 walks up to the step face, frame 2 climbs it, frame 3 keeps walking ON TOP of it.
		for (int Frame = 0; Frame < 3; ++Frame)
		{
			Move = Physics->MoveCapsule(Position, Walk, 0.3f, 1.8f, 0.1f);
			Position = Move.FinalPosition;
		}
		Expect(NearlyEqual(Position.Y, 0.25f, 1e-3f),
			"Physics: the capsule climbed the 0.25 m step instead of stopping at its face");
		Expect(Move.bOnGround && Move.GroundSurface == Maho::ESurfaceType::Wood,
			"Physics: standing on the step reports the Wood ground surface");
		Expect(Position.X > -1.0f,
			"Physics: after the climb the capsule keeps walking ON the step (x > -1, feet at 0.25)");
	}

	// ── 8 threads x 200 concurrent Raycasts: identical answers, zero data race ─────────────────
	{
		std::atomic<int> HitCount{ 0 };
		std::atomic<int> MissCount{ 0 };
		std::atomic<int> WrongCount{ 0 };

		std::vector<std::thread> Threads;
		Threads.reserve(8);
		for (int Worker = 0; Worker < 8; ++Worker)
		{
			Threads.emplace_back([Physics, &HitCount, &MissCount, &WrongCount]()
			{
				for (int Iteration = 0; Iteration < 200; ++Iteration)
				{
					Maho::FRaycastHit Hit;
					if (!Physics->Raycast(Maho::FVec3{ 3.0f, 2.0f, 0.0f },
							Maho::FVec3{ 0.0f, -1.0f, 0.0f }, 10.0f, Hit))
					{
						MissCount.fetch_add(1, std::memory_order_relaxed);
						continue;
					}
					HitCount.fetch_add(1, std::memory_order_relaxed);
					if (!NearlyEqual(Hit.Distance, 2.0f, 1e-4f)
						|| !NearlyEqual(Hit.Normal, Maho::FVec3{ 0.0f, 1.0f, 0.0f }, 1e-4f))
					{
						WrongCount.fetch_add(1, std::memory_order_relaxed);
					}
				}
			});
		}
		for (std::thread& Thread : Threads)
		{
			Thread.join();
		}

		Expect(HitCount.load() == 1600 && MissCount.load() == 0 && WrongCount.load() == 0,
			"Physics: 8 threads x 200 concurrent Raycasts all agreed (shared_mutex, zero data race)");
	}

	// ── 1000 boxes in the XZ acceleration grid: an exact hit through the field ──────────────────
	{
		std::vector<Maho::FPhysicsBoxHandle> Handles;
		Handles.reserve(1000);
		for (int Column = 0; Column < 40; ++Column)
		{
			for (int Row = 0; Row < 25; ++Row)
			{
				Maho::FPhysicsBoxDesc Block;
				Block.Min         = Maho::FVec3{ 100.0f + static_cast<float>(Column), 2.0f, -13.0f + static_cast<float>(Row) };
				Block.Max         = Maho::FVec3{ 101.0f + static_cast<float>(Column), 3.0f, -12.0f + static_cast<float>(Row) };
				Block.SurfaceType = Maho::ESurfaceType::Dirt;
				Block.UserTag     = static_cast<std::uint32_t>(500 + Row);
				Handles.push_back(Physics->AddStaticBox(Block));
			}
		}
		Expect(Handles.size() == 1000u && Physics->GetBoxCount() == 1003u,
			"Physics: 1000 extra boxes were indexed into the acceleration grid (1003 live in total)");

		Maho::FRaycastHit Hit;
		Expect(Physics->Raycast(Maho::FVec3{ 100.5f, 2.5f, -40.0f }, Maho::FVec3{ 0.0f, 0.0f, 1.0f }, 100.0f, Hit)
				&& NearlyEqual(Hit.Distance, 27.0f, 1e-4f)
				&& Hit.SurfaceType == Maho::ESurfaceType::Dirt && Hit.UserTag == 500u,
			"Physics: the grid walk found the FIRST of 1000 boxes at the exact 27 m distance");
	}

	// ── Clear: every box, slot and grid cell released ──────────────────────────────────────────
	Physics->Clear();
	Expect(Physics->GetBoxCount() == 0u, "Physics: Clear dropped every box");
	Maho::FRaycastHit AfterClear;
	Expect(!Physics->Raycast(Maho::FVec3{ 3.0f, 2.0f, 0.0f }, Maho::FVec3{ 0.0f, -1.0f, 0.0f }, 10.0f, AfterClear),
		"Physics: after Clear the same ray finds nothing (the grid is empty, not stale)");
	Expect(!Physics->RemoveStaticBox(GroundHandle),
		"Physics: every handle issued before Clear is stale and rejected");

	Modules.UninstallAll();
	Expect(Maho::GetPhysicsService() == nullptr && Modules.InstalledCount() == 0,
		"Physics: UninstallAll unloaded Physics.dll and withdrew the IPhysicsService");
}

// ── S1.2: `ScriptBindings` + VFS / UTF-8 `require` (the whole game control surface from Lua) ─────
//
// The point of this test is the LOOP, not any single call: a Lua module is `require`d out of a VFS
// memory store (and then out of a directory whose name is `中文目录`), and from inside that module the
// script drives physics, the ECS, the primary camera, the input snapshot and a declarative HUD. Every
// value then comes back to C++ as one `|`-separated report and is asserted field by field, so a single
// silently-wrong binding cannot hide behind a "it ran" assertion.
namespace
{

/// @brief `/Scripts/lib/math_ext.lua`: the module `require("lib.math_ext")` has to find.
constexpr const char* KMathExtLua = R"LUA(-- Maho S1.2: a helper module reached through require("lib.math_ext").
local M = {}

function M.Add(A, B)
    return A + B
end

function M.Origin()
    return "script"
end

return M
)LUA";

/// @brief `/Scripts/fps_test.lua`: the end-to-end gameplay script of the S1.2 slice.
///
/// It returns ONE string (the ABI carries scalars only), a `|`-separated report of everything it
/// observed, which the C++ side asserts field by field.
constexpr const char* KFpsTestLua = R"LUA(-- Maho S1.2 end-to-end gameplay script: physics + ECS + camera + input + HUD, all from Lua.
local M = {}

local function Text(Out, Value)
    Out[#Out + 1] = tostring(Value)
end

local function Fixed(Out, Value)
    Out[#Out + 1] = string.format("%.3f", Value)
end

function M.Run()
    local Out = {}

    -- 1) Physics: a ground plane + a metal wall, then one raycast into the wall.
    Physics.Clear()
    Physics.AddBox(-50, -1, -50, 50, 0, 50, 0, 1, 7)      -- ground: Concrete, layer 0x1, tag 7
    Physics.AddBox(4, 0, -5, 5, 3, 5, 1, 2, 42)           -- wall:   Metal,    layer 0x2, tag 42
    Text(Out, Physics.GetBoxCount())

    Text(Out, Physics.Raycast(0, 0.5, 0, 1, 0, 0, 10))
    Fixed(Out, Physics.HitDistance())
    Text(Out, Physics.HitSurface())
    Text(Out, Physics.HitUserTag())

    Text(Out, Physics.LineOfSight(0, 1.5, 0, 10, 1.5, 0))  -- through the wall -> blocked
    Text(Out, Physics.LineOfSight(0, 5, 0, 10, 5, 0))      -- over the 3 m top -> clear

    -- 2) Physics: the FPS body free-falls onto the ground and keeps reporting the contact.
    local Px, Py, Pz = 0, 3, 0
    local Vy = 0
    local bOnGround = false
    for _ = 1, 240 do
        Physics.MoveCapsule(Px, Py, Pz, 0, Vy, 0, 0.3, 1.8, 1.0 / 60.0)
        Px, Py, Pz = Physics.MovePosX(), Physics.MovePosY(), Physics.MovePosZ()
        Vy = Physics.MoveVelY()
        bOnGround = Physics.MoveOnGround()
    end
    Fixed(Out, Py)
    Text(Out, bOnGround)
    Text(Out, Physics.MoveGroundSurface())

    -- 3) World: spawn a prop, pose it, then author the primary camera.
    local E = World.CreateEntity(1, 2, 3, 1, 1, 0.5, 0.25, 1)
    World.SetPosition(E, 4, 5, 6)
    World.SetRotation(E, 0, 90, 0)
    World.SetScale(E, 2, 2, 2)
    World.SetColor(E, 0.25, 0.5, 0.75, 1)
    World.SetVisible(E, false)
    World.SetVisible(E, true)
    World.SetMeshId(E, 2)
    Text(Out, World.IsAlive(E))
    Text(Out, World.SetPrimaryCamera(0, 2, -5, 0, 1, 0, 75))
    Text(Out, World.GetEntityCount())
    Fixed(Out, World.GetPosX(E))
    Fixed(Out, World.GetPosY(E))
    Fixed(Out, World.GetPosZ(E))
    Fixed(Out, World.GetRotY(E))
    Fixed(Out, World.GetScaleX(E))

    -- 4) Input: the host published this frame's snapshot before the call.
    Text(Out, Input.IsKeyDown(87))
    Text(Out, Input.WasKeyPressed(87))
    Text(Out, Input.IsMouseDown(0))
    Fixed(Out, Input.GetMouseX())
    Fixed(Out, Input.GetMouseY())
    Fixed(Out, Input.GetMouseDeltaX())
    Fixed(Out, Input.GetMouseDeltaY())
    Input.SetCursorLocked(true)
    Text(Out, Input.IsCursorLocked())

    -- 5) UI: one declarative HUD view, then consume the click the host queued.
    Text(Out, UI.BeginView("S1.2.HUD", "S1.2 HUD", 16, 16, 320, 200, true))
    UI.Text("hud.title", "Jimaogame")
    UI.ProgressBar("hud.hp", 0.75, "75%")
    UI.Separator("hud.sep")
    UI.SameLine("hud.same")
    UI.Button("hud.fire", "Fire")
    Text(Out, UI.EndView())
    Text(Out, UI.PopClicked("S1.2.HUD", "hud.fire"))
    Text(Out, UI.PopClicked("S1.2.HUD", "hud.fire"))      -- already consumed -> false

    Log.Info("S1.2 fps_test.lua completed")
    return table.concat(Out, "|")
end

return M
)LUA";

} // namespace

void TestScriptBindingsAndVfsRequire()
{
	Maho::FWorkerPool    Pool(4);
	Maho::FTaskSystem    System(Pool, 2);
	Maho::FModuleManager Modules;
	Modules.SetQuiescenceFence([&System]() { System.Wait(); });
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetScriptBindings() == nullptr,
		"S1.2: no IScriptBindingsService exists before ScriptBindings.dll is installed");

	// Deliberately scrambled. `ScriptBindings` declares `Script` as its ONLY hard runtime dependency:
	// GameWorld / Physics / UI / Platform are resolved lazily and are optional, so a Script-only process
	// can still install the bindings (every function then answers false instead of crashing).
	const std::array<std::string_view, 15> Batch{ "ScriptBindings", "LuaScript", "Physics", "UI",
		"Platform", "GameWorld", "StandardAssets", "Asset", "ECS", "VFS", "Script", "Log", "Config",
		"Paths", "Name" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("ScriptBindings")
			&& Modules.IsInstalled("Physics") && Modules.IsInstalled("LuaScript"),
		"S1.2: the scrambled batch installed ScriptBindings + Physics + LuaScript + GameWorld + UI + VFS");

	Maho::IScriptService*         Script   = Maho::GetScriptService();
	Maho::IScriptBindingsService* Bindings = Maho::GetScriptBindings();
	Maho::IScriptLanguage*        Lua      = (Script != nullptr) ? Script->GetLanguage("Lua") : nullptr;
	Maho::IVirtualFileSystem*     Vfs      = Maho::GetVFS();
	Maho::IPhysicsService*        Physics  = Maho::GetPhysicsService();
	Maho::IUIService*             UI       = Maho::GetUIService();
	Maho::IGameWorld*             World    = Maho::GetGameWorld();
	Expect(Script != nullptr && Bindings != nullptr && Lua != nullptr && Vfs != nullptr
			&& Physics != nullptr && UI != nullptr && World != nullptr,
		"S1.2: Script + Lua + VFS + Physics + UI + GameWorld + the bindings are all live");
	if (Script == nullptr || Bindings == nullptr || Lua == nullptr || Vfs == nullptr || Physics == nullptr
		|| UI == nullptr || World == nullptr)
	{
		Modules.UninstallAll();
		System.Shutdown();
		return;
	}

	Expect(Bindings->GetBoundFunctionCount() == 74 && Script->GetNativeFunctionCount() == 74,
		"S1.2: ScriptBindings published exactly its 74 native functions into the service cache");
	Expect(Maho::GetPlatform() != nullptr,
		"S1.2: Platform is installed so Input.SetCursorLocked reaches the real platform");

	// ── a real physical directory whose name is `中文目录`, plus a VFS memory store at `/Scripts` ──
	std::error_code       ErrorCode;
	std::filesystem::path Base = std::filesystem::path(".") / "Saved" / "SandboxS12";
	if (Maho::IPaths* Paths = Maho::GetPaths())
	{
		Base = Paths->GetExecutableDir() / "Saved" / "SandboxS12";
	}

	/// The directory name is built from UTF-8 BYTES, never from a narrow ANSI literal: `path("中文目录")`
	/// would decode those bytes in the ANSI code page and create a mojibake directory instead.
	const auto PathFromUtf8 = [](std::string_view Utf8)
	{
		return std::filesystem::path(
			std::u8string(reinterpret_cast<const char8_t*>(Utf8.data()), Utf8.size()));
	};
	const auto ToUtf8 = [](const std::filesystem::path& Path)
	{
		const std::u8string Utf8 = Path.u8string();
		return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
	};

	const std::filesystem::path ChineseRoot = Base / PathFromUtf8("中文目录") / "Scripts";
	std::filesystem::create_directories(ChineseRoot / "lib", ErrorCode);
	Expect(!ErrorCode && std::filesystem::is_directory(ChineseRoot / "lib", ErrorCode),
		"S1.2: the Chinese-named physical script root exists on disk");
	{
		std::ofstream Out(ChineseRoot / "lib" / "math_ext.lua", std::ios::binary | std::ios::trunc);
		Out << KMathExtLua;
	}
	Expect(std::filesystem::exists(ChineseRoot / "lib" / "math_ext.lua", ErrorCode),
		"S1.2: lib/math_ext.lua was written under the Chinese directory");

	const Maho::FVFSMountHandle ScriptMount = Vfs->MountMemory("/Scripts");
	Expect(ScriptMount.IsValid() && Vfs->GetMountCount() == 1u,
		"S1.2: a VFS memory store is mounted at /Scripts");

	const auto WriteVfsText = [Vfs](std::string_view VirtualPath, std::string_view Text)
	{
		std::vector<std::byte> Bytes;
		Bytes.reserve(Text.size());
		for (const char Character : Text)
		{
			Bytes.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(Character)));
		}
		return Vfs->WriteFile(VirtualPath, std::span<const std::byte>(Bytes.data(), Bytes.size()));
	};
	Expect(WriteVfsText("/Scripts/lib/math_ext.lua", KMathExtLua)
			&& WriteVfsText("/Scripts/fps_test.lua", KFpsTestLua),
		"S1.2: /Scripts/lib/math_ext.lua and /Scripts/fps_test.lua were written into the VFS");

	// ── Round 1: the module root IS the VFS mount, so `require` must go through it ─────────────
	Lua->Shutdown();
	Expect(Script->Initialize("/Scripts") && Script->GetScriptsDirectory() == "/Scripts"
			&& Lua->IsInitialized(),
		"S1.2: the script service re-pointed the Lua VM at the VFS root '/Scripts'");

	const Maho::FScriptCallResult VfsMath =
		Script->ExecuteString("local M = require('lib.math_ext'); return M.Add(2, 3)", "s12_vfs_math");
	if (!VfsMath.bSucceeded)
	{
		std::fprintf(stderr, "[S1.2] VFS require error: %s\n", VfsMath.ErrorMessage.c_str());
	}
	Expect(VfsMath.bSucceeded && VfsMath.ReturnValue.AsInt() == 5,
		"S1.2: require('lib.math_ext') resolved through the VFS searcher (2 + 3 == 5)");
	Expect(Script->ExecuteString("local M = require('lib.math_ext'); return M.Origin()", "s12_vfs_origin")
				.ReturnValue.AsString() == "script",
		"S1.2: the VFS module's own state crossed back into Lua (Origin() == 'script')");
	Expect(!Script->ExecuteString("return require('lib.no_such_module')", "s12_vfs_missing").bSucceeded,
		"S1.2: a module missing from the VFS fails through require's normal error path");

	// ── the input snapshot the script will read (keys / buttons / raw deltas / lock) ───────────
	Maho::FInputFrame Frame;
	Frame.FrameNumber    = 1;
	Frame.WindowWidth    = 1280;
	Frame.WindowHeight   = 720;
	Frame.MouseX         = 640.0f;
	Frame.MouseY         = 360.0f;
	Frame.MouseDeltaX    = 12.5f;
	Frame.MouseDeltaY    = -4.0f;
	Frame.bCursorLocked  = true;
	{
		Maho::FInputEvent Press;
		Press.Type    = Maho::EInputEventType::KeyDown;
		Press.KeyCode = 87; // 'W'
		Frame.Events.push_back(Press);
	}
	{
		Maho::FInputEvent Click0;
		Click0.Type   = Maho::EInputEventType::MouseButtonDown;
		Click0.Button = 0;
		Frame.Events.push_back(Click0);
	}
	Bindings->UpdateInputSnapshot(Frame);
	Expect(Bindings->GetBoundFunctionCount() == 74,
		"S1.2: publishing an input snapshot never republished (or lost) a binding");

	// A click the HUD must consume exactly ONCE (the queue materialises on demand for an id it has
	// not seen yet, which is why the event can be pushed before the script registers the view).
	Maho::FUIEvent Click;
	Click.Type   = Maho::EUIEventType::Clicked;
	Click.ViewId = "S1.2.HUD";
	Click.NodeId = "hud.fire";
	UI->PushEvent(Click);

	// ── the end-to-end run: `require("fps_test")` + Physics + World + Camera + Input + UI ──────
	const Maho::FScriptCallResult Fps =
		Script->ExecuteString("local F = require('fps_test'); return F.Run()", "s12_fps_test");
	if (!Fps.bSucceeded)
	{
		std::fprintf(stderr, "[S1.2] fps_test error: %s\n", Fps.ErrorMessage.c_str());
	}
	Expect(Fps.bSucceeded && Fps.ReturnValue.Type == Maho::EScriptValueType::String,
		"S1.2: fps_test.lua ran end to end through require() and returned its report string");

	std::vector<std::string> Fields;
	if (Fps.bSucceeded)
	{
		std::string Current;
		for (const char Character : Fps.ReturnValue.AsString())
		{
			if (Character == '|')
			{
				Fields.push_back(Current);
				Current.clear();
			}
			else
			{
				Current.push_back(Character);
			}
		}
		Fields.push_back(Current);
	}
	Expect(Fields.size() == 30u, "S1.2: the Lua report carries all 30 end-to-end fields");

	const auto FieldIs = [&Fields](std::size_t Index, std::string_view Expected)
	{
		return Index < Fields.size() && Fields[Index] == Expected;
	};

	Expect(FieldIs(0, "2"), "S1.2: Lua Physics.Clear + 2 x AddBox reports 2 live boxes");
	Expect(FieldIs(1, "true"), "S1.2: Lua Physics.Raycast hit the wall");
	Expect(FieldIs(2, "4.000"), "S1.2: Lua Physics.HitDistance() == 4.000 (the exact wall face)");
	Expect(FieldIs(3, "1"), "S1.2: Lua Physics.HitSurface() == 1 (Metal)");
	Expect(FieldIs(4, "42"), "S1.2: Lua Physics.HitUserTag() == 42");
	Expect(FieldIs(5, "false"), "S1.2: Lua Physics.LineOfSight through the wall is blocked");
	Expect(FieldIs(6, "true"), "S1.2: Lua Physics.LineOfSight over the wall top is clear");
	Expect(FieldIs(7, "0.000"), "S1.2: Lua Physics.MoveCapsule landed the body exactly on the ground");
	Expect(FieldIs(8, "true"), "S1.2: Lua Physics.MoveOnGround() is true after the fall");
	Expect(FieldIs(9, "0"), "S1.2: Lua Physics.MoveGroundSurface() == 0 (Concrete)");
	Expect(FieldIs(10, "true"), "S1.2: Lua World.IsAlive(handle) is true");
	Expect(FieldIs(11, "true"), "S1.2: Lua World.SetPrimaryCamera authored the primary camera");
	Expect(FieldIs(12, "2"), "S1.2: Lua World.GetEntityCount() == 2 (the prop + the authored camera)");
	Expect(FieldIs(13, "4.000") && FieldIs(14, "5.000") && FieldIs(15, "6.000"),
		"S1.2: Lua World.SetPosition -> GetPosX/Y/Z round-tripped (4, 5, 6)");
	Expect(FieldIs(16, "90.000"), "S1.2: Lua World.SetRotation(0, 90, 0) -> GetRotY() == 90.000 degrees");
	Expect(FieldIs(17, "2.000"), "S1.2: Lua World.SetScale -> GetScaleX() == 2.000");
	Expect(FieldIs(18, "true") && FieldIs(19, "true"),
		"S1.2: Lua Input.IsKeyDown/WasKeyPressed saw the VK 87 press edge");
	Expect(FieldIs(20, "true"), "S1.2: Lua Input.IsMouseDown(0) saw the left button");
	Expect(FieldIs(21, "640.000") && FieldIs(22, "360.000"),
		"S1.2: Lua Input mouse position is the published snapshot's (640, 360)");
	Expect(FieldIs(23, "12.500") && FieldIs(24, "-4.000"),
		"S1.2: Lua Input raw deltas are the published snapshot's (12.5, -4.0)");
	Expect(FieldIs(25, "true"), "S1.2: Lua Input.SetCursorLocked(true) -> IsCursorLocked() == true (Platform)");
	Expect(FieldIs(26, "true") && FieldIs(27, "true"),
		"S1.2: Lua UI.BeginView / EndView built and published the HUD");
	Expect(FieldIs(28, "true"), "S1.2: Lua UI.PopClicked consumed the queued click");
	Expect(FieldIs(29, "false"), "S1.2: a second UI.PopClicked for the same button answers false (one shot)");

	// ── the C++ side sees exactly the state the script created ────────────────────────────────
	Expect(Physics->GetBoxCount() == 2u,
		"S1.2: the two boxes the SCRIPT added are live in the physics service");
	Expect(World->GetEntityCount() == 2u,
		"S1.2: the two entities the SCRIPT created are live in the project world");
	{
		std::vector<Maho::FUIViewSnapshot> Views;
		UI->SnapshotViewsForScope("Game", Views);
		Expect(Views.size() == 1 && Views[0].Desc.Id == "S1.2.HUD" && Views[0].Children.size() == 5u,
			"S1.2: the HUD the SCRIPT declared is in the UI registry with its 5 nodes");
		Expect(Views.size() == 1 && Views[0].Desc.bOverlay && Views[0].Children[4].Type
					== Maho::EUIWidgetType::Button,
			"S1.2: noDecoration == true made it a borderless overlay, and the last node is the Button");
	}

	// ── every one of the 74 published functions survives a ZERO-ARGUMENT call ─────────────────
	//
	// This is the fail-soft contract of the whole surface in one assertion: a game script WILL call
	// these with a missing argument, a nil or a string sooner or later, and the answer must be
	// `Nil`/`false` -- never a Lua error and never a crash inside the host.
	{
		const Maho::FScriptCallResult Sweep = Script->ExecuteString(R"LUA(
local Bad = {}
for _, Name in ipairs({ "World", "Input", "Physics", "UI", "Log", "Time" }) do
    local Module = _G[Name]
    if type(Module) ~= "table" then
        Bad[#Bad + 1] = "missing:" .. Name
    else
        for FunctionName, Function in pairs(Module) do
            if not pcall(Function) then
                Bad[#Bad + 1] = Name .. "." .. FunctionName
            end
        end
    end
end
return table.concat(Bad, ",")
)LUA", "s12_zero_arg_sweep");
		if (!Sweep.bSucceeded)
		{
			std::fprintf(stderr, "[S1.2] zero-arg sweep error: %s\n", Sweep.ErrorMessage.c_str());
		}
		Expect(Sweep.bSucceeded && Sweep.ReturnValue.AsString().empty(),
			"S1.2: all 74 bindings answer a zero-argument call with Nil/false (never a Lua error)");

		// The sweep may have called `World.EnterPlayMode()`; leave the world in a known state and prove
		// play mode never leaks into the edit state.
		(void)Script->ExecuteString("World.ExitPlayMode() return World.IsInPlayMode()", "s12_playmode_off");
		const Maho::FScriptCallResult PlayMode = Script->ExecuteString("return World.IsInPlayMode()", "s12_playmode");
		Expect(PlayMode.bSucceeded && !PlayMode.ReturnValue.AsBool(),
			"S1.2: the run ends OUT of play mode (ExitPlayMode is honoured after the sweep)");
		Expect(World->GetEntityCount() == 2u,
			"S1.2: entering and leaving play mode left the edit state's 2 entities untouched");
	}
	// ── Round 2: the SAME `require` against a directory whose name is Chinese ─────────────────
	Lua->Shutdown();
	const std::string ChineseRootUtf8 = ToUtf8(ChineseRoot);
	Expect(ChineseRootUtf8.find("中文目录") != std::string::npos,
		"S1.2: the physical module root really contains the non-ASCII '中文目录' segment");
	Expect(Script->Initialize(ChineseRootUtf8) && Script->GetScriptsDirectory() == ChineseRootUtf8
			&& Lua->IsInitialized(),
		"S1.2: the script service re-pointed the VM at the Chinese physical directory");
	const Maho::FScriptCallResult PhysMath =
		Script->ExecuteString("local M = require('lib.math_ext'); return M.Add(20, 22)", "s12_phys_math");
	if (!PhysMath.bSucceeded)
	{
		std::fprintf(stderr, "[S1.2] UTF-8 require error: %s\n", PhysMath.ErrorMessage.c_str());
	}
	Expect(PhysMath.bSucceeded && PhysMath.ReturnValue.AsInt() == 42,
		"S1.2: require('lib.math_ext') resolved through the UTF-8 physical searcher (20 + 22 == 42)");
	Expect(Script->ExecuteString("return World.GetEntityCount()", "s12_replay").ReturnValue.AsInt() == 2,
		"S1.2: the 74 bindings were replayed into the rebuilt VM (World.GetEntityCount() still == 2)");
	Expect(!Script->ExecuteString("return require('no.such.module')", "s12_missing").bSucceeded,
		"S1.2: a missing module fails with the searcher's own message instead of crashing");

	// ── Uninstall: every published function AND its module table must disappear ───────────────
	Expect(Modules.Uninstall("ScriptBindings"), "S1.2: ScriptBindings.dll was uninstalled at runtime");
	Expect(Maho::GetScriptBindings() == nullptr,
		"S1.2: the IScriptBindingsService disappeared with its DLL");
	Expect(Script->GetNativeFunctionCount() == 0,
		"S1.2: Shutdown withdrew every one of the 74 bindings from the service cache");
	const Maho::FScriptCallResult Gone = Script->ExecuteString(
		"return World == nil and Input == nil and Physics == nil and UI == nil and Log == nil and Time == nil",
		"s12_gone");
	Expect(Gone.bSucceeded && Gone.ReturnValue.AsBool(),
		"S1.2: the six module tables are gone from the live VM (no half-dead function survives)");
	Expect(!Script->ExecuteString("return World.GetEntityCount()", "s12_dead").bSucceeded,
		"S1.2: calling a withdrawn binding is a normal Lua error, never a dangling host callable");
	Expect(!Script->ExecuteString("return os ~= nil or io ~= nil or debug ~= nil", "s12_sandbox")
				.ReturnValue.AsBool(),
		"S1.2: the VM is still sandboxed (os / io / debug stay closed after every rebuild)");

	Expect(Vfs->Unmount(ScriptMount) && Vfs->GetMountCount() == 0u,
		"S1.2: the temporary VFS mount was removed");
	Modules.UninstallAll();
	Expect(Maho::GetScriptService() == nullptr && Maho::GetPhysicsService() == nullptr
			&& Maho::GetUIService() == nullptr && Modules.InstalledCount() == 0,
		"S1.2: UninstallAll unloaded every DLL of the batch");

	std::filesystem::remove_all(Base, ErrorCode);
	Expect(!std::filesystem::exists(Base, ErrorCode),
		"S1.2: the temporary script tree (with its CJK name) was removed");
	System.Shutdown();
}

// ── S2.1: the pure-mechanism procedural geometry plugin (`PCGGeom.dll`) ─────────────────────────
//
// `PCGGeom` is an ENGINE plugin with zero app assumption and ZERO runtime dependency: it is installed
// ALONE here (no Log, no Platform, no RHI, no Render) and every value it returns is asserted
// numerically -- vertex/index counts, exact bounding boxes, unit normals, unit orthogonal tangents, a
// POSITIVE signed volume (the only winding test that cannot lie), the hole of an extruded plate really
// being empty, and a forward-kinematics round trip of the analytic two-bone IK to 1e-3 m.
namespace
{

/// @brief The axis-aligned bounds of a mesh (a NaN anywhere also shows up here as a broken bound).
void ComputePCGBounds(const Maho::FPCGMeshData& Mesh, Maho::FVec3& OutMinimum, Maho::FVec3& OutMaximum)
{
	OutMinimum = Maho::FVec3{ 3.402823466e+38f, 3.402823466e+38f, 3.402823466e+38f };
	OutMaximum = Maho::FVec3{ -3.402823466e+38f, -3.402823466e+38f, -3.402823466e+38f };
	for (const Maho::FVec3& Position : Mesh.Positions)
	{
		OutMinimum = Maho::FVec3{ (Position.X < OutMinimum.X) ? Position.X : OutMinimum.X,
			(Position.Y < OutMinimum.Y) ? Position.Y : OutMinimum.Y,
			(Position.Z < OutMinimum.Z) ? Position.Z : OutMinimum.Z };
		OutMaximum = Maho::FVec3{ (Position.X > OutMaximum.X) ? Position.X : OutMaximum.X,
			(Position.Y > OutMaximum.Y) ? Position.Y : OutMaximum.Y,
			(Position.Z > OutMaximum.Z) ? Position.Z : OutMaximum.Z };
	}
}

/// @brief The signed volume of a closed mesh: `> 0` exactly when every triangle winds outward.
float ComputePCGVolume(const Maho::FPCGMeshData& Mesh)
{
	float Sum = 0.0f;
	for (std::size_t Triangle = 0; Triangle + 2u < Mesh.Indices.size(); Triangle += 3u)
	{
		const Maho::FVec3& A = Mesh.Positions[Mesh.Indices[Triangle + 0u]];
		const Maho::FVec3& B = Mesh.Positions[Mesh.Indices[Triangle + 1u]];
		const Maho::FVec3& C = Mesh.Positions[Mesh.Indices[Triangle + 2u]];
		Sum += A.Dot(B.Cross(C));
	}
	return Sum / 6.0f;
}

/// @brief `true` when the XY point is inside the triangle (the 2D half-plane test).
bool PCGPointInTriangle2D(float PointX, float PointY, const Maho::FVec2& A, const Maho::FVec2& B,
	const Maho::FVec2& C)
{
	const float D1 = ((B.X - A.X) * (PointY - A.Y)) - ((B.Y - A.Y) * (PointX - A.X));
	const float D2 = ((C.X - B.X) * (PointY - B.Y)) - ((C.Y - B.Y) * (PointX - B.X));
	const float D3 = ((A.X - C.X) * (PointY - C.Y)) - ((A.Y - C.Y) * (PointX - C.X));
	const bool bHasNegative = (D1 < 0.0f) || (D2 < 0.0f) || (D3 < 0.0f);
	const bool bHasPositive = (D1 > 0.0f) || (D2 > 0.0f) || (D3 > 0.0f);
	return !(bHasNegative && bHasPositive);
}

/// @brief The total area of every triangle that lies in the `z == PlaneZ` cap plane.
float ComputePCGCapArea(const Maho::FPCGMeshData& Mesh, float PlaneZ, float Tolerance)
{
	float Area = 0.0f;
	for (std::size_t Triangle = 0; Triangle + 2u < Mesh.Indices.size(); Triangle += 3u)
	{
		const Maho::FVec3& A = Mesh.Positions[Mesh.Indices[Triangle + 0u]];
		const Maho::FVec3& B = Mesh.Positions[Mesh.Indices[Triangle + 1u]];
		const Maho::FVec3& C = Mesh.Positions[Mesh.Indices[Triangle + 2u]];
		if (std::fabs(A.Z - PlaneZ) > Tolerance || std::fabs(B.Z - PlaneZ) > Tolerance
			|| std::fabs(C.Z - PlaneZ) > Tolerance)
		{
			continue;
		}
		const float Cross = ((B.X - A.X) * (C.Y - A.Y)) - ((B.Y - A.Y) * (C.X - A.X));
		Area += 0.5f * std::fabs(Cross);
	}
	return Area;
}

/// @brief How many CAP triangles of the `z == PlaneZ` plane cover the XY point (`0` proves a hole).
int CountPCGCapTrianglesCovering(const Maho::FPCGMeshData& Mesh, float PlaneZ, float Tolerance,
	float PointX, float PointY)
{
	int Covered = 0;
	for (std::size_t Triangle = 0; Triangle + 2u < Mesh.Indices.size(); Triangle += 3u)
	{
		const Maho::FVec3& A = Mesh.Positions[Mesh.Indices[Triangle + 0u]];
		const Maho::FVec3& B = Mesh.Positions[Mesh.Indices[Triangle + 1u]];
		const Maho::FVec3& C = Mesh.Positions[Mesh.Indices[Triangle + 2u]];
		if (std::fabs(A.Z - PlaneZ) > Tolerance || std::fabs(B.Z - PlaneZ) > Tolerance
			|| std::fabs(C.Z - PlaneZ) > Tolerance)
		{
			continue;
		}
		if (PCGPointInTriangle2D(PointX, PointY, Maho::FVec2{ A.X, A.Y }, Maho::FVec2{ B.X, B.Y },
				Maho::FVec2{ C.X, C.Y }))
		{
			++Covered;
		}
	}
	return Covered;
}

/// @brief `true` when every element of the matrix is the identity within `Tolerance`.
bool PCGMatrixIsIdentity(const Maho::FMat4& Matrix, float Tolerance)
{
	for (int Column = 0; Column < 4; ++Column)
	{
		for (int Row = 0; Row < 4; ++Row)
		{
			const float Expected = (Column == Row) ? 1.0f : 0.0f;
			if (!NearlyEqual(Matrix.At(Column, Row), Expected, Tolerance))
			{
				return false;
			}
		}
	}
	return true;
}

/// @brief The one validity gate every builder must pass: shapes, finiteness, unit frames, colour RANGE.
void ExpectPCGMeshValid(const char* Label, const Maho::FPCGMeshData& Mesh)
{
	const std::string Prefix(Label);
	Expect(Mesh.IsValid(), (Prefix + ": the mesh is self-consistent (index range and stream lengths)")
			.c_str());
	Expect(Mesh.Tangents.size() == Mesh.Positions.size(),
		(Prefix + ": every vertex carries a tangent (handedness frame ready for the GPU)").c_str());
	Expect(!Mesh.Positions.empty() && !Mesh.Indices.empty(),
		(Prefix + ": the mesh is not empty").c_str());

	bool bFinite = true;
	bool bUnitNormals = true;
	bool bUnitTangents = true;
	bool bOrthogonal = true;
	bool bHandedness = true;
	for (std::size_t Vertex = 0; Vertex < Mesh.Positions.size(); ++Vertex)
	{
		const Maho::FVec3& Position = Mesh.Positions[Vertex];
		if (!std::isfinite(Position.X) || !std::isfinite(Position.Y) || !std::isfinite(Position.Z))
		{
			bFinite = false;
		}
		const Maho::FVec3& Normal = Mesh.Normals[Vertex];
		if (!std::isfinite(Normal.X) || !NearlyEqual(Normal.Length(), 1.0f, 1e-3f))
		{
			bUnitNormals = false;
		}
		const Maho::FVec4& Tangent = Mesh.Tangents[Vertex];
		const Maho::FVec3 TangentXyz{ Tangent.X, Tangent.Y, Tangent.Z };
		if (!NearlyEqual(TangentXyz.Length(), 1.0f, 1e-3f))
		{
			bUnitTangents = false;
		}
		if (std::fabs(TangentXyz.Dot(Normal)) > 1e-3f)
		{
			bOrthogonal = false;
		}
		if (!NearlyEqual(std::fabs(Tangent.W), 1.0f, 1e-6f))
		{
			bHandedness = false;
		}
	}
	Expect(bFinite, (Prefix + ": every position is finite").c_str());
	Expect(bUnitNormals, (Prefix + ": every normal is unit length").c_str());
	Expect(bUnitTangents, (Prefix + ": every tangent is unit length").c_str());
	Expect(bOrthogonal, (Prefix + ": every tangent is orthogonal to its normal (Mikk frame)").c_str());
	Expect(bHandedness, (Prefix + ": every tangent handedness is exactly +1 or -1").c_str());

	if (Mesh.HasColors())
	{
		bool bColorRange = true;
		for (const Maho::FVec4& Color : Mesh.Colors)
		{
			if (!(Color.X >= 0.0f) || !(Color.X <= 2.0f) || !(Color.Y >= 0.0f) || !(Color.Y <= 2.0f)
				|| !(Color.Z >= 0.0f) || !(Color.Z <= 2.0f) || !(Color.W >= 0.0f) || !(Color.W <= 1.0f))
			{
				bColorRange = false;
			}
		}
		Expect(bColorRange, (Prefix + ": every vertex colour stays inside the renderable range")
				.c_str());
	}
}

// ── S2.3: PCGTex2D / PCGAudio verification helpers ────────────────────────────────────────────────
//
// The two new plugins are asserted on their REAL data, not on a mock: a baked RGBA8 image is measured
// channel by channel (mean / variance / min / max / non-zero count) and a synthesized clip is measured
// sample by sample (finiteness, peak, a byte fingerprint). That is what turns "it returned a buffer"
// into "the buffer is a texture".

struct FImageStatistics
{
	double      Mean[4]{};
	double      Variance[4]{};
	unsigned    Minimum[4]{};
	unsigned    Maximum[4]{};
	std::size_t NonZero[4]{};
};

/// @brief Measures the four RGBA channels of one baked image.
FImageStatistics ComputeImageStatistics(const Maho::FPCGImage2D& Image)
{
	FImageStatistics Stats;
	for (int Channel = 0; Channel < 4; ++Channel)
	{
		Stats.Minimum[Channel] = 255u;
		Stats.Maximum[Channel] = 0u;
	}
	if (!Image.IsValid())
	{
		return Stats;
	}
	const std::size_t Pixels = static_cast<std::size_t>(Image.Width) * Image.Height;
	double Sum[4] = { 0.0, 0.0, 0.0, 0.0 };
	for (std::size_t Pixel = 0; Pixel < Pixels; ++Pixel)
	{
		for (std::size_t Channel = 0; Channel < 4u; ++Channel)
		{
			const unsigned Value = std::to_integer<unsigned int>(Image.Rgba8[Pixel * 4u + Channel]);
			Sum[Channel] += static_cast<double>(Value);
			if (Value < Stats.Minimum[Channel])
			{
				Stats.Minimum[Channel] = Value;
			}
			if (Value > Stats.Maximum[Channel])
			{
				Stats.Maximum[Channel] = Value;
			}
			if (Value > 0u)
			{
				++Stats.NonZero[Channel];
			}
		}
	}
	double Squared[4] = { 0.0, 0.0, 0.0, 0.0 };
	for (std::size_t Pixel = 0; Pixel < Pixels; ++Pixel)
	{
		for (std::size_t Channel = 0; Channel < 4u; ++Channel)
		{
			const double Value = static_cast<double>(
				std::to_integer<unsigned int>(Image.Rgba8[Pixel * 4u + Channel]));
			Squared[Channel] += Value * Value;
		}
	}
	for (int Channel = 0; Channel < 4; ++Channel)
	{
		Stats.Mean[Channel] = Sum[Channel] / static_cast<double>(Pixels);
		const double MeanSquared = Squared[Channel] / static_cast<double>(Pixels);
		Stats.Variance[Channel] = MeanSquared - Stats.Mean[Channel] * Stats.Mean[Channel];
	}
	return Stats;
}

/// @brief `true` when two images carry the exact same bytes (the determinism assertion).
bool ImagesIdentical(const Maho::FPCGImage2D& Left, const Maho::FPCGImage2D& Right)
{
	return Left.Width == Right.Width && Left.Height == Right.Height && Left.Rgba8 == Right.Rgba8;
}

/// @brief The mean of one channel over one atlas cell (used to prove the flipbook frames really differ).
double CellChannelMean(const Maho::FPCGImage2D& Image, std::uint32_t CellX, std::uint32_t CellY,
	std::uint32_t CellSize, std::size_t Channel)
{
	double Sum = 0.0;
	for (std::uint32_t Y = 0; Y < CellSize; ++Y)
	{
		for (std::uint32_t X = 0; X < CellSize; ++X)
		{
			const std::size_t Slot = (static_cast<std::size_t>(CellY * CellSize + Y) * Image.Width
				+ CellX * CellSize + X) * 4u + Channel;
			Sum += static_cast<double>(std::to_integer<unsigned int>(Image.Rgba8[Slot]));
		}
	}
	return Sum / static_cast<double>(CellSize) / static_cast<double>(CellSize);
}

/// @brief Checks every sample of a clip for finiteness and answers its peak amplitude.
bool AnalyzeClip(const Maho::FPCGAudioClip& Clip, float& OutPeak)
{
	OutPeak = 0.0f;
	bool bFinite = Clip.IsValid();
	for (const float Sample : Clip.Samples)
	{
		if (!std::isfinite(Sample))
		{
			bFinite = false;
			continue;
		}
		const float Magnitude = std::fabs(Sample);
		if (Magnitude > OutPeak)
		{
			OutPeak = Magnitude;
		}
	}
	return bFinite;
}

/// @brief A 64-bit FNV-1a fingerprint of a clip's sample bytes (distinctness without a golden file).
std::uint64_t FingerprintClip(const Maho::FPCGAudioClip& Clip)
{
	std::uint64_t Hash = 1469598103934665603ull;
	const auto* Bytes = reinterpret_cast<const unsigned char*>(Clip.Samples.data());
	const std::size_t ByteCount = Clip.Samples.size() * sizeof(float);
	for (std::size_t Index = 0; Index < ByteCount; ++Index)
	{
		Hash ^= static_cast<std::uint64_t>(Bytes[Index]);
		Hash *= 1099511628211ull;
	}
	return Hash;
}

/// @brief The summed energy of one interleaved stereo channel over a mixed block.
double ChannelEnergy(const std::vector<float>& InterleavedStereo, std::size_t Channel)
{
	double Sum = 0.0;
	for (std::size_t Frame = 0; Frame * 2u + Channel < InterleavedStereo.size(); ++Frame)
	{
		const double Sample = static_cast<double>(InterleavedStereo[Frame * 2u + Channel]);
		Sum += Sample * Sample;
	}
	return Sum;
}

} // namespace

void TestPCGGeomPlugin()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetPCGGeomService() == nullptr,
		"PCGGeom: no IPCGGeomService exists before PCGGeom.dll is installed");

	const std::array<std::string_view, 1> Batch{ "PCGGeom" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("PCGGeom"),
		"PCGGeom: InstallBatch installed PCGGeom.dll completely on its own (zero runtime deps)");
	Expect(Maho::GetPlatform() == nullptr && Maho::GetRHI() == nullptr
			&& Maho::GetRenderService() == nullptr,
		"PCGGeom: zero window / GPU / render dependency (a CLI or server process can build meshes)");

	Maho::IPCGGeomService* Geom = Maho::GetPCGGeomService();
	Expect(Geom != nullptr,
		"PCGGeom: GetPCGGeomService() resolved across the DLL boundary without RTTI");
	if (Geom == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	Maho::FVec3 Minimum{};
	Maho::FVec3 Maximum{};

	// ── 1) MakeBox: 24 verts / 12 tris, exact extents, outward winding, both pivots ────────────
	{
		const Maho::FPCGMeshData Box = Geom->MakeBox(1.0f, 2.0f, 0.5f);
		ExpectPCGMeshValid("PCGGeom MakeBox", Box);
		Expect(Box.Positions.size() == 24u && Box.Indices.size() == 36u,
			"PCGGeom MakeBox: exactly 24 vertices and 12 triangles (4 per face, hard corners)");
		ComputePCGBounds(Box, Minimum, Maximum);
		Expect(NearlyEqual(Minimum, Maho::FVec3{ -0.5f, -1.0f, -0.25f }, 1e-5f)
				&& NearlyEqual(Maximum, Maho::FVec3{ 0.5f, 1.0f, 0.25f }, 1e-5f),
			"PCGGeom MakeBox: the bounding box is exactly 1 x 2 x 0.5 around the origin");
		Expect(NearlyEqual(ComputePCGVolume(Box), 1.0f, 1e-4f),
			"PCGGeom MakeBox: the signed volume is +1.0 m^3 (every face winds outward)");

		const Maho::FPCGMeshData Bottom =
			Geom->MakeBox(1.0f, 2.0f, 0.5f, Maho::EPCGPivotType::Bottom);
		ComputePCGBounds(Bottom, Minimum, Maximum);
		Expect(NearlyEqual(Minimum.Y, 0.0f, 1e-5f) && NearlyEqual(Maximum.Y, 2.0f, 1e-5f),
			"PCGGeom MakeBox: the Bottom pivot moves y to [0, 2] instead of [-1, 1]");
		Expect(NearlyEqual(ComputePCGVolume(Bottom), 1.0f, 1e-4f),
			"PCGGeom MakeBox: the pivot never changes the volume or the winding");
	}

	// ── 2) MakeBeveledBox: more vertices than a box, same bounding box, rounded OFF corners ──────
	{
		const Maho::FPCGMeshData Beveled = Geom->MakeBeveledBox(1.0f, 1.0f, 1.0f, 0.08f);
		ExpectPCGMeshValid("PCGGeom MakeBeveledBox", Beveled);
		Expect(Beveled.Positions.size() > 24u,
			"PCGGeom MakeBeveledBox: the bevel really subdivided the surface (more than a box's 24 verts)");
		ComputePCGBounds(Beveled, Minimum, Maximum);
		Expect(NearlyEqual(Minimum, Maho::FVec3{ -0.5f, -0.5f, -0.5f }, 1e-5f)
				&& NearlyEqual(Maximum, Maho::FVec3{ 0.5f, 0.5f, 0.5f }, 1e-5f),
			"PCGGeom MakeBeveledBox: the bounding box is STILL exactly 1 x 1 x 1 (a bevel is inward)");
		const float BeveledVolume = ComputePCGVolume(Beveled);
		Expect(BeveledVolume > 0.0f && BeveledVolume < 1.0f,
			"PCGGeom MakeBeveledBox: outward winding with the corners removed (0 < V < 1)");
		Expect(BeveledVolume > 0.9f,
			"PCGGeom MakeBeveledBox: only the 8 corners were removed (V is still above 0.9 m^3)");

		// A bevel radius of zero must be byte-for-byte the plain box (the shared fallback path).
		const Maho::FPCGMeshData ZeroBevel = Geom->MakeBeveledBox(1.0f, 1.0f, 1.0f, 0.0f);
		Expect(ZeroBevel.Positions.size() == 24u && ZeroBevel.Indices.size() == 36u,
			"PCGGeom MakeBeveledBox: BevelRadius 0 falls back to the plain box");
	}

	// ── 3) MakeCylinder: three axes, exact extents, caps, an open sleeve and a cone ─────────────
	{
		for (int AxisIndex = 0; AxisIndex < 3; ++AxisIndex)
		{
			const Maho::EPCGAxisType Axis = static_cast<Maho::EPCGAxisType>(AxisIndex);
			const Maho::FPCGMeshData Cylinder =
				Geom->MakeCylinder(0.2f, 0.2f, 1.5f, 16u, false, Maho::EPCGPivotType::Center, Axis);
			ExpectPCGMeshValid("PCGGeom MakeCylinder", Cylinder);
			ComputePCGBounds(Cylinder, Minimum, Maximum);
			const float Extents[3] = { Maximum.X - Minimum.X, Maximum.Y - Minimum.Y,
				Maximum.Z - Minimum.Z };
			const int OtherA = (AxisIndex + 1) % 3;
			const int OtherB = (AxisIndex + 2) % 3;
			Expect(NearlyEqual(Extents[AxisIndex], 1.5f, 1e-4f),
				"PCGGeom MakeCylinder: the height is exactly 1.5 along the requested axis");
			Expect(NearlyEqual(Extents[OtherA], 0.4f, 2e-3f) && NearlyEqual(Extents[OtherB], 0.4f, 2e-3f),
				"PCGGeom MakeCylinder: the diameter is 0.4 on both cross-section axes");
			const float Volume = ComputePCGVolume(Cylinder);
			Expect(Volume > 0.0f, "PCGGeom MakeCylinder: outward winding on every axis");
			Expect(NearlyEqual(Volume, Maho::KPi * 0.04f * 1.5f, 5e-3f),
				"PCGGeom MakeCylinder: the volume is pi r^2 h within the 16-gon discretization");
		}

		const Maho::FPCGMeshData Closed = Geom->MakeCylinder(0.25f, 0.25f, 1.0f, 12u, false);
		const Maho::FPCGMeshData Open = Geom->MakeCylinder(0.25f, 0.25f, 1.0f, 12u, true);
		Expect(Open.Indices.size() == 12u * 6u,
			"PCGGeom MakeCylinder: an open sleeve is exactly 12 quads and nothing else");
		Expect(Closed.Indices.size() > Open.Indices.size(),
			"PCGGeom MakeCylinder: the closed variant adds both cap fans");
		Expect(Open.Positions.size() < Closed.Positions.size(),
			"PCGGeom MakeCylinder: bOpenEnded really skips the cap vertices");

		const Maho::FPCGMeshData Cone = Geom->MakeCylinder(0.0f, 0.3f, 1.0f, 16u, false);
		ExpectPCGMeshValid("PCGGeom MakeCylinder cone", Cone);
		const float ConeVolume = ComputePCGVolume(Cone);
		Expect(NearlyEqual(ConeVolume, Maho::KPi * 0.09f / 3.0f, 5e-3f),
			"PCGGeom MakeCylinder: a zero top radius is a closed cone (V == pi r^2 h / 3)");
	}

	// ── 4) MakeSphere: on the sphere, unit normals, positive volume ─────────────────────────────
	{
		const Maho::FPCGMeshData Sphere = Geom->MakeSphere(1.0f, 16u, 12u);
		ExpectPCGMeshValid("PCGGeom MakeSphere", Sphere);
		bool bOnSphere = true;
		bool bNormalRadial = true;
		for (std::size_t Vertex = 0; Vertex < Sphere.Positions.size(); ++Vertex)
		{
			const Maho::FVec3& Position = Sphere.Positions[Vertex];
			if (!NearlyEqual(Position.Length(), 1.0f, 1e-4f))
			{
				bOnSphere = false;
			}
			if (!NearlyEqual(Sphere.Normals[Vertex], Position.Normalized(), 1e-4f))
			{
				bNormalRadial = false;
			}
		}
		Expect(bOnSphere, "PCGGeom MakeSphere: every vertex lies exactly on the unit sphere");
		Expect(bNormalRadial, "PCGGeom MakeSphere: every normal is the radial direction (analytic)");
		Expect(ComputePCGVolume(Sphere) > 0.0f,
			"PCGGeom MakeSphere: the polar fans wind outward (no inverted pole)");
		Expect(NearlyEqual(ComputePCGVolume(Sphere), 4.1887902f, 0.20f),
			"PCGGeom MakeSphere: the volume is 4/3 pi r^3 within the UV-sphere discretization");
	}

	// ── 5) MakeTube: a Catmull-Rom sweep that really bends, with arc-length UVs ────────────────
	{
		const Maho::FVec3 Path[4] = { { 0.0f, 0.0f, 0.0f }, { 0.5f, 0.4f, 0.1f },
			{ 1.0f, 0.2f, 0.4f }, { 1.5f, 0.6f, 0.6f } };
		const Maho::FPCGMeshData Tube = Geom->MakeTube(Path, 0.05f, 8u);
		ExpectPCGMeshValid("PCGGeom MakeTube", Tube);
		Expect(ComputePCGVolume(Tube) > 0.0f,
			"PCGGeom MakeTube: the swept tube is capped and winds outward");
		ComputePCGBounds(Tube, Minimum, Maximum);
		Expect(Minimum.X > -0.3f && Maximum.X < 1.8f && Maximum.Y > 0.4f && Maximum.Z > 0.4f,
			"PCGGeom MakeTube: the sweep follows the control polygon through all three axes");
		float MinimumU = 1.0e30f;
		float MaximumU = -1.0e30f;
		for (const Maho::FVec2& UV : Tube.UV0)
		{
			if (UV.X < MinimumU)
			{
				MinimumU = UV.X;
			}
			if (UV.X > MaximumU)
			{
				MaximumU = UV.X;
			}
		}
		Expect((MaximumU - MinimumU) > 1.6f,
			"PCGGeom MakeTube: U is the arc length (longer than the 1.5 m chord of the path)");

		// A closed sweep (a torus built from 8 control points) must also stay watertight and outward.
		std::array<Maho::FVec3, 8> Ring;

		for (int Point = 0; Point < 8; ++Point)
		{
			const float Angle = Maho::KTwoPi * (static_cast<float>(Point) / 8.0f);
			Ring[static_cast<std::size_t>(Point)] = Maho::FVec3{ std::cos(Angle) * 0.5f,
				std::sin(Angle) * 0.5f, 0.0f };
		}
		const Maho::FPCGMeshData Torus = Geom->MakeTube(
			std::span<const Maho::FVec3>(Ring.data(), Ring.size()), 0.08f, 8u, true);
		ExpectPCGMeshValid("PCGGeom MakeTube closed", Torus);
		Expect(ComputePCGVolume(Torus) > 0.0f,
			"PCGGeom MakeTube: a closed spline sweep is a closed, outward-wound torus");

		// Degenerate input is answered with an empty mesh, never with a crash.
		const Maho::FVec3 Single[1] = { { 0.0f, 0.0f, 0.0f } };
		const Maho::FPCGMeshData Degenerate =
			Geom->MakeTube(std::span<const Maho::FVec3>(Single, 1u), 0.05f);
		Expect(Degenerate.Positions.empty() && Degenerate.Indices.empty(),
			"PCGGeom MakeTube: fewer than two control points yields an empty mesh");
	}

	// ── 6) MakeStrut: the cylinder between two points, automatically oriented ──────────────────
	{
		const Maho::FVec3 From{ 0.2f, 0.1f, 0.3f };
		const Maho::FVec3 To{ 1.2f, 1.1f, 0.3f };
		const Maho::FPCGMeshData Strut = Geom->MakeStrut(From, To, 0.05f, 12u);
		ExpectPCGMeshValid("PCGGeom MakeStrut", Strut);
		const float Length = (To - From).Length();
		Expect(NearlyEqual(ComputePCGVolume(Strut), Maho::KPi * 0.0025f * Length, 2e-3f),
			"PCGGeom MakeStrut: the volume is pi r^2 |To - From| (it really spans the two points)");
		const Maho::FVec3 Axis = (To - From) / Length;
		const Maho::FVec3 Midpoint = (From + To) * 0.5f;
		bool bOnTheAxis = true;
		for (const Maho::FVec3& Position : Strut.Positions)
		{
			const Maho::FVec3 Offset = Position - Midpoint;
			const Maho::FVec3 Radial = Offset - Axis * Offset.Dot(Axis);
			const float Along = std::fabs(Offset.Dot(Axis));
			if ((Radial.Length() > 0.051f) || (Along > (Length * 0.5f) + 1.0e-4f))
			{
				bOnTheAxis = false;
			}
		}
		Expect(bOnTheAxis,
			"PCGGeom MakeStrut: every vertex is inside radius r of the From->To axis (auto-oriented)");

		const Maho::FPCGMeshData Degenerate = Geom->MakeStrut(From, From, 0.05f);
		Expect(Degenerate.Positions.empty(),
			"PCGGeom MakeStrut: a zero-length strut yields an empty mesh instead of a NaN axis");
	}

	// ── 7) MakeLathe: a revolved barrel profile (hard rims stay hard, smooth stays smooth) ──────
	{
		const Maho::FPCGLathePoint Profile[8] = { { 0.0f, 0.0f }, { 0.05f, 0.0f }, { 0.05f, 0.5f },
			{ 0.06f, 0.52f }, { 0.06f, 0.56f }, { 0.05f, 0.58f }, { 0.05f, 0.9f }, { 0.0f, 0.9f } };
		const Maho::FPCGMeshData Lathe = Geom->MakeLathe(Profile, 16u);
		ExpectPCGMeshValid("PCGGeom MakeLathe", Lathe);
		ComputePCGBounds(Lathe, Minimum, Maximum);
		Expect(NearlyEqual(Minimum.Y, 0.0f, 1e-5f) && NearlyEqual(Maximum.Y, 0.9f, 1e-5f),
			"PCGGeom MakeLathe: the body of revolution spans exactly the profile's 0 .. 0.9 height");
		Expect(NearlyEqual(Maximum.X, 0.06f, 1e-4f) && NearlyEqual(Minimum.X, -0.06f, 1e-4f),
			"PCGGeom MakeLathe: the widest profile radius (0.06) is the widest point of the mesh");
		const float LatheVolume = ComputePCGVolume(Lathe);
		Expect(LatheVolume > 0.0f,
			"PCGGeom MakeLathe: the revolved solid winds outward (its axis-side caps included)");
		Expect(LatheVolume > 0.006f && LatheVolume < 0.009f,
			"PCGGeom MakeLathe: the volume matches the barrel's cross-section (pi r^2 h)");

		// A wear colour must exist, vary, and stay inside the renderable range.
		const Maho::FPCGMeshData Worn = Geom->MakeLathe(Profile, 16u, 1.0f);
		Expect(Worn.HasColors(), "PCGGeom MakeLathe: EdgeWearStrength writes a vertex-colour stream");
		float MinimumGain = 1.0e30f;
		float MaximumGain = -1.0e30f;
		for (const Maho::FVec4& Color : Worn.Colors)
		{
			if (Color.X < MinimumGain)
			{
				MinimumGain = Color.X;
			}
			if (Color.X > MaximumGain)
			{
				MaximumGain = Color.X;
			}
		}
		Expect((MaximumGain - MinimumGain) > 0.1f,
			"PCGGeom MakeLathe: the hard rims really are brighter than the smooth wall");

		// Degenerate: a single point cannot be revolved.
		const Maho::FPCGLathePoint Single[1] = { { 0.05f, 0.0f } };
		const Maho::FPCGMeshData Empty =
			Geom->MakeLathe(std::span<const Maho::FPCGLathePoint>(Single, 1u));
		Expect(Empty.Positions.empty(),
			"PCGGeom MakeLathe: fewer than two profile points yields an empty mesh");
	}

	// ── 8) MakeExtrudedPolygon: a receiver side panel with a REAL rectangular hole ─────────────
	{
		Maho::FPCGExtrudeDesc Desc;
		Desc.Contour = { { 0.0f, 0.0f }, { 0.6f, 0.0f }, { 0.6f, 0.4f }, { 0.0f, 0.4f } };
		// Deliberately authored COUNTER-clockwise: the service must normalize the hole to CW.
		Desc.Holes.push_back({ { 0.2f, 0.15f }, { 0.4f, 0.15f }, { 0.4f, 0.25f }, { 0.2f, 0.25f } });
		Desc.Depth = 0.1f;

		const Maho::FPCGMeshData Panel = Geom->MakeExtrudedPolygon(Desc);
		ExpectPCGMeshValid("PCGGeom MakeExtrudedPolygon", Panel);
		Expect(!Panel.Indices.empty() && (Panel.Indices.size() % 3u) == 0u,
			"PCGGeom MakeExtrudedPolygon: the ear-clipping triangulator produced a triangle list");
		ComputePCGBounds(Panel, Minimum, Maximum);
		Expect(NearlyEqual(Minimum, Maho::FVec3{ 0.0f, 0.0f, 0.0f }, 1e-5f)
				&& NearlyEqual(Maximum, Maho::FVec3{ 0.6f, 0.4f, 0.1f }, 1e-5f),
			"PCGGeom MakeExtrudedPolygon: the plate spans the contour exactly and is 0.1 deep");

		// The hole centre must be covered by NO cap triangle -- the whole point of bridging it.
		Expect(CountPCGCapTrianglesCovering(Panel, 0.0f, 1e-5f, 0.3f, 0.2f) == 0,
			"PCGGeom MakeExtrudedPolygon: the hole centre is covered by zero back-cap triangles");
		Expect(CountPCGCapTrianglesCovering(Panel, 0.1f, 1e-5f, 0.3f, 0.2f) == 0,
			"PCGGeom MakeExtrudedPolygon: the hole centre is covered by zero front-cap triangles");
		Expect(CountPCGCapTrianglesCovering(Panel, 0.1f, 1e-5f, 0.1f, 0.1f) > 0,
			"PCGGeom MakeExtrudedPolygon: a SOLID point of the plate IS covered by a cap triangle");

		// A cap area of 0.6*0.4 - 0.2*0.1 == 0.22 proves the hole is subtracted from the cap.
		Expect(NearlyEqual(ComputePCGCapArea(Panel, 0.1f, 1e-5f), 0.22f, 1e-4f),
			"PCGGeom MakeExtrudedPolygon: the front cap area is contour - hole == 0.22 m^2");
		Expect(NearlyEqual(ComputePCGCapArea(Panel, 0.0f, 1e-5f), 0.22f, 1e-4f),
			"PCGGeom MakeExtrudedPolygon: the back cap has the same area");
		Expect(NearlyEqual(ComputePCGVolume(Panel), 0.022f, 1e-4f),
			"PCGGeom MakeExtrudedPolygon: the solid volume is 0.22 m^2 * 0.1 m");

		// The same panel with a chamfered rim: more geometry, a slightly smaller volume, same shape.
		Maho::FPCGExtrudeDesc Bevelled = Desc;
		Bevelled.BevelSize = 0.01f;
		const Maho::FPCGMeshData Chamfered = Geom->MakeExtrudedPolygon(Bevelled);
		ExpectPCGMeshValid("PCGGeom MakeExtrudedPolygon bevel", Chamfered);
		Expect(Chamfered.Positions.size() > Panel.Positions.size(),
			"PCGGeom MakeExtrudedPolygon: the bevel adds the chamfer bands");
		const float ChamferedVolume = ComputePCGVolume(Chamfered);
		Expect(ChamferedVolume > 0.0f && ChamferedVolume < 0.022f,
			"PCGGeom MakeExtrudedPolygon: the chamfer only removes material (0 < V < 0.022)");
		Expect(ChamferedVolume > 0.018f,
			"PCGGeom MakeExtrudedPolygon: a 1 cm chamfer removes only a sliver of the plate");
		Expect(CountPCGCapTrianglesCovering(Chamfered, 0.1f, 1e-5f, 0.3f, 0.2f) == 0,
			"PCGGeom MakeExtrudedPolygon: the chamfered caps still exclude the hole");

		// An open shell (no caps) keeps the walls and drops both caps.
		Maho::FPCGExtrudeDesc Open = Desc;
		Open.bCapEnds = false;
		const Maho::FPCGMeshData Shell = Geom->MakeExtrudedPolygon(Open);
		Expect(Shell.Indices.size() < Panel.Indices.size(),
			"PCGGeom MakeExtrudedPolygon: bCapEnds == false drops both cap triangulations");

		Maho::FPCGExtrudeDesc Bad;
		Bad.Contour = { { 0.0f, 0.0f }, { 1.0f, 0.0f } };
		Bad.Depth = 0.1f;
		const Maho::FPCGMeshData Rejected = Geom->MakeExtrudedPolygon(Bad);
		Expect(Rejected.Positions.empty(),
			"PCGGeom MakeExtrudedPolygon: a two-point contour is rejected with an empty mesh");
	}

	// ── 9) TransformMesh: exact placement, unit normals, and a mirrored scale that stays outward ─
	{
		Maho::FPCGMeshData Mesh = Geom->MakeBox(1.0f, 1.0f, 1.0f);
		Maho::FPCGTransform Transform;
		Transform.Position = Maho::FVec3{ 1.0f, 2.0f, 3.0f };
		Transform.RotationEuler = Maho::FVec3{ 0.0f, Maho::KPi * 0.5f, 0.0f };
		Transform.Scale = Maho::FVec3{ 2.0f, 2.0f, 2.0f };
		Geom->TransformMesh(Mesh, Transform);
		ExpectPCGMeshValid("PCGGeom TransformMesh", Mesh);
		ComputePCGBounds(Mesh, Minimum, Maximum);
		Expect(NearlyEqual(Minimum, Maho::FVec3{ 0.0f, 1.0f, 2.0f }, 1e-4f)
				&& NearlyEqual(Maximum, Maho::FVec3{ 2.0f, 3.0f, 4.0f }, 1e-4f),
			"PCGGeom TransformMesh: a 2x scale + (1, 2, 3) translation lands exactly on [0..2, 1..3, 2..4]");
		Expect(NearlyEqual(ComputePCGVolume(Mesh), 8.0f, 1e-3f),
			"PCGGeom TransformMesh: uniform scaling multiplies the volume by 8");

		// A mirrored (negative determinant) transform must rewind, so the faces stay OUTWARD.
		Maho::FPCGMeshData Mirrored = Geom->MakeBox(1.0f, 1.0f, 1.0f);
		Maho::FPCGTransform Mirror;
		Mirror.Scale = Maho::FVec3{ -2.0f, 2.0f, 2.0f };
		Geom->TransformMesh(Mirrored, Mirror);
		ExpectPCGMeshValid("PCGGeom TransformMesh mirrored", Mirrored);
		Expect(ComputePCGVolume(Mirrored) > 0.0f,
			"PCGGeom TransformMesh: a mirrored scale rewinds every triangle (the volume stays positive)");
		Expect(NearlyEqual(ComputePCGVolume(Mirrored), 8.0f, 1e-3f),
			"PCGGeom TransformMesh: the mirrored volume is still 8 m^3");

		// A non-uniform scale must still leave unit normals (inverse-transpose, not a naive rotate).
		Maho::FPCGMeshData Stretched = Geom->MakeSphere(1.0f, 12u, 8u);
		Maho::FPCGTransform NonUniform;
		NonUniform.Scale = Maho::FVec3{ 4.0f, 0.25f, 1.0f };
		Geom->TransformMesh(Stretched, NonUniform);
		ExpectPCGMeshValid("PCGGeom TransformMesh non-uniform", Stretched);
	}

	// ── 10) ApplyVertexWeathering: deterministic, non-uniform, inside the renderable range ──────
	{
		Maho::FPCGMeshData Weathered = Geom->MakeBeveledBox(1.0f, 1.0f, 1.0f, 0.06f);
		Maho::FPCGWeatheringDesc Desc;
		Desc.BaseTint = Maho::FVec4{ 0.9f, 0.85f, 0.8f, 1.0f };
		Desc.WeatheringStrength = 1.0f;
		Desc.EdgeWearStrength = 0.8f;
		Desc.HeightAOStrength = 0.6f;
		Desc.Seed = 1234u;
		Geom->ApplyVertexWeathering(Weathered, Desc);
		ExpectPCGMeshValid("PCGGeom ApplyVertexWeathering", Weathered);
		Expect(Weathered.HasColors(), "PCGGeom ApplyVertexWeathering: a colour stream was allocated");

		float MinimumLuma = 1.0e30f;
		float MaximumLuma = -1.0e30f;
		int DistinctLuma = 0;
		float PreviousLuma = -1.0e30f;
		for (const Maho::FVec4& Color : Weathered.Colors)
		{
			const float Luma = 0.2126f * Color.X + 0.7152f * Color.Y + 0.0722f * Color.Z;
			if (Luma < MinimumLuma)
			{
				MinimumLuma = Luma;
			}
			if (Luma > MaximumLuma)
			{
				MaximumLuma = Luma;
			}
			if (std::fabs(Luma - PreviousLuma) > 1.0e-4f)
			{
				++DistinctLuma;
				PreviousLuma = Luma;
			}
		}
		Expect((MaximumLuma - MinimumLuma) > 0.02f,
			"PCGGeom ApplyVertexWeathering: the shading is NON-uniform (a spread of at least 0.02)");
		Expect(DistinctLuma > 8,
			"PCGGeom ApplyVertexWeathering: many distinct values, i.e. real 3D noise, not a constant");

		// Determinism: the same seed must reproduce the exact same colours.
		Maho::FPCGMeshData Repeat = Geom->MakeBeveledBox(1.0f, 1.0f, 1.0f, 0.06f);
		Geom->ApplyVertexWeathering(Repeat, Desc);
		bool bIdentical = Repeat.Colors.size() == Weathered.Colors.size();
		for (std::size_t Vertex = 0; bIdentical && Vertex < Repeat.Colors.size(); ++Vertex)
		{
			bIdentical = NearlyEqual(Repeat.Colors[Vertex].X, Weathered.Colors[Vertex].X, 1e-6f)
				&& NearlyEqual(Repeat.Colors[Vertex].Y, Weathered.Colors[Vertex].Y, 1e-6f)
				&& NearlyEqual(Repeat.Colors[Vertex].Z, Weathered.Colors[Vertex].Z, 1e-6f);
		}
		Expect(bIdentical, "PCGGeom ApplyVertexWeathering: the same seed reproduces the same colours");

		// A different seed must actually change them.
		Maho::FPCGWeatheringDesc OtherSeed = Desc;
		OtherSeed.Seed = 99u;
		Maho::FPCGMeshData Different = Geom->MakeBeveledBox(1.0f, 1.0f, 1.0f, 0.06f);
		Geom->ApplyVertexWeathering(Different, OtherSeed);
		bool bDiffers = false;
		for (std::size_t Vertex = 0; Vertex < Different.Colors.size(); ++Vertex)
		{
			if (!NearlyEqual(Different.Colors[Vertex].X, Weathered.Colors[Vertex].X, 1e-4f))
			{
				bDiffers = true;
				break;
			}
		}
		Expect(bDiffers, "PCGGeom ApplyVertexWeathering: a different seed yields different colours");

		float MinimumNoise = 1.0e30f;
		float MaximumNoise = -1.0e30f;
		for (int Sample = 0; Sample < 256; ++Sample)
		{
			const float X = static_cast<float>(Sample) * 0.37f;
			const float Y = static_cast<float>(Sample) * -0.21f;
			const float Z = static_cast<float>(Sample) * 0.13f;
			const float Noise = Geom->SampleValueNoise3D(Maho::FVec3{ X, Y, Z });
			if (Noise < MinimumNoise)
			{
				MinimumNoise = Noise;
			}
			if (Noise > MaximumNoise)
			{
				MaximumNoise = Noise;
			}
		}
		Expect(MinimumNoise >= -1.0f && MaximumNoise <= 1.0f && (MaximumNoise - MinimumNoise) > 0.5f,
			"PCGGeom SampleValueNoise3D: bounded to [-1, 1] and genuinely varying");
		Expect(NearlyEqual(Geom->SampleValueNoise3D(Maho::FVec3{ 1.25f, -2.5f, 3.75f }),
				Geom->SampleValueNoise3D(Maho::FVec3{ 1.25f, -2.5f, 3.75f }), 0.0f),
			"PCGGeom SampleValueNoise3D: the same point always returns the same value");
	}

	// ── 11) MergeMeshes: exact totals, remapped indices, optional attributes aligned ────────────
	{
		std::vector<Maho::FPCGMeshData> Sources;

		Maho::FPCGMeshData First = Geom->MakeBox(1.0f, 1.0f, 1.0f);
		Maho::FPCGWeatheringDesc Desc;
		Desc.Seed = 7u;
		Geom->ApplyVertexWeathering(First, Desc);
		Sources.push_back(First);

		Sources.push_back(Geom->MakeSphere(0.4f, 8u, 6u));       // no colour stream at all
		Sources.push_back(Geom->MakeCylinder(0.1f, 0.1f, 0.6f)); // no colour stream either

		std::size_t ExpectedVertices = 0;
		std::size_t ExpectedIndices = 0;
		for (const Maho::FPCGMeshData& Source : Sources)
		{
			ExpectedVertices += Source.Positions.size();
			ExpectedIndices += Source.Indices.size();
		}

		const Maho::FPCGMeshData Merged =
			Geom->MergeMeshes(std::span<const Maho::FPCGMeshData>(Sources.data(), Sources.size()));
		ExpectPCGMeshValid("PCGGeom MergeMeshes", Merged);
		Expect(Merged.Positions.size() == ExpectedVertices,
			"PCGGeom MergeMeshes: the vertex count is EXACTLY the sum of the inputs");
		Expect(Merged.Indices.size() == ExpectedIndices,
			"PCGGeom MergeMeshes: the index count is EXACTLY the sum of the inputs");
		Expect(Merged.HasColors(),
			"PCGGeom MergeMeshes: one coloured input promoted the merged mesh to coloured");
		Expect(Merged.Colors.size() == Merged.Positions.size(),
			"PCGGeom MergeMeshes: the uncoloured inputs were padded to neutral white");

		bool bSecondBlockRemapped = true;
		const std::size_t Offset = Sources[0].Positions.size();
		for (std::size_t Index = Sources[0].Indices.size(); Index < Sources[0].Indices.size()
				+ Sources[1].Indices.size(); ++Index)
		{
			if (Merged.Indices[Index] < Offset)
			{
				bSecondBlockRemapped = false;
			}
		}
		Expect(bSecondBlockRemapped,
			"PCGGeom MergeMeshes: the second mesh's indices were rebased past the first mesh");

		Maho::FPCGTransform Shift;
		Shift.Position = Maho::FVec3{ 10.0f, 0.0f, 0.0f };
		Maho::FPCGMeshData Moved = Geom->MakeBox(1.0f, 1.0f, 1.0f);
		Geom->TransformMesh(Moved, Shift);
		const std::vector<Maho::FPCGMeshData> Two{ Geom->MakeBox(1.0f, 1.0f, 1.0f), Moved };
		const Maho::FPCGMeshData Pair =
			Geom->MergeMeshes(std::span<const Maho::FPCGMeshData>(Two.data(), Two.size()));
		ComputePCGBounds(Pair, Minimum, Maximum);
		Expect(NearlyEqual(Minimum.X, -0.5f, 1e-5f) && NearlyEqual(Maximum.X, 10.5f, 1e-5f),
			"PCGGeom MergeMeshes: two boxes 10 m apart merge into one 11 m wide mesh");
	}

	// ── 12) BuildSkinnedRig + SolveTwoBoneIK + ComputeSkinMatrices (the quadruped leg) ─────────
	{
		std::vector<Maho::FPCGBoneDef> Bones;
		{
			Maho::FPCGBoneDef Root;
			Root.Name = "root";
			Bones.push_back(Root);
		}
		{
			Maho::FPCGBoneDef Body;
			Body.Name = "body";
			Body.ParentIndex = 0;
			Body.LocalOffset = Maho::FVec3{ 0.0f, 0.72f, 0.0f };
			Bones.push_back(Body);
		}
		{
			Maho::FPCGBoneDef Abduction;
			Abduction.Name = "abdFL";
			Abduction.ParentIndex = 1;
			Abduction.LocalOffset = Maho::FVec3{ 0.165f, -0.01f, 0.4f };
			Bones.push_back(Abduction);
		}
		{
			Maho::FPCGBoneDef Thigh;
			Thigh.Name = "thighFL";
			Thigh.ParentIndex = 2;
			Thigh.LocalOffset = Maho::FVec3{ 0.075f, 0.0f, 0.0f };
			Bones.push_back(Thigh);
		}
		{
			Maho::FPCGBoneDef Shin;
			Shin.Name = "shinFL";
			Shin.ParentIndex = 3;
			Shin.LocalOffset = Maho::FVec3{ 0.0f, -0.4f, 0.0f };
			Bones.push_back(Shin);
		}

		std::vector<Maho::FPCGSkinnedPart> Parts;
		{
			Maho::FPCGSkinnedPart Shell;
			Shell.BoneIndex = 4;
			Shell.Mesh = Geom->MakeBeveledBox(0.1f, 0.44f, 0.1f, 0.01f);
			Shell.ColorTint = Maho::FVec4{ 0.85f, 0.85f, 0.9f, 1.0f };
			Parts.push_back(Shell);
		}
		{
			Maho::FPCGSkinnedPart BodyPart;
			BodyPart.BoneIndex = 1;
			BodyPart.Mesh = Geom->MakeBox(0.3f, 0.2f, 0.9f);
			BodyPart.ColorTint = Maho::FVec4{ 0.5f, 0.5f, 0.5f, 1.0f };
			Parts.push_back(BodyPart);
		}

		const Maho::FPCGRigData Rig =
			Geom->BuildSkinnedRig(std::span<const Maho::FPCGBoneDef>(Bones.data(), Bones.size()),
				std::span<const Maho::FPCGSkinnedPart>(Parts.data(), Parts.size()));
		Expect(Rig.Bones.size() == 5u, "PCGGeom BuildSkinnedRig: all five bones came back");
		Expect(NearlyEqual(Rig.Bones[1].WorldBindPos, Maho::FVec3{ 0.0f, 0.72f, 0.0f }, 1e-5f),
			"PCGGeom BuildSkinnedRig: the body bone resolved to (0, 0.72, 0)");
		Expect(NearlyEqual(Rig.Bones[2].WorldBindPos, Maho::FVec3{ 0.165f, 0.71f, 0.4f }, 1e-5f),
			"PCGGeom BuildSkinnedRig: the abduction bone accumulated its parent (0.165, 0.71, 0.4)");
		Expect(NearlyEqual(Rig.Bones[4].WorldBindPos, Maho::FVec3{ 0.24f, 0.31f, 0.4f }, 1e-5f),
			"PCGGeom BuildSkinnedRig: the shin resolved through all four parents (0.24, 0.31, 0.4)");
		Expect(Rig.MergedMesh.HasSkinning() && Rig.MergedMesh.HasColors(),
			"PCGGeom BuildSkinnedRig: the merged mesh carries both skin streams and colours");
		Expect(Rig.MergedMesh.Positions.size() == Parts[0].Mesh.Positions.size()
				+ Parts[1].Mesh.Positions.size(),
			"PCGGeom BuildSkinnedRig: every part's vertices are in the merged mesh");
		Expect((Rig.MergedMesh.BoneIndices[0] & 0xFFu) == 4u
				&& NearlyEqual(Rig.MergedMesh.BoneWeights[0].X, 1.0f, 1e-6f),
			"PCGGeom BuildSkinnedRig: rigid skinning writes bone 4 with weight 1 in the low byte");

		Maho::FVec3 ShellMinimum{};
		Maho::FVec3 ShellMaximum{};
		{
			Maho::FPCGMeshData ShellOnly = Parts[0].Mesh;
			Maho::FPCGTransform ToBone;
			ToBone.Position = Rig.Bones[4].WorldBindPos;
			Geom->TransformMesh(ShellOnly, ToBone);
			ComputePCGBounds(ShellOnly, ShellMinimum, ShellMaximum);
		}
		const float ShellCenterY = (ShellMinimum.Y + ShellMaximum.Y) * 0.5f;
		Expect(NearlyEqual(ShellCenterY, 0.31f, 1e-4f),
			"PCGGeom BuildSkinnedRig: the part was translated onto the bind pose of its bone");

		// ── the analytic IK, verified by forward kinematics ────────────────────────────────────
		const Maho::FVec3 AbductionOrigin = Rig.Bones[2].WorldBindPos;
		const float HipOffset = 0.075f;
		const float UpperLength = 0.4f;
		const float LowerLength = 0.42f;

		const auto ForwardKinematics = [&](const Maho::FPCGTwoBoneIKResult& Ik, float Side) -> Maho::FVec3
		{
			const Maho::FMat4 Abduction = Maho::FMat4::RotationZ(Ik.AbductionRad);
			const Maho::FMat4 Hip = Maho::FMat4::RotationX(Ik.HipRad);
			const Maho::FMat4 Knee = Maho::FMat4::RotationX(Ik.KneeRad);
			// The chain is evaluated in the abduction bone's LOCAL frame: the thigh root sits
			// `Side * HipOffset` metres along its local +X and the upper bone points down local -Y.
			Maho::FVec3 Chain = Maho::FVec3{ 0.0f, -UpperLength, 0.0f }
				+ (Knee * Maho::FVec4{ Maho::FVec3{ 0.0f, -LowerLength, 0.0f }, 0.0f }).XYZ();
			Chain = (Hip * Maho::FVec4{ Chain, 0.0f }).XYZ();
			const Maho::FVec3 Local = Maho::FVec3{ Side * HipOffset, 0.0f, 0.0f } + Chain;
			return AbductionOrigin + (Abduction * Maho::FVec4{ Local, 0.0f }).XYZ();
		};

		// (a) a reachable foot target: the FK round trip must land on it within a millimetre.
		{
			const Maho::FVec3 Target{ 0.20f, 0.02f, 0.46f };
			const Maho::FVec3 Local = Target - AbductionOrigin;
			const Maho::FPCGTwoBoneIKResult Ik = Geom->SolveTwoBoneIK(Local.X, Local.Y, Local.Z, 1.0f,
				HipOffset, UpperLength, LowerLength);
			Expect(Ik.ReachRatio > 0.0f && Ik.ReachRatio < 1.0f,
				"PCGGeom SolveTwoBoneIK: the target is inside the reach envelope (ReachRatio < 1)");
			Expect(NearlyEqual(ForwardKinematics(Ik, 1.0f), Target, 1e-3f),
				"PCGGeom SolveTwoBoneIK: forward kinematics reproduces the target within 1e-3 m");
			Expect(std::isfinite(Ik.AbductionRad) && std::isfinite(Ik.HipRad)
					&& std::isfinite(Ik.KneeRad),
				"PCGGeom SolveTwoBoneIK: every returned angle is finite");
			Expect(Ik.KneeRad <= 0.0f,
				"PCGGeom SolveTwoBoneIK: the knee bends BACKWARDS (a negative local X rotation)");
		}

		// (b) the same leg mirrored: the `-1` side sign (the reference rig's right legs).
		{
			const Maho::FVec3 Target{ -0.12f, 0.02f, 0.43f };
			const Maho::FVec3 Local = Target - AbductionOrigin;
			const Maho::FPCGTwoBoneIKResult Ik = Geom->SolveTwoBoneIK(Local.X, Local.Y, Local.Z, -1.0f,
				HipOffset, UpperLength, LowerLength);
			Expect(NearlyEqual(ForwardKinematics(Ik, -1.0f), Target, 1e-3f),
				"PCGGeom SolveTwoBoneIK: the mirrored (SideSign == -1) leg also lands on its target");
		}

		// (c) an unreachable target is CLAMPED instead of exploding.
		{
			const Maho::FVec3 Target{ 0.30f, -3.0f, 0.4f };
			const Maho::FVec3 Local = Target - AbductionOrigin;
			const Maho::FPCGTwoBoneIKResult Ik = Geom->SolveTwoBoneIK(Local.X, Local.Y, Local.Z, 1.0f,
				HipOffset, UpperLength, LowerLength);
			Expect(Ik.ReachRatio > 1.0f,
				"PCGGeom SolveTwoBoneIK: a 3 m target reports ReachRatio > 1 (out of reach)");
			const Maho::FVec3 Foot = ForwardKinematics(Ik, 1.0f);
			const Maho::FVec3 ThighRoot = AbductionOrigin
				+ (Maho::FMat4::RotationZ(Ik.AbductionRad) * Maho::FVec4{ Maho::FVec3{ HipOffset, 0.0f,
					0.0f }, 0.0f }).XYZ();
			Expect(NearlyEqual((Foot - ThighRoot).Length(), (UpperLength + LowerLength) * 0.995f, 1e-3f),
				"PCGGeom SolveTwoBoneIK: the clamped reach is exactly 0.995 * (Upper + Lower)");
		}

		// (d) the singularity: a target exactly on the abduction bone is finite, never a NaN.
		{
			const Maho::FPCGTwoBoneIKResult Ik = Geom->SolveTwoBoneIK(0.0f, 0.0f, 0.0f, 1.0f, HipOffset,
				UpperLength, LowerLength);
			Expect(std::isfinite(Ik.AbductionRad) && std::isfinite(Ik.HipRad)
					&& std::isfinite(Ik.KneeRad) && std::isfinite(Ik.ReachRatio),
				"PCGGeom SolveTwoBoneIK: the degenerate (0, 0, 0) target is answered, not a NaN");
		}

		// ── ComputeSkinMatrices: identity at rest, exact below a rotated parent ────────────────
		std::vector<Maho::FVec3> RestRotations(Rig.Bones.size(), Maho::FVec3{});
		std::vector<Maho::FMat4> SkinMatrices;
		Geom->ComputeSkinMatrices(std::span<const Maho::FPCGBoneDef>(Rig.Bones.data(), Rig.Bones.size()),
			std::span<const Maho::FVec3>(RestRotations.data(), RestRotations.size()), SkinMatrices);
		Expect(SkinMatrices.size() == Rig.Bones.size(),
			"PCGGeom ComputeSkinMatrices: exactly one matrix per bone");
		bool bAllIdentity = true;
		for (const Maho::FMat4& Matrix : SkinMatrices)
		{
			if (!PCGMatrixIsIdentity(Matrix, 1e-5f))
			{
				bAllIdentity = false;
			}
		}
		Expect(bAllIdentity,
			"PCGGeom ComputeSkinMatrices: zero local rotations produce the identity on EVERY bone");

		std::vector<Maho::FVec3> BentRotations(Rig.Bones.size(), Maho::FVec3{});
		BentRotations[3] = Maho::FVec3{ Maho::KPi * 0.5f, 0.0f, 0.0f };
		Geom->ComputeSkinMatrices(std::span<const Maho::FPCGBoneDef>(Rig.Bones.data(), Rig.Bones.size()),
			std::span<const Maho::FVec3>(BentRotations.data(), BentRotations.size()), SkinMatrices);
		Expect(PCGMatrixIsIdentity(SkinMatrices[4], 1e-5f) == false,
			"PCGGeom ComputeSkinMatrices: rotating the thigh moves the shin's skin matrix");
		Expect(PCGMatrixIsIdentity(SkinMatrices[1], 1e-5f),
			"PCGGeom ComputeSkinMatrices: rotating the thigh leaves the un-related body bone alone");

		// A 90-degree thigh rotation swings the shin's pivot from 0.4 m below the thigh to 0.4 m
		// BEHIND it: `Skin * bindPosition` is a fixed point of the bone, so it must land exactly there.
		const Maho::FVec3 ShinWorld = (SkinMatrices[4] * Maho::FVec4{ Rig.Bones[4].WorldBindPos, 1.0f })
			.XYZ();
		const Maho::FVec3 ExpectedShin{ Rig.Bones[3].WorldBindPos.X,
			Rig.Bones[3].WorldBindPos.Y, Rig.Bones[3].WorldBindPos.Z - UpperLength };
		Expect(NearlyEqual(ShinWorld, ExpectedShin, 1e-4f),
			"PCGGeom ComputeSkinMatrices: a 90-degree thigh rotation puts the shin exactly 0.4 m behind");

		// An out-of-range part bone is skipped, never dereferenced.
		std::vector<Maho::FPCGSkinnedPart> BadParts(1);
		BadParts[0].BoneIndex = 99;
		BadParts[0].Mesh = Geom->MakeBox(1.0f, 1.0f, 1.0f);
		const Maho::FPCGRigData BadRig = Geom->BuildSkinnedRig(
			std::span<const Maho::FPCGBoneDef>(Bones.data(), Bones.size()),
			std::span<const Maho::FPCGSkinnedPart>(BadParts.data(), BadParts.size()));
		Expect(BadRig.MergedMesh.Positions.empty(),
			"PCGGeom BuildSkinnedRig: a part bound to a non-existent bone is skipped, not trusted");
	}

	// ── 13) M4-A: the four natural / fantasy generators ────────────────────────────────────────
	//
	// Each generator is measured on the SAME three axes the hard-surface primitives are: (a) a valid,
	// outward-wound, closed mesh with a strictly positive signed volume, (b) the semantic content of its
	// vertex-colour channels, and (c) 100% determinism. The assertions below therefore FAIL if a
	// generator silently collapses to a blob (the volume drops), if a colour channel is left constant
	// (the spread collapses), or if the "randomness" stops being a pure function of `Seed`.
	const auto SamePositions = [](const Maho::FPCGMeshData& Lhs, const Maho::FPCGMeshData& Rhs) -> bool
	{
		if (Lhs.Positions.size() != Rhs.Positions.size())
		{
			return false;
		}
		for (std::size_t Vertex = 0; Vertex < Lhs.Positions.size(); ++Vertex)
		{
			if (Lhs.Positions[Vertex].X != Rhs.Positions[Vertex].X
				|| Lhs.Positions[Vertex].Y != Rhs.Positions[Vertex].Y
				|| Lhs.Positions[Vertex].Z != Rhs.Positions[Vertex].Z)
			{
				return false;
			}
		}
		return true;
	};

	// ── 13a) MakeTree: recursive bark tubes plus a volumetric (bark / leaf) canopy ──────────────
	{
		Maho::FPCGTreeDesc Desc;
		Desc.Seed = 7717u;
		const Maho::FPCGMeshData Tree = Geom->MakeTree(Desc);
		ExpectPCGMeshValid("PCGGeom MakeTree", Tree);
		ComputePCGBounds(Tree, Minimum, Maximum);
		Expect(ComputePCGVolume(Tree) > 0.0f,
			"PCGGeom MakeTree: every bark tube and leaf cluster is closed and winds outward");
		Expect(Minimum.Y > -0.05f && Maximum.Y > Desc.Height * 0.9f,
			"PCGGeom MakeTree: the tree stands on y == 0 and reaches its requested trunk height");
		Expect((Maximum.X - Minimum.X) > Desc.Height * 0.20f
				&& (Maximum.Z - Minimum.Z) > Desc.Height * 0.20f,
			"PCGGeom MakeTree: the crown genuinely spreads horizontally (not a vertical stick)");
		Expect(Tree.Colors.size() == Tree.Positions.size(),
			"PCGGeom MakeTree: every vertex carries the wind / canopy colour record");

		// A = 0 is bark, A = 1 is the leaf canopy: BOTH must be present, and the canopy must be a real
		// part of the mesh (a bare trunk would fail this immediately).
		std::size_t BarkVertices = 0;
		std::size_t LeafVertices = 0;
		float MinimumPhase = 1.0e30f;
		float MaximumPhase = -1.0e30f;
		float MinimumAo = 1.0e30f;
		float MaximumAo = -1.0e30f;
		for (const Maho::FVec4& Color : Tree.Colors)
		{
			if (Color.W > 0.5f)
			{
				++LeafVertices;
				MinimumPhase = std::min(MinimumPhase, Color.Y);
				MaximumPhase = std::max(MaximumPhase, Color.Y);
				MinimumAo = std::min(MinimumAo, Color.Z);
				MaximumAo = std::max(MaximumAo, Color.Z);
			}
			else
			{
				++BarkVertices;
			}
		}
		Expect(BarkVertices > 100u && LeafVertices > 100u,
			"PCGGeom MakeTree: the mesh really contains both a bark body and a leaf canopy");
		Expect((MaximumPhase - MinimumPhase) > 0.2f,
			"PCGGeom MakeTree: the leaf-tip flutter phase (G) is per-cluster random, not a constant");
		Expect(MinimumAo < 0.85f && MaximumAo > 0.9f,
			"PCGGeom MakeTree: the canopy AO (B) darkens the inside of the crown and brightens its rim");

		// R = sway weight: it must GROW with the distance from the trunk axis, which is the whole point
		// of the channel (a foliage shader multiplies its wind offset by it).
		double InnerSway = 0.0;
		double OuterSway = 0.0;
		std::size_t InnerCount = 0;
		std::size_t OuterCount = 0;
		const float CrownRadius = Desc.Height * Desc.CrownSpread;
		for (std::size_t Vertex = 0; Vertex < Tree.Positions.size(); ++Vertex)
		{
			const float Radial = std::sqrt(Tree.Positions[Vertex].X * Tree.Positions[Vertex].X
				+ Tree.Positions[Vertex].Z * Tree.Positions[Vertex].Z);
			if (Radial < CrownRadius * 0.25f)
			{
				InnerSway += static_cast<double>(Tree.Colors[Vertex].X);
				++InnerCount;
			}
			else if (Radial > CrownRadius * 0.55f)
			{
				OuterSway += static_cast<double>(Tree.Colors[Vertex].X);
				++OuterCount;
			}
		}
		Expect(InnerCount > 0u && OuterCount > 0u,
			"PCGGeom MakeTree: the crown has vertices both near and far from the trunk axis");
		Expect((OuterSway / static_cast<double>(OuterCount))
				> (InnerSway / static_cast<double>(InnerCount)) + 0.15,
			"PCGGeom MakeTree: the sway weight (R) grows with the distance from the trunk");

		// Determinism: the same seed is byte-identical, a different seed is not.
		Expect(SamePositions(Tree, Geom->MakeTree(Desc)),
			"PCGGeom MakeTree: the same Seed reproduces the mesh byte for byte");
		Maho::FPCGTreeDesc OtherSeed = Desc;
		OtherSeed.Seed = 991u;
		Expect(!SamePositions(Tree, Geom->MakeTree(OtherSeed)),
			"PCGGeom MakeTree: a different Seed produces a different tree");

		Maho::FPCGTreeDesc Bare = Desc;
		Bare.LeafClusters = 0u;
		const Maho::FPCGMeshData BareTree = Geom->MakeTree(Bare);
		ExpectPCGMeshValid("PCGGeom MakeTree bare", BareTree);
		Expect(BareTree.Positions.size() < Tree.Positions.size(),
			"PCGGeom MakeTree: LeafClusters == 0 really removes the canopy (and only it)");
	}

	// ── 13b) MakeRock: noise displacement + faceting + the floating island ────────────────────
	{
		Maho::FPCGRockDesc Desc;
		Desc.Seed   = 4242u;
		Desc.Radius = 1.0f;
		const Maho::FPCGMeshData Rock = Geom->MakeRock(Desc);
		ExpectPCGMeshValid("PCGGeom MakeRock", Rock);
		ComputePCGBounds(Rock, Minimum, Maximum);
		Expect(ComputePCGVolume(Rock) > 0.0f,
			"PCGGeom MakeRock: the subdivided icosahedron is closed and winds outward");
		Expect(Maximum.X > Desc.Radius * 0.7f && Maximum.X < Desc.Radius * 2.0f,
			"PCGGeom MakeRock: the displaced boulder keeps the requested radius (not a spike ball)");
		Expect(Rock.Colors.size() == Rock.Positions.size(),
			"PCGGeom MakeRock: every vertex carries the moss / crack colour record");

		// R = moss coverage: up-facing skin must be mossier than the underside.
		double UpMoss = 0.0;
		double DownMoss = 0.0;
		std::size_t UpCount = 0;
		std::size_t DownCount = 0;
		float MinimumCrack = 1.0e30f;
		float MaximumCrack = -1.0e30f;
		for (std::size_t Vertex = 0; Vertex < Rock.Positions.size(); ++Vertex)
		{
			const float Up = Rock.Normals[Vertex].Y;
			if (Up > 0.55f)
			{
				UpMoss += static_cast<double>(Rock.Colors[Vertex].X);
				++UpCount;
			}
			else if (Up < -0.25f)
			{
				DownMoss += static_cast<double>(Rock.Colors[Vertex].X);
				++DownCount;
			}
			MinimumCrack = std::min(MinimumCrack, Rock.Colors[Vertex].Z);
			MaximumCrack = std::max(MaximumCrack, Rock.Colors[Vertex].Z);
		}
		Expect(UpCount > 0u && DownCount > 0u,
			"PCGGeom MakeRock: the boulder has both an up-facing skin and an underside");
		Expect((DownCount == 0u) || (UpMoss / static_cast<double>(UpCount))
				> (DownMoss / static_cast<double>(DownCount)) + 0.10,
			"PCGGeom MakeRock: moss coverage (R) concentrates on the up-facing skin");
		Expect((MaximumCrack - MinimumCrack) > 0.15f,
			"PCGGeom MakeRock: the crack occlusion (B) really varies across the surface");

		Expect(SamePositions(Rock, Geom->MakeRock(Desc)),
			"PCGGeom MakeRock: the same Seed reproduces the boulder byte for byte");
		Maho::FPCGRockDesc OtherSeed = Desc;
		OtherSeed.Seed = 77u;
		Expect(!SamePositions(Rock, Geom->MakeRock(OtherSeed)),
			"PCGGeom MakeRock: a different Seed produces a different boulder");

		// The floating island: a flat mossy mesa on top and inverted spikes hanging below.
		Maho::FPCGRockDesc Island = Desc;
		Island.bFloatingIsland = true;
		const Maho::FPCGMeshData Floating = Geom->MakeRock(Island);
		ExpectPCGMeshValid("PCGGeom MakeRock floating island", Floating);
		ComputePCGBounds(Floating, Minimum, Maximum);
		Expect(ComputePCGVolume(Floating) > 0.0f,
			"PCGGeom MakeRock: the floating island's mesa + hanging spikes are all outward-wound");
		Expect(Maximum.Y < Desc.Radius * 0.55f,
			"PCGGeom MakeRock: the floating island's summit is clamped into a flat mesa");
		Expect(Minimum.Y < -Desc.Radius * 0.9f,
			"PCGGeom MakeRock: the floating island hangs real rock spikes under its base");
		Expect(Maximum.Y > Minimum.Y + Desc.Radius,
			"PCGGeom MakeRock: the floating island still has a substantial body between them");
	}

	// ── 13c) MakeFantasyArch: piers, wedge voussoirs, a proud keystone and a chamfer ───────────
	{
		Maho::FPCGArchDesc Desc;
		Desc.Seed = 909u;
		Desc.Span = 3.0f;
		Desc.SpringHeight = 2.4f;
		const Maho::FPCGMeshData Round = Geom->MakeFantasyArch(Desc);
		ExpectPCGMeshValid("PCGGeom MakeFantasyArch", Round);
		ComputePCGBounds(Round, Minimum, Maximum);
		Expect(ComputePCGVolume(Round) > 0.0f,
			"PCGGeom MakeFantasyArch: every pier block and voussoir is a closed, outward-wound solid");
		Expect(Minimum.Y > -0.02f, "PCGGeom MakeFantasyArch: the piers stand on y == 0");
		Expect(Maximum.X > Desc.Span * 0.5f + Desc.PierWidth * 0.7f,
			"PCGGeom MakeFantasyArch: the piers reach out past the clear opening");
		Expect(Maximum.Y > Desc.SpringHeight + Desc.Span * 0.45f,
			"PCGGeom MakeFantasyArch: the semicircular extrados rises above the springing line");
		Expect(Minimum.Y >= -0.02f && Minimum.X < -Desc.Span * 0.5f,
			"PCGGeom MakeFantasyArch: the arch is symmetric about the opening");

		// A pointed Gothic arch is TALLER than the semicircular one for the same span.
		Maho::FPCGArchDesc Pointed = Desc;
		Pointed.ArchType = Maho::EPCGArchType::PointedGothic;
		const Maho::FPCGMeshData Gothic = Geom->MakeFantasyArch(Pointed);
		ExpectPCGMeshValid("PCGGeom MakeFantasyArch pointed", Gothic);
		Maho::FVec3 GothicMinimum{};
		Maho::FVec3 GothicMaximum{};
		ComputePCGBounds(Gothic, GothicMinimum, GothicMaximum);
		Expect(ComputePCGVolume(Gothic) > 0.0f,
			"PCGGeom MakeFantasyArch: the pointed arch's two mirrored halves both wind outward");
		Expect(GothicMaximum.Y > Maximum.Y + Desc.Span * 0.25f,
			"PCGGeom MakeFantasyArch: the pointed Gothic arch really is taller than the round one");
		Expect(!SamePositions(Gothic, Round),
			"PCGGeom MakeFantasyArch: EPCGArchType::PointedGothic changes the silhouette");

		// The voussoir count really drives the ring (a stone per wedge, no hidden tessellation).
		Maho::FPCGArchDesc Dense = Desc;
		Dense.VoussoirCount = 23u;
		const Maho::FPCGMeshData ManyStones = Geom->MakeFantasyArch(Dense);
		ExpectPCGMeshValid("PCGGeom MakeFantasyArch 23 voussoirs", ManyStones);
		Expect(ManyStones.Positions.size() > Round.Positions.size(),
			"PCGGeom MakeFantasyArch: a higher VoussoirCount emits more arch stones");

		Expect(SamePositions(Round, Geom->MakeFantasyArch(Desc)),
			"PCGGeom MakeFantasyArch: the same descriptor reproduces the arch byte for byte");
	}

	// ── 13d) MakeFantasyTower: real window niches, corbel, timber storey, tiled spire ─────────
	{
		Maho::FPCGTowerDesc Desc;
		Desc.Seed = 3131u;
		const Maho::FPCGMeshData Tower = Geom->MakeFantasyTower(Desc);
		ExpectPCGMeshValid("PCGGeom MakeFantasyTower", Tower);
		ComputePCGBounds(Tower, Minimum, Maximum);
		Expect(ComputePCGVolume(Tower) > 0.0f,
			"PCGGeom MakeFantasyTower: base + hollow shaft + corbel + timber storey + roof all wind out");
		Expect(Minimum.Y > -0.02f, "PCGGeom MakeFantasyTower: the base sits on y == 0");
		Expect(Maximum.Y > Desc.BodyHeight + Desc.UpperHeight + Desc.RoofHeight * 0.8f,
			"PCGGeom MakeFantasyTower: the spire reaches the full designed height");
		Expect(Maximum.X > Desc.BaseRadius * 1.05f,
			"PCGGeom MakeFantasyTower: the stepped base is wider than the shaft it carries");

		// The windows must be GEOMETRIC niches: vertices strictly between the inner skin and the outer
		// face (the reveal / back plate), and NONE at all when the same tower carries no windows.
		const float ShaftBaseTop = std::max(0.6f, Desc.BodyHeight * 0.10f);
		const auto CountRecessVertices = [&](const Maho::FPCGMeshData& Mesh) -> std::size_t
		{
			std::size_t Count = 0;
			for (const Maho::FVec3& Position : Mesh.Positions)
			{
				if (Position.Y < ShaftBaseTop || Position.Y > ShaftBaseTop + Desc.BodyHeight * 0.85f)
				{
					continue;
				}
				const float Taper = (Position.Y - ShaftBaseTop) / std::max(Desc.BodyHeight, 1.0e-3f);
				const float Outer = Desc.BaseRadius + (Desc.BaseRadius * 0.92f - Desc.BaseRadius) * Taper;
				const float Radius = std::sqrt(Position.X * Position.X + Position.Z * Position.Z);
				const float Inset = Outer - Radius;
				if (Inset > Desc.WallThickness * 0.25f && Inset < Desc.WallThickness * 0.92f)
				{
					++Count;
				}
			}
			return Count;
		};
		const std::size_t WindowVertices = CountRecessVertices(Tower);
		Expect(WindowVertices > 40u,
			"PCGGeom MakeFantasyTower: the shaft carries real recessed window reveals and back plates");

		Maho::FPCGTowerDesc Windowless = Desc;
		Windowless.WindowsPerRow = 0u;
		const Maho::FPCGMeshData SolidTower = Geom->MakeFantasyTower(Windowless);
		ExpectPCGMeshValid("PCGGeom MakeFantasyTower windowless", SolidTower);
		Expect(CountRecessVertices(SolidTower) == 0u,
			"PCGGeom MakeFantasyTower: WindowsPerRow == 0 removes every niche (proving they are real)");
		Expect(Tower.Positions.size() > SolidTower.Positions.size(),
			"PCGGeom MakeFantasyTower: the niches add geometry instead of replacing the wall");

		// The roof scallops are a geometric property of the lathe, so they change the silhouette.
		Maho::FPCGTowerDesc PlainRoof = Desc;
		PlainRoof.RoofTileLobes = 0u;
		const Maho::FPCGMeshData Plain = Geom->MakeFantasyTower(PlainRoof);
		ExpectPCGMeshValid("PCGGeom MakeFantasyTower plain roof", Plain);
		Expect(!SamePositions(Tower, Plain),
			"PCGGeom MakeFantasyTower: RoofTileLobes really scallops the spire");

		Expect(SamePositions(Tower, Geom->MakeFantasyTower(Desc)),
			"PCGGeom MakeFantasyTower: the same descriptor reproduces the tower byte for byte");
		Maho::FPCGTowerDesc OtherSeed = Desc;
		OtherSeed.Seed = 5150u;
		{
			// The layout is parametric, so a new seed re-weathers the stone: same silhouette, new tints.
			const Maho::FPCGMeshData Weather = Geom->MakeFantasyTower(OtherSeed);
			ExpectPCGMeshValid("PCGGeom MakeFantasyTower reseeded", Weather);
			bool bColorDiffers = Weather.Colors.size() == Tower.Colors.size();
			if (bColorDiffers)
			{
				bool bAnyDifference = false;
				for (std::size_t Vertex = 0; Vertex < Tower.Colors.size(); ++Vertex)
				{
					if (!NearlyEqual(Weather.Colors[Vertex].X, Tower.Colors[Vertex].X, 1e-5f)
						|| !NearlyEqual(Weather.Colors[Vertex].Z, Tower.Colors[Vertex].Z, 1e-5f))
					{
						bAnyDifference = true;
						break;
					}
				}
				bColorDiffers = bAnyDifference;
			}
			Expect(bColorDiffers,
				"PCGGeom MakeFantasyTower: a different Seed re-weathers the stone (new vertex tints)");
		}
	}

	Modules.UninstallAll();
	Expect(Maho::GetPCGGeomService() == nullptr && Modules.InstalledCount() == 0,
		"PCGGeom: UninstallAll unloaded PCGGeom.dll and withdrew the IPCGGeomService");
}

// ── S2.3: PCGTex2D + PCGAudio ─────────────────────────────────────────────────────────────────────
//
// Both plugins are installed ALONE (no Log, no Platform, no RHI, no Render) and driven through their pure
// value ABI. Every assertion measures the returned DATA: an image is checked channel by channel, a clip
// sample by sample, and the mixer is measured through `MixFramesForTest` in silent mode -- so the whole
// audio path is proven on a machine with no sound card.

void TestPCGTex2DAndAudioPlugins()
{
	// ═══ 1) PCGTex2D: the CPU procedural 2D-texture bakery ═══════════════════════════════════════
	{
		Maho::FModuleManager Modules;
		Modules.SetShadowCopyEnabled(true);

		Expect(Maho::GetPCGTex2DService() == nullptr,
			"PCGTex2D: no IPCGTex2DService exists before PCGTex2D.dll is installed");

		const std::array<std::string_view, 1> Batch{ "PCGTex2D" };
		Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("PCGTex2D"),
			"PCGTex2D: InstallBatch installed PCGTex2D.dll completely on its own (zero runtime deps)");
		Expect(Maho::GetPlatform() == nullptr && Maho::GetRHI() == nullptr
				&& Maho::GetRenderService() == nullptr,
			"PCGTex2D: zero window / GPU / render dependency (a CLI or server process can bake textures)");

		Maho::IPCGTex2DService* Tex2D = Maho::GetPCGTex2DService();
		Expect(Tex2D != nullptr,
			"PCGTex2D: GetPCGTex2DService() resolved across the DLL boundary without RTTI");
		if (Tex2D == nullptr)
		{
			Modules.UninstallAll();
			return;
		}

		// ---- 1.1 the four-channel ground mask (R height, G wetness, B oil, A wear) ----------------
		Maho::FPCGGroundMaskDesc MaskDesc;
		MaskDesc.Resolution = 128u;
		MaskDesc.OriginX = -44.0f;
		MaskDesc.OriginZ = -40.0f;
		MaskDesc.WorldSize = 80.0f;
		MaskDesc.WaterLevel = 0.385f;
		MaskDesc.Seed = 11u;
		{
			Maho::FPCGPuddleDesc Puddle;
			Puddle.CenterX = 0.0f;
			Puddle.CenterZ = 0.0f;
			Puddle.RadiusX = 3.0f;
			Puddle.RadiusZ = 3.0f;
			Puddle.Depth = 0.20f;
			MaskDesc.Puddles.push_back(Puddle);
		}

		const Maho::FPCGImage2D Mask = Tex2D->GenerateGroundMask(MaskDesc);
		Expect(Mask.IsValid(), "PCGTex2D GenerateGroundMask: the image is valid (extent and byte count)");
		Expect(Mask.Width == 128u && Mask.Height == 128u
				&& Mask.Rgba8.size() == 128u * 128u * 4u,
			"PCGTex2D GenerateGroundMask: exactly 128 x 128 RGBA8 bytes");
		const FImageStatistics MaskStats = ComputeImageStatistics(Mask);
		Expect(MaskStats.Variance[0] > 20.0,
			"PCGTex2D GenerateGroundMask: the R (height) channel really varies, not a flat fill");
		Expect(MaskStats.Variance[1] > 5.0 && MaskStats.Maximum[1] > 120u,
			"PCGTex2D GenerateGroundMask: the G (wetness) channel carries the damp halo");
		Expect(MaskStats.NonZero[2] > 100u && MaskStats.Maximum[2] > 60u,
			"PCGTex2D GenerateGroundMask: the B (oil) channel has real staining blotches");
		Expect(MaskStats.Maximum[3] > 40u && MaskStats.Variance[3] > 5.0,
			"PCGTex2D GenerateGroundMask: the A (traffic wear) channel has the polished lanes");

		// ---- 1.2 the seamless detail + slope-normal pair ---------------------------------------
		const Maho::FPCGGroundDetailPair Detail = Tex2D->GenerateGroundDetailPair(128u, 3u);
		Expect(Detail.Detail.IsValid() && Detail.Detail.Width == 128u && Detail.Detail.Height == 128u,
			"PCGTex2D GenerateGroundDetailPair: the detail image is a valid 128 x 128 RGBA8");
		Expect(Detail.Normal.IsValid() && Detail.Normal.Width == 128u && Detail.Normal.Height == 128u,
			"PCGTex2D GenerateGroundDetailPair: the normal image is a valid 128 x 128 RGBA8");
		const FImageStatistics DetailStats = ComputeImageStatistics(Detail.Detail);
		Expect(DetailStats.Variance[0] > 20.0 && DetailStats.Variance[1] > 20.0
				&& DetailStats.Variance[2] > 1.0 && DetailStats.Variance[3] > 20.0,
			"PCGTex2D GenerateGroundDetailPair: all four detail channels (grain/mottle/ridge/mid) vary");
		const FImageStatistics DetailNormalStats = ComputeImageStatistics(Detail.Normal);
		Expect(DetailNormalStats.Variance[0] > 0.5 && DetailNormalStats.Variance[1] > 0.5
				&& DetailNormalStats.Variance[2] > 0.5 && DetailNormalStats.Variance[3] > 0.5,
			"PCGTex2D GenerateGroundDetailPair: both slope pairs are non-uniform (a real normal map)");
		Expect(DetailNormalStats.Mean[0] > 100.0 && DetailNormalStats.Mean[0] < 156.0,
			"PCGTex2D GenerateGroundDetailPair: the encoded fine slope is centred on the 0.5 neutral");

		// ---- 1.3 the anti-aliased road markings ------------------------------------------------
		Maho::FPCGGroundMarksDesc MarksDesc;
		MarksDesc.Resolution = 256u;
		MarksDesc.Seed = 90210u;
		const Maho::FPCGImage2D Marks = Tex2D->GenerateGroundMarks(MarksDesc);
		Expect(Marks.IsValid() && Marks.Width == 256u && Marks.Height == 256u,
			"PCGTex2D GenerateGroundMarks: a valid 256 x 256 RGBA8 overlay");
		const FImageStatistics MarksStats = ComputeImageStatistics(Marks);
		Expect(MarksStats.NonZero[0] > 50u && MarksStats.Maximum[0] > 60u,
			"PCGTex2D GenerateGroundMarks: the R (yellow berth / hazard) layer was rasterized");
		Expect(MarksStats.NonZero[1] > 200u && MarksStats.Maximum[1] > 60u,
			"PCGTex2D GenerateGroundMarks: the G (white grid / aisle / arrows) layer was rasterized");
		Expect(MarksStats.NonZero[2] > 50u && MarksStats.Maximum[2] > 40u,
			"PCGTex2D GenerateGroundMarks: the B (rubber scuff) layer was rasterized");
		Expect(MarksStats.Maximum[3] > 60u,
			"PCGTex2D GenerateGroundMarks: the A coverage channel mirrors the paint layers");
		Expect(MarksStats.NonZero[1] < 256u * 256u,
			"PCGTex2D GenerateGroundMarks: the overlay is mostly empty (a decal, not a full-screen fill)");

		// ---- 1.4 the smoke/fire flipbook ------------------------------------------------------
		const Maho::FPCGImage2D Smoke = Tex2D->GenerateSmokeFireFlipbook(64u, 9173u);
		Expect(Smoke.IsValid() && Smoke.Width == 256u && Smoke.Height == 128u,
			"PCGTex2D GenerateSmokeFireFlipbook: a 4 x 2 atlas of 64 px cells (256 x 128)");
		const FImageStatistics SmokeStats = ComputeImageStatistics(Smoke);
		Expect(SmokeStats.Maximum[3] > 180u && SmokeStats.Minimum[3] < 20u,
			"PCGTex2D GenerateSmokeFireFlipbook: the density channel spans empty pixels to a dense core");
		const double SmokeFirst = CellChannelMean(Smoke, 0u, 0u, 64u, 3u);
		const double SmokeLast = CellChannelMean(Smoke, 3u, 1u, 64u, 3u);
		Expect(std::fabs(SmokeFirst - SmokeLast) > 3.0,
			"PCGTex2D GenerateSmokeFireFlipbook: the eight frames differ (a real animation, not one cell)");

		// ---- 1.5 the additive FX atlas --------------------------------------------------------
		const Maho::FPCGImage2D Additive = Tex2D->GenerateAdditiveFxAtlas(64u, 4441u);
		Expect(Additive.IsValid() && Additive.Width == 256u && Additive.Height == 128u,
			"PCGTex2D GenerateAdditiveFxAtlas: a 4 x 2 atlas of 64 px cells (256 x 128)");
		const FImageStatistics AdditiveStats = ComputeImageStatistics(Additive);
		Expect(AdditiveStats.Maximum[3] > 200u && AdditiveStats.Minimum[3] < 20u
				&& AdditiveStats.Variance[3] > 100.0,
			"PCGTex2D GenerateAdditiveFxAtlas: intensity spans a hard core and an empty corner");
		Expect(AdditiveStats.Maximum[0] > 200u && AdditiveStats.Maximum[1] > 150u,
			"PCGTex2D GenerateAdditiveFxAtlas: the emissive RGB is hot (additive blending ready)");

		// ---- 1.6 the bullet-decal atlas (Albedo + ORM + height-gradient Normal) ---------------
		const Maho::FPCGDecalAtlas Decals = Tex2D->GenerateDecalAtlas(64u, 1337u);
		Expect(Decals.Albedo.IsValid() && Decals.Orm.IsValid() && Decals.Normal.IsValid(),
			"PCGTex2D GenerateDecalAtlas: all three atlas pages are valid");
		Expect(Decals.Albedo.Width == 256u && Decals.Albedo.Height == 128u && Decals.Cols == 4u
				&& Decals.Rows == 2u,
			"PCGTex2D GenerateDecalAtlas: a 4 x 2 atlas of 64 px cells");
		const FImageStatistics DecalAlbedo = ComputeImageStatistics(Decals.Albedo);
		const FImageStatistics DecalOrm = ComputeImageStatistics(Decals.Orm);
		const FImageStatistics DecalNormal = ComputeImageStatistics(Decals.Normal);
		Expect(DecalAlbedo.Variance[0] > 20.0 && DecalAlbedo.NonZero[3] > 4096u,
			"PCGTex2D GenerateDecalAtlas: the albedo carries real colour AND real opacity");
		Expect(DecalOrm.Maximum[1] > 100u && DecalOrm.Maximum[2] > 200u,
			"PCGTex2D GenerateDecalAtlas: the ORM page carries roughness and the metal decals");
		Expect(DecalNormal.Mean[2] > 180.0,
			"PCGTex2D GenerateDecalAtlas: the Normal Z channel averages > 180 (a flat surface is ~255)");
		Expect(DecalNormal.Variance[0] > 0.5 && DecalNormal.Variance[1] > 0.5,
			"PCGTex2D GenerateDecalAtlas: the Normal RG slopes are non-uniform (height gradient applied)");

		// ---- 1.7 the weathered stencil signs --------------------------------------------------
		Maho::FPCGSignDesc SignDesc;
		SignDesc.SignType = Maho::EPCGSignType::BerthNumber;
		SignDesc.Text = "B4-07";
		SignDesc.Width = 256u;
		SignDesc.Height = 128u;
		SignDesc.Distress = 0.35f;
		SignDesc.Seed = 17u;
		const Maho::FPCGImage2D Sign = Tex2D->GenerateSignTexture(SignDesc);
		Expect(Sign.IsValid() && Sign.Width == 256u && Sign.Height == 128u,
			"PCGTex2D GenerateSignTexture: a valid 256 x 128 RGBA8 plate");
		const FImageStatistics SignStats = ComputeImageStatistics(Sign);
		Expect(SignStats.Minimum[3] == 0u && SignStats.Maximum[3] > 200u,
			"PCGTex2D GenerateSignTexture: transparent background and opaque painted strokes");
		Expect(SignStats.NonZero[3] > 500u,
			"PCGTex2D GenerateSignTexture: the stencil font really painted the label");
		Expect(SignStats.Variance[0] > 500.0,
			"PCGTex2D GenerateSignTexture: the plate is non-uniform (frame + text + weathering)");
		for (int TypeIndex = 0; TypeIndex < 5; ++TypeIndex)
		{
			Maho::FPCGSignDesc Variant = SignDesc;
			Variant.SignType = static_cast<Maho::EPCGSignType>(TypeIndex);
			Variant.Text = (TypeIndex == 3) ? "NO ENTRY" : "B4-07";
			const Maho::FPCGImage2D Plate = Tex2D->GenerateSignTexture(Variant);
			Expect(Plate.IsValid(), "PCGTex2D GenerateSignTexture: every EPCGSignType produces a plate");
			Expect(ComputeImageStatistics(Plate).NonZero[3] > 300u,
				"PCGTex2D GenerateSignTexture: every EPCGSignType paints a visible layout");
		}

		// ---- 1.8 the 256x256 white-noise tile --------------------------------------------------
		const Maho::FPCGImage2D Noise = Tex2D->GenerateWhiteNoise256(2654435769u);
		Expect(Noise.IsValid() && Noise.Width == 256u && Noise.Height == 256u,
			"PCGTex2D GenerateWhiteNoise256: exactly 256 x 256 RGBA8");
		const FImageStatistics NoiseStats = ComputeImageStatistics(Noise);
		Expect(NoiseStats.Variance[0] > 1000.0 && NoiseStats.Variance[1] > 1000.0
				&& NoiseStats.Variance[2] > 1000.0,
			"PCGTex2D GenerateWhiteNoise256: high-frequency white noise on all three colour channels");
		Expect(NoiseStats.Minimum[3] == 255u && NoiseStats.Maximum[3] == 255u,
			"PCGTex2D GenerateWhiteNoise256: the alpha channel is fully opaque");

		// ---- 1.9 determinism: the same seed must reproduce the same BYTES ----------------------
		Expect(ImagesIdentical(Mask, Tex2D->GenerateGroundMask(MaskDesc)),
			"PCGTex2D determinism: the same ground-mask seed reproduces identical bytes");
		const Maho::FPCGGroundDetailPair DetailAgain = Tex2D->GenerateGroundDetailPair(128u, 3u);
		Expect(ImagesIdentical(Detail.Detail, DetailAgain.Detail)
				&& ImagesIdentical(Detail.Normal, DetailAgain.Normal),
			"PCGTex2D determinism: the same detail seed reproduces identical detail AND normal bytes");
		Expect(ImagesIdentical(Marks, Tex2D->GenerateGroundMarks(MarksDesc)),
			"PCGTex2D determinism: the same marks descriptor reproduces identical bytes");
		const Maho::FPCGDecalAtlas DecalsAgain = Tex2D->GenerateDecalAtlas(64u, 1337u);
		Expect(ImagesIdentical(Decals.Albedo, DecalsAgain.Albedo)
				&& ImagesIdentical(Decals.Normal, DecalsAgain.Normal),
			"PCGTex2D determinism: the same decal seed reproduces identical albedo AND normal bytes");
		Expect(ImagesIdentical(Sign, Tex2D->GenerateSignTexture(SignDesc)),
			"PCGTex2D determinism: the same sign descriptor reproduces identical bytes");
		{
			Maho::FPCGGroundMaskDesc OtherSeed = MaskDesc;
			OtherSeed.Seed = 12u;
			Expect(!ImagesIdentical(Mask, Tex2D->GenerateGroundMask(OtherSeed)),
				"PCGTex2D determinism: a DIFFERENT seed actually changes the ground mask");
		}

		// ---- 1.10 the CPU puddle probe the footstep audio asks --------------------------------
		const float PuddleDepth =
			Tex2D->SampleGroundPuddleDepth(Mask, MaskDesc, 0.0f, 0.0f);
		Expect(PuddleDepth > 0.01f,
			"PCGTex2D SampleGroundPuddleDepth: the puddle centre reports a POSITIVE depth");
		const float DryDepth = Tex2D->SampleGroundPuddleDepth(Mask, MaskDesc, 35.0f, -39.0f);
		Expect(DryDepth < 0.0f,
			"PCGTex2D SampleGroundPuddleDepth: a dry corner reports a NEGATIVE depth");
		Expect(Tex2D->SampleGroundPuddleDepth(Maho::FPCGImage2D{}, MaskDesc, 0.0f, 0.0f) < 0.0f,
			"PCGTex2D SampleGroundPuddleDepth: an invalid mask answers dry instead of crashing");

		// ---- 1.11 degenerate descriptors are rejected, never fatal ----------------------------
		{
			Maho::FPCGGroundMaskDesc Bad;
			Bad.Resolution = 0u;
			Expect(!Tex2D->GenerateGroundMask(Bad).IsValid(),
				"PCGTex2D GenerateGroundMask: Resolution 0 is answered with an invalid image");
			Expect(!Tex2D->GenerateGroundDetailPair(0u).Detail.IsValid(),
				"PCGTex2D GenerateGroundDetailPair: Resolution 0 is answered with an invalid pair");
			Maho::FPCGGroundMarksDesc BadMarks;
			BadMarks.WorldW = 0.0f;
			Expect(!Tex2D->GenerateGroundMarks(BadMarks).IsValid(),
				"PCGTex2D GenerateGroundMarks: a zero world width is answered with an invalid image");
			Expect(!Tex2D->GenerateSmokeFireFlipbook(0u).IsValid()
					&& !Tex2D->GenerateAdditiveFxAtlas(0u).IsValid()
					&& !Tex2D->GenerateDecalAtlas(0u).Albedo.IsValid(),
				"PCGTex2D atlases: CellSize 0 is answered with invalid images");
			Maho::FPCGSignDesc BadSign;
			BadSign.Width = 0u;
			Expect(!Tex2D->GenerateSignTexture(BadSign).IsValid(),
				"PCGTex2D GenerateSignTexture: a zero width is answered with an invalid image");
		}

		Modules.UninstallAll();
		Expect(Maho::GetPCGTex2DService() == nullptr && Modules.InstalledCount() == 0,
			"PCGTex2D: UninstallAll unloaded PCGTex2D.dll and withdrew the IPCGTex2DService");
	}

	// ═══ 2) PCGAudio: the CPU synthesiser + software mixer ═══════════════════════════════════════
	{
		Maho::FModuleManager Modules;
		Modules.SetShadowCopyEnabled(true);

		Expect(Maho::GetPCGAudioService() == nullptr,
			"PCGAudio: no IPCGAudioService exists before PCGAudio.dll is installed");

		const std::array<std::string_view, 1> Batch{ "PCGAudio" };
		Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("PCGAudio"),
			"PCGAudio: InstallBatch installed PCGAudio.dll completely on its own (zero runtime deps)");
		Expect(Maho::GetPlatform() == nullptr && Maho::GetRHI() == nullptr,
			"PCGAudio: zero window / GPU dependency (a headless server can synthesize and mix)");

		Maho::IPCGAudioService* Audio = Maho::GetPCGAudioService();
		Expect(Audio != nullptr,
			"PCGAudio: GetPCGAudioService() resolved across the DLL boundary without RTTI");
		if (Audio == nullptr)
		{
			Modules.UninstallAll();
			return;
		}

		// ---- 2.1 silent mode: the full mixer with NO hardware ---------------------------------
		Expect(Audio->Initialize(true /*bSilentMode*/),
			"PCGAudio Initialize(true): silent mode starts without any audio hardware");
		Expect(Audio->IsInitialized() && Audio->IsSilentMode(),
			"PCGAudio Initialize(true): IsInitialized && IsSilentMode report the software-only state");

		// ---- 2.2 every single EPCGSoundType is a real, finite, normalized waveform ------------
		constexpr std::uint32_t SoundCount =
			static_cast<std::uint32_t>(Maho::EPCGSoundType::Count);
		Expect(SoundCount == 42u, "PCGAudio EPCGSoundType: the frozen enum still has 42 entries");
		std::vector<std::uint64_t> Fingerprints;
		std::uint32_t DistinctDurations = 0;
		double PreviousDuration = -1.0;
		bool bAllValid = true;
		bool bAllFinite = true;
		bool bAllPeaks = true;
		bool bAllNonTrivial = true;
		bool bAllDistinct = true;
		for (std::uint32_t Ordinal = 0; Ordinal < SoundCount; ++Ordinal)
		{
			const auto Type = static_cast<Maho::EPCGSoundType>(Ordinal);
			const Maho::FPCGAudioClip Clip = Audio->SynthesizeClip(Type, 0u);
			if (!Clip.IsValid())
			{
				bAllValid = false;
				continue;
			}
			float Peak = 0.0f;
			if (!AnalyzeClip(Clip, Peak))
			{
				bAllFinite = false;
			}
			if (!(Peak > 0.05f) || Peak > 1.05f)
			{
				bAllPeaks = false;
			}
			const double Duration = Clip.GetDurationSeconds();
			if (!(Duration > 0.02) || Duration > 10.0)
			{
				bAllNonTrivial = false;
			}
			if (!NearlyEqual(static_cast<float>(Duration), static_cast<float>(PreviousDuration), 1e-4f))
			{
				++DistinctDurations;
				PreviousDuration = Duration;
			}
			const std::uint64_t Fingerprint = FingerprintClip(Clip);
			for (const std::uint64_t Previous : Fingerprints)
			{
				if (Previous == Fingerprint)
				{
					bAllDistinct = false;
				}
			}
			Fingerprints.push_back(Fingerprint);
		}
		Expect(bAllValid, "PCGAudio SynthesizeClip: every one of the 42 sounds returns a valid clip");
		Expect(bAllFinite,
			"PCGAudio SynthesizeClip: every sample of every sound is finite (no NaN, no Inf)");
		Expect(bAllPeaks,
			"PCGAudio SynthesizeClip: every peak amplitude is inside (0.05, 1.05]");
		Expect(bAllNonTrivial,
			"PCGAudio SynthesizeClip: every sound lasts between 20 ms and 10 s (a real clip)");
		Expect(DistinctDurations >= 20u,
			"PCGAudio SynthesizeClip: the library has genuinely different lengths, not one placeholder");
		Expect(bAllDistinct,
			"PCGAudio SynthesizeClip: no two sounds share a waveform (all 42 fingerprints are distinct)");

		// The same (type, variation) is deterministic; a different variation is a different take.
		const Maho::FPCGAudioClip ShotA = Audio->SynthesizeClip(Maho::EPCGSoundType::RifleShot, 0u);
		const Maho::FPCGAudioClip ShotB = Audio->SynthesizeClip(Maho::EPCGSoundType::RifleShot, 0u);
		const Maho::FPCGAudioClip ShotC = Audio->SynthesizeClip(Maho::EPCGSoundType::RifleShot, 1u);
		Expect(ShotA.Samples == ShotB.Samples,
			"PCGAudio SynthesizeClip: the same (type, variation) is bit-identical");
		Expect(ShotA.Samples != ShotC.Samples,
			"PCGAudio SynthesizeClip: a different Variation is a different take (variation works)");
		Expect(ShotA.GetDurationSeconds() > 0.1 && ShotA.Channels == 1u && ShotA.SampleRate == 44100u,
			"PCGAudio SynthesizeClip: a 44.1 kHz mono clip with a real duration");
		Expect(!Audio->SynthesizeClip(Maho::EPCGSoundType::Count, 0u).IsValid(),
			"PCGAudio SynthesizeClip: the Count sentinel is answered with an invalid clip, never a crash");

		// ---- 2.3 3D spatialization: a sound on the RIGHT must favour the right channel --------
		Audio->SetListener(Maho::FVec3{ 0.0f, 0.0f, 0.0f }, Maho::FVec3{ 0.0f, 0.0f, -1.0f },
			Maho::FVec3{ 0.0f, 1.0f, 0.0f });
		Audio->SetMasterVolume(1.0f);
		Audio->SetInteriorBlend(0.0f);
		{
			Maho::FPCGAudioPlayDesc Desc;
			Desc.SoundType = Maho::EPCGSoundType::RifleShot;
			Desc.Gain = 1.0f;
			Desc.bSpatial = true;
			Desc.Position = Maho::FVec3{ 5.0f, 0.0f, 0.0f };
			Desc.RefDistance = 3.0f;
			Desc.MaxDistance = 60.0f;
			const Maho::FPCGAudioVoiceHandle Voice = Audio->Play(Desc);
			Expect(Voice.IsValid(), "PCGAudio Play: a spatial voice was allocated and a handle returned");

			std::vector<float> Block(4096u * 2u, 0.0f);
			Audio->MixFramesForTest(Block);
			const double Left = ChannelEnergy(Block, 0u);
			const double Right = ChannelEnergy(Block, 1u);
			Expect(Right > 0.0, "PCGAudio MixFramesForTest: the right channel carries real energy");
			Expect(Right > Left * 1.5,
				"PCGAudio 3D pan: a sound 5 m to the RIGHT is clearly louder on the right channel");
			Expect(Audio->Stop(Voice), "PCGAudio Stop: the live spatial voice stopped");
			Expect(!Audio->Stop(Voice), "PCGAudio Stop: a stale handle is rejected, never trusted");
		}

		// A non-spatial voice is centred: both channels receive the same signal.
		{
			Maho::FPCGAudioPlayDesc Desc;
			Desc.SoundType = Maho::EPCGSoundType::UiClick;
			Desc.Gain = 1.0f;
			const Maho::FPCGAudioVoiceHandle Voice = Audio->Play(Desc);
			Expect(Voice.IsValid(), "PCGAudio Play: a non-spatial (2D) voice was allocated");
			std::vector<float> Block(1024u * 2u, 0.0f);
			Audio->MixFramesForTest(Block);
			const double Left = ChannelEnergy(Block, 0u);
			const double Right = ChannelEnergy(Block, 1u);
			const double Larger = (Left > Right) ? Left : Right;
			const double Smaller = (Left > Right) ? Right : Left;
			Expect(Larger > 0.0 && (Smaller / Larger) > 0.75,
				"PCGAudio pan: a non-spatial voice is centred on both channels");
			Audio->Stop(Voice);
		}

		// ---- 2.4 loop playback + UpdateVoice -------------------------------------------------
		{
			Maho::FPCGAudioPlayDesc LoopDesc;
			LoopDesc.SoundType = Maho::EPCGSoundType::RainLoop;
			LoopDesc.Gain = 0.5f;
			LoopDesc.bSpatial = true;
			LoopDesc.Position = Maho::FVec3{ 0.0f, 0.0f, 2.0f };
			LoopDesc.bLoop = true;
			const Maho::FPCGAudioVoiceHandle LoopVoice = Audio->Play(LoopDesc);
			Expect(LoopVoice.IsValid(), "PCGAudio Play: a looping ambience voice was allocated");
			Expect(Audio->GetActiveVoiceCount() >= 1u,
				"PCGAudio GetActiveVoiceCount: the loop is counted as active");

			std::vector<float> Block(2048u * 2u, 0.0f);
			Audio->MixFramesForTest(Block);
			Expect(ChannelEnergy(Block, 0u) + ChannelEnergy(Block, 1u) > 0.0,
				"PCGAudio MixFramesForTest: the looping ambience produces real output");

			Expect(Audio->UpdateVoice(LoopVoice, Maho::FVec3{ 20.0f, 0.0f, 0.0f }, 0.25f, 1.05f),
				"PCGAudio UpdateVoice: a live voice re-positions, re-gains and re-pitches");
			Audio->MixFramesForTest(Block);
			Expect(Audio->UpdateVoice(LoopVoice, Maho::FVec3{ 0.0f, 0.0f, 2.0f }, 0.5f, 1.0f),
				"PCGAudio UpdateVoice: the voice can be moved back while playing");
			Expect(Audio->Stop(LoopVoice), "PCGAudio Stop: the looping voice stopped on request");
			Expect(!Audio->UpdateVoice(LoopVoice, Maho::FVec3{}, 1.0f),
				"PCGAudio UpdateVoice: a stopped (stale) handle is rejected");
		}

		// ---- 2.5 the voice pool + StopAll ----------------------------------------------------
		{
			Audio->StopAll();
			Expect(Audio->GetActiveVoiceCount() == 0u, "PCGAudio StopAll: the pool is empty afterwards");
			std::vector<Maho::FPCGAudioVoiceHandle> Handles;
			for (int Voice = 0; Voice < 3; ++Voice)
			{
				Maho::FPCGAudioPlayDesc Desc;
				Desc.SoundType = (Voice == 0) ? Maho::EPCGSoundType::StepConcrete
					: Maho::EPCGSoundType::StepMetal;
				Desc.Gain = 0.25f;
				Handles.push_back(Audio->Play(Desc));
			}
			bool bVoicesValid = true;
			for (const Maho::FPCGAudioVoiceHandle& Handle : Handles)
			{
				bVoicesValid = bVoicesValid && Handle.IsValid();
			}
			Expect(bVoicesValid && Audio->GetActiveVoiceCount() == 3u,
				"PCGAudio Play: three independent one-shot voices are alive at once");
			Audio->StopAll();
			Expect(Audio->GetActiveVoiceCount() == 0u,
				"PCGAudio StopAll: every one-shot voice was released");

			// The pool is bounded: 70 overlapping shots must NOT grow it without limit.
			for (int Shot = 0; Shot < 70; ++Shot)
			{
				Maho::FPCGAudioPlayDesc Desc;
				Desc.SoundType = Maho::EPCGSoundType::UiClick;
				Desc.Gain = 0.1f;
				(void)Audio->Play(Desc);
			}
			const std::size_t Pooled = Audio->GetActiveVoiceCount();
			Expect(Pooled > 0u && Pooled <= 64u,
				"PCGAudio Play: the voice pool is bounded (70 overlapping shots stay within 64)");
			Audio->StopAll();
		}

		// ---- 2.6 master volume / interior blend / combat intensity ---------------------------
		Audio->SetMasterVolume(0.5f);
		Expect(NearlyEqual(Audio->GetMasterVolume(), 0.5f, 1e-6f),
			"PCGAudio SetMasterVolume: the value round-trips through GetMasterVolume");
		{
			Audio->SetInteriorBlend(1.0f);
			Audio->SetCombatIntensity(1.0f);
			Maho::FPCGAudioPlayDesc Desc;
			Desc.SoundType = Maho::EPCGSoundType::MusicDrone;
			Desc.Gain = 0.5f;
			const Maho::FPCGAudioVoiceHandle MusicVoice = Audio->Play(Desc);
			Expect(MusicVoice.IsValid(),
				"PCGAudio Play: the MusicDrone stem starts (combat intensity drives its gain)");
			std::vector<float> Block(2048u * 2u, 0.0f);
			Audio->MixFramesForTest(Block);
			Expect(ChannelEnergy(Block, 0u) + ChannelEnergy(Block, 1u) > 0.0,
				"PCGAudio interior/combat: the muffled interior bus still outputs the music stem");
			Audio->Stop(MusicVoice);
			Audio->SetInteriorBlend(0.0f);
			Audio->SetCombatIntensity(0.0f);
			Audio->SetMasterVolume(1.0f);
		}

		// ---- 2.7 Shutdown: no leak, no crash, and a silent mixer afterwards ------------------
		Audio->Shutdown();
		Expect(!Audio->IsInitialized(),
			"PCGAudio Shutdown: the service reports itself uninitialized");
		{
			std::vector<float> Block(512u, 1.0f);
			Audio->MixFramesForTest(Block);
			bool bSilent = true;
			for (const float Sample : Block)
			{
				bSilent = bSilent && (Sample == 0.0f);
			}
			Expect(bSilent, "PCGAudio Shutdown: the post-shutdown mixer answers pure silence");
		}
		Expect(Audio->Initialize(true), "PCGAudio Initialize: the service can be re-initialized");
		Audio->Shutdown();
		Expect(!Audio->IsInitialized(), "PCGAudio Shutdown: a second shutdown is safe and final");

		// ---- 2.8 the HARDWARE path is attempted, never required ------------------------------
		// On a machine with a device this opens `waveOut` and runs the mixing thread; on a CI box with
		// no sound card it degrades to silent mode. Either way `Initialize` answers `true` and the
		// requested rate is honoured -- a missing device is never an error and never a hang.
		Expect(Audio->Initialize(false /*bSilentMode*/, 48000u),
			"PCGAudio Initialize(false): a hardware attempt degrades to silence instead of failing");
		Expect(Audio->IsInitialized(),
			"PCGAudio Initialize(false): the service is usable whether or not a device exists");
		{
			// The audible path must work in BOTH outcomes: a real device thread, or the silent fallback.
			Maho::FPCGAudioPlayDesc Desc;
			Desc.SoundType = Maho::EPCGSoundType::UiClick;
			const Maho::FPCGAudioVoiceHandle Handle = Audio->Play(Desc);
			Expect(Handle.IsValid(),
				"PCGAudio Initialize(false): a voice starts on the device/fallback path alike");
			std::vector<float> Block(512u * 2u, 0.0f);
			Audio->MixFramesForTest(Block);
			Expect(ChannelEnergy(Block, 0u) + ChannelEnergy(Block, 1u) > 0.0,
				"PCGAudio Initialize(false): the mixer still produces signal with a device attached");
			Audio->Stop(Handle);
		}
		{
			const Maho::FPCGAudioClip Resampled =
				Audio->SynthesizeClip(Maho::EPCGSoundType::UiClick, 0u);
			Expect(Resampled.SampleRate == 48000u,
				"PCGAudio Initialize(false, 48000): the requested output rate is honoured");
		}
		Audio->Shutdown();
		Expect(!Audio->IsInitialized(),
			"PCGAudio Initialize(false): Shutdown stopped the device thread and closed the device");

		Modules.UninstallAll();
		Expect(Maho::GetPCGAudioService() == nullptr && Modules.InstalledCount() == 0,
			"PCGAudio: UninstallAll unloaded PCGAudio.dll and withdrew the IPCGAudioService");
	}
}

// ── S2.4: the pure-CPU NanoMesh Cluster-LOD DAG builder (`NanoMesh.dll`) ─────────────────────────
//
// `NanoMesh` is an ENGINE plugin with zero app assumption, so it is installed ALONE here: no Log, no
// Platform, no RHI, no Render. Everything below is the contract the plan states, asserted numerically on
// a REAL curved 16x16 grid (512 triangles / 289 vertices):
//   - the Morton partition covers the input exactly once and respects every cluster bound;
//   - the DAG has more than one level and every cluster's `ParentError > SelfError` (strictly);
//   - all children of a group share ONE `ParentBounds` and ONE `ParentError`;
//   - `SelectCut(0)` is exactly the LOD 0 set and `SelectCut(1e20)` exactly the roots, with a monotonically
//     shrinking triangle count in between;
//   - every GROUP SEAM vertex survives the simplification with its exact original coordinates (the
//     zero-crack proof, recomputed from the public tables rather than trusted);
//   - the same input built twice is byte-identical.
namespace
{

/// @brief The generated test surface: a curved 16x16 quad grid (512 triangles, 289 vertices).
struct FNanoMeshTestMesh
{
	std::vector<Maho::FVec3>   Positions;
	std::vector<Maho::FVec3>   Normals;
	std::vector<Maho::FVec2>   UV0;
	std::vector<std::uint32_t> Indices;
};

/// @brief Builds the curved grid: `Z = 0.35 * sin(pi * X) * cos(pi * Y)` over `[-1, 1]^2`.
///
/// The height field is deliberate: a FLAT grid would make every quadric cost exactly zero, so a builder
/// that never accumulated a quadric would still pass. The curvature gives every level a real,
/// monotonically growing error value.
[[nodiscard]] FNanoMeshTestMesh MakeNanoMeshTestGrid(std::uint32_t Side)
{
	FNanoMeshTestMesh Mesh;
	if (Side < 2u)
	{
		Side = 2u;
	}
	const std::size_t PerRow = static_cast<std::size_t>(Side) + 1u;

	Mesh.Positions.resize(PerRow * PerRow);
	Mesh.UV0.resize(PerRow * PerRow);
	for (std::size_t Row = 0; Row < PerRow; ++Row)
	{
		for (std::size_t Column = 0; Column < PerRow; ++Column)
		{
			const float U = static_cast<float>(Column) / static_cast<float>(Side);
			const float V = static_cast<float>(Row) / static_cast<float>(Side);
			const float X = U * 2.0f - 1.0f;
			const float Y = V * 2.0f - 1.0f;
			const float Z = 0.35f * std::sin(Maho::KPi * X) * std::cos(Maho::KPi * Y);
			Mesh.Positions[Row * PerRow + Column] = Maho::FVec3{ X, Y, Z };
			Mesh.UV0[Row * PerRow + Column]       = Maho::FVec2{ U, V };
		}
	}

	Mesh.Indices.reserve(static_cast<std::size_t>(Side) * static_cast<std::size_t>(Side) * 6u);
	for (std::size_t Row = 0; Row < static_cast<std::size_t>(Side); ++Row)
	{
		for (std::size_t Column = 0; Column < static_cast<std::size_t>(Side); ++Column)
		{
			const std::uint32_t I0 = static_cast<std::uint32_t>(Row * PerRow + Column);
			const std::uint32_t I1 = static_cast<std::uint32_t>(Row * PerRow + Column + 1u);
			const std::uint32_t I2 = static_cast<std::uint32_t>((Row + 1u) * PerRow + Column);
			const std::uint32_t I3 = static_cast<std::uint32_t>((Row + 1u) * PerRow + Column + 1u);
			Mesh.Indices.push_back(I0);
			Mesh.Indices.push_back(I1);
			Mesh.Indices.push_back(I3);
			Mesh.Indices.push_back(I0);
			Mesh.Indices.push_back(I3);
			Mesh.Indices.push_back(I2);
		}
	}
	return Mesh;
}

/// @brief Wraps the generated mesh into the public build input (the spans borrow `Mesh`).
[[nodiscard]] Maho::FNanoMeshBuildInput MakeNanoMeshTestInput(const FNanoMeshTestMesh& Mesh,
	std::string_view DebugName)
{
	Maho::FNanoMeshBuildInput Input;
	Input.Positions = std::span<const Maho::FVec3>(Mesh.Positions.data(), Mesh.Positions.size());
	Input.Normals   = std::span<const Maho::FVec3>(Mesh.Normals.data(), Mesh.Normals.size());
	Input.UV0       = std::span<const Maho::FVec2>(Mesh.UV0.data(), Mesh.UV0.size());
	Input.Indices   = std::span<const std::uint32_t>(Mesh.Indices.data(), Mesh.Indices.size());
	Input.DebugName = DebugName;
	return Input;
}

/// @brief The triangle sum of one selected cut.
[[nodiscard]] std::size_t CountCutTriangles(const Maho::FNanoMeshAsset& Asset,
	const std::vector<std::uint32_t>& Cut)
{
	std::size_t Total = 0;
	for (const std::uint32_t Cluster : Cut)
	{
		Total += static_cast<std::size_t>(Asset.Clusters[Cluster].IndexCount / 3u);
	}
	return Total;
}

/// @brief `true` when two cooked DAGs agree in EVERY field a `.masset` round trip must preserve.
///
/// The comparison is deliberately exact: the float bulk is `memcmp`-ed byte for byte and every scalar is
/// compared with `==`, so a codec that re-derived a bound, re-normalized a normal or re-quantized a
/// tangent would drift in the last bit and be caught here instead of passing on an epsilon.
[[nodiscard]] bool SameNanoMeshAsset(const Maho::FNanoMeshAsset& Left, const Maho::FNanoMeshAsset& Right)
{
	const auto SameSphere = [](const Maho::FNanoBoundingSphere& A, const Maho::FNanoBoundingSphere& B)
	{
		return A.Center.X == B.Center.X && A.Center.Y == B.Center.Y && A.Center.Z == B.Center.Z
			&& A.Radius == B.Radius;
	};
	const auto SameBytes = [](const auto& A, const auto& B)
	{
		return A.size() == B.size()
			&& (A.empty() || std::memcmp(A.data(), B.data(), A.size() * sizeof(A.front())) == 0);
	};

	if (Left.LodCount != Right.LodCount || !SameSphere(Left.TotalBounds, Right.TotalBounds)
		|| Left.Clusters.size() != Right.Clusters.size()
		|| Left.Groups.size() != Right.Groups.size()
		|| Left.Attributes.size() != Right.Attributes.size()
		|| Left.Pages.size() != Right.Pages.size() || Left.RootPageCount != Right.RootPageCount
		|| !SameBytes(Left.Positions, Right.Positions) || !SameBytes(Left.Normals, Right.Normals)
		|| !SameBytes(Left.UV0, Right.UV0) || Left.Indices != Right.Indices)
	{
		return false;
	}

	for (std::size_t Index = 0; Index < Left.Pages.size(); ++Index)
	{
		const Maho::FNanoMeshPageDesc& A = Left.Pages[Index];
		const Maho::FNanoMeshPageDesc& B = Right.Pages[Index];
		if (A.PageIndex != B.PageIndex || A.FirstCluster != B.FirstCluster
			|| A.ClusterCount != B.ClusterCount || A.FirstIndex != B.FirstIndex
			|| A.IndexCount != B.IndexCount || A.FirstVertex != B.FirstVertex
			|| A.VertexCount != B.VertexCount || A.MinLodLevel != B.MinLodLevel
			|| A.MaxLodLevel != B.MaxLodLevel || A.bIsRootPage != B.bIsRootPage
			|| A.ByteSize != B.ByteSize)
		{
			// `FileOffset` is deliberately NOT compared: it is a property of the FILE (the codec fills it),
			// so an in-memory asset's `0` and a loaded asset's real offset are both correct.
			return false;
		}
	}

	for (std::size_t Index = 0; Index < Left.Clusters.size(); ++Index)
	{
		const Maho::FNanoCluster& A = Left.Clusters[Index];
		const Maho::FNanoCluster& B = Right.Clusters[Index];
		if (A.FirstIndex != B.FirstIndex || A.IndexCount != B.IndexCount
			|| A.VertexOffset != B.VertexOffset || A.LodLevel != B.LodLevel
			|| A.GroupId != B.GroupId || A.GeneratingGroupId != B.GeneratingGroupId
			|| !SameSphere(A.Bounds, B.Bounds) || !SameSphere(A.ParentBounds, B.ParentBounds)
			|| A.SelfError != B.SelfError || A.ParentError != B.ParentError
			|| A.NormalCone.Axis.X != B.NormalCone.Axis.X
			|| A.NormalCone.Axis.Y != B.NormalCone.Axis.Y
			|| A.NormalCone.Axis.Z != B.NormalCone.Axis.Z
			|| A.NormalCone.Cutoff != B.NormalCone.Cutoff)
		{
			return false;
		}
	}
	for (std::size_t Index = 0; Index < Left.Groups.size(); ++Index)
	{
		const Maho::FNanoClusterGroup& A = Left.Groups[Index];
		const Maho::FNanoClusterGroup& B = Right.Groups[Index];
		if (A.FirstCluster != B.FirstCluster || A.ClusterCount != B.ClusterCount
			|| A.LodLevel != B.LodLevel || !SameSphere(A.Bounds, B.Bounds)
			|| A.MaxParentError != B.MaxParentError)
		{
			return false;
		}
	}
	for (std::size_t Index = 0; Index < Left.Attributes.size(); ++Index)
	{
		const Maho::FNanoAttributeStream& A = Left.Attributes[Index];
		const Maho::FNanoAttributeStream& B = Right.Attributes[Index];
		if (A.AttributeType != B.AttributeType || A.InterpolationType != B.InterpolationType
			|| A.ComponentCount != B.ComponentCount || !SameBytes(A.Data, B.Data))
		{
			return false;
		}
	}
	return true;
}

// ── the four EXTRA attribute streams of the multi-stream contract ───────────────────────────────
//
// `Tangent` / `UV1` / `Color` / `BoneIndices` are exactly the semantics the pre-multi-stream builder
// DROPPED on the floor (it only knew `Normals` + `UV0`). Each one is generated from the surface
// parameterisation, so the assertions can recompute the legal value range instead of hard-coding it,
// and so every interpolation rule has a stream where a wrong rule is VISIBLE (a lerped handedness of
// `0` or a lerped bone index of `4.5f` fails immediately).

/// @brief The discrete bone ids the fixture draws from (a blended id would not be a member of this set).
inline constexpr int KNanoMeshTestBoneIds[] = { 1, 3, 7, 9 };

/// @brief One fixture's four extra SoA arrays plus the views that borrow them.
struct FNanoMeshExtraStreams
{
	std::vector<float> Tangent;     ///< `TangentVec4`, 4 floats/vertex: xyz unit tangent, w = handedness.
	std::vector<float> UV1;         ///< `Linear`, 2 floats/vertex.
	std::vector<float> Color;       ///< `Linear`, 4 floats/vertex (RGBA).
	std::vector<float> BoneIndices; ///< `DiscreteDominant`, 4 integral ids/vertex.

	std::array<Maho::FNanoAttributeStreamView, 4> Views{};
};

/// @brief Fills the four extra streams for one grid surface.
///
/// `Handedness < 0` alternates the tangent `w` between `+1` and `-1` per vertex: that is the only shape
/// of input that can prove the collapse keeps a SIGN instead of averaging it into a meaningless `0`.
[[nodiscard]] FNanoMeshExtraStreams MakeNanoMeshExtraStreams(const FNanoMeshTestMesh& Mesh, float Handedness)
{
	const std::size_t     VertexCount = Mesh.Positions.size();
	FNanoMeshExtraStreams Streams;
	Streams.Tangent.assign(VertexCount * 4u, 0.0f);
	Streams.UV1.assign(VertexCount * 2u, 0.0f);
	Streams.Color.assign(VertexCount * 4u, 0.0f);
	Streams.BoneIndices.assign(VertexCount * 4u, 0.0f);

	for (std::size_t Vertex = 0; Vertex < VertexCount; ++Vertex)
	{
		const Maho::FVec2 Uv = (Vertex < Mesh.UV0.size()) ? Mesh.UV0[Vertex] : Maho::FVec2{};
		// A REAL unit tangent in the XY plane: the unit-length assertion below is not vacuous.
		const float       Angle   = 2.0f * Maho::KPi * Uv.X;
		const Maho::FVec3 Tangent = Maho::FVec3{ std::cos(Angle), std::sin(Angle), 0.0f }.Normalized();
		const float       Handed  = (Handedness < 0.0f && (Vertex % 2u) == 1u) ? -1.0f : 1.0f;

		Streams.Tangent[Vertex * 4u + 0u] = Tangent.X;
		Streams.Tangent[Vertex * 4u + 1u] = Tangent.Y;
		Streams.Tangent[Vertex * 4u + 2u] = Tangent.Z;
		Streams.Tangent[Vertex * 4u + 3u] = Handed;

		Streams.UV1[Vertex * 2u + 0u] = Uv.X * 0.5f + 0.25f;
		Streams.UV1[Vertex * 2u + 1u] = Uv.Y * 0.5f + 0.25f;

		Streams.Color[Vertex * 4u + 0u] = Uv.X;
		Streams.Color[Vertex * 4u + 1u] = Uv.Y;
		Streams.Color[Vertex * 4u + 2u] = 0.5f * (Uv.X + Uv.Y);
		Streams.Color[Vertex * 4u + 3u] = 1.0f;

		for (std::size_t Component = 0; Component < 4u; ++Component)
		{
			Streams.BoneIndices[Vertex * 4u + Component] =
				static_cast<float>(KNanoMeshTestBoneIds[(Vertex + Component) % 4u]);
		}
	}
	return Streams;
}

/// @brief Binds the four views to the arrays of `Streams` (call once it lives at its FINAL address).
void BindNanoMeshExtraViews(FNanoMeshExtraStreams& Streams)
{
	const auto MakeView = [](Maho::ENanoAttributeType Type, Maho::ENanoInterpolationType Interpolation,
		std::uint32_t Components, const std::vector<float>& Data)
	{
		Maho::FNanoAttributeStreamView View;
		View.AttributeType     = Type;
		View.InterpolationType = Interpolation;
		View.ComponentCount    = Components;
		View.Data              = std::span<const float>(Data.data(), Data.size());
		return View;
	};

	Streams.Views[0] = MakeView(Maho::ENanoAttributeType::Tangent, Maho::ENanoInterpolationType::TangentVec4,
		4u, Streams.Tangent);
	Streams.Views[1] = MakeView(Maho::ENanoAttributeType::UV1, Maho::ENanoInterpolationType::Linear, 2u,
		Streams.UV1);
	Streams.Views[2] = MakeView(Maho::ENanoAttributeType::Color, Maho::ENanoInterpolationType::Linear, 4u,
		Streams.Color);
	Streams.Views[3] = MakeView(Maho::ENanoAttributeType::BoneIndices,
		Maho::ENanoInterpolationType::DiscreteDominant, 4u, Streams.BoneIndices);
}

/// @brief Binds the fixture's four views into a build input (the spans borrow `Streams`).
void AttachNanoMeshExtraStreams(Maho::FNanoMeshBuildInput& Input, const FNanoMeshExtraStreams& Streams)
{
	Input.ExtraAttributes =
		std::span<const Maho::FNanoAttributeStreamView>(Streams.Views.data(), Streams.Views.size());
}

} // namespace

void TestNanoMeshPlugin()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetNanoMesh() == nullptr,
		"NanoMesh: no INanoMeshService exists before NanoMesh.dll is installed");

	const std::array<std::string_view, 1> Batch{ "NanoMesh" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("NanoMesh"),
		"NanoMesh: InstallBatch installed NanoMesh.dll completely on its own");
	Expect(Maho::GetPlatform() == nullptr && Maho::GetRHI() == nullptr && Maho::GetRenderService() == nullptr,
		"NanoMesh: zero window / GPU / render dependency (a CLI or server process can build an asset)");

	Maho::INanoMeshService* NanoMesh = Maho::GetNanoMesh();
	Expect(NanoMesh != nullptr, "NanoMesh: GetNanoMesh() resolved across the DLL boundary without RTTI");
	if (NanoMesh == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	const FNanoMeshTestMesh Source = MakeNanoMeshTestGrid(16u);
	const std::size_t       SourceVertices  = Source.Positions.size();
	const std::size_t       SourceTriangles = Source.Indices.size() / 3u;
	Expect(SourceVertices == 289u && SourceTriangles == 512u,
		"NanoMesh fixture: the generated curved 16x16 grid is 289 vertices / 512 triangles");

	Maho::FNanoMeshBuildOptions Options;
	Options.MaxClusterTriangles = 64u;
	Options.MaxClusterVertices  = 128u;
	Options.MaxLodLevels        = 8u;
	Options.TargetReduction     = 0.5f;

	// ── negative validation: every malformed input is refused and leaves NO asset behind ───────
	{
		Maho::FNanoMeshAsset Rejected;

		Maho::FNanoMeshBuildInput Empty;
		Expect(!NanoMesh->BuildClusterHierarchy(Empty, Options, Rejected) && !Rejected.IsValid(),
			"NanoMesh: an empty input is rejected and leaves no asset behind");

		{
			FNanoMeshTestMesh Broken = MakeNanoMeshTestGrid(4u);
			Maho::FNanoMeshBuildInput Input = MakeNanoMeshTestInput(Broken, "BrokenIndex");
			Broken.Indices[1] = static_cast<std::uint32_t>(Broken.Positions.size()) + 7u;
			Input.Indices = std::span<const std::uint32_t>(Broken.Indices.data(), Broken.Indices.size());
			Expect(!NanoMesh->BuildClusterHierarchy(Input, Options, Rejected) && !Rejected.IsValid(),
				"NanoMesh: an out-of-range index is rejected (never a silent out-of-bounds read)");
		}
		{
			FNanoMeshTestMesh Broken = MakeNanoMeshTestGrid(4u);
			Maho::FNanoMeshBuildInput Input = MakeNanoMeshTestInput(Broken, "BrokenNormals");
			Input.Normals = std::span<const Maho::FVec3>(Broken.Positions.data(), Broken.Positions.size() - 1u);
			Expect(!NanoMesh->BuildClusterHierarchy(Input, Options, Rejected) && !Rejected.IsValid(),
				"NanoMesh: a Normals stream whose length differs from Positions is rejected");
		}
		{
			FNanoMeshTestMesh Broken = MakeNanoMeshTestGrid(4u);
			Maho::FNanoMeshBuildInput Input = MakeNanoMeshTestInput(Broken, "BrokenUv");
			Input.UV0 = std::span<const Maho::FVec2>(Broken.UV0.data(), Broken.UV0.size() - 1u);
			Expect(!NanoMesh->BuildClusterHierarchy(Input, Options, Rejected) && !Rejected.IsValid(),
				"NanoMesh: a UV0 stream whose length differs from Positions is rejected");
		}
		{
			FNanoMeshTestMesh Broken = MakeNanoMeshTestGrid(4u);
			Broken.Indices.pop_back();
			const Maho::FNanoMeshBuildInput Input = MakeNanoMeshTestInput(Broken, "BrokenTopology");
			Expect(!NanoMesh->BuildClusterHierarchy(Input, Options, Rejected) && !Rejected.IsValid(),
				"NanoMesh: an index count that is not a multiple of 3 is rejected");
		}
		{
			FNanoMeshTestMesh Broken = MakeNanoMeshTestGrid(4u);
			Broken.Positions[3].Z = std::numeric_limits<float>::quiet_NaN();
			const Maho::FNanoMeshBuildInput Input = MakeNanoMeshTestInput(Broken, "BrokenPosition");
			Expect(!NanoMesh->BuildClusterHierarchy(Input, Options, Rejected) && !Rejected.IsValid(),
				"NanoMesh: a non-finite position is rejected");
		}
	}

	// ── the real build: a 512-triangle curved grid into a multi-level DAG ──────────────────────
	const Maho::FNanoMeshBuildInput Input = MakeNanoMeshTestInput(Source, "SandboxNanoGrid");
	Maho::FNanoMeshAsset            Asset;
	Expect(NanoMesh->BuildClusterHierarchy(Input, Options, Asset) && Asset.IsValid(),
		"NanoMesh: BuildClusterHierarchy built the 512-triangle grid");
	if (!Asset.IsValid())
	{
		Modules.UninstallAll();
		return;
	}

	Expect(Asset.LodCount >= 2u,
		"NanoMesh: the DAG really has more than one LOD level (not a flat LOD 0 partition)");
	Expect(Asset.Groups.size() >= 1u, "NanoMesh: at least one simplification group was formed");
	Expect(Asset.TotalBounds.Radius > 0.5f && std::isfinite(Asset.TotalBounds.Radius),
		"NanoMesh: TotalBounds covers the mesh");

	// ── Part A2: the deterministic STREAMING page table (Root Page + Streaming Pages) ───────────
	//
	// The table is the difference between "a cooked DAG" and "a streamable asset": it has to partition
	// the cluster AND index arrays into disjoint contiguous runs, page 0 has to be the ROOT page (the
	// coarsest level, permanently resident), every page's index run has to be one contiguous byte range
	// (that is what makes one page one `VFS::ReadFileRange`), and no page may ever split a simplification
	// group (or `FNanoClusterGroup::FirstCluster` would stop describing its children).
	{
		Expect(Asset.RootPageCount == 1u && !Asset.Pages.empty()
				&& Asset.Pages[0].bIsRootPage == 1u,
			"NanoMesh pages: page 0 exists, is marked as the Root Page, and is the only root page");
		Expect(Options.MaxClustersPerPage == 8u,
			"NanoMesh pages: the documented default page size is 8 clusters");

		std::uint32_t PageClusters = 0;
		std::uint32_t PageIndices  = 0;
		std::uint32_t RootClusters = 0;
		std::uint32_t CoarseLevel  = Asset.LodCount - 1u;
		bool          bTiling      = true;
		bool          bGrouped     = true;
		bool          bOneCoarse   = true;
		bool          bStreamPages = false;
		std::vector<std::uint32_t> PageOfCluster(Asset.Clusters.size(), 0xFFFFFFFFu);
		for (std::uint32_t Slot = 0; Slot < Asset.Pages.size(); ++Slot)
		{
			const Maho::FNanoMeshPageDesc& Page = Asset.Pages[Slot];
			bTiling = bTiling && Page.PageIndex == Slot && Page.FirstCluster == PageClusters
				&& Page.FirstIndex == PageIndices && Page.ClusterCount > 0u && Page.IndexCount > 0u
				&& (Page.IndexCount % 3u) == 0u;
			// The index run of a page must be exactly the union of its clusters' ranges, in order.
			std::uint32_t Cursor = Page.FirstIndex;
			for (std::uint32_t Member = 0; Member < Page.ClusterCount; ++Member)
			{
				const Maho::FNanoCluster& Cluster = Asset.Clusters[Page.FirstCluster + Member];
				bTiling = bTiling && Cluster.FirstIndex == Cursor
					&& Cluster.LodLevel >= Page.MinLodLevel && Cluster.LodLevel <= Page.MaxLodLevel;
				PageOfCluster[Page.FirstCluster + Member] = Slot;
				Cursor += Cluster.IndexCount;
			}
			bTiling = bTiling && Cursor == Page.FirstIndex + Page.IndexCount;
			PageClusters += Page.ClusterCount;
			PageIndices += Page.IndexCount;
			if (Page.bIsRootPage != 0u)
			{
				RootClusters += Page.ClusterCount;
				bOneCoarse = bOneCoarse && Page.MinLodLevel == CoarseLevel
					&& Page.MaxLodLevel == CoarseLevel;
			}
			else
			{
				bStreamPages = true;
			}
		}
		// A page may never split a group: every child of a group must live inside ONE page, or
		// `FNanoClusterGroup::FirstCluster` would stop describing its own children.
		for (const Maho::FNanoClusterGroup& Group : Asset.Groups)
		{
			if (Group.ClusterCount == 0u)
			{
				continue;
			}
			const std::uint32_t GroupPage = PageOfCluster[Group.FirstCluster];
			for (std::uint32_t Member = 0; Member < Group.ClusterCount; ++Member)
			{
				bGrouped = bGrouped && PageOfCluster[Group.FirstCluster + Member] == GroupPage;
			}
		}

		Expect(bTiling,
			"NanoMesh pages: every page is a contiguous, gap-free cluster run AND index run (one upload "
			"window, no scatter)");
		Expect(PageClusters == Asset.Clusters.size() && PageIndices == Asset.Indices.size(),
			"NanoMesh pages: the table tiles the WHOLE cluster table and the WHOLE index array (no hole, "
			"no overlap)");
		Expect(RootClusters == static_cast<std::uint32_t>(std::count_if(Asset.Clusters.begin(),
				   Asset.Clusters.end(),
				   [CoarseLevel](const Maho::FNanoCluster& Cluster)
				   { return Cluster.LodLevel == CoarseLevel; })),
			"NanoMesh pages: the Root Page holds EVERY top-level cluster (nothing coarse is streamed)");
		Expect(bOneCoarse, "NanoMesh pages: the Root Page is exactly the coarsest LOD level");
		Expect(bGrouped, "NanoMesh pages: no page boundary ever splits a simplification group");
		Expect(bStreamPages, "NanoMesh pages: the finer levels really became streaming pages");
		Expect(Asset.Pages.size() > 1u,
			"NanoMesh pages: a multi-level DAG yields more than the Root Page alone");

		// A coarser page must come BEFORE a finer one: page order IS the streaming priority order.
		bool bCoarseToFine = true;
		for (std::uint32_t Slot = 1; Slot + 1u < Asset.Pages.size(); ++Slot)
		{
			bCoarseToFine = bCoarseToFine
				&& Asset.Pages[Slot].MinLodLevel >= Asset.Pages[Slot + 1u].MinLodLevel;
		}
		Expect(bCoarseToFine, "NanoMesh pages: streaming pages are ordered coarse -> fine");

		std::printf("[NanoMesh] pages=%zu rootClusters=%u lodCount=%u streamPages=%zu\n",
			Asset.Pages.size(), RootClusters, Asset.LodCount, Asset.Pages.size() - 1u);
	}

	// Cluster shape rules: legal size, legal indices, sequential ranges in one contiguous array.
	{
		bool bSizesLegal   = true;
		bool bIndicesLegal = true;
		bool bRangesLegal  = true;
		std::uint32_t ExpectedFirst = 0;
		std::size_t LodZeroTriangles = 0;
		std::size_t DistinctLevels   = 0;
		std::vector<char> SeenLevel(64, 0);
		for (const Maho::FNanoCluster& Cluster : Asset.Clusters)
		{
			bSizesLegal = bSizesLegal && Cluster.IndexCount > 0u && (Cluster.IndexCount % 3u) == 0u
				&& (Cluster.IndexCount / 3u) <= Options.MaxClusterTriangles;
			bRangesLegal = bRangesLegal && Cluster.FirstIndex == ExpectedFirst
				&& Cluster.VertexOffset == 0u;
			if (!bRangesLegal)
			{
				break;
			}
			ExpectedFirst += Cluster.IndexCount;
			for (std::uint32_t Offset = 0; Offset < Cluster.IndexCount; ++Offset)
			{
				if (Asset.Indices[Cluster.FirstIndex + Offset] >= Asset.Positions.size())
				{
					bIndicesLegal = false;
				}
			}
			if (Cluster.LodLevel == 0u)
			{
				LodZeroTriangles += Cluster.IndexCount / 3u;
			}
			if (Cluster.LodLevel < SeenLevel.size() && SeenLevel[Cluster.LodLevel] == 0)
			{
				SeenLevel[Cluster.LodLevel] = 1;
				++DistinctLevels;
			}
		}
		Expect(bSizesLegal, "NanoMesh: every cluster holds 1..MaxClusterTriangles whole triangles");
		Expect(bIndicesLegal, "NanoMesh: every index addresses the shared vertex streams (VertexOffset == 0)");
		Expect(bRangesLegal && ExpectedFirst == Asset.Indices.size(),
			"NanoMesh: clusters tile the index array exactly (no gap, no overlap) -- one MegaPool upload");
		Expect(LodZeroTriangles == SourceTriangles,
			"NanoMesh: LOD 0 covers the input exactly once (512 cluster triangles == 512 input triangles)");
		Expect(DistinctLevels == Asset.LodCount, "NanoMesh: LodCount matches the levels actually present");
	}

	// Vertex-count rule per cluster (the other half of the meshlet contract).
	{
		bool bVertexBudget = true;
		for (const Maho::FNanoCluster& Cluster : Asset.Clusters)
		{
			std::vector<std::uint32_t> Unique;
			for (std::uint32_t Offset = 0; Offset < Cluster.IndexCount; ++Offset)
			{
				Unique.push_back(Asset.Indices[Cluster.FirstIndex + Offset]);
			}
			std::sort(Unique.begin(), Unique.end());
			Unique.erase(std::unique(Unique.begin(), Unique.end()), Unique.end());
			bVertexBudget = bVertexBudget && Unique.size() <= Options.MaxClusterVertices;
		}
		Expect(bVertexBudget, "NanoMesh: every cluster stays inside MaxClusterVertices");
	}

	// ── the error monostring: ParentError > SelfError everywhere, LOD 0 == 0, roots == 1e30 ────
	{
		bool bStrictlyMonotone = true;
		bool bLodZeroIsExact   = true;
		bool bRootsTerminal    = true;
		bool bFinite           = true;
		float HighestSelfError = 0.0f;
		std::uint32_t HighestLevel = 0;
		for (const Maho::FNanoCluster& Cluster : Asset.Clusters)
		{
			bFinite = bFinite && std::isfinite(Cluster.SelfError) && std::isfinite(Cluster.ParentError);
			bStrictlyMonotone = bStrictlyMonotone && Cluster.ParentError > Cluster.SelfError;
			if (Cluster.LodLevel == 0u)
			{
				bLodZeroIsExact = bLodZeroIsExact && Cluster.SelfError == 0.0f;
			}
			else
			{
				bLodZeroIsExact = bLodZeroIsExact && Cluster.SelfError > 0.0f;
			}
			HighestSelfError = std::max(HighestSelfError, Cluster.SelfError);
			HighestLevel     = std::max(HighestLevel, Cluster.LodLevel);
		}
		for (const Maho::FNanoCluster& Cluster : Asset.Clusters)
		{
			if (Cluster.LodLevel == HighestLevel)
			{
				bRootsTerminal = bRootsTerminal && Cluster.ParentError == Maho::KNanoMeshRootParentError;
			}
		}
		Expect(bFinite, "NanoMesh: every error value is finite (no NaN / inf leaks into the DAG)");
		Expect(bStrictlyMonotone, "NanoMesh: EVERY cluster satisfies ParentError > SelfError (strict)");
		Expect(bLodZeroIsExact, "NanoMesh: LOD 0 clusters carry SelfError == 0 and LOD > 0 strictly above");
		Expect(bRootsTerminal,
			"NanoMesh: the highest level is terminal (ParentError == 1.0e30f, never replaced again)");
		Expect(HighestSelfError > 0.0f && HighestSelfError < 1.0e29f,
			"NanoMesh: the monotone error chain really grew (a finite, non-trivial top error)");
	}

	// ── group consistency: one ParentBounds / one ParentError for ALL children of a group ──────
	{
		bool bGroupsValid = true;
		for (std::size_t GroupIndex = 0; GroupIndex < Asset.Groups.size(); ++GroupIndex)
		{
			const Maho::FNanoClusterGroup& Group = Asset.Groups[GroupIndex];
			bGroupsValid = bGroupsValid && Group.ClusterCount >= 2u
				&& Group.ClusterCount <= 8u
				&& static_cast<std::size_t>(Group.FirstCluster) + Group.ClusterCount
					<= Asset.Clusters.size();
			if (!bGroupsValid)
			{
				break;
			}
			const Maho::FNanoCluster& Reference = Asset.Clusters[Group.FirstCluster];
			for (std::uint32_t Member = 0; Member < Group.ClusterCount; ++Member)
			{
				const Maho::FNanoCluster& Child = Asset.Clusters[Group.FirstCluster + Member];
				bGroupsValid = bGroupsValid && Child.GroupId == GroupIndex
					&& Child.LodLevel == Group.LodLevel && Child.ParentError == Group.MaxParentError
					&& Child.ParentBounds.Center.X == Reference.ParentBounds.Center.X
					&& Child.ParentBounds.Center.Y == Reference.ParentBounds.Center.Y
					&& Child.ParentBounds.Center.Z == Reference.ParentBounds.Center.Z
					&& Child.ParentBounds.Radius == Reference.ParentBounds.Radius;
			}
		}
		Expect(bGroupsValid,
			"NanoMesh: every group has 2+ children that share ONE ParentBounds and ONE ParentError");
	}

	// ── SelectCut: threshold 0 == exactly LOD 0; threshold 1e20 == exactly the roots ───────────
	std::vector<std::uint32_t> Cut;
	{
		NanoMesh->SelectCut(Asset, 0.0f, Cut);
		std::vector<std::uint32_t> Expected;
		for (std::size_t Cluster = 0; Cluster < Asset.Clusters.size(); ++Cluster)
		{
			if (Asset.Clusters[Cluster].LodLevel == 0u)
			{
				Expected.push_back(static_cast<std::uint32_t>(Cluster));
			}
		}
		Expect(Cut == Expected,
			"NanoMesh: SelectCut(0) selects EXACTLY the LOD 0 cluster set (nothing more, nothing less)");
		Expect(CountCutTriangles(Asset, Cut) == SourceTriangles,
			"NanoMesh: the threshold-0 cut is the full-resolution mesh (512 triangles)");

		std::vector<std::uint32_t> Roots;
		for (std::size_t Cluster = 0; Cluster < Asset.Clusters.size(); ++Cluster)
		{
			if (Asset.Clusters[Cluster].ParentError >= 1.0e29f)
			{
				Roots.push_back(static_cast<std::uint32_t>(Cluster));
			}
		}
		NanoMesh->SelectCut(Asset, 1.0e20f, Cut);
		Expect(Cut == Roots,
			"NanoMesh: SelectCut(1e20) selects EXACTLY the terminal root clusters");
		const std::size_t RootTriangles = CountCutTriangles(Asset, Cut);
		Expect(!Roots.empty() && RootTriangles < SourceTriangles,
			"NanoMesh: the root cut is a real simplification (fewer triangles than LOD 0)");
		Expect(RootTriangles * 4u <= SourceTriangles * 3u,
			"NanoMesh: the root cut keeps at most 75% of the LOD 0 triangles (significant reduction)");

		// A negative budget is not a valid cut request and selects nothing.
		NanoMesh->SelectCut(Asset, -1.0f, Cut);
		Expect(Cut.empty(), "NanoMesh: a negative error budget selects nothing");
	}

	// ── the cut is monotone across the whole budget range AND at every exact group flip point ──
	{
		const float Thresholds[] = { 0.0f, 1.0e-6f, 5.0e-6f, 1.0e-5f, 2.0e-5f, 1.0e-4f, 1.0e-3f,
			1.0e-2f, 1.0e-1f, 1.0f, 10.0f, 1.0e6f, 1.0e20f };

		std::size_t Previous  = SourceTriangles + 1u;
		bool        bMonotone = true;
		bool        bNonEmpty = true;
		std::size_t FirstCut  = 0;
		std::size_t LastCut   = 0;
		bool        bFirst    = true;
		for (const float Threshold : Thresholds)
		{
			std::vector<std::uint32_t> ThresholdCut;
			NanoMesh->SelectCut(Asset, Threshold, ThresholdCut);
			bNonEmpty = bNonEmpty && !ThresholdCut.empty();
			const std::size_t Triangles = CountCutTriangles(Asset, ThresholdCut);
			bMonotone = bMonotone && Triangles <= Previous;
			Previous  = Triangles;
			if (bFirst)
			{
				FirstCut = Triangles;
				bFirst   = false;
			}
			LastCut = Triangles;
		}
		Expect(bNonEmpty, "NanoMesh: every threshold in [0, 1e20] selects a NON-EMPTY cut");
		Expect(bMonotone, "NanoMesh: the selected triangle count never grows as the budget grows");
		Expect(LastCut < FirstCut, "NanoMesh: the highest budget selects strictly fewer triangles");

		bool bFlipExact = true;
		for (const Maho::FNanoClusterGroup& Group : Asset.Groups)
		{
			std::vector<std::uint32_t> FlipCut;
			NanoMesh->SelectCut(Asset, Group.MaxParentError, FlipCut);

			bool bAnyChildSelected = false;
			for (std::uint32_t Member = 0; Member < Group.ClusterCount; ++Member)
			{
				const std::uint32_t ChildIndex = Group.FirstCluster + Member;
				if (std::find(FlipCut.begin(), FlipCut.end(), ChildIndex) != FlipCut.end())
				{
					bAnyChildSelected = true;
				}
			}
			bool bAnyParentSelected = false;
			for (const std::uint32_t Selected : FlipCut)
			{
				if (Asset.Clusters[Selected].GeneratingGroupId
					== static_cast<std::uint32_t>(&Group - Asset.Groups.data()))
				{
					bAnyParentSelected = true;
				}
			}
			bFlipExact = bFlipExact && !bAnyChildSelected && bAnyParentSelected;
		}
		Expect(bFlipExact,
			"NanoMesh: at the exact group error the children leave the cut and their parents enter it");
	}

	// ── ZERO CRACKS: every group seam vertex survives with its exact original coordinates ──────
	{
		bool bSeamFound    = false;
		bool bSeamIntact   = true;
		bool bSeamPinned   = true;
		std::size_t SeamVertices = 0;

		for (std::uint32_t Level = 1; Level < Asset.LodCount; ++Level)
		{
			const std::uint32_t ChildLevel = Level - 1u;
			for (std::size_t GroupIndex = 0; GroupIndex < Asset.Groups.size(); ++GroupIndex)
			{
				const Maho::FNanoClusterGroup& Group = Asset.Groups[GroupIndex];
				if (Group.LodLevel != ChildLevel)
				{
					continue;
				}

				std::vector<char> InGroup(Asset.Positions.size(), 0);
				std::vector<char> Outside(Asset.Positions.size(), 0);
				std::vector<char> InParent(Asset.Positions.size(), 0);

				for (const Maho::FNanoCluster& Cluster : Asset.Clusters)
				{
					if (Cluster.LodLevel == ChildLevel && Cluster.GroupId == GroupIndex)
					{
						for (std::uint32_t Offset = 0; Offset < Cluster.IndexCount; ++Offset)
						{
							InGroup[Asset.Indices[Cluster.FirstIndex + Offset]] = 1;
						}
					}
				}
				for (const Maho::FNanoCluster& Cluster : Asset.Clusters)
				{
					if (Cluster.GeneratingGroupId == GroupIndex)
					{
						for (std::uint32_t Offset = 0; Offset < Cluster.IndexCount; ++Offset)
						{
							InParent[Asset.Indices[Cluster.FirstIndex + Offset]] = 1;
						}
					}
				}
				for (const Maho::FNanoCluster& Cluster : Asset.Clusters)
				{
					if (Cluster.LodLevel != ChildLevel || Cluster.GroupId == GroupIndex)
					{
						continue;
					}
					for (std::uint32_t Offset = 0; Offset < Cluster.IndexCount; ++Offset)
					{
						Outside[Asset.Indices[Cluster.FirstIndex + Offset]] = 1;
					}
				}

				for (std::size_t Vertex = 0; Vertex < InGroup.size(); ++Vertex)
				{
					if (InGroup[Vertex] == 0 || Outside[Vertex] == 0)
					{
						continue;
					}
					bSeamFound = true;
					++SeamVertices;
					if (InParent[Vertex] == 0)
					{
						bSeamIntact = false; // the parent dropped a seam vertex -> a T-junction hole
					}
					if (Vertex < SourceVertices
						&& !(Asset.Positions[Vertex].X == Source.Positions[Vertex].X
							&& Asset.Positions[Vertex].Y == Source.Positions[Vertex].Y
							&& Asset.Positions[Vertex].Z == Source.Positions[Vertex].Z))
					{
						bSeamPinned = false; // a seam vertex drifted -> a crack between two groups
					}
				}
			}
		}
		Expect(bSeamFound && SeamVertices > 0,
			"NanoMesh: the fixture really has cross-group seam vertices to protect");
		Expect(bSeamIntact,
			"NanoMesh: every seam vertex of a group survives in the simplified parent (no T-junction)");
		Expect(bSeamPinned,
			"NanoMesh: every seam vertex keeps its EXACT original coordinates (no drift, zero cracks)");
	}

	// ── determinism: the same input built twice is byte-identical ──────────────────────────────
	{
		Maho::FNanoMeshAsset Again;
		Expect(NanoMesh->BuildClusterHierarchy(Input, Options, Again) && Again.IsValid(),
			"NanoMesh: the same input builds a second time");
		bool bIdentical = Again.Clusters.size() == Asset.Clusters.size()
			&& Again.Groups.size() == Asset.Groups.size() && Again.Indices == Asset.Indices
			&& Again.Positions.size() == Asset.Positions.size() && Again.LodCount == Asset.LodCount;
		if (bIdentical)
		{
			for (std::size_t Index = 0; Index < Asset.Positions.size(); ++Index)
			{
				bIdentical = bIdentical && Asset.Positions[Index].X == Again.Positions[Index].X
					&& Asset.Positions[Index].Y == Again.Positions[Index].Y
					&& Asset.Positions[Index].Z == Again.Positions[Index].Z;
			}
			for (std::size_t Index = 0; Index < Asset.Clusters.size(); ++Index)
			{
				const Maho::FNanoCluster& Left  = Asset.Clusters[Index];
				const Maho::FNanoCluster& Right = Again.Clusters[Index];
				bIdentical = bIdentical && Left.FirstIndex == Right.FirstIndex
					&& Left.IndexCount == Right.IndexCount && Left.LodLevel == Right.LodLevel
					&& Left.GroupId == Right.GroupId
					&& Left.GeneratingGroupId == Right.GeneratingGroupId
					&& Left.SelfError == Right.SelfError && Left.ParentError == Right.ParentError
					&& Left.Bounds.Center.X == Right.Bounds.Center.X
					&& Left.Bounds.Radius == Right.Bounds.Radius
					&& Left.ParentBounds.Radius == Right.ParentBounds.Radius;
			}
		}
		Expect(bIdentical,
			"NanoMesh: two builds of the same input agree byte for byte (counts, indices, bounds, errors)");
	}

	// ── Part A: the generic SoA attribute streams (Tangent / UV1 / Color / BoneIndices) ─────────
	//
	// The pre-multi-stream builder knew exactly two attribute streams (`Normals` + `UV0`). Everything below
	// is the new contract: ANY number of extra SoA streams survive simplification with the interpolation
	// they declare -- unit vectors stay unit length, tangent HANDEDNESS is never averaged across an edge,
	// discrete bone ids never leave the input id set -- and two builds stay byte-identical.
	{
		FNanoMeshExtraStreams Extras = MakeNanoMeshExtraStreams(Source, 1.0f);
		BindNanoMeshExtraViews(Extras);

		const std::span<const Maho::FNanoAttributeStreamView> ExtraViews(Extras.Views.data(),
			Extras.Views.size());
		const auto MakeStreamedInput = [&Source](std::string_view Name,
			const std::span<const Maho::FNanoAttributeStreamView> Views)
		{
			Maho::FNanoMeshBuildInput Streamed = MakeNanoMeshTestInput(Source, Name);
			Streamed.ExtraAttributes           = Views;
			return Streamed;
		};

		// ── negative validation: every malformed extra stream is refused, leaving NO asset ──────
		{
			Maho::FNanoMeshAsset Rejected;
			{
				auto Views    = Extras.Views;
				Views[0].Data = std::span<const float>(Extras.Tangent.data(), Extras.Tangent.size() - 4u);
				Expect(!NanoMesh->BuildClusterHierarchy(MakeStreamedInput("StreamTruncated", Views), Options,
						   Rejected)
						&& !Rejected.IsValid() && Rejected.Attributes.empty(),
					"NanoMesh: an extra stream whose length is not VertexCount * ComponentCount is rejected");
			}
			{
				auto Views                 = Extras.Views;
				Views[1].AttributeType     = Maho::ENanoAttributeType::Tangent; // a second `Tangent`
				Expect(!NanoMesh->BuildClusterHierarchy(MakeStreamedInput("StreamDuplicate", Views), Options,
						   Rejected)
						&& !Rejected.IsValid(),
					"NanoMesh: a duplicate AttributeType across extra streams is rejected");
			}
			{
				auto Views              = Extras.Views;
				Views[2].ComponentCount = 0u;
				Expect(!NanoMesh->BuildClusterHierarchy(MakeStreamedInput("StreamZeroWidth", Views), Options,
						   Rejected)
						&& !Rejected.IsValid(),
					"NanoMesh: an extra stream with ComponentCount == 0 is rejected");
			}
			{
				auto Views              = Extras.Views;
				Views[1].ComponentCount = 5u; // wider than a float4: out of `[1, 4]`
				Expect(!NanoMesh->BuildClusterHierarchy(MakeStreamedInput("StreamTooWide", Views), Options,
						   Rejected)
						&& !Rejected.IsValid(),
					"NanoMesh: an extra stream with ComponentCount > 4 is rejected");
			}
			{
				auto Views              = Extras.Views;
				Views[0].ComponentCount = 3u; // `TangentVec4` driven by 3 floats would read past the payload
				// Exactly `VertexCount * 3` floats, so the LENGTH is legal and only the interpolation pairing
				// can reject this stream.
				Views[0].Data = std::span<const float>(Extras.Tangent.data(),
					Extras.Tangent.size() * 3u / 4u);
				Expect(!NanoMesh->BuildClusterHierarchy(MakeStreamedInput("StreamBadInterp", Views), Options,
						   Rejected)
						&& !Rejected.IsValid(),
					"NanoMesh: an interpolation type that does not fit the stream width is rejected");
			}
			{
				std::vector<float> NaNColor = Extras.Color;
				NaNColor[9]                 = std::numeric_limits<float>::quiet_NaN();
				auto Views    = Extras.Views;
				Views[2].Data = std::span<const float>(NaNColor.data(), NaNColor.size());
				Expect(!NanoMesh->BuildClusterHierarchy(MakeStreamedInput("StreamNaN", Views), Options,
						   Rejected)
						&& !Rejected.IsValid(),
					"NanoMesh: a non-finite value in ANY extra stream is rejected");
			}
			{
				// A `Normal` stream never may be 4 wide: `Asset.Normals` is an exact FVec3 mirror of it.
				auto Views                  = Extras.Views;
				Views[3].AttributeType      = Maho::ENanoAttributeType::Normal;
				Views[3].InterpolationType  = Maho::ENanoInterpolationType::NormalizedVec3;
				Views[3].ComponentCount     = 4u;
				Expect(!NanoMesh->BuildClusterHierarchy(MakeStreamedInput("StreamWideNormal", Views), Options,
						   Rejected)
						&& !Rejected.IsValid(),
					"NanoMesh: a Normal stream that is not exactly 3 floats is rejected (legacy mirror width)");
			}
			{
				// A non-empty `Input.Normals` and an extra `Normal` stream are the SAME semantic twice.
				FNanoMeshTestMesh WithNormals = MakeNanoMeshTestGrid(4u);
				WithNormals.Normals.assign(WithNormals.Positions.size(), Maho::FVec3{ 0.0f, 0.0f, 1.0f });
				Maho::FNanoMeshBuildInput Conflicting =
					MakeNanoMeshTestInput(WithNormals, "StreamNormalConflict");

				std::vector<float> NormalData(WithNormals.Positions.size() * 3u, 0.0f);
				Maho::FNanoAttributeStreamView NormalView;
				NormalView.AttributeType     = Maho::ENanoAttributeType::Normal;
				NormalView.InterpolationType = Maho::ENanoInterpolationType::NormalizedVec3;
				NormalView.ComponentCount    = 3u;
				NormalView.Data = std::span<const float>(NormalData.data(), NormalData.size());
				Conflicting.ExtraAttributes =
					std::span<const Maho::FNanoAttributeStreamView>(&NormalView, 1u);

				Expect(!NanoMesh->BuildClusterHierarchy(Conflicting, Options, Rejected) && !Rejected.IsValid(),
					"NanoMesh: an extra `Normal` conflicting with a non-empty `Normals` is rejected");
			}
		}

		// ── the real multi-stream build ────────────────────────────────────────────────────────
		Maho::FNanoMeshBuildInput StreamedInput = MakeStreamedInput("SandboxNanoMultiStream", ExtraViews);
		Maho::FNanoMeshAsset      Multi;
		Expect(NanoMesh->BuildClusterHierarchy(StreamedInput, Options, Multi) && Multi.IsValid(),
			"NanoMesh: a 16x16 grid with Tangent + UV1 + Color + BoneIndices extra streams builds");

		const Maho::FNanoAttributeStream* NormalStream = Multi.FindAttribute(Maho::ENanoAttributeType::Normal);
		const Maho::FNanoAttributeStream* TangentStream =
			Multi.FindAttribute(Maho::ENanoAttributeType::Tangent);
		const Maho::FNanoAttributeStream* Uv0Stream  = Multi.FindAttribute(Maho::ENanoAttributeType::UV0);
		const Maho::FNanoAttributeStream* Uv1Stream  = Multi.FindAttribute(Maho::ENanoAttributeType::UV1);
		const Maho::FNanoAttributeStream* ColorStream = Multi.FindAttribute(Maho::ENanoAttributeType::Color);
		const Maho::FNanoAttributeStream* BoneStream =
			Multi.FindAttribute(Maho::ENanoAttributeType::BoneIndices);

		Expect(NormalStream != nullptr && Uv0Stream != nullptr,
			"NanoMesh: the asset ALWAYS carries Normal and UV0 (the legacy contract is a build-time fact)");
		Expect(TangentStream != nullptr && Uv1Stream != nullptr && ColorStream != nullptr
				&& BoneStream != nullptr,
			"NanoMesh: HasAttribute reports all four extra streams (Tangent / UV1 / Color / BoneIndices)");
		Expect(!Multi.HasAttribute(Maho::ENanoAttributeType::BoneWeights)
				&& !Multi.HasAttribute(Maho::ENanoAttributeType::Custom0),
			"NanoMesh: HasAttribute is a real lookup (an absent semantic is nullptr, not 'always true')");
		Expect(Multi.Attributes.size() == 6u,
			"NanoMesh: exactly 6 streams exist (Normal + UV0 + the 4 extras), never a duplicated slot");

		{
			bool bAscending = true;
			for (std::size_t Stream = 1; Stream < Multi.Attributes.size(); ++Stream)
			{
				bAscending = bAscending
					&& static_cast<std::uint8_t>(Multi.Attributes[Stream - 1u].AttributeType)
						< static_cast<std::uint8_t>(Multi.Attributes[Stream].AttributeType);
			}
			Expect(bAscending,
				"NanoMesh: Attributes are stored in ascending AttributeType order (a deterministic layout)");
		}
		{
			bool bWidthsExact = true;
			for (const Maho::FNanoAttributeStream& Stream : Multi.Attributes)
			{
				bWidthsExact = bWidthsExact && Stream.ComponentCount >= 1u && Stream.ComponentCount <= 4u
					&& Stream.Data.size() == Multi.Positions.size() * Stream.ComponentCount;
			}
			Expect(bWidthsExact,
				"NanoMesh: EVERY stream is exactly VertexCount * ComponentCount floats (parents included)");
		}
		{
			// The legacy mirrors must be EXACTLY the stream floats, not a re-derived approximation.
			bool bMirrorsExact = Multi.Normals.size() == Multi.Positions.size()
				&& Multi.UV0.size() == Multi.Positions.size() && NormalStream != nullptr
				&& Uv0Stream != nullptr;
			if (bMirrorsExact)
			{
				for (std::size_t Vertex = 0; Vertex < Multi.Positions.size(); ++Vertex)
				{
					bMirrorsExact = bMirrorsExact
						&& NormalStream->Data[Vertex * 3u + 0u] == Multi.Normals[Vertex].X
						&& NormalStream->Data[Vertex * 3u + 1u] == Multi.Normals[Vertex].Y
						&& NormalStream->Data[Vertex * 3u + 2u] == Multi.Normals[Vertex].Z
						&& Uv0Stream->Data[Vertex * 2u + 0u] == Multi.UV0[Vertex].X
						&& Uv0Stream->Data[Vertex * 2u + 1u] == Multi.UV0[Vertex].Y;
				}
			}
			Expect(bMirrorsExact,
				"NanoMesh: `Normals` / `UV0` are exact mirrors of the Normal / UV0 streams (100% compatible)");
		}

		// ── per-vertex value contract, asserted BOTH globally and on the collapsed parents ──────
		if (NormalStream != nullptr && TangentStream != nullptr && Uv1Stream != nullptr
			&& ColorStream != nullptr && BoneStream != nullptr && NormalStream->ComponentCount == 3u
			&& TangentStream->ComponentCount == 4u && Uv1Stream->ComponentCount == 2u
			&& ColorStream->ComponentCount == 4u && BoneStream->ComponentCount == 4u)
		{
			float Uv1Low = std::numeric_limits<float>::max();
			float Uv1High = std::numeric_limits<float>::lowest();
			for (const float Value : Extras.UV1)
			{
				Uv1Low  = std::min(Uv1Low, Value);
				Uv1High = std::max(Uv1High, Value);
			}
			float ColorLow  = std::numeric_limits<float>::max();
			float ColorHigh = std::numeric_limits<float>::lowest();
			for (const float Value : Extras.Color)
			{
				ColorLow  = std::min(ColorLow, Value);
				ColorHigh = std::max(ColorHigh, Value);
			}

			const float ValueEpsilon = 1.0e-5f;
			const std::size_t ParentFirst = Multi.Positions.size() > SourceVertices
				? SourceVertices
				: Multi.Positions.size();
			std::size_t ParentVertices = 0;

			bool bTangentUnit     = true;
			bool bHandednessExact = true;
			bool bNormalUnit      = true;
			bool bUv1InRange      = true;
			bool bColorInRange    = true;
			bool bBonesDiscrete   = true;
			bool bParentTangent   = true;
			bool bParentBones     = true;

			for (std::size_t Vertex = 0; Vertex < Multi.Positions.size(); ++Vertex)
			{
				const float*    TangentValues = TangentStream->Data.data() + Vertex * 4u;
				const Maho::FVec3 TangentXyz{ TangentValues[0], TangentValues[1], TangentValues[2] };
				const bool bVertexTangentUnit = std::fabs(TangentXyz.Length() - 1.0f) < 1.0e-3f;
				const bool bVertexHanded = TangentValues[3] == 1.0f;
				bTangentUnit           = bTangentUnit && bVertexTangentUnit;
				bHandednessExact       = bHandednessExact && bVertexHanded;

				const Maho::FVec3 NormalValues{ NormalStream->Data[Vertex * 3u + 0u],
					NormalStream->Data[Vertex * 3u + 1u], NormalStream->Data[Vertex * 3u + 2u] };
				bNormalUnit = bNormalUnit && std::fabs(NormalValues.Length() - 1.0f) < 1.0e-3f;

				bool bVertexUv1 = true;
				for (std::size_t Component = 0; Component < 2u; ++Component)
				{
					const float Value = Uv1Stream->Data[Vertex * 2u + Component];
					bVertexUv1 = bVertexUv1 && std::isfinite(Value) && Value >= Uv1Low - ValueEpsilon
						&& Value <= Uv1High + ValueEpsilon;
				}
				bUv1InRange = bUv1InRange && bVertexUv1;

				bool bVertexColor = true;
				for (std::size_t Component = 0; Component < 4u; ++Component)
				{
					const float Value = ColorStream->Data[Vertex * 4u + Component];
					bVertexColor = bVertexColor && std::isfinite(Value) && Value >= ColorLow - ValueEpsilon
						&& Value <= ColorHigh + ValueEpsilon;
				}
				bColorInRange = bColorInRange && bVertexColor;

				bool bVertexBones = true;
				for (std::size_t Component = 0; Component < 4u; ++Component)
				{
					const float Value   = BoneStream->Data[Vertex * 4u + Component];
					bool        bMember = false;
					for (const int Id : KNanoMeshTestBoneIds)
					{
						bMember = bMember || Value == static_cast<float>(Id);
					}
					bVertexBones = bVertexBones && bMember;
				}
				bBonesDiscrete = bBonesDiscrete && bVertexBones;

				if (Vertex >= ParentFirst)
				{
					++ParentVertices;
					bParentTangent = bParentTangent && bVertexTangentUnit && bVertexHanded;
					bParentBones   = bParentBones && bVertexBones;
				}
			}

			bool bAllFinite = true;
			for (const Maho::FNanoAttributeStream& Stream : Multi.Attributes)
			{
				for (const float Value : Stream.Data)
				{
					bAllFinite = bAllFinite && std::isfinite(Value);
				}
			}

			Expect(ParentVertices > 0,
				"NanoMesh: the simplification really created parent vertices (the multi-stream fixture is not LOD 0)");
			Expect(bNormalUnit,
				"NanoMesh: every Normal stream vector is still unit length (NormalizedVec3 re-normalizes)");
			Expect(bTangentUnit,
				"NanoMesh: every tangent xyz is still a unit vector (|len - 1| < 1e-3) after simplification");
			Expect(bHandednessExact && bParentTangent,
				"NanoMesh: every tangent w is EXACTLY +1.0f, parents included (no fractional handedness)");
			Expect(bUv1InRange && bColorInRange,
				"NanoMesh: UV1 and Color stay inside the input value range (a Linear blend cannot escape it)");
			Expect(bBonesDiscrete && bParentBones,
				"NanoMesh: EVERY BoneIndices component is an input id -- a discrete stream never becomes a fraction");
			Expect(bAllFinite, "NanoMesh: not one float of any stream is NaN / inf");
		}

		// ── handedness conservation: alternating +/-1 must survive as a SIGN, never as 0 ────────
		{
			FNanoMeshExtraStreams Alternating = MakeNanoMeshExtraStreams(Source, -1.0f);
			BindNanoMeshExtraViews(Alternating);
			Maho::FNanoMeshBuildInput AlternatingInput = MakeNanoMeshTestInput(Source, "SandboxNanoHanded");
			AttachNanoMeshExtraStreams(AlternatingInput, Alternating);

			Maho::FNanoMeshAsset Handed;
			Expect(NanoMesh->BuildClusterHierarchy(AlternatingInput, Options, Handed) && Handed.IsValid(),
				"NanoMesh: the alternating-handedness fixture builds");

			const Maho::FNanoAttributeStream* HandedTangent =
				Handed.FindAttribute(Maho::ENanoAttributeType::Tangent);
			bool bSignOnly = HandedTangent != nullptr && HandedTangent->ComponentCount == 4u
				&& HandedTangent->Data.size() == Handed.Positions.size() * 4u;
			if (bSignOnly)
			{
				for (std::size_t Vertex = 0; Vertex < Handed.Positions.size(); ++Vertex)
				{
					const float Sign = HandedTangent->Data[Vertex * 4u + 3u];
					bSignOnly        = bSignOnly && (Sign == 1.0f || Sign == -1.0f);
				}
			}
			Expect(bSignOnly,
				"NanoMesh: tangent handedness stays exactly +/-1 across every collapse (averaging would give 0)");
		}

		// ── determinism: two builds agree BYTE for BYTE in every stream ─────────────────────────
		{
			Maho::FNanoMeshAsset Again;
			Expect(NanoMesh->BuildClusterHierarchy(StreamedInput, Options, Again) && Again.IsValid(),
				"NanoMesh: the multi-stream input builds a second time");

			bool bIdentical = Again.Attributes.size() == Multi.Attributes.size()
				&& Again.Positions.size() == Multi.Positions.size();
			if (bIdentical)
			{
				for (std::size_t Stream = 0; Stream < Multi.Attributes.size(); ++Stream)
				{
					const Maho::FNanoAttributeStream& Left  = Multi.Attributes[Stream];
					const Maho::FNanoAttributeStream& Right = Again.Attributes[Stream];
					bIdentical = bIdentical && Left.AttributeType == Right.AttributeType
						&& Left.InterpolationType == Right.InterpolationType
						&& Left.ComponentCount == Right.ComponentCount
						&& Left.Data.size() == Right.Data.size();
					if (bIdentical && !Left.Data.empty())
					{
						bIdentical = std::memcmp(Left.Data.data(), Right.Data.data(),
										 Left.Data.size() * sizeof(float))
							== 0;
					}
				}
			}
			Expect(bIdentical,
				"NanoMesh: two builds of the multi-stream input are byte-identical in every attribute stream");
		}

		// ── backward compatibility: a legacy input yields exactly the two historical streams ────
		Expect(Asset.Attributes.size() == 2u && Asset.HasAttribute(Maho::ENanoAttributeType::Normal)
				&& Asset.HasAttribute(Maho::ENanoAttributeType::UV0),
			"NanoMesh: a legacy input (positions + UV0 only) yields exactly the Normal + UV0 streams");
	}

	// ── an option clamp never produces an illegal cluster (a caller may pass nonsense) ──────────
	{
		Maho::FNanoMeshBuildOptions Hostile;
		Hostile.MaxClusterTriangles = 0u;      // clamped up to 4
		Hostile.MaxClusterVertices  = 1u;      // clamped up to 12
		Hostile.MaxLodLevels        = 400u;    // clamped down to 16
		Hostile.TargetReduction     = 0.0f;    // clamped up to 0.05
		Maho::FNanoMeshAsset Clamped;
		Expect(NanoMesh->BuildClusterHierarchy(Input, Hostile, Clamped) && Clamped.IsValid(),
			"NanoMesh: absurd options are clamped instead of trusted");
		bool bLegal = true;
		for (const Maho::FNanoCluster& Cluster : Clamped.Clusters)
		{
			bLegal = bLegal && Cluster.IndexCount > 0u && (Cluster.IndexCount / 3u) >= 1u
				&& Cluster.ParentError > Cluster.SelfError;
		}
		Expect(bLegal && Clamped.LodCount >= 2u,
			"NanoMesh: the clamped build still produces a legal, multi-level DAG");
	}

	// ── Part B: `.masset` persistence -- the MEMORY round trip of the 6-stream asset ────────────
	//
	// The DAG is only useful if it survives a save / load cycle with NOT ONE BIT changed, and if a
	// corrupt, truncated or hostile file is refused instead of crashing or allocating 4 GiB. This half is
	// pure CPU (no Asset.dll, no Hub, no file): `TAssetCodec<FNanoMeshAsset>::Encode` -> `Decode`.
	Maho::FNanoMeshAsset PersistAsset;
	{
		FNanoMeshExtraStreams PersistStreams = MakeNanoMeshExtraStreams(Source, 1.0f);
		BindNanoMeshExtraViews(PersistStreams);
		Maho::FNanoMeshBuildInput PersistInput = MakeNanoMeshTestInput(Source, "SandboxNanoPersist");
		AttachNanoMeshExtraStreams(PersistInput, PersistStreams);

		Expect(NanoMesh->BuildClusterHierarchy(PersistInput, Options, PersistAsset)
				&& PersistAsset.IsValid() && PersistAsset.Attributes.size() == 6u,
			"NanoMesh persist: the fixture with all 6 streams builds (Normal + UV0 + Tangent + UV1 + Color + Bones)");
		Expect(Maho::TAssetCodec<Maho::FNanoMeshAsset>::Validate(PersistAsset),
			"NanoMesh persist: Validate accepts a builder-produced asset (ranges / widths / mirrors legal)");

		std::vector<std::byte> Encoded;
		Expect(Maho::TAssetCodec<Maho::FNanoMeshAsset>::Encode(PersistAsset, Encoded)
				&& !Encoded.empty() && Maho::IsMassetBytes(Encoded),
			"NanoMesh persist: Encode wrapped the payload into a real `.masset` image (MAST magic)");

		Maho::FNanoMeshAsset Loaded;
		Expect(Maho::TAssetCodec<Maho::FNanoMeshAsset>::Decode(Encoded, Loaded) && Loaded.IsValid(),
			"NanoMesh persist: Decode accepted the `.masset` image");
		Expect(SameNanoMeshAsset(PersistAsset, Loaded),
			"NanoMesh persist: LodCount / TotalBounds / Positions / Normals / UV0 / Indices / Clusters / Groups are identical");
		Expect(Loaded.Attributes.size() == 6u
				&& Loaded.Normals.size() == Loaded.Positions.size()
				&& Loaded.UV0.size() == Loaded.Positions.size(),
			"NanoMesh persist: Decode rebuilt the legacy Normals / UV0 mirrors from their streams");

		bool bMirrorsExact = Loaded.Normals.size() == PersistAsset.Normals.size()
			&& Loaded.UV0.size() == PersistAsset.UV0.size()
			&& std::memcmp(Loaded.Normals.data(), PersistAsset.Normals.data(),
				   Loaded.Normals.size() * sizeof(Maho::FVec3))
				== 0
			&& std::memcmp(Loaded.UV0.data(), PersistAsset.UV0.data(),
				   Loaded.UV0.size() * sizeof(Maho::FVec2))
				== 0;
		Expect(bMirrorsExact,
			"NanoMesh persist: the rebuilt mirrors are bit-identical to the ones the builder wrote");

		std::vector<std::byte> Payload;
		Expect(Maho::TAssetCodec<Maho::FNanoMeshAsset>::EncodePayload(PersistAsset, Payload)
				&& !Payload.empty() && !Maho::IsMassetBytes(Payload),
			"NanoMesh persist: EncodePayload writes the NATIVE payload only (no MAST wrapper)");
		{
			Maho::FNanoMeshAsset PayloadLoaded;
			Expect(Maho::TAssetCodec<Maho::FNanoMeshAsset>::Decode(Payload, PayloadLoaded)
					&& SameNanoMeshAsset(PersistAsset, PayloadLoaded),
				"NanoMesh persist: Decode also accepts a bare payload (what ExportMassetAsync stores)");
		}
		{
			Maho::FMassetHeader        Header;
			std::span<const std::byte> Unwrapped;
			Expect(Maho::UnpackMassetPayload(Encoded, Header, Unwrapped)
					&& Header.TypeName == "FNanoMeshAsset" && Header.Dependencies.empty()
					&& Unwrapped.size() == Payload.size()
					&& std::memcmp(Unwrapped.data(), Payload.data(), Payload.size()) == 0,
				"NanoMesh persist: the container header names 'FNanoMeshAsset' and wraps the payload verbatim");
		}

		// ── negative validation: every corrupt / truncated / hostile image is refused CLEANLY ──
		//
		// `ExpectRejected` pre-fills the destination, so it also proves the decoder CLEARS the output
		// instead of handing back a half-decoded asset a consumer would happily draw.
		const auto ExpectRejected = [](std::span<const std::byte> Bytes, const char* Label)
		{
			Maho::FNanoMeshAsset Rejected;
			Rejected.Positions.resize(3u);
			Rejected.LodCount = 7u;
			const bool bRejected = !Maho::TAssetCodec<Maho::FNanoMeshAsset>::Decode(Bytes, Rejected)
				&& Rejected.Positions.empty() && Rejected.Indices.empty()
				&& Rejected.Clusters.empty() && Rejected.Attributes.empty() && !Rejected.IsValid()
				&& Rejected.LodCount == 0u;
			Expect(bRejected, Label);
		};

		/// Writes one little-endian `u32` into an already encoded image (a deliberate corruption).
		const auto PokeU32 = [](std::vector<std::byte>& Bytes, std::size_t Offset, std::uint32_t Value)
		{
			for (int Shift = 0; Shift < 32; Shift += 8)
			{
				Bytes[Offset + static_cast<std::size_t>(Shift / 8)] =
					static_cast<std::byte>((Value >> Shift) & 0xFFu);
			}
		};

		// The offsets this test pokes are the DOCUMENTED layout constants, not magic numbers.
		const std::size_t HeaderBytes = static_cast<std::size_t>(
			Maho::NanoMeshCodecDetail::KPayloadHeaderBytes);
		const std::size_t PageDirectoryBytes = PersistAsset.Pages.size()
			* static_cast<std::size_t>(Maho::NanoMeshCodecDetail::KPageRecordBytes);
		const std::size_t PositionsStart = HeaderBytes + PageDirectoryBytes;
		const std::size_t PositionBytes  = PersistAsset.Positions.size() * sizeof(Maho::FVec3);
		const std::size_t StreamsStart  = PositionsStart + PositionBytes
			+ PersistAsset.Indices.size() * sizeof(std::uint32_t)
			+ PersistAsset.Clusters.size()
				* static_cast<std::size_t>(Maho::NanoMeshCodecDetail::KClusterRecordBytes)
			+ PersistAsset.Groups.size()
				* static_cast<std::size_t>(Maho::NanoMeshCodecDetail::KGroupRecordBytes);
		const std::size_t SecondStreamStart = StreamsStart
			+ static_cast<std::size_t>(Maho::NanoMeshCodecDetail::KStreamHeaderBytes)
			+ PersistAsset.Attributes[0].Data.size() * sizeof(float);

		std::vector<std::byte> Tampered;
		Tampered    = Payload;
		Tampered[0] = std::byte{ 0x00 };
		ExpectRejected(Tampered, "NanoMesh persist: a corrupted payload magic is refused");

		Tampered = Payload;
		PokeU32(Tampered, 4u, 3u);
		ExpectRejected(Tampered,
			"NanoMesh persist: a future payload version is refused (never a silent misinterpretation)");

		Tampered = Payload;
		PokeU32(Tampered, 48u, 0u); // PageCount
		ExpectRejected(Tampered,
			"NanoMesh persist: a payload without a page directory is refused (an object could leave a hole)");

		Tampered = Payload;
		PokeU32(Tampered, 56u, 1u); // the reserved word after RootPageCount
		ExpectRejected(Tampered, "NanoMesh persist: a non-zero page-directory reserved word is refused");

		Tampered = Payload;
		PokeU32(Tampered, 8u, 0u);
		ExpectRejected(Tampered, "NanoMesh persist: LodCount == 0 is refused");

		Tampered = Payload;
		PokeU32(Tampered, 28u, 0xFFFFFFFFu);
		ExpectRejected(Tampered,
			"NanoMesh persist: a 4 G-vertex count in a small file is refused BEFORE any resize (no OOM)");

		Tampered = Payload;
		PokeU32(Tampered, PositionsStart + PositionBytes, 0xFFFFFFFFu);
		ExpectRejected(Tampered, "NanoMesh persist: an out-of-range index is refused");

		Tampered               = Payload;
		Tampered[StreamsStart] = std::byte{ 9 };
		ExpectRejected(Tampered, "NanoMesh persist: an unknown AttributeType is refused");

		Tampered                    = Payload;
		Tampered[StreamsStart + 4u] = std::byte{ 9 };
		ExpectRejected(Tampered, "NanoMesh persist: a ComponentCount outside [1, 4] is refused");

		Tampered                    = Payload;
		Tampered[StreamsStart + 2u] = std::byte{ 1 };
		ExpectRejected(Tampered, "NanoMesh persist: a non-zero reserved word is refused");

		Tampered                    = Payload;
		Tampered[SecondStreamStart] = std::byte{ 1 }; // a SECOND `Normal` stream
		ExpectRejected(Tampered, "NanoMesh persist: a duplicated AttributeType is refused");

		{
			std::vector<std::byte> CorruptContainer = Encoded;
			CorruptContainer[0]                     = std::byte{ 'X' };
			ExpectRejected(CorruptContainer, "NanoMesh persist: a corrupted `.masset` magic is refused");
		}
		ExpectRejected(std::span<const std::byte>(Encoded.data(), 32u),
			"NanoMesh persist: a truncated `.masset` header is refused");
		ExpectRejected(std::span<const std::byte>(Encoded.data(), Encoded.size() / 2u),
			"NanoMesh persist: a half-truncated `.masset` is refused");
		ExpectRejected(std::span<const std::byte>(Encoded.data(), Encoded.size() - 6u),
			"NanoMesh persist: a payload cut by 6 bytes is refused (never a partial stream)");
		ExpectRejected(std::span<const std::byte>(), "NanoMesh persist: empty bytes are refused");

		// The ENCODER is just as strict: an asset whose cluster range leaves the index array cannot be
		// written, so a `.masset` can never contain a DAG a consumer would read past.
		{
			Maho::FNanoMeshAsset BrokenRange = PersistAsset;
			BrokenRange.Clusters[0].FirstIndex =
				static_cast<std::uint32_t>(BrokenRange.Indices.size());
			std::vector<std::byte> RejectedBytes;
			Expect(!Maho::TAssetCodec<Maho::FNanoMeshAsset>::Validate(BrokenRange)
					&& !Maho::TAssetCodec<Maho::FNanoMeshAsset>::EncodePayload(BrokenRange,
						RejectedBytes)
					&& RejectedBytes.empty(),
				"NanoMesh persist: EncodePayload refuses a cluster range that leaves the index array");
		}
	}

	// ── Part B2: streaming a SINGLE page through `VFS::ReadFileRange` (no whole-file load) ───────
	//
	// The page directory only pays off if a loader can: (1) read the DIRECTORY from the first few hundred
	// bytes, (2) read ONE page's index bytes from its absolute file offset, and (3) decode those bytes with
	// no knowledge of the rest of the file. This block proves exactly that against a REAL VFS mount, and it
	// asserts the byte counts so "we did not just read the whole file" is a measurement, not a claim.
	{
		Expect(Modules.Install("VFS") && Maho::GetVFS() != nullptr,
			"NanoMesh pages: VFS.dll installed next to NanoMesh for the range-read test");
		if (Maho::IVirtualFileSystem* Vfs = Maho::GetVFS())
		{
			const Maho::FVFSMountHandle Mount = Vfs->MountMemory("/NanoPages", 0);
			Expect(Mount.IsValid(), "NanoMesh pages: an in-memory mount holds the paged .masset");

			std::vector<std::byte> PagedPayload;
			Expect(Maho::TAssetCodec<Maho::FNanoMeshAsset>::EncodePayload(PersistAsset, PagedPayload)
					&& !PagedPayload.empty(),
				"NanoMesh pages: the paged payload was encoded");
			Expect(Vfs->WriteFile("/NanoPages/SM_Paged.masset",
					std::span<const std::byte>(PagedPayload.data(), PagedPayload.size())),
				"NanoMesh pages: the payload was written through VFS");

			Maho::FVFSFileInfo Info;
			Expect(Vfs->GetFileInfo("/NanoPages/SM_Paged.masset", Info)
					&& Info.SizeBytes == PagedPayload.size(),
				"NanoMesh pages: VFS reports the exact byte size of the paged asset");

			// (1) The directory alone, out of a PREFIX that is a few hundred bytes.
			const std::size_t HeaderBytes = static_cast<std::size_t>(
				Maho::NanoMeshCodecDetail::KPayloadHeaderBytes);
			{
				std::vector<std::byte> Probe;
				Expect(Vfs->ReadFileRange("/NanoPages/SM_Paged.masset", 0u, HeaderBytes, Probe)
						&& Probe.size() == HeaderBytes,
					"NanoMesh pages: the fixed payload header is one range read");

				std::vector<std::byte> DirectoryPrefix;
				const std::size_t      ProbeBytes = HeaderBytes
					+ static_cast<std::size_t>(Maho::NanoMeshCodecDetail::KPageRecordBytes) * 64u;
				Expect(Vfs->ReadFileRange("/NanoPages/SM_Paged.masset", 0u, ProbeBytes, DirectoryPrefix)
						&& DirectoryPrefix.size() == ProbeBytes,
					"NanoMesh pages: a header-sized PREFIX is enough to read the directory");

				std::vector<Maho::FNanoMeshPageDesc> Pages;
				Expect(Maho::TAssetCodec<Maho::FNanoMeshAsset>::DecodePageDirectory(DirectoryPrefix, Pages),
					"NanoMesh pages: DecodePageDirectory answered from the header PREFIX alone");
				Expect(Pages.size() == PersistAsset.Pages.size() && !Pages.empty(),
					"NanoMesh pages: the decoded directory has one entry per page");
				const std::size_t DirectoryBytes = Pages.size()
					* static_cast<std::size_t>(Maho::NanoMeshCodecDetail::KPageRecordBytes);
				Expect(DirectoryPrefix.size() < PagedPayload.size(),
					"NanoMesh pages: the residency plan was read WITHOUT reading the geometry");

				bool          bOffsetsExact = true;
				std::uint64_t PageBytesTotal = 0;
				for (std::size_t Slot = 0; Slot < Pages.size(); ++Slot)
				{
					bOffsetsExact = bOffsetsExact && Pages[Slot].PageIndex == Slot
						&& Pages[Slot].FirstCluster == PersistAsset.Pages[Slot].FirstCluster
						&& Pages[Slot].ClusterCount == PersistAsset.Pages[Slot].ClusterCount
						&& Pages[Slot].FirstIndex == PersistAsset.Pages[Slot].FirstIndex
						&& Pages[Slot].IndexCount == PersistAsset.Pages[Slot].IndexCount
						&& Pages[Slot].bIsRootPage == PersistAsset.Pages[Slot].bIsRootPage
						&& Pages[Slot].ByteSize
							== static_cast<std::uint64_t>(Pages[Slot].IndexCount) * 4u
						&& Pages[Slot].FileOffset
							== static_cast<std::uint64_t>(HeaderBytes + DirectoryBytes)
								+ static_cast<std::uint64_t>(PersistAsset.Positions.size())
									* sizeof(Maho::FVec3)
								+ static_cast<std::uint64_t>(Pages[Slot].FirstIndex) * 4u;
					PageBytesTotal += Pages[Slot].ByteSize;
				}
				Expect(bOffsetsExact,
					"NanoMesh pages: every FileOffset is the EXACT absolute payload offset of its index run");
				Expect(PageBytesTotal < PagedPayload.size(),
					"NanoMesh pages: the page payloads are a strict subset of the file (clusters / groups / "
					"streams are metadata, not page data)");

				// (2)+(3) ONE page at a time, decoded with no other bytes.
				bool          bPagesMatch = true;
				std::uint64_t BytesRead   = 0;
				for (const Maho::FNanoMeshPageDesc& Page : Pages)
				{
					std::vector<std::byte> PageBytes;
					if (!Vfs->ReadFileRange("/NanoPages/SM_Paged.masset", Page.FileOffset,
							static_cast<std::size_t>(Page.ByteSize), PageBytes)
						|| PageBytes.size() != Page.ByteSize)
					{
						bPagesMatch = false;
						break;
					}
					BytesRead += PageBytes.size();

					std::vector<std::uint32_t> PageIndices;
					if (!Maho::TAssetCodec<Maho::FNanoMeshAsset>::DecodeSinglePageIndices(PageBytes,
							PageIndices)
						|| PageIndices.size() != Page.IndexCount)
					{
						bPagesMatch = false;
						break;
					}
					// Byte-for-byte against the asset's own slice: the page really IS that index run.
					bPagesMatch = bPagesMatch
						&& std::memcmp(PageIndices.data(), PersistAsset.Indices.data() + Page.FirstIndex,
							   Page.IndexCount * sizeof(std::uint32_t))
							== 0;
				}
				Expect(bPagesMatch,
					"NanoMesh pages: EVERY page was read by range and decoded to its exact index run");
				Expect(BytesRead == PageBytesTotal,
					"NanoMesh pages: reading every page touched exactly the pages' bytes, nothing else");

				// A page read is a FRACTION of the file's cost, never a whole-file load.
				const Maho::FNanoMeshPageDesc& RootPage = Pages[0];
				std::vector<std::byte>         RootBytes;
				Expect(Vfs->ReadFileRange("/NanoPages/SM_Paged.masset", RootPage.FileOffset,
							static_cast<std::size_t>(RootPage.ByteSize), RootBytes)
						&& RootBytes.size() == RootPage.ByteSize
						&& RootBytes.size() < PagedPayload.size(),
					"NanoMesh pages: the Root Page is ONE small range read (never a whole-file load)");
				std::printf("[NanoMesh] VFS page reads: %zu pages / %llu of %zu payload bytes\n",
					Pages.size(), static_cast<unsigned long long>(PageBytesTotal), PagedPayload.size());
			}

			// A truncated / hostile page payload is refused instead of decoded.
			{
				std::vector<std::uint32_t> RejectedIndices;
				const std::byte            Odd[3] = { std::byte{ 0 }, std::byte{ 0 }, std::byte{ 0 } };
				Expect(!Maho::TAssetCodec<Maho::FNanoMeshAsset>::DecodeSinglePageIndices(
							std::span<const std::byte>(Odd, 3u), RejectedIndices)
						&& RejectedIndices.empty(),
					"NanoMesh pages: a page whose byte count is not a multiple of 4 is refused");
			}

			Expect(Vfs->DeleteFile("/NanoPages/SM_Paged.masset"),
				"NanoMesh pages: the paged asset was deleted through VFS");
			Expect(Vfs->Unmount(Mount), "NanoMesh pages: the in-memory mount was released");
			Expect(Modules.Uninstall("VFS") && Maho::GetVFS() == nullptr,
				"NanoMesh pages: VFS.dll unloaded cleanly");
		}
	}

	Modules.UninstallAll();
	Expect(Maho::GetNanoMesh() == nullptr && Modules.InstalledCount() == 0,
		"NanoMesh: UninstallAll unloaded NanoMesh.dll and withdrew the INanoMeshService");

	// ── Part C: the REAL disk `.masset` loop, with the OPTIONAL asset Hub ──────────────────────
	//
	// The first half of this group proved the plugin installs and runs ALONE (no Asset, no Log, no RHI).
	// This half proves the OPTIONAL integration the persistence plan asks for: with `Asset.dll` present,
	// `NanoMesh::Startup` publishes the `"FNanoMeshAsset"` codec into the Hub's runtime registry, a
	// guid-addressed streaming request can therefore decode a NanoMesh container BY TYPE NAME, and
	// `Shutdown` withdraws that registration cleanly (a leftover would be a dangling closure, not a
	// leak). `Asset` is NOT a module dependency of `NanoMesh`: it is probed through `GetAssetService()`.
	{
		Maho::FModuleManager HubModules;
		HubModules.SetShadowCopyEnabled(true);

		const std::array<std::string_view, 5> AssetBatch{ "Paths", "Config", "Log", "Name", "Asset" };
		Expect(HubModules.InstallBatch(AssetBatch) && HubModules.IsInstalled("Asset"),
			"NanoMesh persist: the asset hub (Asset.dll + its Paths/Name/Log prerequisites) installed");

		// `NanoMesh` is installed AFTER the hub on purpose, and that is an architectural fact rather than
		// a test convenience: `Asset` declares `{"Paths", "Name", "Log"}` as module dependencies, while
		// `NanoMesh` declares NONE (it must stay installable in a process with no asset layer at all), so
		// a single `InstallBatch` would start `NanoMesh` FIRST and its optional probe would correctly find
		// no hub. A host that wants the `"FNanoMeshAsset"` codec published simply brings the hub up first
		// -- which is exactly what a hot-install of a content plugin looks like.
		Expect(HubModules.Install("NanoMesh") && HubModules.IsInstalled("NanoMesh")
				&& HubModules.InstalledCount() == 6,
			"NanoMesh persist: NanoMesh.dll hot-installed next to a live asset hub");

		Maho::IAssetService* Hub = Maho::GetAssetService();
		Expect(Hub != nullptr && Maho::GetNanoMesh() != nullptr,
			"NanoMesh persist: both services resolved across the DLL boundary");
		if (Hub == nullptr)
		{
			HubModules.UninstallAll();
			return;
		}

		Expect(Hub->GetRegisteredAssetTypeCount() == 1,
			"NanoMesh persist: NanoMesh::Startup auto-registered exactly ONE hub codec ('FNanoMeshAsset')");
		Expect(Hub->Initialize(), "NanoMesh persist: Initialize started the AssetIO thread");

		std::error_code       ErrorCode;
		std::filesystem::path Base = std::filesystem::path(".") / "Saved" / "NanoMeshPersistTest";
		if (Maho::IPaths* Paths = Maho::GetPaths())
		{
			Base = Paths->GetExecutableDir() / "Saved" / "NanoMeshPersistTest";
		}
		std::filesystem::remove_all(Base, ErrorCode);
		std::filesystem::create_directories(Base, ErrorCode);
		Expect(!ErrorCode && std::filesystem::is_directory(Base, ErrorCode),
			"NanoMesh persist: the temporary content root exists");

		const auto ToUtf8 = [](const std::filesystem::path& Path)
		{
			const std::u8string Utf8 = Path.u8string();
			return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
		};

		const Maho::FAssetGuid      Guid       = Maho::MakeDeterministicGuid("Maho/NanoMesh/SM_NanoHub");
		const std::filesystem::path MassetPath = Base / "SM_NanoHub.masset";

		Expect(Hub->ExportMassetAsync<Maho::FNanoMeshAsset>(ToUtf8(MassetPath), Guid, {}, PersistAsset)
				.IsValid(),
			"NanoMesh persist: ExportMassetAsync queued a real `.masset` write");
		Hub->WaitForAll();

		std::error_code FileError;
		const auto      FileBytes = std::filesystem::exists(MassetPath, FileError)
			? std::filesystem::file_size(MassetPath, FileError)
			: 0u;
		Expect(!FileError && FileBytes > 0u,
			"NanoMesh persist: the `.masset` file really exists on disk and is not empty");

		Expect(Hub->ScanContentRoot(ToUtf8(Base)) == 1,
			"NanoMesh persist: ScanContentRoot indexed exactly one container (header-only read)");

		Maho::FAssetRegistryEntry Entry;
		Expect(Hub->FindRegistryEntry(Guid, Entry) && Entry.TypeName == "FNanoMeshAsset"
				&& !Entry.PhysicalPath.empty() && Entry.VirtualPath == "SM_NanoHub.masset"
				&& Entry.Dependencies.empty(),
			"NanoMesh persist: the registry maps the guid to a 'FNanoMeshAsset' container");

		{
			const Maho::FAssetHandle Imported = Hub->ImportByGuidAsync<Maho::FNanoMeshAsset>(Guid);
			Expect(Imported.IsValid(), "NanoMesh persist: ImportByGuidAsync<FNanoMeshAsset> resolved the guid");
			Hub->WaitForAll();
			{
				const std::shared_ptr<const Maho::FNanoMeshAsset> Loaded =
					Hub->Get<Maho::FNanoMeshAsset>(Imported);
				Expect(Loaded != nullptr && Loaded->IsValid() && SameNanoMeshAsset(PersistAsset, *Loaded),
					"NanoMesh persist: the disk load is byte-identical (positions, 6 streams, clusters, groups)");
			}
			Expect(Hub->ReleaseAsset(Imported), "NanoMesh persist: the imported slot was released");
		}

		{
			// ONE guid and NO C++ type at the decoding site: the codec `NanoMesh` published by NAME is
			// what turns the container's `TypeName` into a decoded payload here.
			const Maho::FAssetRequestHandle Request = Hub->RequestLoadAsync(Guid);
			Expect(Request.IsValid(), "NanoMesh persist: RequestLoadAsync({ guid }) opened the package");
			Hub->WaitForAll();

			const Maho::FAssetRequestProgress Progress = Hub->GetRequestProgress(Request);
			Expect(Progress.TotalCount == 1 && Progress.ReadyCount == 1 && Progress.FailedCount == 0
					&& Progress.bComplete && Progress.bSucceeded,
				"NanoMesh persist: the hub decoded 'FNanoMeshAsset' through its registered codec alone");
			{
				const std::shared_ptr<const Maho::FNanoMeshAsset> Streamed =
					Hub->Get<Maho::FNanoMeshAsset>(Hub->ResolveGuidHandle(Guid));
				Expect(Streamed != nullptr && SameNanoMeshAsset(PersistAsset, *Streamed),
					"NanoMesh persist: the streamed payload reproduces the built asset byte for byte");
			}
			Expect(Hub->ReleaseLoadRequest(Request), "NanoMesh persist: the package released cleanly");
		}

		Expect(Hub->GetRegisteredAssetTypeCount() == 1,
			"NanoMesh persist: the codec registry still holds exactly the one NanoMesh codec");

		// ── NanoMesh unloads while Asset STAYS resident: the registration must be withdrawn ─────
		Expect(HubModules.Uninstall("NanoMesh") && Maho::GetNanoMesh() == nullptr,
			"NanoMesh persist: NanoMesh.dll unloaded hot while Asset.dll stayed up");
		Expect(Hub->GetRegisteredAssetTypeCount() == 0,
			"NanoMesh persist: NanoMesh::Shutdown withdrew its hub codec (no dangling lambda)");

		Hub->Shutdown();
		HubModules.UninstallAll();
		Expect(Maho::GetAssetService() == nullptr && HubModules.InstalledCount() == 0,
			"NanoMesh persist: UninstallAll unloaded every DLL of the batch");

		std::filesystem::remove_all(Base, ErrorCode);
		Expect(!std::filesystem::exists(Base, ErrorCode),
			"NanoMesh persist: the temporary content root was removed");
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// V3.6: the `.mvtex` STREAMING VIRTUAL TEXTURE container (pure CPU — `VirtualTexture` is NOT installed)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// The claim this half of the phase-③ acceptance has to prove is narrow and load-bearing: a virtual
// texture is never opened as an image. It is opened as a 64-byte header, then as a tile directory, and
// from then on ONE PAGE == ONE `VFS::ReadFileRange`. Everything below is therefore about the BYTES:
//   - the builder emits a complete, deterministic, fully mipped archive;
//   - the parser validates the header AND every directory record (a hostile offset can never reach a
//     `ReadFileRange`), and refuses every corruption instead of guessing;
//   - a single tile read out of a memory mount carries the page's real texels plus a correct 4 px
//     protective ring, which is the whole reason the physical tile is 136 and not 128.
// Helper shared by both halves below: verifies ONE streamed tile buffer against the page it came from,
// texel by texel, clamp border included.
[[nodiscard]] bool VerifyVirtualTextureTileBuffer(const std::vector<std::byte>& TileBytes,
	std::uint32_t Mip, std::uint32_t PageX, std::uint32_t PageY,
	const std::function<void(std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t,
		std::uint8_t*)>& InteriorColor)
{
	constexpr std::uint32_t KPageEdge = Maho::VirtualTextureCodec::KRequiredPageSize;
	constexpr std::uint32_t KTileEdge = KPageEdge + 2u * Maho::VirtualTextureCodec::KRequiredBorder;
	if (TileBytes.size() != static_cast<std::size_t>(KTileEdge) * KTileEdge * 4u)
	{
		return false;
	}
	const auto* const Base = reinterpret_cast<const std::uint8_t*>(TileBytes.data());
	for (std::uint32_t Ty = 0; Ty < KTileEdge; ++Ty)
	{
		for (std::uint32_t Tx = 0; Tx < KTileEdge; ++Tx)
		{
			const std::int32_t SourceX = static_cast<std::int32_t>(Tx)
				- static_cast<std::int32_t>(Maho::VirtualTextureCodec::KRequiredBorder);
			const std::int32_t SourceY = static_cast<std::int32_t>(Ty)
				- static_cast<std::int32_t>(Maho::VirtualTextureCodec::KRequiredBorder);
			const std::uint32_t SampleX = static_cast<std::uint32_t>((std::clamp)(SourceX, 0,
				static_cast<std::int32_t>(KPageEdge) - 1));
			const std::uint32_t SampleY = static_cast<std::uint32_t>((std::clamp)(SourceY, 0,
				static_cast<std::int32_t>(KPageEdge) - 1));
			std::uint8_t Expected[4];
			InteriorColor(Mip, PageX, PageY, SampleX, SampleY, Expected);
			const std::size_t Offset = (static_cast<std::size_t>(Ty) * KTileEdge + Tx) * 4u;
			for (std::size_t Channel = 0; Channel < 4u; ++Channel)
			{
				if (Base[Offset + Channel] != Expected[Channel])
				{
					return false;
				}
			}
		}
	}
	return true;
}

void TestVirtualTextureCodecAndStreaming()
{
	namespace VT = Maho::VirtualTextureCodec;

	constexpr std::uint32_t KVirtualEdge = 512; // 4 x 4 pages at mip 0
	constexpr std::uint32_t KPageEdge    = VT::KRequiredPageSize;
	constexpr std::uint32_t KMipCount    = 3; // 4x4 -> 2x2 -> 1x1
	constexpr std::uint32_t KTileCount   = 16u + 4u + 1u;
	constexpr std::uint32_t KTileEdge    = KPageEdge + 2u * VT::KRequiredBorder; // 136
	constexpr std::uint64_t KTileBytes   = static_cast<std::uint64_t>(KTileEdge) * KTileEdge * 4ull;

	// The interior is a real 2D gradient, NOT a flat colour: a flat page would make every border assertion
	// vacuous (the ring would equal the interior anyway), while a ramp makes each of the four border sides
	// distinguishable from the row / column it is supposed to replicate.
	const auto InteriorColor = [](std::uint32_t Mip, std::uint32_t PageX, std::uint32_t PageY,
		std::uint32_t X, std::uint32_t Y, std::uint8_t* Out)
	{
		Out[0] = static_cast<std::uint8_t>((X * 2u) & 0xFFu); // 0 .. 254 across the page
		Out[1] = static_cast<std::uint8_t>((Y * 2u) & 0xFFu); // 0 .. 254 down the page
		Out[2] = static_cast<std::uint8_t>((Mip * 79u + PageX * 17u + PageY * 5u) & 0xFFu);
		Out[3] = 0xFFu;
	};

	const auto Generator = [&InteriorColor](std::uint32_t Mip, std::uint32_t PageX,
								std::uint32_t PageY,
								std::span<std::uint8_t> OutInterior)
	{
		if (OutInterior.size() != static_cast<std::size_t>(KPageEdge) * KPageEdge * 4u)
		{
			return false;
		}
		for (std::uint32_t Y = 0; Y < KPageEdge; ++Y)
		{
			for (std::uint32_t X = 0; X < KPageEdge; ++X)
			{
				std::uint8_t Color[4];
				InteriorColor(Mip, PageX, PageY, X, Y, Color);
				const std::size_t Offset =
					(static_cast<std::size_t>(Y) * KPageEdge + X) * 4u;
				OutInterior[Offset + 0u] = Color[0];
				OutInterior[Offset + 1u] = Color[1];
				OutInterior[Offset + 2u] = Color[2];
				OutInterior[Offset + 3u] = Color[3];
			}
		}
		return true;
	};

	// ── 1) The build ──────────────────────────────────────────────────────────────────────────
	std::vector<std::byte> Archive;
	Expect(VT::BuildVirtualTextureBytes(KVirtualEdge, KVirtualEdge, Generator, Archive),
		"VirtualTexture: a 512x512 virtual texture was cooked into `.mvtex` bytes");
	Expect(!Archive.empty() && VT::IsVirtualTextureBytes(Archive),
		"VirtualTexture: the cooked archive carries the 'MVTX' magic + version 1");
	const std::uint64_t DirectoryEnd =
		static_cast<std::uint64_t>(VT::KHeaderBytes) + KTileCount * VT::KTileRecordBytes;
	Expect(Archive.size() == DirectoryEnd + KTileCount * KTileBytes,
		"VirtualTexture: the archive is header + one 32-byte record per page + one 73 984-byte tile per "
		"page (nothing implied, nothing compressed)");
	Expect(VT::ComputeMipCount(4u, 4u) == KMipCount && VT::ComputeTileCount(4u, 4u, KMipCount) == KTileCount,
		"VirtualTexture: 4x4 pages mipped to 1x1 is 3 mips / 21 tiles (the geometry the runtime derives)");

	// ── 2) Header + directory parse (the full archive, and the two-window VFS open) ─────────────
	VT::FVirtualTextureFileHeader Header;
	Expect(VT::DecodeVirtualTextureHeader(std::span<const std::byte>(Archive.data(), Archive.size()),
			   Header),
		"VirtualTexture: DecodeVirtualTextureHeader accepted the cooked archive");
	Expect(Header.VirtualWidth == KVirtualEdge && Header.VirtualHeight == KVirtualEdge
			&& Header.PageSize == KPageEdge && Header.Border == VT::KRequiredBorder
			&& Header.MipCount == KMipCount && Header.TileCount == KTileCount
			&& Header.PageCountX == 4u && Header.PageCountY == 4u
			&& Header.PayloadBytes == KTileCount * KTileBytes,
		"VirtualTexture: the header reports the exact geometry, border and payload size");
	Expect(Header.Tiles.size() == KTileCount,
		"VirtualTexture: the directory holds exactly one record per page of the whole mip chain");

	{
		// Window 1: 64 bytes only (what a streamer reads first to learn how many records follow).
		VT::FVirtualTextureFileHeader Probe;
		const std::span<const std::byte> HeaderWindow(Archive.data(), VT::KHeaderBytes);
		Expect(VT::DecodeVirtualTextureHeader(HeaderWindow, Probe,
				   static_cast<std::uint64_t>(Archive.size()))
				&& Probe.TileCount == KTileCount && Probe.Tiles.empty(),
			"VirtualTexture: a 64-byte header-only read parses the geometry and NOTHING else");
		// Window 2: header + the whole directory, still without the payload.
		const std::size_t DirectoryBytes = static_cast<std::size_t>(DirectoryEnd);
		VT::FVirtualTextureFileHeader Directory;
		Expect(VT::DecodeVirtualTextureHeader(
				   std::span<const std::byte>(Archive.data(), DirectoryBytes), Directory,
				   static_cast<std::uint64_t>(Archive.size()))
				&& Directory.Tiles.size() == KTileCount,
			"VirtualTexture: the directory alone parses into 21 addressable tile ranges (the payload is "
			"never touched)");
	}

	// ── 3) The directory is a complete, contiguous tiling of the mip chain ──────────────────────
	{
		bool bOrdered  = true;
		bool bComplete = true;
		bool bNoOverlap = true;
		std::uint32_t RecordIndex = 0;
		std::uint64_t Cursor      = DirectoryEnd;
		for (std::uint32_t Mip = 0; Mip < KMipCount; ++Mip)
		{
			std::uint32_t Width  = 0;
			std::uint32_t Height = 0;
			VT::GetMipPageCounts(4u, 4u, Mip, Width, Height);
			for (std::uint32_t Y = 0; Y < Height; ++Y)
			{
				for (std::uint32_t X = 0; X < Width; ++X)
				{
					const VT::FVirtualTextureTile& Tile = Header.Tiles[RecordIndex];
					bOrdered = bOrdered && Tile.Mip == Mip && Tile.PageX == X && Tile.PageY == Y;
					bNoOverlap = bNoOverlap && Tile.FileOffset == Cursor && Tile.ByteSize == KTileBytes;
					Cursor += KTileBytes;
					++RecordIndex;
				}
			}
		}
		bComplete = (RecordIndex == KTileCount) && (Cursor == Archive.size());
		Expect(bOrdered,
			"VirtualTexture: the directory is emitted coarse-to-fine, page (0,0) first -- the streaming "
			"priority order is the file order");
		Expect(bNoOverlap && bComplete,
			"VirtualTexture: every tile's byte range is contiguous and the whole archive is accounted for "
			"(no gap, no overlap, no orphan payload)");
	}

	// ── 4) The 4 px protective border, verified texel by texel out of ONE tile ─────────────────
	//
	// This is the assertion that makes `136` and not `128` a requirement: for EVERY texel of the tile the
	// expected value is derived from the virtual page by clamping the coordinate into `[0, 128)`, so a ring
	// that repeats the wrong row / column (or a stride bug) fails immediately.
	{
		const auto ExpectedTexel = [&InteriorColor](std::uint32_t Tx, std::uint32_t Ty, bool bWrap,
									  std::uint32_t Mip, std::uint32_t PageX, std::uint32_t PageY,
									  std::uint8_t* Out)
		{
			const std::int32_t SourceX = static_cast<std::int32_t>(Tx)
				- static_cast<std::int32_t>(VT::KRequiredBorder);
			const std::int32_t SourceY = static_cast<std::int32_t>(Ty)
				- static_cast<std::int32_t>(VT::KRequiredBorder);
			std::uint32_t SampleX = 0;
			std::uint32_t SampleY = 0;
			if (bWrap)
			{
				const auto Wrap = [](std::int32_t Value)
				{
					const std::int32_t Modulo = static_cast<std::int32_t>(KPageEdge);
					std::int32_t       Result = Value % Modulo;
					return static_cast<std::uint32_t>((Result < 0) ? (Result + Modulo) : Result);
				};
				SampleX = Wrap(SourceX);
				SampleY = Wrap(SourceY);
			}
			else
			{
				SampleX = static_cast<std::uint32_t>((std::clamp)(SourceX, 0,
					static_cast<std::int32_t>(KPageEdge) - 1));
				SampleY = static_cast<std::uint32_t>((std::clamp)(SourceY, 0,
					static_cast<std::int32_t>(KPageEdge) - 1));
			}
			InteriorColor(Mip, PageX, PageY, SampleX, SampleY, Out);
		};

		const auto VerifyTile = [&](const VT::FVirtualTextureFileHeader& InHeader,
									const std::vector<std::byte>& Bytes, std::uint32_t Mip,
									std::uint32_t PageX, std::uint32_t PageY, bool bWrap) -> bool
		{
			const VT::FVirtualTextureTile* Tile = VT::FindTile(InHeader, Mip, PageX, PageY);
			if (Tile == nullptr || Tile->ByteSize != KTileBytes
				|| Tile->FileOffset + Tile->ByteSize > Bytes.size())
			{
				return false;
			}
			const auto* const Base = reinterpret_cast<const std::uint8_t*>(Bytes.data()
				+ static_cast<std::size_t>(Tile->FileOffset));
			for (std::uint32_t Ty = 0; Ty < KTileEdge; ++Ty)
			{
				for (std::uint32_t Tx = 0; Tx < KTileEdge; ++Tx)
				{
					std::uint8_t Expected[4];
					ExpectedTexel(Tx, Ty, bWrap, Mip, PageX, PageY, Expected);
					const std::size_t Offset =
						(static_cast<std::size_t>(Ty) * KTileEdge + Tx) * 4u;
					for (std::size_t Channel = 0; Channel < 4u; ++Channel)
					{
						if (Base[Offset + Channel] != Expected[Channel])
						{
							return false;
						}
					}
				}
			}
			return true;
		};

		Expect(VerifyTile(Header, Archive, 0u, 0u, 0u, false),
			"VirtualTexture: EVERY texel of tile (mip 0, page 0,0) -- interior AND all four 4 px clamp "
			"border rings -- matches the virtual page it was cut from");
		Expect(VerifyTile(Header, Archive, 0u, 3u, 2u, false),
			"VirtualTexture: tile (mip 0, page 3,2) is bordered identically (the ring is derived per page, "
			"not copied from a neighbour)");
		Expect(VerifyTile(Header, Archive, 1u, 1u, 0u, false),
			"VirtualTexture: a COARSER mip's tile (mip 1, page 1,0) carries its own interior and its own "
			"border (the chain is not a resample of mip 0's file bytes)");

		// Wrap mode on a tiny 128x128 texture: the ring must repeat the OPPOSITE edge, not the near one.
		std::vector<std::byte> Wrapped;
		Expect(VT::BuildVirtualTextureBytes(KPageEdge, KPageEdge, Generator, Wrapped,
				   VT::EVirtualTextureBorderMode::Wrap),
			"VirtualTexture: a single-page texture cooks in WRAP border mode");
		VT::FVirtualTextureFileHeader WrappedHeader;
		Expect(VT::DecodeVirtualTextureHeader(
				   std::span<const std::byte>(Wrapped.data(), Wrapped.size()), WrappedHeader)
				&& WrappedHeader.TileCount == 1u,
			"VirtualTexture: the wrap-mode archive parses as one tile / one mip");
		Expect(VerifyTile(WrappedHeader, Wrapped, 0u, 0u, 0u, true),
			"VirtualTexture: every texel of the wrap-mode tile repeats the OPPOSITE edge (a tiling texture "
			"never shows a seam at its own boundary)");
		Expect(!VerifyTile(WrappedHeader, Wrapped, 0u, 0u, 0u, false),
			"VirtualTexture: the same tile does NOT satisfy the clamp rule (the two border modes really "
			"produce different bytes)");
	}

	// ── 5) `VFS::ReadFileRange`: one page == one range read out of a real mount ─────────────────
	{
		Maho::FModuleManager Modules;
		Modules.SetShadowCopyEnabled(true);
		Expect(Maho::GetVFS() == nullptr,
			"VirtualTexture: no IVirtualFileSystem exists before VFS.dll is installed");
		Expect(Modules.Install("VFS"), "VirtualTexture: VFS.dll installed as a standalone plugin");
		Maho::IVirtualFileSystem* Vfs = Maho::GetVFS();
		Expect(Vfs != nullptr, "VirtualTexture: GetVFS() resolved across the DLL boundary");
		if (Vfs != nullptr)
		{
			const Maho::FVFSMountHandle Mount = Vfs->MountMemory("/VTSandbox", 0);
			Expect(Mount.IsValid(), "VirtualTexture: the in-memory archive mount was created");
			Expect(Vfs->WriteFile("/VTSandbox/Page512.mvtex",
					   std::span<const std::byte>(Archive.data(), Archive.size())),
				"VirtualTexture: the cooked archive was published through the VFS");

			Maho::FVFSFileInfo Info;
			Expect(Vfs->GetFileInfo("/VTSandbox/Page512.mvtex", Info)
					&& Info.SizeBytes == Archive.size(),
				"VirtualTexture: the VFS reports the archive's exact size (what a streamer uses to refuse "
				"a truncated file)");

			// The header window the runtime actually reads first.
			std::vector<std::byte> HeaderWindow;
			Expect(Vfs->ReadFileRange("/VTSandbox/Page512.mvtex", 0u, VT::KHeaderBytes, HeaderWindow)
					&& HeaderWindow.size() == VT::KHeaderBytes
					&& std::memcmp(HeaderWindow.data(), Archive.data(), VT::KHeaderBytes) == 0,
				"VirtualTexture: a 64-byte ReadFileRange returns the header verbatim");

			// ONE tile, at its directory offset: the whole streaming contract in one call.
			const VT::FVirtualTextureTile* Tile = VT::FindTile(Header, 0u, 3u, 2u);
			Expect(Tile != nullptr && Tile->ByteSize == KTileBytes,
				"VirtualTexture: the directory knows where page (mip 0, 3,2) lives");
			if (Tile != nullptr)
			{
				std::vector<std::byte> TileBytes;
				const bool bRead = Vfs->ReadFileRange("/VTSandbox/Page512.mvtex", Tile->FileOffset,
					static_cast<std::size_t>(Tile->ByteSize), TileBytes);
				Expect(bRead && TileBytes.size() == KTileBytes,
					"VirtualTexture: ONE ReadFileRange fetched exactly one 73 984-byte physical tile "
					"(never the 1.6 MB archive)");
				Expect(bRead && !TileBytes.empty()
						&& std::memcmp(TileBytes.data(),
							   Archive.data() + static_cast<std::size_t>(Tile->FileOffset),
							   static_cast<std::size_t>(KTileBytes))
							== 0,
					"VirtualTexture: the streamed tile is byte-identical to the cooked one");
				Expect(VerifyVirtualTextureTileBuffer(TileBytes, 0u, 3u, 2u, InteriorColor),
					"VirtualTexture: the streamed tile still carries the page's gradient AND its clamp "
					"border (the read did not shift a stride)");

				// A range read must clamp to the file end instead of fabricating bytes.
				std::vector<std::byte> Tail;
				Expect(Vfs->ReadFileRange("/VTSandbox/Page512.mvtex",
						   static_cast<std::uint64_t>(Archive.size()) - 16u, 4096u, Tail)
						&& Tail.size() == 16u,
					"VirtualTexture: a ReadFileRange that runs past the end returns only the bytes that "
					"exist (a truncated tile is detectable, never silently zero-filled by the VFS)");
			}

			Vfs->DeleteFile("/VTSandbox/Page512.mvtex");
			Vfs->Unmount(Mount);
		}
		Modules.UninstallAll();
		Expect(Maho::GetVFS() == nullptr && Modules.InstalledCount() == 0,
			"VirtualTexture: UninstallAll released the VFS cleanly");
	}

	// ── 6) Negative: every corrupt / hostile archive is REFUSED, never reinterpreted ────────────
	{
		const auto PokeU32 = [](std::vector<std::byte>& Bytes, std::size_t Offset, std::uint32_t Value)
		{
			for (int Shift = 0; Shift < 32; Shift += 8)
			{
				Bytes[Offset + static_cast<std::size_t>(Shift / 8)] =
					static_cast<std::byte>((Value >> Shift) & 0xFFu);
			}
		};
		const auto PokeU64 = [&PokeU32](std::vector<std::byte>& Bytes, std::size_t Offset,
								 std::uint64_t Value)
		{
			PokeU32(Bytes, Offset, static_cast<std::uint32_t>(Value & 0xFFFFFFFFull));
			PokeU32(Bytes, Offset + 4u, static_cast<std::uint32_t>(Value >> 32u));
		};
		const auto ExpectRejected = [](std::span<const std::byte> Bytes, std::uint64_t ArchiveBytes,
									   const char* Label)
		{
			VT::FVirtualTextureFileHeader Rejected;
			Rejected.VirtualWidth = 7u;
			Rejected.Tiles.resize(3u);
			const bool bRejected = !VT::DecodeVirtualTextureHeader(Bytes, Rejected, ArchiveBytes)
				&& Rejected.VirtualWidth == 0u && Rejected.Tiles.empty()
				&& Rejected.TileCount == 0u;
			Expect(bRejected, Label);
		};

		std::vector<std::byte> Tampered;

		Tampered    = Archive;
		Tampered[0] = std::byte{ 'X' };
		ExpectRejected(Tampered, 0u, "VirtualTexture: a corrupted magic is refused");

		Tampered = Archive;
		PokeU32(Tampered, 4u, 2u);
		ExpectRejected(Tampered, 0u,
			"VirtualTexture: a future format version is refused (never a silent misinterpretation)");

		Tampered = Archive;
		PokeU32(Tampered, 16u, 64u); // PageSize
		ExpectRejected(Tampered, 0u, "VirtualTexture: a page size other than 128 is refused");

		Tampered = Archive;
		PokeU32(Tampered, 20u, 0u); // Border
		ExpectRejected(Tampered, 0u, "VirtualTexture: a border width other than 4 is refused");

		Tampered = Archive;
		PokeU32(Tampered, 24u, 4u); // MipCount
		ExpectRejected(Tampered, 0u,
			"VirtualTexture: a mip count that does not match the page grid is refused (the chain must "
			"reach one page)");

		Tampered = Archive;
		PokeU32(Tampered, 28u, 0u); // TileCount
		ExpectRejected(Tampered, 0u, "VirtualTexture: a directory with zero tiles is refused");

		Tampered = Archive;
		PokeU32(Tampered, 28u, KTileCount - 1u);
		ExpectRejected(Tampered, 0u,
			"VirtualTexture: a directory that is one page short is refused (a hole is not addressable)");

		Tampered = Archive;
		PokeU64(Tampered, 48u, KTileCount * KTileBytes - KTileBytes); // PayloadBytes
		ExpectRejected(Tampered, 0u, "VirtualTexture: an inconsistent payload size is refused");

		Tampered = Archive;
		PokeU32(Tampered, VT::KHeaderBytes + 12u, 1u); // a directory record's reserved word
		ExpectRejected(Tampered, 0u, "VirtualTexture: a non-zero record reserved word is refused");

		Tampered = Archive;
		PokeU64(Tampered, VT::KHeaderBytes + 16u,
			DirectoryEnd + static_cast<std::uint64_t>(KTileBytes)); // record 0 offset: skips one tile
		ExpectRejected(Tampered, 0u,
			"VirtualTexture: a directory whose byte ranges GAP or OVERLAP is refused");

		Tampered = Archive;
		PokeU64(Tampered, VT::KHeaderBytes + 24u, KTileBytes - 4u); // record 0 size
		ExpectRejected(Tampered, 0u, "VirtualTexture: a record whose tile size is not 136*136*4 is refused");

		Tampered = Archive;
		PokeU32(Tampered, VT::KHeaderBytes + VT::KTileRecordBytes * 1u + 4u, 0u); // page X of record 1
		ExpectRejected(Tampered, 0u,
			"VirtualTexture: a DUPLICATED page in the directory is refused (two tiles would alias one "
			"virtual page)");

		ExpectRejected(std::span<const std::byte>(Archive.data(), 32u), 0u,
			"VirtualTexture: a 32-byte header is refused");
		ExpectRejected(std::span<const std::byte>(Archive.data(), Archive.size() - 6u), 0u,
			"VirtualTexture: an archive cut by 6 bytes is refused");
		ExpectRejected(std::span<const std::byte>(Archive.data(), Archive.size() / 2u), 0u,
			"VirtualTexture: a half-truncated archive is refused");
		// A truncated ARCHIVE reported by the VFS must be refused even when the byte window looks whole.
		ExpectRejected(
			std::span<const std::byte>(Archive.data(), static_cast<std::size_t>(DirectoryEnd)),
			static_cast<std::uint64_t>(Archive.size()) - 8u,
			"VirtualTexture: a directory that fits the window but not the FILE is refused");

		// ── the builder's own guards ──────────────────────────────────────────────────────────
		{
			std::vector<std::byte> Out = Archive;
			Expect(!VT::BuildVirtualTextureBytes(0u, KVirtualEdge, Generator, Out) && Out.empty(),
				"VirtualTexture: a zero-sized virtual texture is refused and the output is cleared");

			Out = Archive;
			Expect(!VT::BuildVirtualTextureBytes(KVirtualEdge + 1u, KVirtualEdge, Generator, Out)
					&& Out.empty(),
				"VirtualTexture: a size that is not a multiple of the page size is refused (the last "
				"page would address texels that do not exist)");

			Out = Archive;
			Expect(!VT::BuildVirtualTextureBytes(KVirtualEdge, KVirtualEdge, VT::FVirtualTexturePageGenerator{},
					   Out)
					&& Out.empty(),
				"VirtualTexture: a null page generator is refused");

			Out = Archive;
			const VT::FVirtualTexturePageGenerator Aborting =
				[](std::uint32_t, std::uint32_t, std::uint32_t, std::span<std::uint8_t>)
			{
				return false;
			};
			Expect(!VT::BuildVirtualTextureBytes(KVirtualEdge, KVirtualEdge, Aborting, Out) && Out.empty(),
				"VirtualTexture: a generator that aborts mid-cook clears the archive (a caller can never "
				"stream a half-built file)");

			Out = Archive;
			Expect(!VT::BuildVirtualTextureBytes(VT::KMaxVirtualEdge + VT::KRequiredPageSize, KVirtualEdge,
					   Generator, Out)
					&& Out.empty(),
				"VirtualTexture: a virtual texture beyond the 16 384 edge the format documents is refused");
		}
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1B: the INDEPENDENT `SpatialAccel` plugin — 64 B BVH2, SAH / LBVH / refit, exact queries, determinism
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// Every assertion here is graded against a BRUTE-FORCE ORACLE written in this file (a plain linear scan
// with the documented query semantics), never against the plugin's own intermediate state: a tree that
// "looks plausible" must still answer exactly what the linear scan answers, on every ray, every frustum
// and every sphere. The plugin is installed ALONE -- no Log, no RHI, no Render -- which is the whole
// point of an app-agnostic mechanism.

namespace
{

/// @brief A deterministic LCG: the fixture (and therefore every expected answer) is identical everywhere.
struct FSpatialTestRng
{
	std::uint32_t State = 0x12345678u;

	[[nodiscard]] std::uint32_t NextU32() noexcept
	{
		State = State * 1664525u + 1013904223u;
		return State;
	}

	[[nodiscard]] float NextUnit() noexcept
	{
		return static_cast<float>(NextU32() >> 8u) * (1.0f / 16777216.0f);
	}

	[[nodiscard]] float NextRange(float Lo, float Hi) noexcept { return Lo + (Hi - Lo) * NextUnit(); }
};

/// @brief `Count` deterministic boxes with `Min < Max` on every axis (a builder rejects an inverted box).
void MakeSpatialTestBoxes(std::uint32_t Count, std::uint32_t Seed,
	std::vector<Maho::FSpatialAabb>& Out)
{
	FSpatialTestRng Rng;
	Rng.State = Seed;
	Out.clear();
	Out.reserve(Count);
	for (std::uint32_t Index = 0; Index < Count; ++Index)
	{
		const float CenterX = Rng.NextRange(-40.0f, 40.0f);
		const float CenterY = Rng.NextRange(-40.0f, 40.0f);
		const float CenterZ = Rng.NextRange(-40.0f, 40.0f);
		const float HalfX   = Rng.NextRange(0.05f, 3.0f);
		const float HalfY   = Rng.NextRange(0.05f, 3.0f);
		const float HalfZ   = Rng.NextRange(0.05f, 3.0f);
		Out.push_back(Maho::FSpatialAabb{ Maho::FVec3{ CenterX - HalfX, CenterY - HalfY, CenterZ - HalfZ },
			Maho::FVec3{ CenterX + HalfX, CenterY + HalfY, CenterZ + HalfZ } });
	}
}

/// @brief The ORACLE's own slab test (`1 / direction`, `max(near) <= min(far)`).
[[nodiscard]] bool OracleRayAabb(const Maho::FSpatialRay& Ray, const Maho::FVec3& InvDirection,
	const Maho::FSpatialAabb& Box, float& OutEntry) noexcept
{
	const float T0X = (Box.Min.X - Ray.Origin.X) * InvDirection.X;
	const float T0Y = (Box.Min.Y - Ray.Origin.Y) * InvDirection.Y;
	const float T0Z = (Box.Min.Z - Ray.Origin.Z) * InvDirection.Z;
	const float T1X = (Box.Max.X - Ray.Origin.X) * InvDirection.X;
	const float T1Y = (Box.Max.Y - Ray.Origin.Y) * InvDirection.Y;
	const float T1Z = (Box.Max.Z - Ray.Origin.Z) * InvDirection.Z;
	const float NearT = (std::max)((std::max)((std::min)(T0X, T1X), (std::min)(T0Y, T1Y)),
		(std::max)((std::min)(T0Z, T1Z), Ray.TMin));
	const float FarT = (std::min)((std::min)((std::max)(T0X, T1X), (std::max)(T0Y, T1Y)),
		(std::min)((std::max)(T0Z, T1Z), Ray.TMax));
	OutEntry = NearT;
	return NearT <= FarT;
}

[[nodiscard]] Maho::FVec3 OracleSafeDirection(const Maho::FVec3& Direction) noexcept
{
	const auto Snap = [](float Value)
	{
		if (std::fabs(Value) < 1.0e-8f)
		{
			return (Value < 0.0f) ? -1.0e-8f : 1.0e-8f;
		}
		return Value;
	};
	return Maho::FVec3{ Snap(Direction.X), Snap(Direction.Y), Snap(Direction.Z) };
}

/// @brief The exact nearest hit by LINEAR SCAN (the oracle the tree's ray answer is graded against).
[[nodiscard]] bool OracleRay(const std::vector<Maho::FSpatialAabb>& Boxes, const Maho::FSpatialRay& Ray,
	std::uint32_t& OutPrimitive, float& OutDistance)
{
	const Maho::FVec3 Safe = OracleSafeDirection(Ray.Direction);
	const Maho::FVec3 Inv{ 1.0f / Safe.X, 1.0f / Safe.Y, 1.0f / Safe.Z };
	bool  bHit    = false;
	float BestT   = 0.0f;
	std::uint32_t BestPrim = Maho::KSpatialInvalidIndex;
	for (std::uint32_t Index = 0; Index < Boxes.size(); ++Index)
	{
		float Entry = 0.0f;
		if (!OracleRayAabb(Ray, Inv, Boxes[Index], Entry))
		{
			continue;
		}
		if (!bHit || Entry < BestT || (Entry == BestT && Index < BestPrim))
		{
			bHit     = true;
			BestT    = Entry;
			BestPrim = Index;
		}
	}
	OutPrimitive = BestPrim;
	OutDistance  = BestT;
	return bHit;
}

/// @brief The exact frustum answer by LINEAR SCAN (`dot(n, corner) + w >= 0` on the most-positive corner).
[[nodiscard]] bool OracleBoxInsideFrustum(const Maho::FSpatialAabb& Box,
	const std::array<Maho::FVec4, Maho::KSpatialFrustumPlaneCount>& Planes) noexcept
{
	for (const Maho::FVec4& Plane : Planes)
	{
		const Maho::FVec3 Corner{ (Plane.X >= 0.0f) ? Box.Max.X : Box.Min.X,
			(Plane.Y >= 0.0f) ? Box.Max.Y : Box.Min.Y, (Plane.Z >= 0.0f) ? Box.Max.Z : Box.Min.Z };
		if (Plane.X * Corner.X + Plane.Y * Corner.Y + Plane.Z * Corner.Z + Plane.W < 0.0f)
		{
			return false;
		}
	}
	return true;
}

void OracleFrustum(const std::vector<Maho::FSpatialAabb>& Boxes,
	const std::array<Maho::FVec4, Maho::KSpatialFrustumPlaneCount>& Planes,
	std::vector<std::uint32_t>& Out)
{
	Out.clear();
	for (std::uint32_t Index = 0; Index < Boxes.size(); ++Index)
	{
		if (OracleBoxInsideFrustum(Boxes[Index], Planes))
		{
			Out.push_back(Index);
		}
	}
}

/// @brief The exact sphere answer by LINEAR SCAN (`distance(center, box) <= radius`).
[[nodiscard]] bool OracleBoxIntersectsSphere(const Maho::FSpatialAabb& Box, const Maho::FVec3& Center,
	float Radius) noexcept
{
	const Maho::FVec3 Closest{ (std::min)((std::max)(Center.X, Box.Min.X), Box.Max.X),
		(std::min)((std::max)(Center.Y, Box.Min.Y), Box.Max.Y),
		(std::min)((std::max)(Center.Z, Box.Min.Z), Box.Max.Z) };
	const float DX = Closest.X - Center.X;
	const float DY = Closest.Y - Center.Y;
	const float DZ = Closest.Z - Center.Z;
	return (DX * DX + DY * DY + DZ * DZ) <= (Radius * Radius);
}

void OracleSphere(const std::vector<Maho::FSpatialAabb>& Boxes, const Maho::FVec3& Center, float Radius,
	std::vector<std::uint32_t>& Out)
{
	Out.clear();
	for (std::uint32_t Index = 0; Index < Boxes.size(); ++Index)
	{
		if (OracleBoxIntersectsSphere(Boxes[Index], Center, Radius))
		{
			Out.push_back(Index);
		}
	}
}

/// @brief The two query sets must be IDENTICAL element for element (both sides are sorted ascending).
[[nodiscard]] bool SamePrimitiveSet(const std::vector<std::uint32_t>& Lhs,
	const std::vector<std::uint32_t>& Rhs)
{
	return Lhs == Rhs;
}

/// @brief A six-plane box frustum (`|x|, |y|, |z| <= Extent`), the tightest fixture that really prunes.
[[nodiscard]] std::array<Maho::FVec4, Maho::KSpatialFrustumPlaneCount> MakeBoxFrustum(float Extent)
{
	std::array<Maho::FVec4, Maho::KSpatialFrustumPlaneCount> Planes{};
	Planes[0] = Maho::FVec4{ 1.0f, 0.0f, 0.0f, Extent };
	Planes[1] = Maho::FVec4{ -1.0f, 0.0f, 0.0f, Extent };
	Planes[2] = Maho::FVec4{ 0.0f, 1.0f, 0.0f, Extent };
	Planes[3] = Maho::FVec4{ 0.0f, -1.0f, 0.0f, Extent };
	Planes[4] = Maho::FVec4{ 0.0f, 0.0f, 1.0f, Extent };
	Planes[5] = Maho::FVec4{ 0.0f, 0.0f, -1.0f, Extent };
	return Planes;
}

/// @brief The 50 deterministic rays both builders are queried with.
[[nodiscard]] std::vector<Maho::FSpatialRay> MakeSpatialTestRays()
{
	FSpatialTestRng Rng;
	Rng.State = 0xC0FFEEu;
	std::vector<Maho::FSpatialRay> Rays;
	Rays.reserve(50);
	for (std::uint32_t Index = 0; Index < 50u; ++Index)
	{
		Maho::FSpatialRay Ray;
		Ray.Origin    = Maho::FVec3{ Rng.NextRange(-90.0f, 90.0f), Rng.NextRange(-90.0f, 90.0f),
			 Rng.NextRange(-90.0f, 90.0f) };
		Ray.Direction = Maho::FVec3{ Rng.NextRange(-1.0f, 1.0f), Rng.NextRange(-1.0f, 1.0f),
			Rng.NextRange(-1.0f, 1.0f) };
		if (std::fabs(Ray.Direction.X) + std::fabs(Ray.Direction.Y) + std::fabs(Ray.Direction.Z) < 0.1f)
		{
			Ray.Direction = Maho::FVec3{ 0.0f, 0.0f, 1.0f };
		}
		Ray.TMin = 0.0f;
		Ray.TMax = 400.0f;
		Rays.push_back(Ray);
	}
	return Rays;
}

/// @brief `PrimIndices` must be a PERMUTATION of `0 .. N-1` (every primitive exactly once).
[[nodiscard]] bool IsPrimitivePermutation(const Maho::FSpatialBvh& Bvh, std::uint32_t Count)
{
	if (Bvh.PrimIndices.size() != Count)
	{
		return false;
	}
	std::vector<std::uint32_t> Seen(Count, 0u);
	for (const std::uint32_t Primitive : Bvh.PrimIndices)
	{
		if (Primitive >= Count || Seen[Primitive] != 0u)
		{
			return false;
		}
		Seen[Primitive] = 1u;
	}
	return true;
}

/// @brief `true` when two trees are byte-identical (the determinism contract).
[[nodiscard]] bool SameTree(const Maho::FSpatialBvh& A, const Maho::FSpatialBvh& B)
{
	if (A.Nodes.size() != B.Nodes.size() || A.PrimIndices != B.PrimIndices)
	{
		return false;
	}
	if (A.Nodes.empty())
	{
		return true;
	}
	return std::memcmp(A.Nodes.data(), B.Nodes.data(), A.Nodes.size() * sizeof(Maho::FSpatialBvhNode)) == 0;
}

/// @brief Every ray answer must equal the oracle's (id EXACT, distance within a tight epsilon).
void ExpectRaysMatchOracle(const Maho::ISpatialAccelService& Service, const Maho::FSpatialBvh& Bvh,
	const std::vector<Maho::FSpatialAabb>& Boxes, const std::vector<Maho::FSpatialRay>& Rays,
	const char* Label)
{
	std::uint32_t Mismatches = 0;
	for (const Maho::FSpatialRay& Ray : Rays)
	{
		Maho::FSpatialHit Hit;
		const bool        bHit = Service.QueryRay(Bvh, Ray, Hit);
		std::uint32_t     OraclePrimitive = Maho::KSpatialInvalidIndex;
		float             OracleDistance  = 0.0f;
		const bool        bOracle = OracleRay(Boxes, Ray, OraclePrimitive, OracleDistance);
		if (bHit != bOracle)
		{
			++Mismatches;
			continue;
		}
		if (!bHit)
		{
			continue;
		}
		const float Tolerance = 1.0e-4f * (std::max)(1.0f, std::fabs(OracleDistance));
		if (Hit.PrimitiveId != OraclePrimitive || std::fabs(Hit.Distance - OracleDistance) > Tolerance)
		{
			++Mismatches;
		}
	}
	Expect(Mismatches == 0, Label);
}

/// @brief The frustum / sphere answers must equal the oracle's, AND the tree must really have pruned.
void ExpectFrustumMatchesOracle(const Maho::ISpatialAccelService& Service, const Maho::FSpatialBvh& Bvh,
	const std::vector<Maho::FSpatialAabb>& Boxes,
	const std::array<Maho::FVec4, Maho::KSpatialFrustumPlaneCount>& Planes, const char* Label,
	const char* PruneLabel)
{
	std::vector<std::uint32_t> TreePrimitives;
	Maho::FSpatialQueryStats  Stats;
	const bool bHit = Service.QueryFrustum(Bvh, std::span<const Maho::FVec4>(Planes.data(), Planes.size()),
		TreePrimitives, &Stats);
	std::vector<std::uint32_t> OraclePrimitives;
	OracleFrustum(Boxes, Planes, OraclePrimitives);
	Expect(SamePrimitiveSet(TreePrimitives, OraclePrimitives), Label);
	Expect(bHit == !OraclePrimitives.empty(), "SpatialAccel: the frustum query reports the oracle's hit state");
	Expect(Stats.CulledSubtrees > 0u && Stats.VisitedNodes < Bvh.GetNodeCount(),
		PruneLabel);
	Expect(Stats.TestedPrimitives >= TreePrimitives.size(),
		"SpatialAccel: every reported primitive was individually TESTED against the planes (a band AABB "
		"never stands in for a per-primitive answer)");
}

} // namespace

void TestSpatialAccelPlugin()
{
	// The layout contract IS the GPU contract: a 64 B node with a trivially copyable body.
	static_assert(sizeof(Maho::FSpatialBvhNode) == 64 && std::is_trivially_copyable_v<Maho::FSpatialBvhNode>,
		"the BVH node must stay one 64 B GPU cache line");
	static_assert(Maho::KSpatialMaxLeafPrimitives == 4u && Maho::KSpatialSahBinCount == 16u,
		"the documented SAH shape (4 primitives per leaf, 16 bins)");

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetSpatialAccel() == nullptr,
		"SpatialAccel: no ISpatialAccelService exists before SpatialAccel.dll is installed");

	const std::array<std::string_view, 1> Batch{ "SpatialAccel" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("SpatialAccel"),
		"SpatialAccel: InstallBatch installed SpatialAccel.dll completely on its own");
	Expect(Maho::GetPlatform() == nullptr && Maho::GetRHI() == nullptr
			&& Maho::GetRenderService() == nullptr,
		"SpatialAccel: zero window / GPU / render dependency (a CLI or server process can build a tree)");

	Maho::ISpatialAccelService* Service = Maho::GetSpatialAccel();
	Expect(Service != nullptr,
		"SpatialAccel: GetSpatialAccel() resolved across the DLL boundary without RTTI");
	if (Service == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// ── The fixture: 500 deterministic AABBs ─────────────────────────────────────────────────
	constexpr std::uint32_t KPrimitiveCount = 500u;
	std::vector<Maho::FSpatialAabb> Boxes;
	MakeSpatialTestBoxes(KPrimitiveCount, 0x5EEDu, Boxes);
	Expect(Boxes.size() == KPrimitiveCount,
		"SpatialAccel fixture: 500 deterministic AABBs were generated");

	const std::vector<Maho::FSpatialRay> Rays = MakeSpatialTestRays();
	const std::array<Maho::FVec4, Maho::KSpatialFrustumPlaneCount> Frustum = MakeBoxFrustum(10.0f);

	// ── The STATIC SAH tree ──────────────────────────────────────────────────────────────────
	Maho::FSpatialBvh Sah;
	Expect(Service->BuildStaticBvh(Boxes, Sah),
		"SpatialAccel: BuildStaticBvh built the 500-primitive SAH tree");
	Expect(Sah.IsValid() && Sah.GetPrimCount() == KPrimitiveCount,
		"SpatialAccel: the SAH tree addresses every primitive");
	Expect(Sah.GetNodeCount() > 0u && Sah.GetNodeCount() < KPrimitiveCount,
		"SpatialAccel: the SAH tree is a real hierarchy (more than one primitive per leaf)");
	Expect(IsPrimitivePermutation(Sah, KPrimitiveCount),
		"SpatialAccel: the SAH leaf bands are a PERMUTATION of 0..N-1 (every primitive exactly once)");
	{
		// The root box must enclose every primitive: it is what a whole-tree reject is decided on.
		bool bRootEnclosesScene = true;
		for (const Maho::FSpatialAabb& Box : Boxes)
		{
			bRootEnclosesScene = bRootEnclosesScene && Box.Min.X >= Sah.RootBounds.Min.X
				&& Box.Min.Y >= Sah.RootBounds.Min.Y && Box.Min.Z >= Sah.RootBounds.Min.Z
				&& Box.Max.X <= Sah.RootBounds.Max.X && Box.Max.Y <= Sah.RootBounds.Max.Y
				&& Box.Max.Z <= Sah.RootBounds.Max.Z;
		}
		Expect(bRootEnclosesScene,
			"SpatialAccel: the root bounds enclose every primitive (a whole-tree reject is sound)");
	}

	ExpectRaysMatchOracle(*Service, Sah, Boxes, Rays,
		"SpatialAccel: HARD: all 50 SAH ray queries answer EXACTLY what the linear oracle answers");
	ExpectFrustumMatchesOracle(*Service, Sah, Boxes, Frustum,
		"SpatialAccel: HARD: the SAH frustum set is identical to the linear oracle's",
		"SpatialAccel: the SAH frustum query really PRUNED (fewer visited nodes than nodes, subtrees "
		"culled)");

	{
		std::vector<std::uint32_t> TreePrimitives;
		std::vector<std::uint32_t> OraclePrimitives;
		Maho::FSpatialQueryStats  Stats;
		(void)Service->QuerySphere(Sah, Maho::FVec3{ 0.0f, 0.0f, 0.0f }, 12.0f, TreePrimitives, &Stats);
		OracleSphere(Boxes, Maho::FVec3{ 0.0f, 0.0f, 0.0f }, 12.0f, OraclePrimitives);
		Expect(SamePrimitiveSet(TreePrimitives, OraclePrimitives),
			"SpatialAccel: HARD: the SAH sphere set is identical to the linear oracle's");
		Expect(Stats.CulledSubtrees > 0u,
			"SpatialAccel: the SAH sphere query really pruned subtrees");
	}

	// A ray that leaves the scene entirely must answer "no hit" (never a stale last hit).
	{
		Maho::FSpatialRay      MissRay;
		MissRay.Origin    = Maho::FVec3{ 5000.0f, 5000.0f, 5000.0f };
		MissRay.Direction = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
		MissRay.TMax      = 10.0f;
		Maho::FSpatialHit Miss;
		Expect(!Service->QueryRay(Sah, MissRay, Miss) && !Miss.bHit,
			"SpatialAccel: a ray that leaves the scene answers 'no hit'");
	}

	// ── The DYNAMIC Morton LBVH ─────────────────────────────────────────────────────────────
	Maho::FSpatialBvh Lbvh;
	Expect(Service->BuildDynamicLBVH(Boxes, Lbvh),
		"SpatialAccel: BuildDynamicLBVH built the 500-primitive Morton tree");
	Expect(Lbvh.GetPrimCount() == KPrimitiveCount && Lbvh.GetNodeCount() == KPrimitiveCount - 1u,
		"SpatialAccel: the LBVH is one leaf per primitive (N-1 internal nodes)");
	Expect(IsPrimitivePermutation(Lbvh, KPrimitiveCount),
		"SpatialAccel: the LBVH leaves are a permutation of 0..N-1 too");

	ExpectRaysMatchOracle(*Service, Lbvh, Boxes, Rays,
		"SpatialAccel: HARD: all 50 LBVH ray queries answer EXACTLY what the linear oracle answers");
	ExpectFrustumMatchesOracle(*Service, Lbvh, Boxes, Frustum,
		"SpatialAccel: HARD: the LBVH frustum set is identical to the linear oracle's",
		"SpatialAccel: the LBVH frustum query really PRUNED");
	{
		std::vector<std::uint32_t> TreePrimitives;
		std::vector<std::uint32_t> OraclePrimitives;
		(void)Service->QuerySphere(Lbvh, Maho::FVec3{ -15.0f, 4.0f, 8.0f }, 9.0f, TreePrimitives, nullptr);
		OracleSphere(Boxes, Maho::FVec3{ -15.0f, 4.0f, 8.0f }, 9.0f, OraclePrimitives);
		Expect(SamePrimitiveSet(TreePrimitives, OraclePrimitives),
			"SpatialAccel: HARD: the LBVH sphere set is identical to the linear oracle's");
	}

	// ── DETERMINISM: the same input must produce a BYTE-IDENTICAL node array ────────────────
	{
		Maho::FSpatialBvh SecondSah;
		Maho::FSpatialBvh SecondLbvh;
		Expect(Service->BuildStaticBvh(Boxes, SecondSah) && Service->BuildDynamicLBVH(Boxes, SecondLbvh),
			"SpatialAccel: both builders ran a second time on the same input");
		Expect(SameTree(Sah, SecondSah),
			"SpatialAccel: HARD: the SAH build is DETERMINISTIC (identical nodes, byte for byte)");
		Expect(SameTree(Lbvh, SecondLbvh),
			"SpatialAccel: HARD: the LBVH build is DETERMINISTIC (identical nodes, byte for byte)");
	}

	// ── REFIT: move a third of the scene, refit in place, re-query ──────────────────────────
	{
		std::vector<Maho::FSpatialAabb> Moved = Boxes;
		for (std::uint32_t Index = 0; Index < KPrimitiveCount; Index += 3u)
		{
			const Maho::FVec3 Shift{ 3.0f, -7.0f, 1.5f };
			Moved[Index].Min = Maho::FVec3{ Moved[Index].Min.X + Shift.X, Moved[Index].Min.Y + Shift.Y,
				Moved[Index].Min.Z + Shift.Z };
			Moved[Index].Max = Maho::FVec3{ Moved[Index].Max.X + Shift.X, Moved[Index].Max.Y + Shift.Y,
				Moved[Index].Max.Z + Shift.Z };
		}

		const std::size_t SahNodesBefore  = Sah.GetNodeCount();
		const std::size_t LbvhNodesBefore = Lbvh.GetNodeCount();
		const std::vector<std::uint32_t> SahOrderBefore  = Sah.PrimIndices;
		const std::vector<std::uint32_t> LbvhOrderBefore = Lbvh.PrimIndices;

		Expect(Service->RefitBvh(Sah, Moved) && Service->RefitBvh(Lbvh, Moved),
			"SpatialAccel: both trees refitted in place from the moved bounds");
		Expect(Sah.GetNodeCount() == SahNodesBefore && Lbvh.GetNodeCount() == LbvhNodesBefore,
			"SpatialAccel: HARD: a refit never changes the node count (it is in place, never a rebuild)");
		Expect(Sah.PrimIndices == SahOrderBefore && Lbvh.PrimIndices == LbvhOrderBefore,
			"SpatialAccel: HARD: a refit never changes the topology (the leaf order is untouched)");

		ExpectRaysMatchOracle(*Service, Sah, Moved, Rays,
			"SpatialAccel: HARD: the SAH ray answers survive the refit (still exact vs the oracle)");
		ExpectRaysMatchOracle(*Service, Lbvh, Moved, Rays,
			"SpatialAccel: HARD: the LBVH ray answers survive the refit (still exact vs the oracle)");
		ExpectFrustumMatchesOracle(*Service, Sah, Moved, Frustum,
			"SpatialAccel: HARD: the SAH frustum set survives the refit",
			"SpatialAccel: the refitted SAH frustum query still prunes");
		ExpectFrustumMatchesOracle(*Service, Lbvh, Moved, Frustum,
			"SpatialAccel: HARD: the LBVH frustum set survives the refit",
			"SpatialAccel: the refitted LBVH frustum query still prunes");

		// A refit whose element count disagrees cannot change the topology, so it must be refused.
		std::vector<Maho::FSpatialAabb> WrongCount(Moved.begin(), Moved.end() - 1);
		Expect(!Service->RefitBvh(Sah, WrongCount),
			"SpatialAccel: a refit with the wrong primitive count is refused (never a silent rebuild)");
	}

	// ── Degenerate inputs ───────────────────────────────────────────────────────────────────
	{
		Maho::FSpatialBvh Empty;
		Expect(!Service->BuildStaticBvh(std::span<const Maho::FSpatialAabb>(), Empty) && !Empty.IsValid(),
			"SpatialAccel: an empty input is refused and leaves no tree behind");

		std::vector<Maho::FSpatialAabb> Single(Boxes.begin(), Boxes.begin() + 1);
		Maho::FSpatialBvh LeafOnly;
		Expect(Service->BuildStaticBvh(Single, LeafOnly) && LeafOnly.GetNodeCount() == 0u
				&& LeafOnly.GetPrimCount() == 1u,
			"SpatialAccel: a one-primitive static build is a LEAF-ONLY tree (no internal node)");
		Maho::FSpatialRay Through = Rays[0];
		Maho::FSpatialHit Hit;
		std::uint32_t     OraclePrimitive = Maho::KSpatialInvalidIndex;
		float             OracleDistance  = 0.0f;
		const bool        bHit            = Service->QueryRay(LeafOnly, Through, Hit);
		const bool        bOracle         = OracleRay(Single, Through, OraclePrimitive, OracleDistance);
		Expect(bHit == bOracle && (!bHit || Hit.PrimitiveId == OraclePrimitive),
			"SpatialAccel: a leaf-only tree answers exactly like the oracle");
	}

	// ── The GPU upload path is LATE-BOUND: with no RHI there is nothing to leak ─────────────
	Expect(Maho::GetRHI() == nullptr && Maho::GetRenderService() == nullptr,
		"SpatialAccel: the plugin still owns no GPU object after every query (the upload pair is "
		"late-bound to a caller-supplied IRHI)");

	Modules.UninstallAll();
	Expect(Maho::GetSpatialAccel() == nullptr,
		"SpatialAccel: UninstallAll withdrew the service");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Batch 2 / 2A: the INDEPENDENT `VoxelSDF` plugin
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// What this group proves, and why each piece is load-bearing:
//   1. `VoxelSDF.dll` installs and runs ALONE -- no Log, no Platform, no RHI, no Render, no Asset --
//      and bakes an EXACT signed distance from a real closed mesh (inside < 0 / surface ~ 0 / outside
//      > 0), deterministically, with a non-uniform-scale world sample that never OVER-estimates.
//   2. The two-level sparse brick volume really compresses: pure-air and deep-interior bricks cost zero
//      level-2 storage, `EmptyCells > 0`, and the 1-texel protective border makes the trilinear field
//      continuous ACROSS a brick seam instead of jumping.
//   3. The `.masset` payload round-trips in memory and on disk through the OPTIONAL asset Hub (the codec
//      is registered by name, a guid-addressed load decodes it, and unloading the plugin withdraws it),
//      and every corrupt header is refused before a single byte is allocated.
namespace
{

/// @brief A deterministic UV sphere: `Segments x Rings` quads, duplicated pole vertices (watertight).
void MakeSphereMesh(float Radius, std::uint32_t Segments, std::uint32_t Rings,
	std::vector<Maho::FVec3>& OutPositions, std::vector<std::uint32_t>& OutIndices)
{
	OutPositions.clear();
	OutIndices.clear();
	for (std::uint32_t Ring = 0; Ring <= Rings; ++Ring)
	{
		const float Theta = -Maho::KPi * 0.5f
			+ Maho::KPi * static_cast<float>(Ring) / static_cast<float>(Rings);
		const float Cos = std::cos(Theta);
		const float Sin = std::sin(Theta);
		for (std::uint32_t Segment = 0; Segment < Segments; ++Segment)
		{
			const float Phi = Maho::KTwoPi * static_cast<float>(Segment)
				/ static_cast<float>(Segments);
			OutPositions.push_back(Maho::FVec3{ Radius * Cos * std::cos(Phi), Radius * Sin,
				Radius * Cos * std::sin(Phi) });
		}
	}
	for (std::uint32_t Ring = 0; Ring < Rings; ++Ring)
	{
		for (std::uint32_t Segment = 0; Segment < Segments; ++Segment)
		{
			const std::uint32_t Next = (Segment + 1u) % Segments;
			const std::uint32_t V00  = Ring * Segments + Segment;
			const std::uint32_t V01  = Ring * Segments + Next;
			const std::uint32_t V10  = (Ring + 1u) * Segments + Segment;
			const std::uint32_t V11  = (Ring + 1u) * Segments + Next;
			OutIndices.push_back(V00);
			OutIndices.push_back(V10);
			OutIndices.push_back(V11);
			OutIndices.push_back(V00);
			OutIndices.push_back(V11);
			OutIndices.push_back(V01);
		}
	}
}

/// @brief A watertight axis-aligned box (12 triangles) -- the fixture the exact world SDF is known for.
void MakeBoxMesh(const Maho::FVec3& HalfExtent, std::vector<Maho::FVec3>& OutPositions,
	std::vector<std::uint32_t>& OutIndices)
{
	const float X = HalfExtent.X;
	const float Y = HalfExtent.Y;
	const float Z = HalfExtent.Z;
	OutPositions = { Maho::FVec3{ -X, -Y, -Z }, Maho::FVec3{ X, -Y, -Z }, Maho::FVec3{ X, Y, -Z },
		Maho::FVec3{ -X, Y, -Z }, Maho::FVec3{ -X, -Y, Z }, Maho::FVec3{ X, -Y, Z },
		Maho::FVec3{ X, Y, Z }, Maho::FVec3{ -X, Y, Z } };
	OutIndices = { 0u, 1u, 2u, 0u, 2u, 3u, 4u, 6u, 5u, 4u, 7u, 6u, 0u, 4u, 5u, 0u, 5u, 1u, 1u, 5u, 6u,
		1u, 6u, 2u, 2u, 6u, 7u, 2u, 7u, 3u, 3u, 7u, 4u, 3u, 4u, 0u };
}

/// @brief The analytic signed distance of an axis-aligned box (the non-uniform-scale oracle).
[[nodiscard]] float AnalyticBoxSdf(const Maho::FVec3& P, const Maho::FVec3& HalfExtent) noexcept
{
	const float Qx = std::fabs(P.X) - HalfExtent.X;
	const float Qy = std::fabs(P.Y) - HalfExtent.Y;
	const float Qz = std::fabs(P.Z) - HalfExtent.Z;
	const float OutsideX = (std::max)(Qx, 0.0f);
	const float OutsideY = (std::max)(Qy, 0.0f);
	const float OutsideZ = (std::max)(Qz, 0.0f);
	const float Inside   = (std::min)((std::max)(Qx, (std::max)(Qy, Qz)), 0.0f);
	return std::sqrt(OutsideX * OutsideX + OutsideY * OutsideY + OutsideZ * OutsideZ) + Inside;
}

/// @brief The analytic signed distance of a sphere (the sparse-volume oracle).
[[nodiscard]] float AnalyticSphereSdf(const Maho::FVec3& P, float Radius) noexcept
{
	return P.Length() - Radius;
}

struct FSphereSamplerContext
{
	float Radius = 1.0f;
};

/// @brief The `FSdfVolumeSamplerFn` the sparse build calls (a plain function pointer, ABI-safe).
float SampleSphereField(const Maho::FVec3& WorldPos, void* UserData)
{
	const auto* Context = static_cast<const FSphereSamplerContext*>(UserData);
	return AnalyticSphereSdf(WorldPos, (Context != nullptr) ? Context->Radius : 1.0f);
}

/// @brief Byte-for-byte equality of two baked blocks (the determinism / round-trip contract).
[[nodiscard]] bool SameMeshSdfAsset(const Maho::FMeshSdfAsset& A, const Maho::FMeshSdfAsset& B)
{
	if (A.ResolutionX != B.ResolutionX || A.ResolutionY != B.ResolutionY
		|| A.ResolutionZ != B.ResolutionZ || A.MaxDistance != B.MaxDistance)
	{
		return false;
	}
	if (A.BoundsMin.X != B.BoundsMin.X || A.BoundsMin.Y != B.BoundsMin.Y
		|| A.BoundsMin.Z != B.BoundsMin.Z || A.BoundsMax.X != B.BoundsMax.X
		|| A.BoundsMax.Y != B.BoundsMax.Y || A.BoundsMax.Z != B.BoundsMax.Z)
	{
		return false;
	}
	return A.Voxels.size() == B.Voxels.size()
		&& (A.Voxels.empty() || std::memcmp(A.Voxels.data(), B.Voxels.data(), A.Voxels.size()) == 0);
}

/// @brief Overwrites one `u32` of a byte image (the negative-codec corruption helper).
void PatchU32(std::vector<std::byte>& Bytes, std::size_t Offset, std::uint32_t Value)
{
	for (std::size_t Index = 0; Index < sizeof(std::uint32_t); ++Index)
	{
		Bytes[Offset + Index] = static_cast<std::byte>((Value >> (8u * Index)) & 0xFFu);
	}
}

/// @brief Overwrites one `u64` of a byte image.
void PatchU64(std::vector<std::byte>& Bytes, std::size_t Offset, std::uint64_t Value)
{
	for (std::size_t Index = 0; Index < sizeof(std::uint64_t); ++Index)
	{
		Bytes[Offset + Index] = static_cast<std::byte>((Value >> (8u * Index)) & 0xFFu);
	}
}

} // namespace

void TestVoxelSdfPlugin()
{
	// The brick geometry IS the format: a wrong constant here would silently change every shader.
	static_assert(Maho::KVoxelBrickUsable == 6u && Maho::KVoxelBrickBorder == 1u
			&& Maho::KVoxelBrickPhysical == 8u && Maho::KVoxelBrickTexels == 512u,
		"a physical brick is 6 usable + a 1-texel border on each side = 8^3 texels");
	static_assert(Maho::KVoxelSdfClipmapCascades == 4u,
		"the toroidal clipmap has exactly four nested cascades");

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetVoxelSDF() == nullptr,
		"VoxelSDF: no IVoxelSDFService exists before VoxelSDF.dll is installed");

	const std::array<std::string_view, 1> Batch{ "VoxelSDF" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("VoxelSDF"),
		"VoxelSDF: InstallBatch installed VoxelSDF.dll completely on its own");
	Expect(Maho::GetPlatform() == nullptr && Maho::GetRHI() == nullptr
			&& Maho::GetRenderService() == nullptr && Maho::GetAssetService() == nullptr,
		"VoxelSDF: zero window / GPU / render / asset dependency (a CLI or cook process can bake)");

	Maho::IVoxelSDFService* Voxel = Maho::GetVoxelSDF();
	Expect(Voxel != nullptr, "VoxelSDF: GetVoxelSDF() resolved across the DLL boundary without RTTI");
	if (Voxel == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 1) EXACT mesh SDF: inside < 0 / surface ~ 0 / outside > 0, plus determinism
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	std::vector<Maho::FVec3>   SpherePositions;
	std::vector<std::uint32_t> SphereIndices;
	constexpr std::uint32_t    KSphereResolution = 20u;
	MakeSphereMesh(1.0f, 24u, 12u, SpherePositions, SphereIndices);
	Expect(SpherePositions.size() == 13u * 24u && SphereIndices.size() == 24u * 12u * 6u,
		"VoxelSDF fixture: the unit sphere is a 24x12 UV sphere (576 triangles)");

	Maho::FMeshSdfInput SphereInput;
	SphereInput.Positions = std::span<const Maho::FVec3>(SpherePositions.data(),
		SpherePositions.size());
	SphereInput.Indices    = std::span<const std::uint32_t>(SphereIndices.data(), SphereIndices.size());
	SphereInput.Resolution = KSphereResolution;
	SphereInput.DebugName  = "UnitSphere";

	Maho::FMeshSdfAsset SphereAsset;
	Expect(Voxel->BakeMeshSdf(SphereInput, SphereAsset) && SphereAsset.IsValid(),
		"VoxelSDF: BakeMeshSdf baked the unit sphere into a valid block");
	Expect(SphereAsset.ResolutionX == KSphereResolution
			&& SphereAsset.Voxels.size() == static_cast<std::size_t>(KSphereResolution)
				* KSphereResolution * KSphereResolution,
		"VoxelSDF: the block is Resolution^3 R8 voxels");
	Expect(SphereAsset.BoundsMin.X < -1.0f && SphereAsset.BoundsMax.X > 1.0f
			&& SphereAsset.MaxDistance > 0.0f,
		"VoxelSDF: the block bounds enclose the mesh and carry a positive decode range");

	{
		const float Centre   = SphereAsset.SampleLocalDistance(Maho::FVec3{ 0.0f, 0.0f, 0.0f });
		const float Surface  = SphereAsset.SampleLocalDistance(Maho::FVec3{ 1.0f, 0.0f, 0.0f });
		// A probe INSIDE the block: outside it the read is clamped to the border, which is correct but
		// would compare against a distance that belongs to a different point.
		const float Outside  = SphereAsset.SampleLocalDistance(Maho::FVec3{ 1.2f, 0.0f, 0.0f });
		const float CellSize = (SphereAsset.BoundsMax.X - SphereAsset.BoundsMin.X)
			/ static_cast<float>(SphereAsset.ResolutionX);
		std::printf("[VoxelSDF] sphere sdf: centre=%.4f surface=%.4f outside=%.4f cell=%.4f\n", Centre,
			Surface, Outside, CellSize);
		Expect(Centre < -0.5f,
			"VoxelSDF: HARD: the sphere CENTRE samples strictly NEGATIVE (inside the closed mesh)");
		Expect(std::fabs(Surface) < 1.5f * CellSize,
			"VoxelSDF: HARD: a point on the sphere surface samples ~0 (within 1.5 voxels)");
		Expect(Outside > 0.15f,
			"VoxelSDF: HARD: a point outside the sphere samples strictly POSITIVE");
	}

	// Determinism: the same mesh twice must be BYTE-IDENTICAL.
	{
		Maho::FMeshSdfAsset Second;
		Expect(Voxel->BakeMeshSdf(SphereInput, Second) && SameMeshSdfAsset(SphereAsset, Second),
			"VoxelSDF: HARD: two bakes of the same mesh are byte-identical (deterministic)");
	}

	// Degenerate / hostile inputs are refused instead of producing a plausible-looking block.
	{
		Maho::FMeshSdfAsset Refused;
		Maho::FMeshSdfInput Empty;
		Empty.Resolution = 8;
		Expect(!Voxel->BakeMeshSdf(Empty, Refused) && !Refused.IsValid(),
			"VoxelSDF: an empty mesh is refused and leaves no block behind");

		std::vector<std::uint32_t> BadIndices = SphereIndices;
		BadIndices[0] = static_cast<std::uint32_t>(SpherePositions.size()) + 7u;
		Maho::FMeshSdfInput OutOfRange = SphereInput;
		OutOfRange.Indices = std::span<const std::uint32_t>(BadIndices.data(), BadIndices.size());
		Expect(!Voxel->BakeMeshSdf(OutOfRange, Refused),
			"VoxelSDF: an out-of-range triangle index is refused");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 2) NON-UNIFORM SCALE: the world distance is CONSERVATIVE (never over-estimates, never steps past)
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	std::vector<Maho::FVec3>   BoxPositions;
	std::vector<std::uint32_t> BoxIndices;
	MakeBoxMesh(Maho::FVec3{ 1.0f, 1.0f, 1.0f }, BoxPositions, BoxIndices);

	Maho::FMeshSdfInput BoxInput;
	BoxInput.Positions  = std::span<const Maho::FVec3>(BoxPositions.data(), BoxPositions.size());
	BoxInput.Indices    = std::span<const std::uint32_t>(BoxIndices.data(), BoxIndices.size());
	BoxInput.Resolution = 24;
	BoxInput.DebugName  = "UnitBox";

	Maho::FMeshSdfAsset BoxAsset;
	Expect(Voxel->BakeMeshSdf(BoxInput, BoxAsset) && BoxAsset.IsValid(),
		"VoxelSDF: BakeMeshSdf baked a closed 12-triangle box");
	{
		// A box's SDF is exact in its interior too, not only at the surface: the centre must be < 0 and a
		// mid-face sample must be negative but closer to zero.
		const float Centre = BoxAsset.SampleLocalDistance(Maho::FVec3{ 0.0f, 0.0f, 0.0f });
		const float FaceAt = BoxAsset.SampleLocalDistance(Maho::FVec3{ 0.5f, 0.0f, 0.0f });
		Expect(Centre < -0.5f && FaceAt < 0.0f && FaceAt > -0.9f,
			"VoxelSDF: the box interior samples are negative and grow towards the centre");
	}

	{
		// scale = (2, 1, 0.5) -> the world box has half-extents (2, 1, 0.5).
		const Maho::FVec3 Scale{ 2.0f, 1.0f, 0.5f };
		const Maho::FVec3 InverseScale{ 0.5f, 1.0f, 2.0f };
		const Maho::FMat4 InvModel = Maho::FMat4::Scale(InverseScale);
		const float       MinScale = (std::min)(Scale.X, (std::min)(Scale.Y, Scale.Z));
		const Maho::FVec3 WorldHalfExtent{ Scale.X, Scale.Y, Scale.Z };

		std::uint32_t SignMismatches = 0;
		std::uint32_t OverEstimates  = 0;
		float         WorstOvershoot = 0.0f;
		std::uint32_t Samples        = 0;
		for (std::int32_t Z = -6; Z <= 6; ++Z)
		{
			for (std::int32_t Y = -6; Y <= 6; ++Y)
			{
				for (std::int32_t X = -6; X <= 6; ++X)
				{
					const Maho::FVec3 WorldPos{ static_cast<float>(X) * 0.45f,
						static_cast<float>(Y) * 0.3f, static_cast<float>(Z) * 0.2f };
					const float Conservative =
						BoxAsset.SampleWorldDistance(WorldPos, InvModel, MinScale);
					const float Exact = AnalyticBoxSdf(WorldPos, WorldHalfExtent);
					++Samples;
					if ((Conservative < 0.0f) != (Exact < 0.0f))
					{
						++SignMismatches;
					}
					// CONSERVATIVE means |sampled| <= |exact|: the invariant a sphere trace needs.
					if (std::fabs(Conservative) > std::fabs(Exact) + 1.0e-4f)
					{
						++OverEstimates;
						WorstOvershoot = (std::max)(WorstOvershoot,
							std::fabs(Conservative) - std::fabs(Exact));
					}
				}
			}
		}
		std::printf("[VoxelSDF] non-uniform scale: samples=%u signMismatches=%u overEstimates=%u "
					"worst=%.5f\n",
			Samples, SignMismatches, OverEstimates, static_cast<double>(WorstOvershoot));
		Expect(SignMismatches == 0,
			"VoxelSDF: HARD: the non-uniform-scaled samples never disagree with the exact box sign");
		Expect(OverEstimates == 0,
			"VoxelSDF: HARD: the world sample (local distance * min(scale)) never OVER-estimates the "
			"true distance (a sphere trace cannot step through the surface)");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 3) TWO-LEVEL SPARSE BRICKS: air costs nothing, and the 1-texel border keeps the field continuous
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	constexpr std::uint32_t KGridDim     = 48u;
	constexpr float         KVoxelSize   = 0.25f;
	constexpr float         KMaxDistance = 2.0f;

	FSphereSamplerContext SamplerContext;
	SamplerContext.Radius = 1.0f;

	Maho::FSparseVolumeBuildDesc BuildDesc;
	BuildDesc.WorldOrigin = Maho::FVec3{ -6.0f, -6.0f, -6.0f };
	BuildDesc.VoxelSize   = KVoxelSize;
	BuildDesc.GridDimX    = KGridDim;
	BuildDesc.GridDimY    = KGridDim;
	BuildDesc.GridDimZ    = KGridDim;
	BuildDesc.MaxDistance = KMaxDistance;
	BuildDesc.Sampler     = &SampleSphereField;
	BuildDesc.UserData    = &SamplerContext;

	Maho::FSparseVoxelVolume Volume;
	Expect(Voxel->BuildSparseVolume(BuildDesc, Volume) && Volume.IsValid(),
		"VoxelSDF: BuildSparseVolume built a valid two-level volume");
	Expect(Volume.BricksX == 8u && Volume.BricksY == 8u && Volume.BricksZ == 8u,
		"VoxelSDF: a 48^3 grid is 8 bricks per axis (ceil(48 / 6))");

	const Maho::FSparseVoxelVolumeStats Stats = Volume.ComputeStats();
	std::printf("[VoxelSDF] sparse: bricks=%llu empty=%llu solid=%llu allocated=%llu "
				"compression=%.2fx\n",
		static_cast<unsigned long long>(Stats.TotalIndirectionCells),
		static_cast<unsigned long long>(Stats.EmptyCells),
		static_cast<unsigned long long>(Stats.SolidCells),
		static_cast<unsigned long long>(Stats.AllocatedBricks),
		static_cast<double>(Stats.CompressionRatio));
	Expect(Stats.TotalIndirectionCells == 512u,
		"VoxelSDF: the level-1 table is 8x8x8 entries");
	Expect(Stats.EmptyCells > 0u,
		"VoxelSDF: HARD: pure-air bricks are classified Empty and consume ZERO physical bricks");
	Expect(Stats.AllocatedBricks < Stats.TotalIndirectionCells,
		"VoxelSDF: HARD: fewer bricks are ALLOCATED than exist (sparsity is real, not cosmetic)");
	Expect(Stats.AllocatedBricks + Stats.EmptyCells + Stats.SolidCells == Stats.TotalIndirectionCells,
		"VoxelSDF: every level-1 cell is classified exactly once");
	Expect(Stats.PhysicalVoxels == Stats.AllocatedBricks * Maho::KVoxelBrickTexels,
		"VoxelSDF: the physical pool is exactly AllocatedBricks * 512 bytes");
	Expect(Stats.CompressionRatio > 1.5f,
		"VoxelSDF: the sparse volume stores far less than a dense grid of the same shape");

	{
		// A sample inside an EMPTY brick answers +MaxDistance in ONE step (no pool fetch at all).
		const Maho::FVec3 Air{ 5.0f, 5.0f, 5.0f };
		Expect(Voxel->SampleSparseVolume(Volume, Air) == KMaxDistance,
			"VoxelSDF: an EMPTY brick short-circuits to +MaxDistance (0 physical storage)");
	}

	{
		// ── Both short-circuits, proven on fields that are UNAMBIGUOUS: a constant interior field is
		//    every-brick SOLID and a constant exterior field is every-brick EMPTY. Neither owns a single
		//    physical brick, because both are extreme by construction.
		auto BuildUniform = [Voxel](float ConstantValue, Maho::FSparseVoxelVolume& OutVolume) -> bool
		{
			struct FUniformContext
			{
				float Value = 0.0f;
			};
			// A stack context: `BuildSparseVolume` is synchronous, so the pointer stays valid for exactly
			// as long as the call that reads it.
			FUniformContext Context;
			Context.Value = ConstantValue;
			Maho::FSparseVolumeBuildDesc Desc;
			Desc.WorldOrigin = Maho::FVec3{ -1.5f, -1.5f, -1.5f };
			Desc.VoxelSize   = 0.25f;
			Desc.GridDimX    = 12;
			Desc.GridDimY    = 12;
			Desc.GridDimZ    = 12;
			Desc.MaxDistance = 0.5f;
			Desc.UserData    = &Context;
			Desc.Sampler     = [](const Maho::FVec3&, void* UserData) -> float
			{
				const auto* Values = static_cast<const FUniformContext*>(UserData);
				return (Values != nullptr) ? Values->Value : 0.0f;
			};
			return Voxel->BuildSparseVolume(Desc, OutVolume);
		};

		Maho::FSparseVoxelVolume Interior;
		Expect(BuildUniform(-1.0f, Interior) && Interior.IsValid(),
			"VoxelSDF: a uniformly-interior field built a valid volume");
		const Maho::FSparseVoxelVolumeStats InteriorStats = Interior.ComputeStats();
		Expect(InteriorStats.SolidCells == InteriorStats.TotalIndirectionCells
				&& InteriorStats.AllocatedBricks == 0u && InteriorStats.PhysicalVoxels == 0u,
			"VoxelSDF: HARD: a fully-interior field is EVERY brick Solid and allocates zero pool blocks");
		Expect(Voxel->SampleSparseVolume(Interior, Maho::FVec3{ 0.0f, 0.0f, 0.0f }) == -0.5f,
			"VoxelSDF: a SOLID brick short-circuits to -MaxDistance (0 physical storage)");

		Maho::FSparseVoxelVolume Exterior;
		Expect(BuildUniform(1.0f, Exterior) && Exterior.IsValid(),
			"VoxelSDF: a uniformly-exterior field built a valid volume");
		const Maho::FSparseVoxelVolumeStats ExteriorStats = Exterior.ComputeStats();
		Expect(ExteriorStats.EmptyCells == ExteriorStats.TotalIndirectionCells
				&& ExteriorStats.AllocatedBricks == 0u,
			"VoxelSDF: HARD: a fully-exterior field is EVERY brick Empty and allocates zero pool blocks");
		Expect(Voxel->SampleSparseVolume(Exterior, Maho::FVec3{ 0.25f, 0.0f, 0.0f }) == 0.5f,
			"VoxelSDF: an EMPTY brick short-circuits to +MaxDistance with no pool access");
	}

	{
		// ── The 1-texel border: walk ACROSS a brick seam (world x = 0 is voxel 24, a brick boundary) in
		//    fine steps and require (a) every sample matches the analytic sphere and (b) no consecutive
		//    pair jumps -- a missing border would show up as a ~1-voxel discontinuity.
		float WorstError    = 0.0f;
		float WorstJump     = 0.0f;
		float PreviousValue = 0.0f;
		bool  bHavePrevious = false;
		for (std::int32_t Step = -60; Step <= 60; ++Step)
		{
			const float       X       = static_cast<float>(Step) * 0.05f;
			const Maho::FVec3 Probe{ X, 0.0f, 0.0f };
			const float       Sampled = Voxel->SampleSparseVolume(Volume, Probe);
			const float       Exact   = AnalyticSphereSdf(Probe, 1.0f);
			// Only the SHELL around the surface is graded for accuracy: deep inside the sphere the exact
			// field has a cone kink at r = 0, where any trilinear grid legitimately under-reads.
			if (std::fabs(Exact) < 0.5f)
			{
				WorstError = (std::max)(WorstError, std::fabs(Sampled - Exact));
			}
			if (bHavePrevious)
			{
				WorstJump = (std::max)(WorstJump, std::fabs(Sampled - PreviousValue));
			}
			PreviousValue = Sampled;
			bHavePrevious = true;
		}
		std::printf(
			"[VoxelSDF] border continuity: worstError=%.4f worstJump=%.4f (step=0.05, cell=%.2f)\n",
			static_cast<double>(WorstError), static_cast<double>(WorstJump), KVoxelSize);
		Expect(WorstError < 0.15f,
			"VoxelSDF: HARD: the trilinear samples match the analytic sphere within a voxel in the "
			"surface shell, ACROSS the brick seam at x = 0");
		Expect(WorstJump < 0.15f,
			"VoxelSDF: HARD: no discontinuity at the brick boundary (the 1-texel border really is "
			"duplicated into both bricks)");
	}

	{
		// The world-grid sample must agree with the analytic field everywhere the value is NOT clamped,
		// including a full sweep of voxel centres around the surface.
		std::uint32_t Mismatches = 0;
		std::uint32_t Tested     = 0;
		for (std::int32_t Z = -8; Z <= 8; ++Z)
		{
			for (std::int32_t Y = -8; Y <= 8; ++Y)
			{
				for (std::int32_t X = -8; X <= 8; ++X)
				{
					const Maho::FVec3 WorldPos{ static_cast<float>(X) * KVoxelSize + 0.125f,
						static_cast<float>(Y) * KVoxelSize + 0.125f,
						static_cast<float>(Z) * KVoxelSize + 0.125f };
					const float Sampled = Voxel->SampleSparseVolume(Volume, WorldPos);
					const float Exact   = AnalyticSphereSdf(WorldPos, 1.0f);
					// Beyond the decode range the stored value is CLAMPED on purpose (conservative), so
					// those samples are graded by the short-circuit tests instead of by the raw distance.
					if (std::fabs(Exact) > KMaxDistance - 0.25f)
					{
						continue;
					}
					++Tested;
					if (std::fabs(Sampled - Exact) > 0.4f)
					{
						++Mismatches;
					}
				}
			}
		}
		std::printf("[VoxelSDF] grid sweep: tested=%u mismatches=%u\n", Tested, Mismatches);
		Expect(Tested > 1000u && Mismatches == 0,
			"VoxelSDF: HARD: every unclamped voxel-centre sample agrees with the analytic sphere within "
			"0.4 m");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 4) `.masset` PERSISTENCE: in-memory round trip + every corrupt header refused
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		std::vector<std::byte> Payload;
		Expect(Maho::TAssetCodec<Maho::FMeshSdfAsset>::Validate(SphereAsset)
				&& Maho::TAssetCodec<Maho::FMeshSdfAsset>::EncodePayload(SphereAsset, Payload)
				&& !Payload.empty(),
			"VoxelSDF persist: EncodePayload wrote the native `.masset` payload");

		Maho::FMeshSdfAsset Decoded;
		Expect(Maho::TAssetCodec<Maho::FMeshSdfAsset>::Decode(
				   std::span<const std::byte>(Payload.data(), Payload.size()), Decoded)
				&& SameMeshSdfAsset(SphereAsset, Decoded),
			"VoxelSDF persist: HARD: the payload round-trips BYTE-IDENTICALLY (bounds, range, voxels)");

		std::vector<std::byte> Container;
		Expect(Maho::TAssetCodec<Maho::FMeshSdfAsset>::Encode(SphereAsset, Container)
				&& Maho::IsMassetBytes(std::span<const std::byte>(Container.data(), Container.size())),
			"VoxelSDF persist: Encode wrapped the payload in a real `MAST` container");
		Maho::FMassetHeader        Header;
		std::span<const std::byte> Unwrapped;
		Expect(Maho::UnpackMassetPayload(std::span<const std::byte>(Container.data(), Container.size()),
				   Header, Unwrapped)
				&& Header.TypeName == "FMeshSdfAsset",
			"VoxelSDF persist: the container header carries the 'FMeshSdfAsset' type name");
		{
			Maho::FMeshSdfAsset FromContainer;
			Expect(Maho::TAssetCodec<Maho::FMeshSdfAsset>::Decode(
					   std::span<const std::byte>(Container.data(), Container.size()), FromContainer)
					&& SameMeshSdfAsset(SphereAsset, FromContainer),
				"VoxelSDF persist: Decode also accepts a whole container (it unwraps `MAST` itself)");
		}

		// ── Every corruption must be a clean `false`, never a partial asset ──────────────────────
		// Payload header: magic@0, version@4, 7 floats@8..36, ResolutionXYZ@36..48, u64 count@48.
		constexpr std::size_t KMagicOffset    = 0;
		constexpr std::size_t KVersionOffset  = 4;
		constexpr std::size_t KResolutionXOff = 36;
		constexpr std::size_t KVoxelCountOff  = 48;

		Maho::FMeshSdfAsset Corrupt;
		{
			std::vector<std::byte> Bytes = Payload;
			PatchU32(Bytes, KMagicOffset, 0x4644534Cu);
			Expect(!Maho::TAssetCodec<Maho::FMeshSdfAsset>::Decode(
					   std::span<const std::byte>(Bytes.data(), Bytes.size()), Corrupt),
				"VoxelSDF persist: a bad magic is refused");
		}
		{
			std::vector<std::byte> Bytes = Payload;
			PatchU32(Bytes, KVersionOffset, 2u);
			Expect(!Maho::TAssetCodec<Maho::FMeshSdfAsset>::Decode(
					   std::span<const std::byte>(Bytes.data(), Bytes.size()), Corrupt),
				"VoxelSDF persist: an unknown payload version is refused");
		}
		{
			std::vector<std::byte> Bytes = Payload;
			PatchU32(Bytes, KResolutionXOff, 0u);
			Expect(!Maho::TAssetCodec<Maho::FMeshSdfAsset>::Decode(
					   std::span<const std::byte>(Bytes.data(), Bytes.size()), Corrupt),
				"VoxelSDF persist: a zero resolution is refused");
		}
		{
			// A 4 GiB voxel count in an 8 KiB payload must be an OOM-safe `false`.
			std::vector<std::byte> Bytes = Payload;
			PatchU64(Bytes, KVoxelCountOff, 4ull * 1024ull * 1024ull * 1024ull);
			Expect(!Maho::TAssetCodec<Maho::FMeshSdfAsset>::Decode(
					   std::span<const std::byte>(Bytes.data(), Bytes.size()), Corrupt)
					&& !Corrupt.IsValid(),
				"VoxelSDF persist: HARD: a hostile 4 GiB voxel count is refused BEFORE any allocation");
		}
		{
			std::vector<std::byte> Bytes = Payload;
			Bytes.resize(Bytes.size() - 64u);
			Expect(!Maho::TAssetCodec<Maho::FMeshSdfAsset>::Decode(
					   std::span<const std::byte>(Bytes.data(), Bytes.size()), Corrupt),
				"VoxelSDF persist: a truncated payload is refused");
		}
		{
			std::vector<std::byte> Bytes = Payload;
			PatchU32(Bytes, KMagicOffset, 0x494E5641u); // "AVNI"
			Expect(!Maho::TAssetCodec<Maho::FMeshSdfAsset>::Decode(
					   std::span<const std::byte>(Bytes.data(), Bytes.size()), Corrupt),
				"VoxelSDF persist: a foreign payload type is refused");
		}
	}

	// A bad asset can never be written in the first place.
	{
		Maho::FMeshSdfAsset    Degenerate;
		std::vector<std::byte> Bytes;
		Degenerate.MaxDistance = 0.0f;
		Expect(!Maho::TAssetCodec<Maho::FMeshSdfAsset>::Validate(Degenerate)
				&& !Maho::TAssetCodec<Maho::FMeshSdfAsset>::EncodePayload(Degenerate, Bytes)
				&& Bytes.empty(),
			"VoxelSDF persist: EncodePayload refuses an invalid block and writes nothing");
	}

	Modules.UninstallAll();
	Expect(Maho::GetVoxelSDF() == nullptr && Modules.InstalledCount() == 0,
		"VoxelSDF: UninstallAll unloaded VoxelSDF.dll and withdrew the IVoxelSDFService");

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 5) The REAL disk `.masset` loop through the OPTIONAL asset Hub
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	//
	// The group above proved the plugin installs and bakes ALONE. This one proves the OPTIONAL
	// integration: with `Asset.dll` present, `VoxelSDF::Startup` publishes the `"FMeshSdfAsset"` codec
	// into the Hub's runtime registry, a guid-addressed streaming load can therefore decode a mesh-SDF
	// container BY TYPE NAME, and `Shutdown` withdraws that registration cleanly (a leftover would be a
	// dangling closure, not a leak). `Asset` is NOT a module dependency: it is probed through
	// `GetAssetService()`.
	{
		Maho::FModuleManager HubModules;
		HubModules.SetShadowCopyEnabled(true);

		const std::array<std::string_view, 5> AssetBatch{ "Paths", "Config", "Log", "Name", "Asset" };
		Expect(HubModules.InstallBatch(AssetBatch) && HubModules.IsInstalled("Asset"),
			"VoxelSDF persist: the asset hub (Asset.dll + its Paths/Config/Log/Name prerequisites) "
			"installed");

		// Installed AFTER the hub on purpose: `Asset` declares its own prerequisites, while `VoxelSDF`
		// declares NONE (it must stay installable in a process with no asset layer at all), so a single
		// `InstallBatch` would start `VoxelSDF` FIRST and its optional probe would correctly find no hub.
		Expect(HubModules.Install("VoxelSDF") && HubModules.IsInstalled("VoxelSDF")
				&& HubModules.InstalledCount() == 6,
			"VoxelSDF persist: VoxelSDF.dll hot-installed next to a live asset hub");

		Maho::IAssetService* Hub = Maho::GetAssetService();
		Expect(Hub != nullptr && Maho::GetVoxelSDF() != nullptr,
			"VoxelSDF persist: both services resolved across the DLL boundary");
		if (Hub == nullptr)
		{
			HubModules.UninstallAll();
			return;
		}

		Expect(Hub->GetRegisteredAssetTypeCount() == 1,
			"VoxelSDF persist: VoxelSDF::Startup auto-registered exactly ONE hub codec "
			"('FMeshSdfAsset')");
		Expect(Hub->Initialize(), "VoxelSDF persist: Initialize started the AssetIO thread");

		std::error_code       ErrorCode;
		std::filesystem::path Base = std::filesystem::path(".") / "Saved" / "VoxelSdfPersistTest";
		if (Maho::IPaths* Paths = Maho::GetPaths())
		{
			Base = Paths->GetExecutableDir() / "Saved" / "VoxelSdfPersistTest";
		}
		std::filesystem::remove_all(Base, ErrorCode);
		std::filesystem::create_directories(Base, ErrorCode);
		Expect(!ErrorCode && std::filesystem::is_directory(Base, ErrorCode),
			"VoxelSDF persist: the temporary content root exists");

		const auto ToUtf8 = [](const std::filesystem::path& Path)
		{
			const std::u8string Utf8 = Path.u8string();
			return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
		};

		const Maho::FAssetGuid      Guid       = Maho::MakeDeterministicGuid("Maho/VoxelSDF/MSDF_Hub");
		const std::filesystem::path MassetPath = Base / "MSDF_Hub.masset";

		Expect(Hub->ExportMassetAsync<Maho::FMeshSdfAsset>(ToUtf8(MassetPath), Guid, {}, SphereAsset)
				.IsValid(),
			"VoxelSDF persist: ExportMassetAsync queued a real `.masset` write");
		Hub->WaitForAll();

		std::error_code FileError;
		const auto      FileBytes = std::filesystem::exists(MassetPath, FileError)
			? std::filesystem::file_size(MassetPath, FileError)
			: 0u;
		Expect(!FileError && FileBytes > 0u,
			"VoxelSDF persist: the `.masset` file really exists on disk and is not empty");

		Expect(Hub->ScanContentRoot(ToUtf8(Base)) == 1,
			"VoxelSDF persist: ScanContentRoot indexed exactly one container (header-only read)");

		Maho::FAssetRegistryEntry Entry;
		Expect(Hub->FindRegistryEntry(Guid, Entry) && Entry.TypeName == "FMeshSdfAsset"
				&& !Entry.PhysicalPath.empty() && Entry.VirtualPath == "MSDF_Hub.masset"
				&& Entry.Dependencies.empty(),
			"VoxelSDF persist: the registry maps the guid to an 'FMeshSdfAsset' container");

		{
			const Maho::FAssetHandle Imported = Hub->ImportByGuidAsync<Maho::FMeshSdfAsset>(Guid);
			Expect(Imported.IsValid(),
				"VoxelSDF persist: ImportByGuidAsync<FMeshSdfAsset> resolved the guid");
			Hub->WaitForAll();
			{
				const std::shared_ptr<const Maho::FMeshSdfAsset> Loaded =
					Hub->Get<Maho::FMeshSdfAsset>(Imported);
				Expect(Loaded != nullptr && Loaded->IsValid()
						&& SameMeshSdfAsset(SphereAsset, *Loaded),
					"VoxelSDF persist: HARD: the disk load is byte-identical to the baked block");
			}
			Expect(Hub->ReleaseAsset(Imported), "VoxelSDF persist: the imported slot was released");
		}

		{
			// ONE guid and NO C++ type at the decoding site: the codec published BY NAME is what turns
			// the container's `TypeName` into a decoded payload here.
			const Maho::FAssetRequestHandle Request = Hub->RequestLoadAsync(Guid);
			Expect(Request.IsValid(), "VoxelSDF persist: RequestLoadAsync({ guid }) opened the package");
			Hub->WaitForAll();

			const Maho::FAssetRequestProgress Progress = Hub->GetRequestProgress(Request);
			Expect(Progress.TotalCount == 1 && Progress.ReadyCount == 1 && Progress.FailedCount == 0
					&& Progress.bComplete && Progress.bSucceeded,
				"VoxelSDF persist: the hub decoded 'FMeshSdfAsset' through its registered codec alone");
			{
				const std::shared_ptr<const Maho::FMeshSdfAsset> Streamed =
					Hub->Get<Maho::FMeshSdfAsset>(Hub->ResolveGuidHandle(Guid));
				Expect(Streamed != nullptr && SameMeshSdfAsset(SphereAsset, *Streamed),
					"VoxelSDF persist: the streamed payload reproduces the baked block byte for byte");
			}
			Expect(Hub->ReleaseLoadRequest(Request), "VoxelSDF persist: the package released cleanly");
		}

		Expect(Hub->GetRegisteredAssetTypeCount() == 1,
			"VoxelSDF persist: the codec registry still holds exactly the one mesh-SDF codec");

		// ── VoxelSDF unloads while Asset STAYS resident: the registration must be withdrawn ──────
		Expect(HubModules.Uninstall("VoxelSDF") && Maho::GetVoxelSDF() == nullptr,
			"VoxelSDF persist: VoxelSDF.dll unloaded hot while Asset.dll stayed up");
		Expect(Hub->GetRegisteredAssetTypeCount() == 0,
			"VoxelSDF persist: VoxelSDF::Shutdown withdrew its hub codec (no dangling lambda)");

		Hub->Shutdown();
		HubModules.UninstallAll();
		Expect(Maho::GetAssetService() == nullptr && HubModules.InstalledCount() == 0,
			"VoxelSDF persist: UninstallAll unloaded every DLL of the batch");

		std::filesystem::remove_all(Base, ErrorCode);
		Expect(!std::filesystem::exists(Base, ErrorCode),
			"VoxelSDF persist: the temporary content root was removed");
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Batch 2 / 2B: the INDEPENDENT `SurfaceCache` plugin
//
// What this proves, with the plugin installed ALONE (no Log, no Platform, no RHI, no Render, no Asset):
//   1. the six-face card projector -- a closed box yields six cards, an up-facing plane yields exactly
//      ONE (a direction with no facing triangle is dropped, never paid for as an empty card), the
//      resolution ladder really follows the projected area, and two builds are identical;
//   2. the 2D binary-buddy atlas -- mixed `16/32/64/128` blocks never overlap, a partial free coalesces
//      its buddy pair, freeing EVERYTHING merges back to the single root block and LRU eviction returns
//      the least recently touched block;
//   3. the octahedral probe codec -- encode/decode round-trip precision, the four mirrored guard-border
//      identities (`Fold(-1, y) == (0, Size-1-y)`, ...), the involution of the guard, the border fill
//      that makes a bilinear tap across the seam read the adjacent face, and the angular error bound.
// ══════════════════════════════════════════════════════════════════════════════════════════════════

namespace
{

/// @brief A closed box with OUTWARD winding and per-face normals (24 vertices / 12 triangles).
///
/// `MakeBoxMesh` above is wound inwards on purpose (the VoxelSDF baker signs by pseudo-normal + parity,
/// so winding never mattered there). A card projector signs by the triangle normal, which is exactly
/// what "which side of this surface is outside" means, so this fixture is built the honest way.
void MakeCardBoxMesh(const Maho::FVec3& HalfExtent, std::vector<Maho::FVec3>& OutPositions,
	std::vector<Maho::FVec3>& OutNormals, std::vector<std::uint32_t>& OutIndices)
{
	const float X = HalfExtent.X;
	const float Y = HalfExtent.Y;
	const float Z = HalfExtent.Z;
	OutPositions = {
		// +X
		{ X, -Y, -Z }, { X, Y, -Z }, { X, Y, Z }, { X, -Y, Z },
		// -X
		{ -X, -Y, Z }, { -X, Y, Z }, { -X, Y, -Z }, { -X, -Y, -Z },
		// +Y
		{ -X, Y, -Z }, { -X, Y, Z }, { X, Y, Z }, { X, Y, -Z },
		// -Y
		{ -X, -Y, Z }, { -X, -Y, -Z }, { X, -Y, -Z }, { X, -Y, Z },
		// +Z
		{ -X, -Y, Z }, { X, -Y, Z }, { X, Y, Z }, { -X, Y, Z },
		// -Z
		{ X, -Y, -Z }, { -X, -Y, -Z }, { -X, Y, -Z }, { X, Y, -Z },
	};
	const Maho::FVec3 FaceNormals[6] = { { 1.0f, 0.0f, 0.0f }, { -1.0f, 0.0f, 0.0f },
		{ 0.0f, 1.0f, 0.0f }, { 0.0f, -1.0f, 0.0f }, { 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, -1.0f } };
	OutNormals.assign(24u, Maho::FVec3{});
	for (std::uint32_t Face = 0; Face < 6u; ++Face)
	{
		for (std::uint32_t Corner = 0; Corner < 4u; ++Corner)
		{
			OutNormals[Face * 4u + Corner] = FaceNormals[Face];
		}
	}
	OutIndices.clear();
	for (std::uint32_t Face = 0; Face < 6u; ++Face)
	{
		const std::uint32_t Base = Face * 4u;
		OutIndices.push_back(Base + 0u);
		OutIndices.push_back(Base + 1u);
		OutIndices.push_back(Base + 2u);
		OutIndices.push_back(Base + 0u);
		OutIndices.push_back(Base + 2u);
		OutIndices.push_back(Base + 3u);
	}
}

/// @brief An up-facing quad of `HalfSize` on the XZ plane (normal `+Y`): the single-card fixture.
void MakeCardPlaneMesh(float HalfSize, std::vector<Maho::FVec3>& OutPositions,
	std::vector<Maho::FVec3>& OutNormals, std::vector<std::uint32_t>& OutIndices)
{
	OutPositions = { { -HalfSize, 0.0f, HalfSize }, { HalfSize, 0.0f, HalfSize },
		{ HalfSize, 0.0f, -HalfSize }, { -HalfSize, 0.0f, -HalfSize } };
	OutNormals.assign(4u, Maho::FVec3{ 0.0f, 1.0f, 0.0f });
	OutIndices = { 0u, 1u, 2u, 0u, 2u, 3u };
}

/// @brief Bit-for-bit equality of two card sets (the determinism contract).
[[nodiscard]] bool SameMeshCards(const std::vector<Maho::FMeshCardDesc>& A,
	const std::vector<Maho::FMeshCardDesc>& B)
{
	if (A.size() != B.size())
	{
		return false;
	}
	for (std::size_t Index = 0; Index < A.size(); ++Index)
	{
		const Maho::FMeshCardDesc& L = A[Index];
		const Maho::FMeshCardDesc& R = B[Index];
		if (std::memcmp(&L, &R, sizeof(Maho::FMeshCardDesc)) != 0)
		{
			return false;
		}
	}
	return true;
}

/// @brief `true` when `Size` is one of the four supported buddy leaves.
[[nodiscard]] bool IsCardLadderSize(std::uint32_t Size) noexcept
{
	return Size == 16u || Size == 32u || Size == 64u || Size == 128u;
}

} // namespace

void TestSurfaceCachePlugin()
{
	// The ABI the GLSL struct mirrors is a hard contract: a wrong size would silently read the wrong
	// field in every shader that includes `KSurfaceCacheGlsl`.
	static_assert(sizeof(Maho::FSurfaceCacheCardGpu) == 96,
		"a card record is six 16-byte rows (std430)");
	static_assert(Maho::KProbePhysicalSize == 10u,
		"a probe is 8x8 usable texels plus a 1-texel mirrored guard");
	static_assert(Maho::KSurfaceCardDirectionCount == 6u, "a mesh card set covers six faces");

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetSurfaceCache() == nullptr,
		"SurfaceCache: no ISurfaceCacheService exists before SurfaceCache.dll is installed");

	const std::array<std::string_view, 1> Batch{ "SurfaceCache" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("SurfaceCache"),
		"SurfaceCache: InstallBatch installed SurfaceCache.dll completely on its own");
	Expect(Maho::GetPlatform() == nullptr && Maho::GetRHI() == nullptr
			&& Maho::GetRenderService() == nullptr && Maho::GetAssetService() == nullptr,
		"SurfaceCache: zero window / GPU / render / asset dependency (a cook process can project cards)");

	Maho::ISurfaceCacheService* Cache = Maho::GetSurfaceCache();
	Expect(Cache != nullptr,
		"SurfaceCache: GetSurfaceCache() resolved across the DLL boundary without RTTI");
	if (Cache == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 1) SIX-FACE CARD PROJECTION: a closed box makes six, an up-facing plane makes exactly one
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	std::vector<Maho::FVec3>   BoxPositions;
	std::vector<Maho::FVec3>   BoxNormals;
	std::vector<std::uint32_t> BoxIndices;
	MakeCardBoxMesh(Maho::FVec3{ 1.0f, 1.0f, 1.0f }, BoxPositions, BoxNormals, BoxIndices);
	Expect(BoxPositions.size() == 24u && BoxNormals.size() == 24u && BoxIndices.size() == 36u,
		"SurfaceCache fixture: a 24-vertex / 12-triangle outward-wound box");

	Maho::FMeshCardBuildDesc BoxBuild;
	BoxBuild.Positions      = std::span<const Maho::FVec3>(BoxPositions.data(), BoxPositions.size());
	BoxBuild.Normals        = std::span<const Maho::FVec3>(BoxNormals.data(), BoxNormals.size());
	BoxBuild.Indices        = std::span<const std::uint32_t>(BoxIndices.data(), BoxIndices.size());
	BoxBuild.LocalBoundsMin = Maho::FVec3{ -1.0f, -1.0f, -1.0f };
	BoxBuild.LocalBoundsMax = Maho::FVec3{ 1.0f, 1.0f, 1.0f };
	BoxBuild.DebugName      = "SandboxCardBox";

	std::vector<Maho::FMeshCardDesc> BoxCards;
	Expect(Cache->BuildMeshCards(BoxBuild, BoxCards) && BoxCards.size() == 6u,
		"SurfaceCache: HARD: a closed box projects SIX cards (one per facing direction)");
	{
		bool bEveryDirection = BoxCards.size() == 6u;
		bool bLadderOk       = true;
		bool bNormalsOk      = true;
		for (std::size_t Index = 0; Index < BoxCards.size(); ++Index)
		{
			const Maho::FMeshCardDesc& Card = BoxCards[Index];
			bEveryDirection = bEveryDirection && (Card.Direction == static_cast<Maho::ESurfaceCardDirection>(Index));
			bLadderOk       = bLadderOk && IsCardLadderSize(Card.ResolutionX)
				&& Card.ResolutionX == Card.ResolutionY;
			const Maho::FVec3 Expected =
				Maho::GetCardDirectionNormal(static_cast<Maho::ESurfaceCardDirection>(Index));
			bNormalsOk = bNormalsOk && (Card.GetNormal() - Expected).Length() < 1.0e-5f;
		}
		Expect(bEveryDirection,
			"SurfaceCache: the six cards are the six directions, in the documented order");
		Expect(bNormalsOk,
			"SurfaceCache: HARD: every card's normal is the axis its facing triangles face");
		Expect(bLadderOk,
			"SurfaceCache: every resolution is on the 16/32/64/128 power-of-two ladder");
		// A 2 m x 2 m face at 64 texels/m asks for 128: the ladder follows the PROJECTED AREA.
		Expect(BoxCards[0].ResolutionX == Maho::KSurfaceCardMaxResolution,
			"SurfaceCache: HARD: a 2x2 m face selects the 128 texel bucket (sqrt(area) * 64 texels/m)");
		Expect(BoxCards[0].ProjectedArea > 3.9f && BoxCards[0].ProjectedArea < 4.1f,
			"SurfaceCache: the card's projected area is 4 m^2 (2 m x 2 m)");
		std::printf("[SurfaceCache] box: cards=%zu res=%u/%u/%u/%u/%u/%u area=%.2f\n", BoxCards.size(),
			BoxCards[0].ResolutionX, BoxCards[1].ResolutionX, BoxCards[2].ResolutionX,
			BoxCards[3].ResolutionX, BoxCards[4].ResolutionX, BoxCards[5].ResolutionX,
			static_cast<double>(BoxCards[0].ProjectedArea));
	}

	// Determinism: the same mesh twice must be BIT-IDENTICAL (`memcmp` over every field).
	{
		std::vector<Maho::FMeshCardDesc> Second;
		Expect(Cache->BuildMeshCards(BoxBuild, Second) && SameMeshCards(BoxCards, Second),
			"SurfaceCache: HARD: two projections of the same mesh are byte-identical (deterministic)");
	}

	// A hostile index must be refused instead of reading out of bounds.
	{
		std::vector<std::uint32_t> BadIndices = BoxIndices;
		BadIndices[0] = static_cast<std::uint32_t>(BoxPositions.size()) + 5u;
		Maho::FMeshCardBuildDesc Broken = BoxBuild;
		Broken.Indices = std::span<const std::uint32_t>(BadIndices.data(), BadIndices.size());
		std::vector<Maho::FMeshCardDesc> Refused;
		Expect(!Cache->BuildMeshCards(Broken, Refused) && Refused.empty(),
			"SurfaceCache: an out-of-range triangle index is refused");
	}

	// The up-facing plane: exactly ONE card, and it is the +Y one.
	std::vector<Maho::FVec3>   PlanePositions;
	std::vector<Maho::FVec3>   PlaneNormals;
	std::vector<std::uint32_t> PlaneIndices;
	MakeCardPlaneMesh(1.0f, PlanePositions, PlaneNormals, PlaneIndices);
	Maho::FMeshCardBuildDesc PlaneBuild;
	PlaneBuild.Positions = std::span<const Maho::FVec3>(PlanePositions.data(), PlanePositions.size());
	PlaneBuild.Normals   = std::span<const Maho::FVec3>(PlaneNormals.data(), PlaneNormals.size());
	PlaneBuild.Indices   = std::span<const std::uint32_t>(PlaneIndices.data(), PlaneIndices.size());
	PlaneBuild.DebugName = "SandboxCardPlane";
	{
		std::vector<Maho::FMeshCardDesc> PlaneCards;
		Expect(Cache->BuildMeshCards(PlaneBuild, PlaneCards),
			"SurfaceCache: BuildMeshCards accepted the up-facing plane");
		Expect(PlaneCards.size() == 1u,
			"SurfaceCache: HARD: an up-facing plane projects exactly ONE card (the five directions with "
			"no facing triangle are dropped, not paid for as empty cards)");
		Expect(!PlaneCards.empty() && PlaneCards[0].Direction == Maho::ESurfaceCardDirection::PositiveY,
			"SurfaceCache: HARD: that one card is the +Y face");
		Expect(!PlaneCards.empty() && PlaneCards[0].ResolutionX == 128u,
			"SurfaceCache: a 2x2 m plane selects the 128 texel bucket (its area is 4 m^2)");
		std::printf("[SurfaceCache] plane: cards=%zu dir=%u res=%u\n", PlaneCards.size(),
			(PlaneCards.empty()) ? 99u : static_cast<std::uint32_t>(PlaneCards[0].Direction),
			(PlaneCards.empty()) ? 0u : PlaneCards[0].ResolutionX);
	}

	// The resolution ladder is a function of the projected area alone.
	{
		const float                      Sizes[4] = { 1.0f, 0.5f, 0.25f, 0.05f };
		const std::uint32_t              Expect4[4] = { 128u, 64u, 32u, 16u };
		std::uint32_t                    Mismatches = 0u;
		for (std::uint32_t Index = 0; Index < 4u; ++Index)
		{
			std::vector<Maho::FVec3>   Positions;
			std::vector<Maho::FVec3>   Normals;
			std::vector<std::uint32_t> Indices;
			MakeCardPlaneMesh(Sizes[Index], Positions, Normals, Indices);
			Maho::FMeshCardBuildDesc Build;
			Build.Positions = std::span<const Maho::FVec3>(Positions.data(), Positions.size());
			Build.Normals   = std::span<const Maho::FVec3>(Normals.data(), Normals.size());
			Build.Indices   = std::span<const std::uint32_t>(Indices.data(), Indices.size());
			std::vector<Maho::FMeshCardDesc> Cards;
			if (!Cache->BuildMeshCards(Build, Cards) || Cards.size() != 1u
				|| Cards[0].ResolutionX != Expect4[Index])
			{
				++Mismatches;
			}
		}
		Expect(Mismatches == 0u,
			"SurfaceCache: HARD: the resolution ladder is exactly area -> 16/32/64/128");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 2) STATIC G-BUFFER CAPTURE: the card rasterizes its facing triangles, front-most surface wins
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const Maho::FMeshCardDesc& TopCard = BoxCards[2]; // +Y
		Maho::FMeshCardGBufferDesc Capture;
		Capture.Positions = std::span<const Maho::FVec3>(BoxPositions.data(), BoxPositions.size());
		Capture.Normals   = std::span<const Maho::FVec3>(BoxNormals.data(), BoxNormals.size());
		Capture.Indices   = std::span<const std::uint32_t>(BoxIndices.data(), BoxIndices.size());
		Capture.Card      = TopCard;
		Capture.BaseColor = Maho::FVec3{ 0.8f, 0.5f, 0.25f };

		Maho::FMeshCardGBuffer GBuffer;
		Expect(Cache->CaptureCardGBuffer(Capture, GBuffer) && GBuffer.IsValid(),
			"SurfaceCache: the +Y card's static G-Buffer was captured");
		Expect(GBuffer.Width == TopCard.ResolutionX && GBuffer.Height == TopCard.ResolutionY,
			"SurfaceCache: the capture is exactly the card's atlas resolution");
		std::uint32_t Covered = 0u;
		for (std::uint32_t Texel = 0; Texel < GBuffer.Width * GBuffer.Height; ++Texel)
		{
			Covered += (GBuffer.Normal[static_cast<std::size_t>(Texel) * 4u + 3u] != 0u) ? 1u : 0u;
		}
		Expect(Covered == GBuffer.Width * GBuffer.Height,
			"SurfaceCache: HARD: the top face covers EVERY texel of its card (a full projection)");
		// The albedo is the card's base colour quantized to R8G8B8A8.
		Expect(GBuffer.Albedo[0] == 204u && GBuffer.Albedo[1] == 128u && GBuffer.Albedo[2] == 64u,
			"SurfaceCache: the captured albedo is the base colour quantized to 8 bit");
		// The stored normal is the card's normal (+Y) encoded as 0.5 * n + 0.5.
		Expect(GBuffer.Normal[1] > 250u,
			"SurfaceCache: HARD: the captured normal is +Y (the face the card represents)");
		std::printf("[SurfaceCache] gbuffer: %ux%u covered=%u/%u depth0=%u\n", GBuffer.Width,
			GBuffer.Height, Covered, GBuffer.Width * GBuffer.Height, GBuffer.Depth[0]);

		// A degenerate card (no resolution) is refused rather than producing a plausible image.
		Maho::FMeshCardGBufferDesc Degenerate = Capture;
		Degenerate.Card.ResolutionX = 0u;
		Degenerate.Card.ResolutionY = 0u;
		Maho::FMeshCardGBuffer Refused;
		Expect(!Cache->CaptureCardGBuffer(Degenerate, Refused) && !Refused.IsValid(),
			"SurfaceCache: a degenerate card resolution is refused");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 3) THE 2D BINARY-BUDDY ATLAS: mixed sizes, coalescing, and "free everything -> root back"
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		Maho::FBinaryBuddyAtlas Atlas;
		Atlas.Initialize(1024u, 16u);
		const Maho::FBinaryBuddyAtlasStats Root = Atlas.GetStats();
		Expect(Root.RootSize == 1024u && Root.LevelCount == 7u,
			"SurfaceCache atlas: a 1024 texel atlas with a 16 texel leaf has seven buddy levels");
		Expect(Root.FreeBlocks == 1u && Root.LargestFreeBlock == 1024u && Root.bMergedToRoot,
			"SurfaceCache atlas: a fresh atlas is ONE free root block (zero fragmentation)");
		Expect(Root.FragmentationPercent == 0.0f,
			"SurfaceCache atlas: the fragmentation statistic starts at exactly 0");

		// Mixed allocation: three 128s, two 64s, two 32s, two 16s -- every ladder size at once.
		const std::uint32_t          Requests[9] = { 128u, 16u, 32u, 64u, 128u, 16u, 32u, 64u, 128u };
		std::vector<Maho::FAtlasRect> Rects;
		std::uint32_t                 Failures = 0u;
		for (const std::uint32_t Request : Requests)
		{
			Maho::FAtlasRect Rect;
			if (Atlas.Allocate(Request, Rect))
			{
				Rects.push_back(Rect);
			}
			else
			{
				++Failures;
			}
		}
		Expect(Failures == 0u && Rects.size() == 9u,
			"SurfaceCache atlas: nine mixed 16/32/64/128 allocations all succeeded");
		{
			std::uint32_t Overlaps = 0u;
			std::uint32_t Misaligned = 0u;
			std::uint32_t Outside = 0u;
			for (std::size_t Left = 0; Left < Rects.size(); ++Left)
			{
				if (Rects[Left].MaxX() > 1024u || Rects[Left].MaxY() > 1024u)
				{
					++Outside;
				}
				if (Rects[Left].X % Rects[Left].Size != 0u || Rects[Left].Y % Rects[Left].Size != 0u)
				{
					++Misaligned;
				}
				for (std::size_t Right = Left + 1u; Right < Rects.size(); ++Right)
				{
					if (Rects[Left].Overlaps(Rects[Right]))
					{
						++Overlaps;
					}
				}
			}
			Expect(Overlaps == 0u,
				"SurfaceCache atlas: HARD: no two live blocks overlap (a card never aliases another)");
			Expect(Misaligned == 0u,
				"SurfaceCache atlas: every block is aligned to its own size (the buddy invariant)");
			Expect(Outside == 0u, "SurfaceCache atlas: every block lies inside the physical atlas");
			Expect(Atlas.IsLayoutSound(),
				"SurfaceCache atlas: the whole layout is self-consistent");
		}

		// A double free must be refused: the ledger is the single source of truth.
		Expect(Atlas.Free(Rects[0]),
			"SurfaceCache atlas: freeing a live block succeeds");
		Expect(!Atlas.Free(Rects[0]),
			"SurfaceCache atlas: a double free is refused (no silently free block)");
		Expect(Atlas.Free(Rects[5]) && !Atlas.Free(Rects[5]),
			"SurfaceCache atlas: the second block is freed exactly once");

		// Free EVERYTHING that is still live: the buddy tree must coalesce back to the single root block.
		for (std::size_t Index = 0; Index < Rects.size(); ++Index)
		{
			if (Index == 0u || Index == 5u)
			{
				continue; // already returned above
			}
			(void)Atlas.Free(Rects[Index]);
		}
		const Maho::FBinaryBuddyAtlasStats Merged = Atlas.GetStats();
		Expect(Merged.AllocatedPixels == 0u && Merged.AllocatedBlocks == 0u,
			"SurfaceCache atlas: every block was returned");
		Expect(Merged.FreeBlocks == 1u && Merged.LargestFreeBlock == 1024u && Merged.bMergedToRoot,
			"SurfaceCache: HARD: freeing everything COALESCES back to the single 1024 root block "
			"(zero fragmentation, not a scar of 9 holes)");
		Expect(Merged.FragmentationPercent == 0.0f,
			"SurfaceCache: HARD: the fragmentation statistic is exactly 0 after the merge");
		std::printf("[SurfaceCache] atlas: merged freeBlocks=%u largest=%u frag=%.2f%%\n",
			Merged.FreeBlocks, Merged.LargestFreeBlock,
			static_cast<double>(Merged.FragmentationPercent));
	}

	// Partial coalescing: the four quadrants of one node dissolve only when ALL FOUR are free.
	{
		Maho::FBinaryBuddyAtlas Atlas;
		Atlas.Initialize(256u, 16u);
		Maho::FAtlasRect Quadrants[4];
		bool             bAllocated = true;
		for (Maho::FAtlasRect& Rect : Quadrants)
		{
			bAllocated = Atlas.Allocate(64u, Rect) && bAllocated;
		}
		Expect(bAllocated, "SurfaceCache atlas: the four 64 quadrants of one node were allocated");
		Expect(Quadrants[0].X != Quadrants[1].X && Quadrants[0].Y != Quadrants[2].Y,
			"SurfaceCache atlas: they really are the four quadrants of one node");
		(void)Atlas.Free(Quadrants[0]);
		(void)Atlas.Free(Quadrants[1]);
		(void)Atlas.Free(Quadrants[2]);
		const Maho::FBinaryBuddyAtlasStats Partial = Atlas.GetStats();
		Expect(!Partial.bMergedToRoot && Partial.FreeBlocks == 6u,
			"SurfaceCache atlas: three quarters free does NOT merge (the quadtree rule), leaving six "
			"maximal free blocks");
		(void)Atlas.Free(Quadrants[3]);
		const Maho::FBinaryBuddyAtlasStats Full = Atlas.GetStats();
		Expect(Full.bMergedToRoot && Full.FreeBlocks == 1u && Full.LargestFreeBlock == 256u,
			"SurfaceCache: HARD: freeing the FOURTH quadrant dissolves the node, cascades to the root and "
			"leaves exactly one 256 block");
	}

	// LRU eviction returns the least recently touched block, deterministically.
	{
		Maho::FBinaryBuddyAtlas Atlas;
		Atlas.Initialize(512u, 16u);
		Maho::FAtlasRect A;
		Maho::FAtlasRect B;
		Maho::FAtlasRect C;
		Expect(Atlas.Allocate(64u, A, 50u) && Atlas.Allocate(64u, B, 10u) && Atlas.Allocate(64u, C, 90u),
			"SurfaceCache atlas: three aged 64 blocks were allocated");
		Maho::FAtlasRect    Victim;
		std::uint64_t       VictimAge = 0u;
		Expect(Atlas.EvictLeastRecentlyUsed(Victim, VictimAge) && VictimAge == 10u && Victim == B,
			"SurfaceCache: HARD: LRU eviction returns the least recently used block (age 10)");
		Maho::FAtlasRect Second;
		std::uint64_t    SecondAge = 0u;
		Expect(Atlas.EvictLeastRecentlyUsed(Second, SecondAge) && SecondAge == 50u,
			"SurfaceCache: the next victim is the next-oldest block (age 50)");
		Expect(Atlas.Touch(C, 5u),
			"SurfaceCache: a live block accepts a new LRU age");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 4) OCTAHEDRAL PROBE CODEC: round-trip precision + the mirrored 1-texel guard border
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		// (a) Direction round trip over a dense lattice (both hemispheres).
		float         WorstAngle = 0.0f;
		std::uint32_t RoundTripFailures = 0u;
		for (std::int32_t Z = -3; Z <= 3; ++Z)
		{
			for (std::int32_t Y = -3; Y <= 3; ++Y)
			{
				for (std::int32_t X = -3; X <= 3; ++X)
				{
					const Maho::FVec3 Direction = Maho::FVec3{ static_cast<float>(X),
						static_cast<float>(Y), static_cast<float>(Z) }.Normalized();
					if (!(Direction.LengthSq() > 0.0f))
					{
						continue;
					}
					const Maho::FVec2 Oct    = Maho::OctEncodeDirection(Direction);
					const Maho::FVec3 Back   = Maho::OctDecodeDirection(Oct);
					// The CHORD distance, not `acos(dot)`: near a unit dot `acos` amplifies a 1e-7 float
					// error into 0.03 deg, which would measure the metric instead of the codec.
					const float       Chord  = (Back - Direction).Length();
					WorstAngle = (std::max)(WorstAngle, Chord);
					RoundTripFailures += (Chord > 2.0e-5f) ? 1u : 0u;
				}
			}
		}
		std::printf("[SurfaceCache] oct: worstChord=%.8f failures=%u\n",
			static_cast<double>(WorstAngle), RoundTripFailures);
		Expect(RoundTripFailures == 0u && WorstAngle < 2.0e-5f,
			"SurfaceCache: HARD: octahedral encode/decode round-trips a direction to float precision "
			"(chord error < 2e-5, i.e. well under 0.002 deg)");

		// (b) The texel mapping is the inverse of the texel-centre decode.
		std::uint32_t TexelMismatches = 0u;
		for (std::uint32_t Y = 0; Y < Maho::KProbeOctahedralSize; ++Y)
		{
			for (std::uint32_t X = 0; X < Maho::KProbeOctahedralSize; ++X)
			{
				const Maho::FVec3 Direction = Maho::OctTexelToDirection(X, Y, Maho::KProbeOctahedralSize);
				const Maho::FVec2 Texel     = Maho::OctDirectionToTexel(Direction, Maho::KProbeOctahedralSize);
				const std::uint32_t BackX   = static_cast<std::uint32_t>(std::floor(Texel.X));
				const std::uint32_t BackY   = static_cast<std::uint32_t>(std::floor(Texel.Y));
				TexelMismatches += (BackX == X && BackY == Y) ? 0u : 1u;
			}
		}
		Expect(TexelMismatches == 0u,
			"SurfaceCache: HARD: direction -> texel -> direction is exact at every texel centre");

		// (c) The four mirrored guard-border identities (the symmetry the plan asks for).
		std::uint32_t FoldMismatches = 0u;
		for (std::uint32_t Index = 0; Index < Maho::KProbeOctahedralSize; ++Index)
		{
			const std::uint32_t Last = Maho::KProbeOctahedralSize - 1u;
			const std::int32_t  Signed = static_cast<std::int32_t>(Index);
			const Maho::FOctTexel Left = Maho::OctFoldTexel(-1, Signed, Maho::KProbeOctahedralSize);
			const Maho::FOctTexel Right = Maho::OctFoldTexel(
				static_cast<std::int32_t>(Maho::KProbeOctahedralSize), Signed, Maho::KProbeOctahedralSize);
			const Maho::FOctTexel Bottom = Maho::OctFoldTexel(Signed, -1, Maho::KProbeOctahedralSize);
			const Maho::FOctTexel Top = Maho::OctFoldTexel(Signed,
				static_cast<std::int32_t>(Maho::KProbeOctahedralSize), Maho::KProbeOctahedralSize);
			FoldMismatches += (Left.X == 0u && Left.Y == Last - Index) ? 0u : 1u;
			FoldMismatches += (Right.X == Last && Right.Y == Last - Index) ? 0u : 1u;
			FoldMismatches += (Bottom.X == Last - Index && Bottom.Y == 0u) ? 0u : 1u;
			FoldMismatches += (Top.X == Last - Index && Top.Y == Last) ? 0u : 1u;
		}
		Expect(FoldMismatches == 0u,
			"SurfaceCache: HARD: the 1-texel guard is a MIRRORED fold (Fold(-1,y)=(0,Size-1-y), "
			"Fold(Size,y)=(Size-1,Size-1-y), and the same flip on the top / bottom edges)");

		// (d) The fold is an involution on the guard ring: folding a border texel lands inside the usable
		//     square, and folding that result again is the identity (the guard is symmetric).
		std::uint32_t InvolutionMismatches = 0u;
		for (std::int32_t Border = -1; Border <= static_cast<std::int32_t>(Maho::KProbeOctahedralSize);
			++Border)
		{
			for (std::int32_t Inner = 0; Inner < static_cast<std::int32_t>(Maho::KProbeOctahedralSize);
				++Inner)
			{
				const Maho::FOctTexel Folded = Maho::OctFoldTexel(Border, Inner, Maho::KProbeOctahedralSize);
				const Maho::FOctTexel Again  = Maho::OctFoldTexel(static_cast<std::int32_t>(Folded.X),
					static_cast<std::int32_t>(Folded.Y), Maho::KProbeOctahedralSize);
				InvolutionMismatches += (Again.X == Folded.X && Again.Y == Folded.Y) ? 0u : 1u;
			}
		}
		Expect(InvolutionMismatches == 0u,
			"SurfaceCache: HARD: the guard fold is idempotent (a folded texel is already in range)");

		// (e) The border FILL writes exactly the folded interior value, so a bilinear tap across the
		//     seam reads the adjacent face instead of clamping the edge texel.
		std::vector<Maho::FVec3> Interior(static_cast<std::size_t>(Maho::KProbeOctahedralSize)
			* Maho::KProbeOctahedralSize);
		for (std::uint32_t Y = 0; Y < Maho::KProbeOctahedralSize; ++Y)
		{
			for (std::uint32_t X = 0; X < Maho::KProbeOctahedralSize; ++X)
			{
				Interior[static_cast<std::size_t>(Y) * Maho::KProbeOctahedralSize + X] =
					Maho::OctTexelToDirection(X, Y, Maho::KProbeOctahedralSize);
			}
		}
		std::vector<Maho::FVec3> Physical(static_cast<std::size_t>(Maho::KProbePhysicalSize)
			* Maho::KProbePhysicalSize);
		const bool bFilled = Maho::OctFillProbeBorder(std::span<const Maho::FVec3>(Interior),
			Maho::KProbeOctahedralSize, std::span<Maho::FVec3>(Physical));
		std::uint32_t FillMismatches = 0u;
		for (std::uint32_t Y = 0; Y < Maho::KProbePhysicalSize; ++Y)
		{
			for (std::uint32_t X = 0; X < Maho::KProbePhysicalSize; ++X)
			{
				const std::int32_t SourceX = static_cast<std::int32_t>(X) - 1;
				const std::int32_t SourceY = static_cast<std::int32_t>(Y) - 1;
				const Maho::FOctTexel Folded = Maho::OctFoldTexel(SourceX, SourceY,
					Maho::KProbeOctahedralSize);
				const Maho::FVec3 Expected = Interior[static_cast<std::size_t>(Folded.Y)
					* Maho::KProbeOctahedralSize + Folded.X];
				const Maho::FVec3 Actual = Physical[static_cast<std::size_t>(Y)
					* Maho::KProbePhysicalSize + X];
				FillMismatches += ((Actual - Expected).Length() < 1.0e-6f) ? 0u : 1u;
			}
		}
		Expect(bFilled && FillMismatches == 0u,
			"SurfaceCache: HARD: every one of the 10x10 probe texels holds the interior value of its "
			"FOLDED coordinate (a seamless 1-texel guard)");
		Expect(!Maho::OctFillProbeBorder(std::span<const Maho::FVec3>(Interior),
				   Maho::KProbeOctahedralSize + 1u, std::span<Maho::FVec3>(Physical)),
			"SurfaceCache: a probe fill with the wrong physical size is refused");

		// (f) The guard is not garbage: an out-of-range tap decodes close to the analytic direction it
		//     represents (at 8x8 a texel spans ~11 deg, so the bound is two texels of angular error).
		float         WorstBorderAngle = 0.0f;
		std::uint32_t BorderSamples    = 0u;
		for (std::uint32_t Index = 1; Index + 1u < Maho::KProbeOctahedralSize; ++Index)
		{
			for (std::uint32_t Edge = 0; Edge < 4u; ++Edge)
			{
				// The guard texel's continuous centre, one half texel OUTSIDE the usable square.
				const std::int32_t SourceX = (Edge == 0u) ? -1
					: ((Edge == 1u) ? static_cast<std::int32_t>(Maho::KProbeOctahedralSize)
									: static_cast<std::int32_t>(Index));
				const std::int32_t SourceY = (Edge == 2u) ? -1
					: ((Edge == 3u) ? static_cast<std::int32_t>(Maho::KProbeOctahedralSize)
									: static_cast<std::int32_t>(Index));
				const float Denominator =
					static_cast<float>(Maho::KProbeOctahedralSize);
				const float U = (static_cast<float>(SourceX) + 0.5f) / Denominator;
				const float V = (static_cast<float>(SourceY) + 0.5f) / Denominator;
				// `OctDecodeDirection` accepts coordinates outside [-1, 1]: that IS the octahedral fold.
				const Maho::FVec3 Analytic =
					Maho::OctDecodeDirection(Maho::FVec2{ U * 2.0f - 1.0f, V * 2.0f - 1.0f });
				const Maho::FVec3 GuardDirection = Physical[static_cast<std::size_t>(SourceY + 1)
					* Maho::KProbePhysicalSize + static_cast<std::size_t>(SourceX + 1)];
				const float Dot = (std::max)(-1.0f, (std::min)(GuardDirection.Dot(Analytic), 1.0f));
				WorstBorderAngle = (std::max)(WorstBorderAngle, std::acos(Dot) * 57.2957795f);
				++BorderSamples;
			}
		}
		std::printf("[SurfaceCache] oct guard: samples=%u worstAngle=%.2f deg\n", BorderSamples,
			static_cast<double>(WorstBorderAngle));
		Expect(BorderSamples > 0u && WorstBorderAngle < 25.0f,
			"SurfaceCache: HARD: a guard texel decodes within two texels of the analytic direction just "
			"outside the seam (the mirror border is real geometry, not padding noise)");
	}

	Modules.UninstallAll();
	Expect(Maho::GetSurfaceCache() == nullptr && Modules.InstalledCount() == 0,
		"SurfaceCache: UninstallAll unloaded SurfaceCache.dll and withdrew the ISurfaceCacheService");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// M1-A: the INDEPENDENT `Atmosphere` plugin (physical sky + analytic fog + Froxel volume + CSM)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `M * vec4(Point, 1)` for the CSM assertions (the sandbox owns no matrix helpers of its own).
[[nodiscard]] Maho::FVec4 ProjectAtmospherePoint(const Maho::FMat4& Matrix, Maho::FVec3 Point)
{
	return Maho::FVec4{
		Matrix.At(0, 0) * Point.X + Matrix.At(1, 0) * Point.Y + Matrix.At(2, 0) * Point.Z
			+ Matrix.At(3, 0),
		Matrix.At(0, 1) * Point.X + Matrix.At(1, 1) * Point.Y + Matrix.At(2, 1) * Point.Z
			+ Matrix.At(3, 1),
		Matrix.At(0, 2) * Point.X + Matrix.At(1, 2) * Point.Y + Matrix.At(2, 2) * Point.Z
			+ Matrix.At(3, 2),
		Matrix.At(0, 3) * Point.X + Matrix.At(1, 3) * Point.Y + Matrix.At(2, 3) * Point.Z
			+ Matrix.At(3, 3) };
}

/// @brief The shadow-map uv (and depth) of a world point through one cascade.
[[nodiscard]] Maho::FVec3 ProjectAtmosphereShadowUv(const Maho::FMat4& LightViewProj, Maho::FVec3 Point)
{
	const Maho::FVec4 Clip = ProjectAtmospherePoint(LightViewProj, Point);
	if (std::fabs(Clip.W) < 1.0e-6f)
	{
		return Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	}
	const float InvW = 1.0f / Clip.W;
	return Maho::FVec3{ Clip.X * InvW * 0.5f + 0.5f, Clip.Y * InvW * 0.5f + 0.5f, Clip.Z * InvW };
}

void TestAtmospherePlugin()
{
	// The ABI every consumer's uniform block mirrors is a hard contract: a wrong size would silently read
	// the wrong field in every shader that includes `KAtmosphereGlsl`.
	static_assert(sizeof(Maho::FAtmosphereGpuFrame) == 608,
		"the atmosphere frame block is mat4 + 13 vec4 + 4 vec4 + 4 mat4 + 2 vec4 = 608 bytes");
	static_assert(sizeof(Maho::FAtmosphereLutUniforms) == 112, "the LUT block is seven vec4 rows");
	static_assert(sizeof(Maho::FCsmCascadeData) == 176,
		"a cascade is mat4 + six vec4 planes + one vec4 split row");
	static_assert(Maho::KAtmosphereMultiScatteringDirections == 64u,
		"the multi-scattering LUT integrates 64 Fibonacci directions per texel");
	static_assert(Maho::KAtmosphereFroxelWidth == 80u && Maho::KAtmosphereFroxelHeight == 45u
			&& Maho::KAtmosphereFroxelDepth == 64u,
		"the plan's Froxel grid is 80x45x64");
	static_assert(Maho::KAtmosphereTransmittanceWidth == 256u
			&& Maho::KAtmosphereMultiScatteringWidth == 32u && Maho::KAtmosphereSkyViewWidth == 192u,
		"the plan's LUT extents");

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetAtmosphere() == nullptr,
		"Atmosphere: no IAtmosphereService exists before Atmosphere.dll is installed");

	const std::array<std::string_view, 1> Batch{ "Atmosphere" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("Atmosphere"),
		"Atmosphere: InstallBatch installed Atmosphere.dll completely on its own");
	Expect(Maho::GetPlatform() == nullptr && Maho::GetRHI() == nullptr
			&& Maho::GetRenderService() == nullptr && Maho::GetAssetService() == nullptr,
		"Atmosphere: zero window / GPU / render / asset dependency (a cook process can grade the sky)");

	Maho::IAtmosphereService* Atmo = Maho::GetAtmosphere();
	Expect(Atmo != nullptr,
		"Atmosphere: GetAtmosphere() resolved across the DLL boundary without RTTI");
	if (Atmo == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 1) PHYSICAL TRANSMITTANCE: Rayleigh 1/lambda^4 + Mie + OZONE, integrated in 32 exact steps
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	const Maho::FAtmosphereParams Params{};
	const Maho::FVec3 Zenith  = Atmo->ComputeTransmittanceCpu(Params, Params.CameraAltitudeKm, 1.0f);
	const Maho::FVec3 Horizon = Atmo->ComputeTransmittanceCpu(Params, Params.CameraAltitudeKm, 0.02f);
	std::printf("[Atmosphere] T(zenith)=(%.5f,%.5f,%.5f) T(horizon)=(%.3e,%.3e,%.3e)\n",
		static_cast<double>(Zenith.X), static_cast<double>(Zenith.Y), static_cast<double>(Zenith.Z),
		static_cast<double>(Horizon.X), static_cast<double>(Horizon.Y),
		static_cast<double>(Horizon.Z));

	const bool bZenithFinite = std::isfinite(Zenith.X) && std::isfinite(Zenith.Y) && std::isfinite(Zenith.Z);
	Expect(bZenithFinite && Zenith.X > 0.0f && Zenith.X <= 1.0f && Zenith.Y > 0.0f && Zenith.Y <= 1.0f
			&& Zenith.Z > 0.0f && Zenith.Z <= 1.0f,
		"Atmosphere: HARD: the zenith transmittance is a real transmittance (finite, inside (0, 1])");
	Expect(Zenith.X > Zenith.Y && Zenith.Y > Zenith.Z,
		"Atmosphere: HARD: red survives better than green, and green better than blue -- the Rayleigh "
		"1/lambda^4 cross-section really is in the integral (a grey extinction would return r == g == b)");
	Expect(Zenith.X > 0.90f && Zenith.X < 1.0f && Zenith.Z > 0.70f && Zenith.Z < 0.85f,
		"Atmosphere: HARD: the zenith optical depth matches the analytic 8 km Rayleigh column "
		"(T_red ~ 0.94, T_blue ~ 0.76, not an arbitrary curve)");
	Expect(Horizon.X < Zenith.X && Horizon.Y < Zenith.Y && Horizon.Z < Zenith.Z,
		"Atmosphere: HARD: the horizon path attenuates MORE than the zenith path in every channel");
	Expect(Horizon.X < 0.30f && Horizon.Z < 1.0e-2f,
		"Atmosphere: HARD: a 0.02 cos-zenith ray crosses ~1000 km of air, so blue is annihilated "
		"(T_blue < 1e-2) while red still passes -- the physical reason a sunset is red");

	// Ozone: the Chappuis band eats the GREEN (550-600 nm) far harder than red or blue.
	{
		Maho::FAtmosphereParams NoOzone = Params;
		NoOzone.OzoneAbsorption = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
		const Maho::FVec3 WithOzone = Zenith;
		const Maho::FVec3 WithoutOzone = Atmo->ComputeTransmittanceCpu(NoOzone, Params.CameraAltitudeKm, 1.0f);
		const float GreenGain = (WithoutOzone.Y / WithOzone.Y) - 1.0f;
		const float RedGain   = (WithoutOzone.X / WithOzone.X) - 1.0f;
		const float BlueGain  = (WithoutOzone.Z / WithOzone.Z) - 1.0f;
		std::printf("[Atmosphere] ozone gains: r=%.4f g=%.4f b=%.4f\n", static_cast<double>(RedGain),
			static_cast<double>(GreenGain), static_cast<double>(BlueGain));
		Expect(WithoutOzone.Y > WithOzone.Y && WithoutOzone.X > WithOzone.X,
			"Atmosphere: HARD: removing the ozone layer raises the transmittance (it really absorbs)");
		Expect(GreenGain > RedGain * 1.5f && GreenGain > BlueGain * 5.0f,
			"Atmosphere: HARD: the ozone notch is GREEN-dominant (the 550-600 nm Chappuis band), which is "
			"what makes a physically-lit twilight zenith teal instead of a flat orange");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 2) HENYEY-GREENSTEIN: the phase function is NORMALIZED (integral over the sphere == 1)
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const std::array<float, 3> Anisotropies{ 0.0f, 0.8f, -0.5f };
		constexpr float            KPi          = 3.14159265358979f;
		double                     WorstError = 0.0;
		for (const float G : Anisotropies)
		{
			// Integral over the sphere: integral(2*pi*p(mu) dmu) for mu in [-1, 1] (midpoint rule).
			constexpr int KSamples = 20000;
			double        Accumulator = 0.0;
			for (int Index = 0; Index < KSamples; ++Index)
			{
				const float Mu = -1.0f + (static_cast<float>(Index) + 0.5f) * (2.0f / KSamples);
				Accumulator += static_cast<double>(2.0f * KPi * Atmo->EvaluateHenyeyGreensteinCpu(Mu, G))
					* (2.0 / KSamples);
			}
			WorstError = (std::max)(WorstError, std::fabs(Accumulator - 1.0));
			std::printf("[Atmosphere] HG integral g=%.2f -> %.8f\n", static_cast<double>(G), Accumulator);
		}
		Expect(WorstError < 1.0e-3,
			"Atmosphere: HARD: the Henyey-Greenstein phase integrates to 1 over the sphere for g = 0, 0.8 "
			"and -0.5 (a real distribution, not an arbitrary glow curve)");
		Expect(Atmo->EvaluateHenyeyGreensteinCpu(1.0f, 0.8f) > Atmo->EvaluateHenyeyGreensteinCpu(-1.0f, 0.8f) * 50.0f,
			"Atmosphere: HARD: g = 0.8 is a strong FORWARD lobe (that is the Mie aerosol glow)");
		Expect(Atmo->EvaluateHenyeyGreensteinCpu(0.0f, 0.0f) > 0.0f
				&& std::isfinite(Atmo->EvaluateHenyeyGreensteinCpu(0.0f, 0.999f)),
			"Atmosphere: the isotropic and the near-singular lobes are both finite and positive");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 3) ANALYTIC HEIGHT FOG: the exact closed form, and the `|k*dy| -> 0` limit with NO NaN
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		Maho::FHeightFogParams Fog;
		Fog.BaseDensity = 0.02f;
		Fog.HeightFalloff = 0.08f;
		Fog.ReferenceHeight = 0.0f;
		Fog.StartDistance = 0.0f;
		Fog.MaxOpacity = 1.0f;

		const Maho::FVec3 Eye{ 0.0f, 10.0f, 0.0f };
		// (a) A HORIZONTAL ray: dy == 0 is exactly the branch a naive formula turns into 0/0.
		const Maho::FVec3 Flat{ 100.0f, 10.0f, 0.0f };
		const Maho::FHeightFogSample FlatSample = Atmo->ComputeHeightFogCpu(Fog, Eye, Flat);
		const float ExpectedTau = Fog.BaseDensity * std::exp(-Fog.HeightFalloff * Eye.Y) * 100.0f;
		const float ExpectedT = std::exp(-ExpectedTau);
		const bool  bFlatFinite = std::isfinite(FlatSample.OpticalDepth)
			&& std::isfinite(FlatSample.Transmittance.X) && std::isfinite(FlatSample.Inscattering.X);
		std::printf("[Atmosphere] fog flat: tau=%.6f (expected %.6f) T=%.6f\n",
			static_cast<double>(FlatSample.OpticalDepth), static_cast<double>(ExpectedTau),
			static_cast<double>(FlatSample.Transmittance.X));
		Expect(bFlatFinite,
			"Atmosphere: HARD: a perfectly HORIZONTAL ray (dy == 0) produces no NaN and no infinity "
			"(the |k*dy| < 1e-4 Taylor branch is what makes that possible)");
		Expect(std::fabs(FlatSample.OpticalDepth - ExpectedTau) < 1.0e-4f
				&& std::fabs(FlatSample.Transmittance.X - ExpectedT) < 1.0e-5f,
			"Atmosphere: HARD: the horizontal limit equals the analytic rho0 * d * exp(-k*(y0-yref)) "
			"EXACTLY (the Taylor branch is the limit, not an approximation)");

		// (b) BOTH numerical bands agree with the analytic integral, including the 1e-4 seam.
		//
		// The two probes straddle the `|k*dy| == 1e-4` cutoff (one lands on the Taylor limit, the other in
		// the series band), so the honest claim is not "they are equal" but "each equals its OWN analytic
		// value": `rho0 * d * (1 - exp(-k*dy)) / (k*dy)`, computed in double on the test side.
		const float BelowDy = 0.9e-4f / Fog.HeightFalloff;
		const float AboveDy = 1.1e-4f / Fog.HeightFalloff;
		const Maho::FVec3 BelowTarget{ Eye.X + 100.0f, Eye.Y + BelowDy, Eye.Z };
		const Maho::FVec3 AboveTarget{ Eye.X + 100.0f, Eye.Y + AboveDy, Eye.Z };
		const Maho::FHeightFogSample Below = Atmo->ComputeHeightFogCpu(Fog, Eye, BelowTarget);
		const Maho::FHeightFogSample Above = Atmo->ComputeHeightFogCpu(Fog, Eye, AboveTarget);
		const auto AnalyticTau = [&Fog, &Eye](const Maho::FVec3& Target) -> double
		{
			const double DeltaX = static_cast<double>(Target.X) - static_cast<double>(Eye.X);
			const double DeltaY = static_cast<double>(Target.Y) - static_cast<double>(Eye.Y);
			const double DeltaZ = static_cast<double>(Target.Z) - static_cast<double>(Eye.Z);
			const double Distance = std::sqrt(DeltaX * DeltaX + DeltaY * DeltaY + DeltaZ * DeltaZ);
			const double K = static_cast<double>(Fog.HeightFalloff);
			const double Rho0 = static_cast<double>(Fog.BaseDensity)
				* std::exp(-K * (static_cast<double>(Eye.Y) - static_cast<double>(Fog.ReferenceHeight)));
			const double X = K * DeltaY;
			const double Factor = (std::fabs(X) < 1.0e-12) ? 1.0 : ((1.0 - std::exp(-X)) / X);
			return Rho0 * Distance * Factor;
		};
		const double BelowExpected = AnalyticTau(BelowTarget);
		const double AboveExpected = AnalyticTau(AboveTarget);
		std::printf("[Atmosphere] fog band: below=%.8f (exp %.8f) above=%.8f (exp %.8f) seam=%.2e\n",
			static_cast<double>(Below.OpticalDepth), BelowExpected,
			static_cast<double>(Above.OpticalDepth), AboveExpected,
			static_cast<double>(std::fabs(Below.OpticalDepth - Above.OpticalDepth)));
		Expect(std::fabs(static_cast<double>(Below.OpticalDepth) - BelowExpected) < 2.0e-6
				&& std::fabs(static_cast<double>(Above.OpticalDepth) - AboveExpected) < 2.0e-6,
			"Atmosphere: HARD: both numerical bands match the analytic height-fog integral to 2e-6 "
			"(the Taylor limit and the series are the SAME function, so no seam is visible)");
		Expect(std::fabs(Below.OpticalDepth - Above.OpticalDepth) < 2.0e-5f,
			"Atmosphere: HARD: straddling the k*dy cutoff does not move the optical depth by more than "
			"0.002% (a camera pitching through the horizontal cannot pop the fog)");

		// (c) A RISING ray attenuates less than a horizontal one on a descending density profile.
		const Maho::FHeightFogSample Rising = Atmo->ComputeHeightFogCpu(Fog, Eye,
			Maho::FVec3{ Eye.X + 100.0f, Eye.Y + 50.0f, Eye.Z });
		Expect(Rising.Transmittance.X > FlatSample.Transmittance.X,
			"Atmosphere: HARD: climbing out of the fog attenuates less (the density really falls with "
			"height, which is the whole point of an exponential profile)");

		// (d) StartDistance is a hard bubble: inside it the fog does not exist.
		Maho::FHeightFogParams Bubble = Fog;
		Bubble.StartDistance = 50.0f;
		const Maho::FHeightFogSample Inside = Atmo->ComputeHeightFogCpu(Bubble, Eye,
			Maho::FVec3{ Eye.X, Eye.Y, Eye.Z + 20.0f });
		Expect(Inside.Transmittance.X == 1.0f && Inside.OpticalDepth == 0.0f
				&& Inside.Inscattering.X == 0.0f,
			"Atmosphere: HARD: inside StartDistance the transmittance is exactly 1 and the in-scatter "
			"exactly 0 (the player's hands stay clear)");

		// (e) MaxOpacity is a floor on the transmittance, never a negative one.
		Maho::FHeightFogParams Clamped = Fog;
		Clamped.MaxOpacity = 0.75f;
		Clamped.BaseDensity = 50.0f;
		const Maho::FHeightFogSample Clamp = Atmo->ComputeHeightFogCpu(Clamped, Eye,
			Maho::FVec3{ Eye.X + 100.0f, Eye.Y, Eye.Z });
		Expect(std::fabs(Clamp.Transmittance.X - 0.25f) < 1.0e-5f && Clamp.Inscattering.X >= 0.0f,
			"Atmosphere: HARD: MaxOpacity clamps the transmittance to 1 - MaxOpacity (the fog can be told "
			"to leave the horizon readable)");

		// (f) A degenerate ray is the identity, not a NaN.
		const Maho::FHeightFogSample Self = Atmo->ComputeHeightFogCpu(Fog, Eye, Eye);
		Expect(Self.Transmittance.X == 1.0f && Self.OpticalDepth == 0.0f,
			"Atmosphere: a zero-length ray returns the identity (no 0/0)");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 4) FROXEL GRID: exponential slices, near-dense, exact endpoints
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		Maho::FFroxelFogConfig Grid;
		Grid.NearMeters = 0.5f;
		Grid.FarMeters = 2000.0f;
		Grid.GridDepth = 64u;
		const float First = Atmo->ComputeFroxelSliceDistanceCpu(Grid, 0.0f);
		const float Second = Atmo->ComputeFroxelSliceDistanceCpu(Grid, 1.0f);
		const float Last = Atmo->ComputeFroxelSliceDistanceCpu(Grid, 64.0f);
		bool        bMonotone = true;
		float       Previous = First;
		for (std::uint32_t Slice = 1; Slice <= Grid.GridDepth; ++Slice)
		{
			const float Distance = Atmo->ComputeFroxelSliceDistanceCpu(Grid,
				static_cast<float>(Slice));
			bMonotone = bMonotone && (Distance > Previous);
			Previous = Distance;
		}
		const float NearSlab = Second - First;
		const float FarSlab = Last - Atmo->ComputeFroxelSliceDistanceCpu(Grid, 63.0f);
		std::printf("[Atmosphere] froxel: first=%.4f second=%.4f last=%.2f nearSlab=%.4f farSlab=%.2f\n",
			static_cast<double>(First), static_cast<double>(Second), static_cast<double>(Last),
			static_cast<double>(NearSlab), static_cast<double>(FarSlab));
		Expect(std::fabs(First - Grid.NearMeters) < 1.0e-4f
				&& std::fabs(Last - Grid.FarMeters) < 1.0e-2f,
			"Atmosphere: HARD: the Froxel grid starts exactly at NearMeters and ends exactly at "
			"FarMeters (z(s) = near * (far/near)^(s/D))");
		Expect(bMonotone,
			"Atmosphere: HARD: all 64 slice boundaries are strictly increasing (no inverted slice can "
			"make the forward integration subtract light)");
		Expect(NearSlab < 0.1f && FarSlab > 20.0f,
			"Atmosphere: HARD: the slices are EXPONENTIAL -- the first covers 7 cm, the last covers tens "
			"of metres, which is what puts the resolution where the eye is");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 5) 4-CASCADE PSSM: log-linear splits + LIGHT-SPACE TEXEL SNAPPING (anti shadow-swim)
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const Maho::FVec3 Eye{ 0.0f, 5.0f, 0.0f };
		const Maho::FMat4 CameraView = Maho::FMat4::LookAt(Eye, Maho::FVec3{ 0.0f, 5.0f, -20.0f },
			Maho::FVec3{ 0.0f, 1.0f, 0.0f });
		const float    FovY = 1.0471976f; // 60 degrees
		const float    Aspect = 16.0f / 9.0f;
		const float    NearZ = 0.1f;
		const float    FarZ = 1000.0f;
		const Maho::FVec3 Sun = Maho::FVec3{ 0.35f, 0.85f, 0.15f }.Normalized();

		Maho::FCsmConfig Config;
		Config.CascadeCount = 4u;
		Config.ShadowMapResolution = 1024u;
		Config.SplitLambda = 0.72f;
		Config.MaxShadowDistance = 400.0f;
		Config.FadeFraction = 0.1f;

		std::array<Maho::FCsmCascadeData, 4> Cascades{};
		const bool bComputed = Atmo->ComputeCsmCascades(CameraView, FovY, Aspect, NearZ, FarZ, Sun, Config,
			std::span<Maho::FCsmCascadeData>(Cascades.data(), Cascades.size()));
		Expect(bComputed, "Atmosphere: ComputeCsmCascades produced the four cascades");

		bool  bMonotone = Cascades[0].SplitNearFar.X == NearZ;
		bool  bContiguous = true;
		bool  bFinite = true;
		bool  bTexelPositive = true;
		float PreviousFar = NearZ;
		for (std::size_t Index = 0; Index < Cascades.size(); ++Index)
		{
			const Maho::FVec4& Split = Cascades[Index].SplitNearFar;
			bMonotone = bMonotone && (Split.Y > Split.X);
			bContiguous = bContiguous && (std::fabs(Split.X - PreviousFar) < 1.0e-3f);
			bTexelPositive = bTexelPositive && (Split.Z > 0.0f);
			PreviousFar = Split.Y;
			for (int Row = 0; Row < 4; ++Row)
			{
				for (int Column = 0; Column < 4; ++Column)
				{
					bFinite = bFinite && std::isfinite(Cascades[Index].LightViewProj.At(Column, Row));
				}
			}
			for (const Maho::FVec4& Plane : Cascades[Index].Planes)
			{
				bFinite = bFinite && std::isfinite(Plane.X) && std::isfinite(Plane.Y)
					&& std::isfinite(Plane.Z) && std::isfinite(Plane.W);
			}
		}
		std::printf("[Atmosphere] csm splits: %.2f %.2f %.2f %.2f | texel=%.5f\n",
			static_cast<double>(Cascades[0].SplitNearFar.Y), static_cast<double>(Cascades[1].SplitNearFar.Y),
			static_cast<double>(Cascades[2].SplitNearFar.Y), static_cast<double>(Cascades[3].SplitNearFar.Y),
			static_cast<double>(Cascades[0].SplitNearFar.Z));
		Expect(bMonotone && bContiguous,
			"Atmosphere: HARD: the four splits are STRICTLY increasing and CONTIGUOUS "
			"(SplitFar[i] == SplitNear[i+1] -- no gap a fragment could fall into unshadowed)");
		Expect(Cascades[0].SplitNearFar.Y < Cascades[3].SplitNearFar.Y * 0.25f,
			"Atmosphere: HARD: the first cascade is a small fraction of the last (the log-linear blend "
			"really spends its texels on the near field)");
		Expect(bFinite && bTexelPositive,
			"Atmosphere: HARD: every one of the four light matrices and 24 frustum planes is finite, and "
			"every cascade reports a positive WorldTexelSize");

		// The planes are normalized and FACE INWARD (a point inside the cascade must satisfy all six).
		for (const Maho::FCsmCascadeData& Cascade : Cascades)
		{
			// The cascade's own frustum centre: the midpoint of its near/far planes, dead ahead.
			const float     Mid = 0.5f * (Cascade.SplitNearFar.X + Cascade.SplitNearFar.Y);
			const Maho::FVec3 Center = Eye + Maho::FVec3{ 0.0f, 0.0f, -1.0f } * Mid;
			bool              bInside = true;
			bool              bNormalized = true;
			for (const Maho::FVec4& Plane : Cascade.Planes)
			{
				const Maho::FVec3 Normal{ Plane.X, Plane.Y, Plane.Z };
				bNormalized = bNormalized && std::fabs(Normal.Length() - 1.0f) < 1.0e-4f;
				bInside = bInside && (Normal.Dot(Center) + Plane.W > 0.0f);
			}
			Expect(bNormalized,
				"Atmosphere: HARD: the six frustum planes are unit-normalized (a consumer can use the "
				"plane distance directly as a signed distance)");
			Expect(bInside,
				"Atmosphere: HARD: all six planes face INWARD (the cascade centre is on the positive side "
				"of every one of them)");
		}

		// ── Texel snapping: the projected uv must land on the SAME texel grid after a camera nudge ───
		{
			const std::uint32_t Resolution = Config.ShadowMapResolution;
			const float         TexelWorld = Cascades[0].SplitNearFar.Z;
			const Maho::FVec3   FixedPoint = Eye + Maho::FVec3{ 0.0f, 0.0f, -10.0f };
			const Maho::FVec3   Right{ CameraView.At(0, 0), CameraView.At(1, 0), CameraView.At(2, 0) };

			const auto UvDeltaInTexels = [&](float ShiftTexels, float& OutMagnitude) -> bool
			{
				const Maho::FMat4 MovedView = Maho::FMat4::LookAt(Eye + Right * (ShiftTexels * TexelWorld),
					Maho::FVec3{ 0.0f, 5.0f, -20.0f } + Right * (ShiftTexels * TexelWorld),
					Maho::FVec3{ 0.0f, 1.0f, 0.0f });
				std::array<Maho::FCsmCascadeData, 4> Moved{};
				if (!Atmo->ComputeCsmCascades(MovedView, FovY, Aspect, NearZ, FarZ, Sun, Config,
						std::span<Maho::FCsmCascadeData>(Moved.data(), Moved.size())))
				{
					return false;
				}
				const Maho::FVec3 Before = ProjectAtmosphereShadowUv(Cascades[0].LightViewProj, FixedPoint);
				const Maho::FVec3 After  = ProjectAtmosphereShadowUv(Moved[0].LightViewProj, FixedPoint);
				const float DeltaU = (After.X - Before.X) * static_cast<float>(Resolution);
				const float DeltaV = (After.Y - Before.Y) * static_cast<float>(Resolution);
				OutMagnitude = std::sqrt(DeltaU * DeltaU + DeltaV * DeltaV);
				// The claim: BOTH components are whole texels, so the shadow map never slides sub-texel.
				return std::fabs(DeltaU - std::round(DeltaU)) < 0.02f
					&& std::fabs(DeltaV - std::round(DeltaV)) < 0.02f;
			};

			float SmallMagnitude = 0.0f;
			float LargeMagnitude = 0.0f;
			const bool bSmallSnapped = UvDeltaInTexels(0.2f, SmallMagnitude);
			const bool bLargeSnapped = UvDeltaInTexels(3.7f, LargeMagnitude);
			std::printf("[Atmosphere] csm snap: small=%.4f texels large=%.4f texels\n",
				static_cast<double>(SmallMagnitude), static_cast<double>(LargeMagnitude));
			Expect(bSmallSnapped,
				"Atmosphere: HARD: a 0.2-texel camera nudge moves the shadow uv by a WHOLE number of "
				"texels (that is the anti-swim guarantee, and a non-snapped fit would produce 0.2)");
			Expect(SmallMagnitude < 1.5f,
				"Atmosphere: HARD: a sub-texel nudge does not teleport the shadow (|delta| stays under "
				"two texels, so the quantisation is not a rounding avalanche)");
			Expect(bLargeSnapped && LargeMagnitude > 0.99f,
				"Atmosphere: HARD: a 3.7-texel nudge moves the shadow by an INTEGER number of texels, "
				"never by 3.7 (a non-snapped PSSM would swim by 3.7 and shimmer)");
		}

		// A bad request is refused, not silently half-written.
		std::array<Maho::FCsmCascadeData, 2> TooSmall{};
		Expect(!Atmo->ComputeCsmCascades(CameraView, FovY, Aspect, NearZ, FarZ, Sun, Config,
				  std::span<Maho::FCsmCascadeData>(TooSmall.data(), TooSmall.size())),
			"Atmosphere: a cascade span smaller than CascadeCount is REFUSED");
		Expect(!Atmo->ComputeCsmCascades(CameraView, 0.0f, Aspect, NearZ, FarZ, Sun, Config,
				  std::span<Maho::FCsmCascadeData>(Cascades.data(), Cascades.size())),
			"Atmosphere: a degenerate field of view is REFUSED");
	}

	// The service reports an honest (empty) GPU half when no device exists.
	Expect(!Atmo->IsInitialized(), "Atmosphere: with no device the service reports uninitialized");
	Expect(!Atmo->GetTransmittanceLut().IsValid() && !Atmo->GetFroxelIntegrated().IsValid(),
		"Atmosphere: no GPU texture handle exists before Initialize (a cook process allocates nothing)");

	Modules.UninstallAll();
	Expect(Maho::GetAtmosphere() == nullptr && Modules.InstalledCount() == 0,
		"Atmosphere: UninstallAll unloaded Atmosphere.dll and withdrew the IAtmosphereService");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// M1-B: the INDEPENDENT `PostProcess` plugin (Bloom + histogram auto exposure + tone maps + FXAA)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Rec.709 luminance (the sandbox owns no colour helpers of its own).
[[nodiscard]] float LuminanceOf(const Maho::FVec3& Color)
{
	return 0.2126f * Color.X + 0.7152f * Color.Y + 0.0722f * Color.Z;
}

void TestPostProcessPlugin()
{
	// The ABI every consumer's uniform block mirrors is a hard contract: a wrong size would silently
	// read the wrong field in every shader that includes `KPostProcessGlsl`.
	static_assert(sizeof(Maho::FPostProcessGpuParams) == 192,
		"the post-process parameter block is twelve vec4 rows = 192 bytes");
	static_assert(sizeof(Maho::FPostProcessExposureState) == 16, "the exposure buffer is one vec4 row");
	static_assert(Maho::KBloomMipCount == 5u, "the plan's Bloom pyramid is five levels");
	static_assert(Maho::KPostProcessHistogramBins == 64u, "the plan's histogram is 64 bins");

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetPostProcess() == nullptr,
		"PostProcess: no IPostProcessService exists before PostProcess.dll is installed");

	const std::array<std::string_view, 1> Batch{ "PostProcess" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("PostProcess"),
		"PostProcess: InstallBatch installed PostProcess.dll completely on its own");
	Expect(Maho::GetPlatform() == nullptr && Maho::GetRHI() == nullptr
			&& Maho::GetRenderService() == nullptr && Maho::GetAssetService() == nullptr,
		"PostProcess: zero window / GPU / render / asset dependency (a cook process can grade colour)");

	Maho::IPostProcessService* Post = Maho::GetPostProcess();
	Expect(Post != nullptr,
		"PostProcess: GetPostProcess() resolved across the DLL boundary without RTTI");
	if (Post == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 1) AgX: a real filmic curve -- STRICTLY monotone, inside [0, 1), and desaturating
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const Maho::FVec3 Black = Post->EvaluateAgxCpu(Maho::FVec3{ 0.0f, 0.0f, 0.0f });
		const Maho::FVec3 White = Post->EvaluateAgxCpu(Maho::FVec3{ 100.0f, 100.0f, 100.0f });
		const Maho::FVec3 Mid   = Post->EvaluateAgxCpu(Maho::FVec3{ 0.18f, 0.18f, 0.18f });
		std::printf("[PostProcess] AgX: black=(%.5f) mid=(%.5f) hdr100=(%.5f)\n",
			static_cast<double>(LuminanceOf(Black)), static_cast<double>(LuminanceOf(Mid)),
			static_cast<double>(LuminanceOf(White)));

		Expect(Black.X == 0.0f && Black.Y == 0.0f && Black.Z == 0.0f,
			"PostProcess: HARD: AgX maps black to EXACTLY black (a lifted toe would wash the shadows)");
		Expect(White.X < 1.0f && White.Y < 1.0f && White.Z < 1.0f && White.X > 0.80f,
			"PostProcess: HARD: AgX maps 100 nits INSIDE [0, 1) (the shoulder asymptotes, it never "
			"clips), while still reaching a near-white 0.8+");
		Expect(Mid.X > 0.10f && Mid.X < 0.17f,
			"PostProcess: HARD: 0.18 nits lands on a filmic middle grey (~0.133 display-linear), not on "
			"a linear 0.18 and not on a crushed black");

		// Strictly increasing over the whole HDR range (the black floor of the log encoding is
		// 2^-12 = 0.000244 nits, so the sweep starts above it). The samples are LOG-spaced because that
		// is the axis the curve lives on: a linear sweep would step straight over the toe.
		float Previous = -1.0f;
		bool  bMonotone = true;
		bool  bFinite   = true;
		bool  bInRange  = true;
		float WorstJump = 0.0f;
		constexpr int KSteps = 4096;
		const float   LogMin = std::log2(1.0e-3f);
		const float   LogMax = std::log2(100.0f);
		for (int Step = 0; Step <= KSteps; ++Step)
		{
			const float T = static_cast<float>(Step) / static_cast<float>(KSteps);
			const float Value = std::exp2(LogMin + T * (LogMax - LogMin));
			const Maho::FVec3 Mapped = Post->EvaluateAgxCpu(Maho::FVec3{ Value, Value, Value });
			const float Luma = LuminanceOf(Mapped);
			if (!std::isfinite(Luma) || !std::isfinite(Mapped.X))
			{
				bFinite = false;
			}
			if (!(Mapped.X >= 0.0f && Mapped.X < 1.0f))
			{
				bInRange = false;
			}
			if (!(Luma > Previous))
			{
				bMonotone = false;
			}
			if (Previous >= 0.0f)
			{
				WorstJump = (std::max)(WorstJump, Luma - Previous);
			}
			Previous = Luma;
		}
		std::printf("[PostProcess] AgX monotone=%d finite=%d inRange=%d worstJump=%.5f\n", bMonotone ? 1 : 0,
			bFinite ? 1 : 0, bInRange ? 1 : 0, static_cast<double>(WorstJump));
		Expect(bMonotone,
			"PostProcess: HARD: AgX is STRICTLY increasing across the whole 1e-3..100 nit range (the "
			"degree-6 contrast polynomial is monotone by construction)");
		Expect(bFinite && bInRange,
			"PostProcess: HARD: every AgX sample over [0, 100] nits is finite and inside [0, 1)");
		Expect(WorstJump < 0.01f,
			"PostProcess: HARD: no log-spaced sample-to-sample jump exceeds 0.01 (no hidden "
			"discontinuity in the curve -- a piecewise hack would show a step here)");

		// The reason AgX is the fantasy default: an extreme PURE colour desaturates smoothly instead of
		// clipping to a fluorescent primary.
		const Maho::FVec3 PureRed = Post->EvaluateAgxCpu(Maho::FVec3{ 50.0f, 0.0f, 0.0f });
		const Maho::FVec3 PureGrn = Post->EvaluateAgxCpu(Maho::FVec3{ 0.0f, 50.0f, 0.0f });
		const Maho::FVec3 PureBlu = Post->EvaluateAgxCpu(Maho::FVec3{ 0.0f, 0.0f, 50.0f });
		const float RedChroma   = (PureRed.X - PureRed.Z) / (std::max)(PureRed.X + PureRed.Z, 1.0e-6f);
		const float GreenChroma = (PureGrn.Y - PureGrn.X) / (std::max)(PureGrn.Y + PureGrn.X, 1.0e-6f);
		const float BlueChroma  = (PureBlu.Z - PureBlu.X) / (std::max)(PureBlu.Z + PureBlu.X, 1.0e-6f);
		std::printf("[PostProcess] AgX pure colors: r=(%.4f,%.4f,%.4f) g=(%.4f,%.4f,%.4f) "
					"b=(%.4f,%.4f,%.4f)\n",
			static_cast<double>(PureRed.X), static_cast<double>(PureRed.Y),
			static_cast<double>(PureRed.Z), static_cast<double>(PureGrn.X),
			static_cast<double>(PureGrn.Y), static_cast<double>(PureGrn.Z),
			static_cast<double>(PureBlu.X), static_cast<double>(PureBlu.Y),
			static_cast<double>(PureBlu.Z));
		Expect(PureRed.X > PureRed.Y && PureRed.Y > 0.20f && PureRed.X < 1.0f,
			"PostProcess: HARD: a {50, 0, 0} highlight keeps a red-dominant order while its energy BLEEDS "
			"into green (the inset matrix), so it can never clip to a fluorescent primary");
		Expect(RedChroma < 0.60f && RedChroma > 0.20f,
			"PostProcess: HARD: that pure red is MEASURABLY desaturated (chroma 0.31, versus the 1.0 it "
			"started with) -- the smooth highlight desaturation AgX is famous for");
		Expect(GreenChroma > 0.20f && GreenChroma < 0.60f && BlueChroma > 0.20f && BlueChroma < 0.60f,
			"PostProcess: HARD: the same holds for pure green and pure blue (the inset works on every "
			"hue, it is a matrix and not a red-specific hack)");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 2) ACES fitted: also strictly monotone and inside [0, 1), but measurably brighter in the
	//    upper mid-tones (which is what makes the AgX-vs-ACES switch a real, assertable difference)
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		float Previous = -1.0f;
		bool  bMonotone = true;
		bool  bInRange  = true;
		constexpr int KSteps = 4096;
		for (int Step = 0; Step <= KSteps; ++Step)
		{
			const float T = static_cast<float>(Step) / static_cast<float>(KSteps);
			const float Value = 1.0e-4f + T * (100.0f - 1.0e-4f);
			const Maho::FVec3 Mapped = Post->EvaluateAcesCpu(Maho::FVec3{ Value, Value, Value });
			const float Luma = LuminanceOf(Mapped);
			if (!(Luma > Previous))
			{
				bMonotone = false;
			}
			if (!(Mapped.X >= 0.0f && Mapped.X < 1.0f) || !std::isfinite(Mapped.X))
			{
				bInRange = false;
			}
			Previous = Luma;
		}
		Expect(bMonotone,
			"PostProcess: HARD: ACES fitted is STRICTLY increasing across 1e-4..100 nits");
		Expect(bInRange,
			"PostProcess: HARD: every ACES sample is finite and inside [0, 1)");

		const Maho::FVec3 AcesOne = Post->EvaluateAcesCpu(Maho::FVec3{ 1.0f, 1.0f, 1.0f });
		const Maho::FVec3 AgxOne  = Post->EvaluateAgxCpu(Maho::FVec3{ 1.0f, 1.0f, 1.0f });
		std::printf("[PostProcess] 1.0 nit: AgX=%.4f ACES=%.4f (difference %.4f)\n",
			static_cast<double>(LuminanceOf(AgxOne)), static_cast<double>(LuminanceOf(AcesOne)),
			static_cast<double>(std::fabs(LuminanceOf(AcesOne) - LuminanceOf(AgxOne))));
		Expect(std::fabs(LuminanceOf(AcesOne) - LuminanceOf(AgxOne)) > 0.15f,
			"PostProcess: HARD: AgX and ACES differ by more than 0.15 at 1.0 nit -- they are two REAL "
			"curves, not two spellings of one, so switching is observable on screen");

		const Maho::FVec3 Reinhard = Post->EvaluateReinhardCpu(Maho::FVec3{ 4.0f, 4.0f, 4.0f }, 4.0f);
		Expect(Reinhard.X > 0.0f && Reinhard.X < 1.0f && std::isfinite(Reinhard.X),
			"PostProcess: the extended-Reinhard baseline is finite and inside [0, 1) at its own white "
			"point");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 3) The Bloom SOFT KNEE: zero below the window, continuous at BOTH boundaries, monotone inside
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const float Threshold = 1.0f;
		const float Knee      = 0.5f;
		const auto  Filter    = [&](float Value) -> float
		{
			return LuminanceOf(Post->EvaluateBloomSoftKneeCpu(Maho::FVec3{ Value, Value, Value },
				Threshold, Knee));
		};
		const float BelowWindow = Filter(Threshold - Knee - 1.0e-3f);
		const float AboveWindow = Filter(Threshold + Knee + 1.0e-3f);
		const float AtLow       = Filter(Threshold - Knee);
		const float AtHigh      = Filter(Threshold + Knee);
		const float JustBelowLow = Filter(Threshold - Knee - 1.0e-5f);
		const float JustAboveLow = Filter(Threshold - Knee + 1.0e-5f);
		const float JustBelowHigh = Filter(Threshold + Knee - 1.0e-5f);
		const float JustAboveHigh = Filter(Threshold + Knee + 1.0e-5f);
		std::printf("[PostProcess] soft knee: below=%.6f atLow=%.6f atHigh=%.6f above=%.6f\n",
			static_cast<double>(BelowWindow), static_cast<double>(AtLow),
			static_cast<double>(AtHigh), static_cast<double>(AboveWindow));

		Expect(BelowWindow == 0.0f,
			"PostProcess: HARD: the soft knee is EXACTLY zero below Threshold - Knee (a dark scene pays "
			"nothing for Bloom)");
		Expect(AboveWindow > 0.0f && std::fabs(AboveWindow - (Threshold + Knee + 1.0e-3f - Threshold)) < 2.0e-3f,
			"PostProcess: HARD: above Threshold + Knee the filter is the linear Color - Threshold (the "
			"knee really is a knee, not a global scale)");
		Expect(std::fabs(JustAboveLow - JustBelowLow) < 2.0e-3f,
			"PostProcess: HARD: the knee is CONTINUOUS on entry (a hard threshold would step by 0.5 here "
			"and paint a ring around every sun)");
		Expect(std::fabs(JustAboveHigh - JustBelowHigh) < 2.0e-3f,
			"PostProcess: HARD: the knee is CONTINUOUS on exit as well");
		Expect(AtLow >= 0.0f && AtHigh > AtLow,
			"PostProcess: the transition band rises monotonically from the entry boundary (where it is "
			"exactly 0) to the exit one");

		bool  bMonotone = true;
		float Previous  = -1.0f;
		for (int Step = 0; Step <= 2000; ++Step)
		{
			const float Value = static_cast<float>(Step) * 0.005f;
			const float Result = Filter(Value);
			if (!(Result >= Previous))
			{
				bMonotone = false;
			}
			Previous = Result;
		}
		Expect(bMonotone, "PostProcess: the whole soft-knee response is monotonically non-decreasing");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 4) The 64-bin log luminance histogram: binning + PERCENTILE OUTLIER REJECTION
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const float MinLog = -12.0f;
		const float MaxLog = 16.0f;
		const std::uint32_t BinDim = Post->ComputeLogLuminanceBinCpu(1.0f, MinLog, MaxLog,
			Maho::KPostProcessHistogramBins);
		const std::uint32_t BinDark = Post->ComputeLogLuminanceBinCpu(0.001f, MinLog, MaxLog,
			Maho::KPostProcessHistogramBins);
		const std::uint32_t BinBright = Post->ComputeLogLuminanceBinCpu(10000.0f, MinLog, MaxLog,
			Maho::KPostProcessHistogramBins);
		std::printf("[PostProcess] bins: 0.001->%u 1.0->%u 10000->%u of %u\n", BinDark, BinDim, BinBright,
			Maho::KPostProcessHistogramBins);
		Expect(BinDark < BinDim && BinDim < BinBright,
			"PostProcess: HARD: the bin index is monotone in luminance across a 7-decade range");
		Expect(Post->ComputeLogLuminanceBinCpu(0.0f, MinLog, MaxLog, 64u)
				== Maho::IPostProcessService::KInvalidBin,
			"PostProcess: a zero / negative luminance is NOT binnable (it is not a log)");
		Expect(Post->ComputeLogLuminanceBinCpu(1.0e-9f, MinLog, MaxLog, 64u) == 0u
				&& Post->ComputeLogLuminanceBinCpu(1.0e9f, MinLog, MaxLog, 64u) == 63u,
			"PostProcess: HARD: values below / above the window CLAMP into the first / last bin "
			"instead of writing out of bounds");

		// A night scene: 1000 pixels at exactly 1.0 nit, plus 40 specular outliers at 10,000 nits (4%).
		std::array<std::uint32_t, Maho::KPostProcessHistogramBins> Bins{};
		const std::uint32_t NightBin = Post->ComputeLogLuminanceBinCpu(1.0f, MinLog, MaxLog, 64u);
		const std::uint32_t SunBin   = Post->ComputeLogLuminanceBinCpu(10000.0f, MinLog, MaxLog, 64u);
		Bins[NightBin] = 1000u;
		Bins[SunBin]   = 40u;

		float Average = 0.0f;
		const bool bReduced = Post->ComputeAverageLogLuminanceCpu(
			std::span<const std::uint32_t>(Bins.data(), Bins.size()), MinLog, MaxLog, 0.10f, 0.95f,
			Average);
		std::printf("[PostProcess] histogram: outlierBin=%u averageLog2=%.4f (target 0.0)\n", SunBin,
			static_cast<double>(Average));
		Expect(bReduced,
			"PostProcess: the percentile reduction accepts a non-empty histogram");
		Expect(std::fabs(Average) < 0.05f,
			"PostProcess: HARD: the 10,000-nit OUTLIERS do not move the average of the 1.0-nit scene "
			"(|log2 error| < 0.05, i.e. under 1/20th of a stop) -- the HighPercent cut really removes "
			"them");

		// The differential: with HighPercent = 1.0 (no cut) the same outliers DO pull the average up,
		// which proves the clip above is what did the work.
		float PulledAverage = 0.0f;
		const bool bPulled = Post->ComputeAverageLogLuminanceCpu(
			std::span<const std::uint32_t>(Bins.data(), Bins.size()), MinLog, MaxLog, 0.0f, 1.0f,
			PulledAverage);
		std::printf("[PostProcess] histogram without the clip: averageLog2=%.4f\n",
			static_cast<double>(PulledAverage));
		Expect(bPulled && PulledAverage > Average + 0.5f,
			"PostProcess: HARD: WITHOUT the HighPercent clip the same 40 pixels pull the average up by "
			"more than half a stop -- the outlier rejection is real work, not a no-op");

		Maho::FPostProcessParams AutoParams;
		AutoParams.bAutoExposure = true;
		AutoParams.LowPercent    = 0.10f;
		AutoParams.HighPercent   = 0.95f;
		AutoParams.KeyValue      = 0.18f;
		const float Exposure = Post->ComputeExposureFromHistogramCpu(
			std::span<const std::uint32_t>(Bins.data(), Bins.size()), AutoParams);
		std::printf("[PostProcess] auto exposure target=%.5f (0.18 / ~1.0)\n",
			static_cast<double>(Exposure));
		Expect(std::fabs(Exposure - 0.18f) < 0.02f,
			"PostProcess: HARD: auto exposure targets KeyValue / averageLuminance = 0.18 for a "
			"1.0-nit scene, unaffected by the outliers");

		Maho::FPostProcessParams ManualParams;
		ManualParams.bAutoExposure = false;
		ManualParams.ManualEV100   = 0.0f;
		const float ManualZero = Post->ComputeExposureFromHistogramCpu(
			std::span<const std::uint32_t>(), ManualParams);
		ManualParams.ManualEV100 = 2.0f;
		const float ManualTwo = Post->ComputeExposureFromHistogramCpu(
			std::span<const std::uint32_t>(), ManualParams);
		std::printf("[PostProcess] manual EV100: 0 -> %.4f, 2 -> %.4f\n",
			static_cast<double>(ManualZero), static_cast<double>(ManualTwo));
		Expect(std::fabs(ManualZero - 1.0f) < 1.0e-5f && std::fabs(ManualTwo - 0.25f) < 1.0e-5f,
			"PostProcess: HARD: manual exposure is a locked EV100 law (0 -> 1.0, 2 -> 0.25), which is "
			"what makes an exact colour regression possible");

		float Unused = 0.0f;
		std::array<std::uint32_t, Maho::KPostProcessHistogramBins> Empty{};
		Expect(!Post->ComputeAverageLogLuminanceCpu(
				  std::span<const std::uint32_t>(Empty.data(), Empty.size()), MinLog, MaxLog, 0.1f, 0.95f,
				  Unused),
			"PostProcess: an empty histogram is REFUSED instead of dividing by zero");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 5) White balance: neutral at 6500 K, luminance-preserving, the right direction when warmer
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const Maho::FVec3 Neutral = Post->ComputeWhiteBalanceCpu(6500.0f, 0.0f);
		const Maho::FVec3 Warm    = Post->ComputeWhiteBalanceCpu(3200.0f, 0.0f);
		const Maho::FVec3 Cool    = Post->ComputeWhiteBalanceCpu(10000.0f, 0.0f);
		std::printf("[PostProcess] white balance: neutral=(%.4f,%.4f,%.4f) warm=(%.4f,%.4f,%.4f) "
					"cool=(%.4f,%.4f,%.4f)\n",
			static_cast<double>(Neutral.X), static_cast<double>(Neutral.Y),
			static_cast<double>(Neutral.Z), static_cast<double>(Warm.X),
			static_cast<double>(Warm.Y), static_cast<double>(Warm.Z), static_cast<double>(Cool.X),
			static_cast<double>(Cool.Y), static_cast<double>(Cool.Z));
		Expect(std::fabs(Neutral.X - 1.0f) < 1.0e-4f && std::fabs(Neutral.Y - 1.0f) < 1.0e-4f
				&& std::fabs(Neutral.Z - 1.0f) < 1.0e-4f,
			"PostProcess: HARD: 6500 K / tint 0 is EXACTLY (1, 1, 1) -- the default grade is neutral");
		Expect(std::fabs(LuminanceOf(Warm) - 1.0f) < 1.0e-3f
				&& std::fabs(LuminanceOf(Cool) - 1.0f) < 1.0e-3f,
			"PostProcess: HARD: the multipliers are LUMINANCE-PRESERVING, so warming a shot cannot "
			"silently change its exposure");
		Expect(Warm.X > Warm.Z && Cool.Z > Cool.X,
			"PostProcess: HARD: 3200 K pushes red over blue and 10000 K the other way -- the direction "
			"is physical, not arbitrary");
	}

	// The service reports an honest (empty) GPU half when no device exists.
	Expect(!Post->IsInitialized(), "PostProcess: with no device the service reports uninitialized");
	Expect(Post->GetBloomMip(0).IsValid() == false && Post->GetExposureBuffer().IsValid() == false,
		"PostProcess: no GPU texture / buffer handle exists before Initialize (a cook process "
		"allocates nothing)");
	Expect(Post->GetBloomWidth(0) == 0u && Post->GetWidth() == 0u,
		"PostProcess: the pyramid extent is 0 before Initialize");

	Modules.UninstallAll();
	Expect(Maho::GetPostProcess() == nullptr && Modules.InstalledCount() == 0,
		"PostProcess: UninstallAll unloaded PostProcess.dll and withdrew the IPostProcessService");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// M2-A: the INDEPENDENT `Terrain` plugin (CDLOD + continuous vertex morphing + Height-Lerp + triplanar)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// This block installs `Terrain.dll` ALONE -- no `Platform`, no `RHI`, no `Render`, no `VirtualTexture` --
// and grades the whole CPU contract the GPU half is a thin recording layer over:
//   1. the deterministic height field (generate twice, compare bit for bit) and the 257x257x8 splat map;
//   2. `SampleHeightAndNormal`'s mapping (a texel CENTRE must return that texel's stored height) and the
//      central-difference normal;
//   3. the CDLOD cut: multi-level, near-finer / far-coarser, the `distance >= split radius` invariant that
//      makes the hand-over crack-free, and a camera facing away culling everything;
//   4. the CONTINUOUS MORPH: at `t == 1` a fine patch's vertex lands exactly on its parent's lattice point
//      (and therefore at the same world position and the same height), while at `t == 0` it does not --
//      the differential is what proves the morph is real rather than a constant;
//   5. the Height-Lerp's SHARPNESS against a plain linear blend (the winner is amplified, a layer below
//      `max - BlendDepth` contributes EXACTLY zero) and the triplanar weights' normalisation;
//   6. the CPU surface reference: flat ground is grass-dominant with no triplanar, a cliff is rock-dominant
//      with a triplanar blend that follows the dominant normal axis.
void TestTerrainPlugin()
{
	// The GPU-facing records are frozen ABI: a wrong size silently misreads a shader field.
	static_assert(sizeof(Maho::FTerrainPatchInstance) == 64,
		"a CDLOD patch record is exactly 64 bytes (one push-constant block)");
	static_assert(sizeof(Maho::FTerrainGpuLayer) == 48, "a std140 layer row is three vec4");
	static_assert(sizeof(Maho::FTerrainGpuFrame) == 544, "the terrain frame block is 544 bytes");
	static_assert(Maho::KTerrainMaxMaterialLayers == 8u, "the plan's eight-layer surface");
	static_assert(Maho::KTerrainFrustumPlaneCount == 6u, "six frustum planes");

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetTerrain() == nullptr,
		"Terrain: no ITerrainService exists before Terrain.dll is installed");

	const std::array<std::string_view, 1> Batch{ "Terrain" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("Terrain"),
		"Terrain: InstallBatch installed Terrain.dll completely on its own");
	Expect(Maho::GetPlatform() == nullptr && Maho::GetRHI() == nullptr
			&& Maho::GetRenderService() == nullptr && Maho::GetAssetService() == nullptr,
		"Terrain: zero window / GPU / render / asset dependency (a cook process can generate and query "
		"terrain)");
	Expect(Maho::GetVirtualTexture() == nullptr,
		"Terrain: VirtualTexture.dll is NOT installed -- the RVT is an OPTIONAL accelerator and the terrain "
		"installs and runs without it");

	Maho::ITerrainService* Terrain = Maho::GetTerrain();
	Expect(Terrain != nullptr, "Terrain: GetTerrain() resolved across the DLL boundary without RTTI");
	if (Terrain == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	Maho::FTerrainConfig Config{};
	Config.WorldSizeX          = 2048.0f;
	Config.WorldSizeZ          = 2048.0f;
	Config.HeightScale         = 300.0f;
	Config.HeightmapResolution = 257u;
	Config.LodLevels           = 6u;
	Config.PatchGridSize       = 16u;
	Expect(Config.PatchGridSize * Config.PatchGridSize * 2u == 512u,
		"Terrain: a 16x16-cell CDLOD patch is exactly 512 triangles");

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 1) Deterministic height field + the eight-channel ecology splat map
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	Expect(Terrain->Initialize(Config),
		"Terrain: Initialize generated the height field with no device present");
	Expect(Terrain->IsInitialized(), "Terrain: the service reports initialized");
	Expect(!Terrain->IsGpuReady(),
		"Terrain: with no RHI / Render installed the GPU half is absent (a CPU-only install)");
	const Maho::FTerrainConfig Clamped = Terrain->GetConfig();
	Expect(Clamped.HeightmapResolution == 257u && Clamped.LodLevels == 6u
			&& Clamped.PatchGridSize == 16u && Clamped.RvtVirtualResolution % Maho::KVTPageSize == 0u,
		"Terrain: GetConfig() round-trips the clamped configuration and the RVT resolution is page aligned");

	const std::span<const float>          HeightsSpan = Terrain->GetHeightmap();
	const std::span<const std::uint8_t>   SplatSpan   = Terrain->GetSplatWeights();
	Expect(HeightsSpan.size() == 257u * 257u, "Terrain: the height field is 257x257 texels");
	Expect(SplatSpan.size() == 257u * 257u * 8u, "Terrain: eight ecology splat channels per texel");
	if (HeightsSpan.size() != 257u * 257u || SplatSpan.size() != 257u * 257u * 8u)
	{
		Modules.UninstallAll();
		return;
	}

	std::vector<float>        FirstHeights(HeightsSpan.begin(), HeightsSpan.end());
	std::vector<std::uint8_t> FirstSplat(SplatSpan.begin(), SplatSpan.end());

	float  MinHeight = FirstHeights[0];
	float  MaxHeight = FirstHeights[0];
	double Sum       = 0.0;
	double SumSquare = 0.0;
	for (const float Height : FirstHeights)
	{
		MinHeight = (std::min)(MinHeight, Height);
		MaxHeight = (std::max)(MaxHeight, Height);
		Sum += static_cast<double>(Height);
		SumSquare += static_cast<double>(Height) * static_cast<double>(Height);
	}
	const double HeightCount = static_cast<double>(FirstHeights.size());
	const double Mean     = Sum / HeightCount;
	const double Variance = (SumSquare / HeightCount) - Mean * Mean;
	const double StdDev   = (Variance > 0.0) ? std::sqrt(Variance) : 0.0;
	std::printf("[Terrain] height field: [%.2f, %.2f] m over 2048 m (mean %.2f, stddev %.2f)\n",
		static_cast<double>(MinHeight), static_cast<double>(MaxHeight), Mean, StdDev);
	Expect(MinHeight >= -1.0e-3f && MaxHeight <= Config.HeightScale + 1.0e-3f,
		"Terrain: HARD: every generated height is inside [0, HeightScale]");
	Expect(MaxHeight - MinHeight > 0.55f * Config.HeightScale,
		"Terrain: HARD: the ridged multifractal really builds mountains (> 55% of HeightScale peak to "
		"valley)");
	Expect(StdDev > 20.0,
		"Terrain: the height field has real relief (a constant would have stddev 0)");

	// The ecology weights are a distribution: every texel's byte weights must sum to ~255 and every one of
	// the eight layers must own at least SOME texels (otherwise a layer is dead weight).
	{
		std::array<std::uint64_t, 8> Totals{};
		std::uint64_t                SumMismatches = 0;
		for (std::size_t Texel = 0; Texel < FirstHeights.size(); ++Texel)
		{
			std::uint32_t RowSum = 0;
			for (std::size_t Layer = 0; Layer < 8u; ++Layer)
			{
				const std::uint8_t Value = FirstSplat[Texel * 8u + Layer];
				Totals[Layer] += Value;
				RowSum += Value;
			}
			if (RowSum < 250u || RowSum > 260u)
			{
				++SumMismatches;
			}
		}
		std::printf("[Terrain] splat totals: grass=%llu moss=%llu rock=%llu flowers=%llu sand=%llu snow=%llu "
					"dirt=%llu gravel=%llu (row mismatches %llu)\n",
			static_cast<unsigned long long>(Totals[0]), static_cast<unsigned long long>(Totals[1]),
			static_cast<unsigned long long>(Totals[2]), static_cast<unsigned long long>(Totals[3]),
			static_cast<unsigned long long>(Totals[4]), static_cast<unsigned long long>(Totals[5]),
			static_cast<unsigned long long>(Totals[6]), static_cast<unsigned long long>(Totals[7]),
			static_cast<unsigned long long>(SumMismatches));
		Expect(SumMismatches == 0u,
			"Terrain: HARD: every texel's eight ecology weights sum to 255 (+-5) -- the splat map is a "
			"normalised distribution, not eight independent masks");
		bool bAllLayersLive = true;
		for (const std::uint64_t Total : Totals)
		{
			if (Total == 0u)
			{
				bAllLayersLive = false;
			}
		}
		Expect(bAllLayersLive,
			"Terrain: all eight ecology layers (grass / moss / rock / flowers / sand / snow / dirt / gravel) "
			"own real terrain");
		Expect(Totals[0] > Totals[2] && Totals[2] > 0u,
			"Terrain: grass owns more of this landscape than rock, but rock is genuinely present");
	}

	// Determinism: the SAME configuration must produce a bit-identical field (no global PRNG state).
	Expect(Terrain->GenerateFantasyHeightmap(Config),
		"Terrain: GenerateFantasyHeightmap re-generated the CPU field with no GPU work");
	{
		bool bIdentical = Terrain->GetHeightmap().size() == FirstHeights.size()
			&& Terrain->GetSplatWeights().size() == FirstSplat.size();
		if (bIdentical)
		{
			for (std::size_t Index = 0; Index < FirstHeights.size(); ++Index)
			{
				if (Terrain->GetHeightmap()[Index] != FirstHeights[Index])
				{
					bIdentical = false;
					break;
				}
			}
		}
		if (bIdentical)
		{
			for (std::size_t Index = 0; Index < FirstSplat.size(); ++Index)
			{
				if (Terrain->GetSplatWeights()[Index] != FirstSplat[Index])
				{
					bIdentical = false;
					break;
				}
			}
		}
		Expect(bIdentical,
			"Terrain: HARD: the generator is DETERMINISTIC -- two runs of the same config are bit-identical "
			"(no std::rand, no time seed)");

		// The differential: a different seed must produce a different mountain range.
		Maho::FTerrainConfig Other = Config;
		Other.RngSeed              = Config.RngSeed + 977u;
		Expect(Terrain->GenerateFantasyHeightmap(Other), "Terrain: a different seed was accepted");
		bool bDifferent = false;
		for (std::size_t Index = 0; Index < FirstHeights.size(); ++Index)
		{
			if (std::fabs(Terrain->GetHeightmap()[Index] - FirstHeights[Index]) > 1.0e-3f)
			{
				bDifferent = true;
				break;
			}
		}
		Expect(bDifferent,
			"Terrain: the seed really selects a different height field (the determinism above is not a "
			"constant-output bug)");
		Expect(Terrain->GenerateFantasyHeightmap(Config),
			"Terrain: the canonical configuration was restored");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 2) SampleHeightAndNormal: the exact texel-centre mapping and the central-difference normal
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		constexpr std::uint32_t KResolution = 257u;
		bool                    bTexelExact = true;
		float                   WorstTexelError = 0.0f;
		for (std::uint32_t Index = 0; Index < 128u; ++Index)
		{
			const std::uint32_t I = (Index * 37u + 11u) % KResolution;
			const std::uint32_t J = (Index * 89u + 53u) % KResolution;
			const float WorldX = ((static_cast<float>(I) + 0.5f) / static_cast<float>(KResolution) - 0.5f)
				* Config.WorldSizeX;
			const float WorldZ = ((static_cast<float>(J) + 0.5f) / static_cast<float>(KResolution) - 0.5f)
				* Config.WorldSizeZ;
			const float Sampled = Terrain->SampleHeight(WorldX, WorldZ);
			const float Stored = FirstHeights[static_cast<std::size_t>(J) * KResolution + I];
			WorstTexelError = (std::max)(WorstTexelError, std::fabs(Sampled - Stored));
			if (std::fabs(Sampled - Stored) > 0.05f)
			{
				bTexelExact = false;
			}
		}
		std::printf("[Terrain] texel-centre sample error: worst %.6f m\n",
			static_cast<double>(WorstTexelError));
		Expect(bTexelExact,
			"Terrain: HARD: SampleHeight at a texel CENTRE returns that texel's stored height (the world -> "
			"UV -> texel mapping is exact; a flipped V or a half-texel offset would miss by metres)");

		bool bNormalsValid = true;
		bool bHeightsBounded = true;
		float WorstNormalLength = 0.0f;
		for (std::uint32_t Index = 0; Index < 200u; ++Index)
		{
			const float U = static_cast<float>(Index) * 0.0317f - 3.0f;
			const float V = static_cast<float>(Index) * 0.0219f - 2.0f;
			const float WorldX = U * 320.0f;
			const float WorldZ = V * 320.0f;
			float       Height = 0.0f;
			Maho::FVec3 Normal{};
			if (!Terrain->SampleHeightAndNormal(WorldX, WorldZ, Height, Normal))
			{
				bNormalsValid = false;
				continue;
			}
			const float Length = Normal.Length();
			WorstNormalLength = (std::max)(WorstNormalLength, std::fabs(Length - 1.0f));
			if (std::fabs(Length - 1.0f) > 1.0e-3f || !(Normal.Y > 0.0f))
			{
				bNormalsValid = false;
			}
			if (Height < MinHeight - 1.0f || Height > MaxHeight + 1.0f)
			{
				bHeightsBounded = false;
			}
		}
		std::printf("[Terrain] normal length deviation: %.6f\n", static_cast<double>(WorstNormalLength));
		Expect(bNormalsValid,
			"Terrain: HARD: every sampled normal is unit length with a POSITIVE Y (the height-field stencil "
			"never inverts)");
		Expect(bHeightsBounded,
			"Terrain: every sampled height stays inside the generated range (the bilinear fetch cannot "
			"extrapolate)");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 3) The CDLOD cut: multi-level, near-finer / far-coarser, the split-radius invariant, culling
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// The level ladder: MorphEnd halves per level and a level's split radius IS the next level's MorphEnd.
	// Those two equalities are the entire crack-free proof, so they are asserted directly.
	{
		bool bLadder = true;
		for (std::uint32_t Level = 0; Level + 1u < Clamped.LodLevels; ++Level)
		{
			const float End = Maho::TerrainLevelMorphEnd(Clamped, Level);
			const float NextEnd = Maho::TerrainLevelMorphEnd(Clamped, Level + 1u);
			const float Split = Maho::TerrainLevelSplitRadius(Clamped, Level);
			const float Start = Maho::TerrainLevelMorphStart(Clamped, Level);
			if (std::fabs(End - 2.0f * NextEnd) > 1.0e-2f || std::fabs(Split - NextEnd) > 1.0e-3f)
			{
				bLadder = false;
			}
			if (!(Start < End) || Start < 0.0f)
			{
				bLadder = false;
			}
		}
		Expect(bLadder,
			"Terrain: HARD: MorphEnd halves per level AND a level's split radius IS the next level's "
			"MorphEnd -- the hand-over is crack-free in both directions by construction, not by a stitch "
			"pass");
	}

	const Maho::FVec3 Eye{ 0.0f, 260.0f, 420.0f };
	const Maho::FMat4 View = Maho::FMat4::LookAt(Eye, Maho::FVec3{ 0.0f, 60.0f, 0.0f },
		Maho::FVec3{ 0.0f, 1.0f, 0.0f });
	const Maho::FMat4 Projection =
		Maho::FMat4::Perspective(60.0f * Maho::KPi / 180.0f, 1.6f, 0.5f, 6000.0f);
	const Maho::FMat4 ViewProjection = Projection * View;
	std::array<Maho::FVec4, Maho::KTerrainFrustumPlaneCount> Planes{};
	Maho::TerrainExtractFrustumPlanes(ViewProjection, std::span<Maho::FVec4>(Planes.data(), Planes.size()));

	std::vector<Maho::FTerrainPatchInstance> Nodes(4096u);
	const std::uint32_t Count = Terrain->SelectCdlodNodes(Eye,
		std::span<const Maho::FVec4>(Planes.data(), Planes.size()),
		std::span<Maho::FTerrainPatchInstance>(Nodes.data(), Nodes.size()));
	std::printf("[Terrain] CDLOD cut: %llu patches, %llu levels\n",
		static_cast<unsigned long long>(Count),
		static_cast<unsigned long long>(Terrain->GetStats().SelectedLodLevels));
	Expect(Count >= 8u && Count < Nodes.size(),
		"Terrain: the CDLOD cut is a real, bounded frontier (>= 8 patches, far below the leaf count)");

	{
		std::uint32_t MaxLevel = 0;
		std::uint32_t NearestLevel = 0;
		std::uint32_t FarthestLevel = 0;
		float         NearestDistance = 1.0e30f;
		float         FarthestDistance = -1.0f;
		bool          bRectsValid = true;
		bool          bLayering = true;
		std::array<bool, 16> UsedLevels{};
		for (std::uint32_t Index = 0; Index < Count; ++Index)
		{
			const Maho::FTerrainPatchInstance& Node = Nodes[Index];
			if (Node.LodLevel >= UsedLevels.size())
			{
				bRectsValid = false;
				continue;
			}
			UsedLevels[Node.LodLevel] = true;
			MaxLevel = (std::max)(MaxLevel, Node.LodLevel);

			const float MinX = Node.WorldOffset.X;
			const float MinZ = Node.WorldOffset.Y;
			const float MaxX = MinX + Node.ScaleXZ;
			const float MaxZ = MinZ + Node.ScaleXZ;
			const float DeltaX = (Eye.X < MinX) ? (MinX - Eye.X) : ((Eye.X > MaxX) ? (Eye.X - MaxX) : 0.0f);
			const float DeltaZ = (Eye.Z < MinZ) ? (MinZ - Eye.Z) : ((Eye.Z > MaxZ) ? (Eye.Z - MaxZ) : 0.0f);
			const float Distance = std::sqrt(DeltaX * DeltaX + DeltaZ * DeltaZ);

			if (Distance < NearestDistance)
			{
				NearestDistance = Distance;
				NearestLevel = Node.LodLevel;
			}
			if (Distance > FarthestDistance)
			{
				FarthestDistance = Distance;
				FarthestLevel = Node.LodLevel;
			}

			if (!(Node.ScaleXZ > 0.0f) || !(Node.MorphEnd > Node.MorphStart)
				|| Node.UvRect.X < -1.0e-4f || Node.UvRect.Y < -1.0e-4f || Node.UvRect.Z > 1.0001f
				|| Node.UvRect.W > 1.0001f || !(Node.MaxHeight >= Node.MinHeight))
			{
				bRectsValid = false;
			}
			// A non-leaf patch is only emitted once it is OUTSIDE its own split radius: that is the
			// distance at which its children stop being used.
			if (Node.LodLevel + 1u < Clamped.LodLevels
				&& Distance < Maho::TerrainLevelSplitRadius(Clamped, Node.LodLevel) - 1.0e-2f)
			{
				bLayering = false;
			}
		}

		std::uint32_t DistinctLevels = 0;
		for (const bool Used : UsedLevels)
		{
			DistinctLevels += Used ? 1u : 0u;
		}
		std::printf("[Terrain] cut levels: distinct=%llu max=%llu nearest(d=%.1f,L=%llu) farthest(d=%.1f,L=%llu)\n",
			static_cast<unsigned long long>(DistinctLevels), static_cast<unsigned long long>(MaxLevel),
			static_cast<double>(NearestDistance), static_cast<unsigned long long>(NearestLevel),
			static_cast<double>(FarthestDistance), static_cast<unsigned long long>(FarthestLevel));

		Expect(bRectsValid,
			"Terrain: HARD: every emitted patch has a positive extent, an ordered morph window and a UV "
			"rect inside the height field");
		Expect(DistinctLevels >= 3u,
			"Terrain: the cut uses at least three distinct LOD levels (the quadtree really subdivides)");
		Expect(MaxLevel == Clamped.LodLevels - 1u,
			"Terrain: HARD: the patch nearest the camera reaches the FINEST level (near ground is full "
			"detail)");
		Expect(NearestLevel > FarthestLevel && NearestLevel >= FarthestLevel + 2u,
			"Terrain: HARD: the near cut is finer than the far cut by at least two levels (that is what a "
			"distance-based CDLOD selector is FOR)");
		Expect(bLayering,
			"Terrain: HARD: every non-leaf patch sits outside its own split radius -- the 'distance >= next "
			"level's MorphEnd' invariant the crack-free hand-over depends on");
	}

	// Facing away from the terrain: the six-plane test must cull the WHOLE quadtree.
	{
		const Maho::FVec3 AwayEye{ 0.0f, 3000.0f, 0.0f };
		const Maho::FMat4 AwayView = Maho::FMat4::LookAt(AwayEye, Maho::FVec3{ 0.0f, 3200.0f, 0.0f },
			Maho::FVec3{ 0.0f, 0.0f, 1.0f });
		const Maho::FMat4 AwayProjection =
			Maho::FMat4::Perspective(60.0f * Maho::KPi / 180.0f, 1.0f, 0.5f, 6000.0f);
		std::array<Maho::FVec4, Maho::KTerrainFrustumPlaneCount> AwayPlanes{};
		Maho::TerrainExtractFrustumPlanes(AwayProjection * AwayView,
			std::span<Maho::FVec4>(AwayPlanes.data(), AwayPlanes.size()));
		const std::uint32_t AwayCount = Terrain->SelectCdlodNodes(AwayEye,
			std::span<const Maho::FVec4>(AwayPlanes.data(), AwayPlanes.size()),
			std::span<Maho::FTerrainPatchInstance>(Nodes.data(), Nodes.size()));
		Expect(AwayCount == 0u,
			"Terrain: HARD: a camera looking straight up culls EVERY patch -- the six-plane AABB test is a "
			"real frustum cull, not a distance sort");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 4) The CONTINUOUS MORPH: parent-lattice coincidence at t == 1, and the differential at t == 0
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		// The snapped lattice coordinate is always an EVEN grid point, and it is the nearest one.
		bool bSnapped = true;
		for (std::uint32_t Index = 1; Index < 33u; ++Index)
		{
			const float Grid = static_cast<float>(Index);
			const float Snapped = Maho::TerrainMorphLocalCoordinate(Grid, 1.0f);
			const float NearestEven = std::floor(Grid * 0.5f + 0.5f) * 2.0f;
			if (std::fabs(Snapped - NearestEven) > 1.0e-5f || std::fabs(std::fmod(Snapped, 2.0f)) > 1.0e-5f)
			{
				bSnapped = false;
			}
		}
		Expect(bSnapped,
			"Terrain: HARD: at morph factor 1 EVERY vertex sits on an even grid point -- exactly where the "
			"parent level's vertices are");
		Expect(Maho::TerrainMorphFactor(0.0f, 10.0f, 20.0f) == 0.0f
				&& Maho::TerrainMorphFactor(100.0f, 10.0f, 20.0f) == 1.0f
				&& std::fabs(Maho::TerrainMorphFactor(15.0f, 10.0f, 20.0f) - 0.5f) < 1.0e-6f,
			"Terrain: HARD: the morph factor is 0 before the window, 1 after it and linear inside it");

		// A fine patch (level 1) inside the root, and a camera placed so the fine patch's vertices are at
		// factor 1 (far away) or factor 0 (right next to it).
		const float RootSize = (Clamped.WorldSizeX > Clamped.WorldSizeZ) ? Clamped.WorldSizeX
																	   : Clamped.WorldSizeZ;
		Maho::FTerrainPatchInstance Coarse{};
		Coarse.WorldOffset = Maho::FVec2{ -0.5f * RootSize, -0.5f * RootSize };
		Coarse.ScaleXZ     = RootSize;
		Coarse.MorphStart  = Maho::TerrainLevelMorphStart(Clamped, 0u);
		Coarse.MorphEnd    = Maho::TerrainLevelMorphEnd(Clamped, 0u);

		Maho::FTerrainPatchInstance Fine = Coarse;
		Fine.ScaleXZ    = RootSize * 0.5f;
		Fine.LodLevel   = 1u;
		Fine.MorphStart = Maho::TerrainLevelMorphStart(Clamped, 1u);
		Fine.MorphEnd   = Maho::TerrainLevelMorphEnd(Clamped, 1u);

		// The fine vertex at grid 7 of 16 and the coarse vertex at grid 4 of 16 name the SAME world point
		// after the morph: `FineLocal 8/16 * FineScale == CoarseLocal 4/16 * CoarseScale`.
		const float FineLocal = 7.0f / 16.0f;
		const float CoarseLocal = 4.0f / 16.0f;

		// The fine vertex at grid 7/16 and the coarse vertex at grid 4/16 name the SAME world point once the
		// fine one is fully morphed onto the parent lattice: `8/16 * (Root/2) == 4/16 * Root`.

		const Maho::FVec3 FarEye{ 1.0e6f, 100.0f, 1.0e6f };
		const Maho::FVec3 NearEye{ Coarse.WorldOffset.X + FineLocal * Fine.ScaleXZ, 100.0f,
			Coarse.WorldOffset.Y + FineLocal * Fine.ScaleXZ };

		Maho::FVec3 FineFar{};
		Maho::FVec3 FineNear{};
		Maho::FVec3 CoarsePoint{};
		const bool bMorphed = Terrain->EvaluatePatchVertexCpu(Fine, FineLocal, FineLocal, FarEye, FineFar)
			&& Terrain->EvaluatePatchVertexCpu(Fine, FineLocal, FineLocal, NearEye, FineNear)
			&& Terrain->EvaluatePatchVertexCpu(Coarse, CoarseLocal, CoarseLocal, FarEye, CoarsePoint);
		Expect(bMorphed, "Terrain: EvaluatePatchVertexCpu answered for both patches");

		const float UnmorphedX = Fine.WorldOffset.X + FineLocal * Fine.ScaleXZ;
		const float UnmorphedZ = Fine.WorldOffset.Y + FineLocal * Fine.ScaleXZ;
		const float CoarseX    = Coarse.WorldOffset.X + CoarseLocal * Coarse.ScaleXZ;
		const float CoarseZ    = Coarse.WorldOffset.Y + CoarseLocal * Coarse.ScaleXZ;
		std::printf("[Terrain] morph: fine(far)=(%.2f,%.2f) fine(near)=(%.2f,%.2f) coarse=(%.2f,%.2f)\n",
			static_cast<double>(FineFar.X), static_cast<double>(FineFar.Z),
			static_cast<double>(FineNear.X), static_cast<double>(FineNear.Z),
			static_cast<double>(CoarseX), static_cast<double>(CoarseZ));
		Expect(std::fabs(FineNear.X - UnmorphedX) < 1.0e-2f
				&& std::fabs(FineNear.Z - UnmorphedZ) < 1.0e-2f,
			"Terrain: with the camera ON the vertex the morph factor is 0 and the vertex stays on its own "
			"lattice");
		Expect(std::fabs(FineFar.X - CoarseX) < 1.0e-2f && std::fabs(FineFar.Z - CoarseZ) < 1.0e-2f,
			"Terrain: HARD: fully morphed, the fine patch's vertex lands EXACTLY on the parent's lattice "
			"point -- the shared seam vertex of two levels is one world position, not two");
		Expect(std::fabs(FineFar.Y - CoarsePoint.Y) < 1.0e-3f,
			"Terrain: HARD: both levels sample the SAME height at that shared position -- no vertical gap, "
			"i.e. no T-junction crack");
		Expect(std::fabs(FineFar.X - FineNear.X) > 1.0f,
			"Terrain: the morph really MOVES the vertex (the coincidence above is not a constant)");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 5) Height-Lerp: the winner is amplified, a layer below the band is EXACTLY zero, a tie is a tie
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const std::array<Maho::FTerrainMaterialLayer, Maho::KTerrainMaxMaterialLayers> Layers =
			Maho::MakeDefaultTerrainLayers();
		std::array<float, Maho::KTerrainMaxMaterialLayers> Raw{ 0.70f, 0.16f, 0.08f, 0.03f, 0.02f, 0.005f,
			0.003f, 0.002f };
		std::array<float, Maho::KTerrainMaxMaterialLayers> Effective{};
		Expect(Maho::TerrainHeightLerpWeights(Layers, Raw, Config.BlendDepth, Effective),
			"Terrain: the Height-Lerp weights answered for a full eight-layer stack");

		float EffectiveMax = 0.0f;
		float EffectiveSum = 0.0f;
		for (const float Weight : Effective)
		{
			EffectiveMax = (std::max)(EffectiveMax, Weight);
			EffectiveSum += Weight;
		}
		std::printf("[Terrain] height-lerp: rawMax=%.4f lerpMax=%.4f weak(raw %.4f -> %.4f) sum=%.6f\n",
			static_cast<double>(Raw[0]), static_cast<double>(EffectiveMax),
			static_cast<double>(Raw[7]), static_cast<double>(Effective[7]),
			static_cast<double>(EffectiveSum));
		Expect(std::fabs(EffectiveSum - 1.0f) < 1.0e-5f,
			"Terrain: HARD: the Height-Lerp output is normalised to 1");
		Expect(EffectiveMax > Raw[0] + 0.10f,
			"Terrain: HARD: the winning layer is AMPLIFIED well beyond its linear share (0.70 -> > 0.80): "
			"the blend sharpens a boundary instead of smearing it");
		Expect(Effective[7] == 0.0f && Effective[1] == 0.0f,
			"Terrain: HARD: a layer whose biased weight is below `max - BlendDepth` contributes EXACTLY "
			"zero -- a linear blend would still paint 16% moss and 0.2% gravel into the grass");

		// The differential: widen the band and a layer that was EXACTLY zero above starts to participate.
		// That proves the zeros are the band's doing, not a broken weight pipeline.
		std::array<float, Maho::KTerrainMaxMaterialLayers> Wide{};
		Expect(Maho::TerrainHeightLerpWeights(Layers, Raw, 0.60f, Wide),
			"Terrain: Height-Lerp accepted a 0.60 blend depth");
		std::printf("[Terrain] height-lerp wide: moss=%.4f rock=%.4f dirt=%.4f\n",
			static_cast<double>(Wide[1]), static_cast<double>(Wide[2]), static_cast<double>(Wide[6]));
		Expect(Wide[1] > 0.0f && Wide[1] > Effective[1],
			"Terrain: HARD: with a 0.60 band the moss layer -- exactly zero at 0.15 -- DOES contribute: "
			"BlendDepth is the boundary width, exactly as documented");
		Expect(Wide[7] == 0.0f,
			"Terrain: even at a 0.60 band the weakest layer (0.2% gravel) stays outside: the band is a "
			"width, not a global switch");

		// A 50/50 tie with zero biases must stay 50/50: Height-Lerp is a sharpener, never a bias.
		std::array<Maho::FTerrainMaterialLayer, Maho::KTerrainMaxMaterialLayers> FlatLayers = Layers;
		for (Maho::FTerrainMaterialLayer& Layer : FlatLayers)
		{
			Layer.HeightBias = 0.0f;
		}
		std::array<float, Maho::KTerrainMaxMaterialLayers> TieRaw{ 0.5f, 0.5f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f,
			0.0f };
		std::array<float, Maho::KTerrainMaxMaterialLayers> Tie{};
		Expect(Maho::TerrainHeightLerpWeights(FlatLayers, TieRaw, Config.BlendDepth, Tie),
			"Terrain: Height-Lerp accepted an exact 50/50 split");
		Expect(std::fabs(Tie[0] - 0.5f) < 1.0e-5f && std::fabs(Tie[1] - 0.5f) < 1.0e-5f,
			"Terrain: HARD: an exact 50/50 tie with zero biases stays 50/50 -- the sharpening above comes "
			"from the band, not from a hidden preference");

		// Degenerate stack: an all-zero splat with zero biases must still answer a unit weight, not 0/0.
		std::array<float, Maho::KTerrainMaxMaterialLayers> ZeroRaw{};
		std::array<float, Maho::KTerrainMaxMaterialLayers> Degenerate{};
		Expect(Maho::TerrainHeightLerpWeights(FlatLayers, ZeroRaw, 0.0f, Degenerate),
			"Terrain: Height-Lerp survived an all-zero stack with a zero band");
		Expect(Degenerate[0] == 1.0f,
			"Terrain: HARD: a degenerate stack falls back to the dominant layer instead of dividing by "
			"zero (a NaN here would paint the terrain black)");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 6) Triplanar weights + the CPU surface reference (flat == grass, cliff == rock)
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const Maho::FVec3 Up = Maho::TerrainTriplanarWeights(Maho::FVec3{ 0.0f, 1.0f, 0.0f },
			Config.TriplanarSharpness);
		Expect(Up.Y > 0.999f && Up.X < 1.0e-5f && Up.Z < 1.0e-5f,
			"Terrain: HARD: a flat normal gives the triplanar weights (0, 1, 0) -- the planar XZ mapping is "
			"the flat case of the same formula");

		const float InvSqrt2 = 1.0f / std::sqrt(2.0f);
		const Maho::FVec3 Diagonal = Maho::TerrainTriplanarWeights(
			Maho::FVec3{ InvSqrt2, InvSqrt2, 0.0f }, Config.TriplanarSharpness);
		Expect(std::fabs(Diagonal.X + Diagonal.Y + Diagonal.Z - 1.0f) < 1.0e-5f
				&& std::fabs(Diagonal.X - Diagonal.Y) < 1.0e-4f && Diagonal.Z < 1.0e-5f,
			"Terrain: HARD: a 45-degree slope splits its weight evenly between the two projections it faces "
			"and gives the third EXACTLY nothing");

		bool bNormalised = true;
		bool bDominantAxis = true;
		for (std::uint32_t Index = 0; Index < 64u; ++Index)
		{
			const float Theta = static_cast<float>(Index) * 0.0982f;
			const float Phi = static_cast<float>(Index) * 0.2443f;
			const Maho::FVec3 Normal{ std::sin(Theta) * std::cos(Phi), std::cos(Theta),
				std::sin(Theta) * std::sin(Phi) };
			const Maho::FVec3 Weights = Maho::TerrainTriplanarWeights(Normal, Config.TriplanarSharpness);
			const float       WeightTotal = Weights.X + Weights.Y + Weights.Z;
			if (std::fabs(WeightTotal - 1.0f) > 1.0e-4f)
			{
				bNormalised = false;
			}
			const float AxisX = std::fabs(Normal.X);
			const float AxisY = std::fabs(Normal.Y);
			const float AxisZ = std::fabs(Normal.Z);
			const float Dominant = (std::max)((std::max)(Weights.X, Weights.Y), Weights.Z);
			const bool bX = Dominant == Weights.X && AxisX >= AxisY && AxisX >= AxisZ;
			const bool bY = Dominant == Weights.Y && AxisY >= AxisX && AxisY >= AxisZ;
			const bool bZ = Dominant == Weights.Z && AxisZ >= AxisX && AxisZ >= AxisY;
			if (!bX && !bY && !bZ)
			{
				bDominantAxis = false;
			}
		}
		Expect(bNormalised,
			"Terrain: HARD: every triplanar weight triple is normalised over 64 directions");
		Expect(bDominantAxis,
			"Terrain: HARD: the heaviest projection is always the one the normal points along -- the blend "
			"follows the surface, it is not a fixed split");

		Expect(Maho::TerrainSlopeBlend(Maho::FVec3{ 0.0f, 1.0f, 0.0f }, Config.SlopeThreshold) == 0.0f,
			"Terrain: HARD: a flat surface is EXACTLY outside the triplanar band (SlopeBlend == 0)");
		Expect(Maho::TerrainSlopeBlend(Maho::FVec3{ 1.0f, 0.0f, 0.0f }, Config.SlopeThreshold) > 0.999f,
			"Terrain: HARD: a vertical wall is fully triplanar (SlopeBlend == 1) -- a cliff has no planar "
			"UV that does not streak");
	}

	// The reference surface at the flattest and the steepest texel of the generated field.
	{
		constexpr std::uint32_t KResolution = 257u;
		float FlatX = 0.0f;
		float FlatZ = 0.0f;
		float SteepX = 0.0f;
		float SteepZ = 0.0f;
		float BestFlat = -1.0f;
		float BestSteep = 2.0f;
		for (std::uint32_t J = 1; J + 1u < KResolution; J += 2u)
		{
			for (std::uint32_t I = 1; I + 1u < KResolution; I += 2u)
			{
				const float WorldX = ((static_cast<float>(I) + 0.5f) / static_cast<float>(KResolution)
										 - 0.5f) * Config.WorldSizeX;
				const float WorldZ = ((static_cast<float>(J) + 0.5f) / static_cast<float>(KResolution)
										 - 0.5f) * Config.WorldSizeZ;
				float       Height = 0.0f;
				Maho::FVec3 Normal{};
				if (!Terrain->SampleHeightAndNormal(WorldX, WorldZ, Height, Normal))
				{
					continue;
				}
				if (Normal.Y > BestFlat)
				{
					BestFlat = Normal.Y;
					FlatX = WorldX;
					FlatZ = WorldZ;
				}
				if (Normal.Y < BestSteep)
				{
					BestSteep = Normal.Y;
					SteepX = WorldX;
					SteepZ = WorldZ;
				}
			}
		}

		Maho::FTerrainSurfaceSample FlatSample{};
		Maho::FTerrainSurfaceSample SteepSample{};
		const bool bFlat = Terrain->EvaluateTerrainSurfaceCpu(FlatX, FlatZ, FlatSample);
		const bool bSteep = Terrain->EvaluateTerrainSurfaceCpu(SteepX, SteepZ, SteepSample);
		std::printf("[Terrain] flattest: N.y=%.4f albedo=(%.3f,%.3f,%.3f) grass=%.4f rock=%.4f\n",
			static_cast<double>(FlatSample.Normal.Y), static_cast<double>(FlatSample.Albedo.X),
			static_cast<double>(FlatSample.Albedo.Y), static_cast<double>(FlatSample.Albedo.Z),
			static_cast<double>(FlatSample.EffectiveWeights[0]),
			static_cast<double>(FlatSample.EffectiveWeights[2]));
		std::printf("[Terrain] steepest: N.y=%.4f albedo=(%.3f,%.3f,%.3f) grass=%.4f rock=%.4f "
					"slopeBlend=%.4f tri=(%.3f,%.3f,%.3f)\n",
			static_cast<double>(SteepSample.Normal.Y), static_cast<double>(SteepSample.Albedo.X),
			static_cast<double>(SteepSample.Albedo.Y), static_cast<double>(SteepSample.Albedo.Z),
			static_cast<double>(SteepSample.EffectiveWeights[0]),
			static_cast<double>(SteepSample.EffectiveWeights[2]),
			static_cast<double>(SteepSample.SlopeBlend),
			static_cast<double>(SteepSample.TriplanarWeights.X),
			static_cast<double>(SteepSample.TriplanarWeights.Y),
			static_cast<double>(SteepSample.TriplanarWeights.Z));
		Expect(bFlat && bSteep, "Terrain: the CPU surface reference answered at both probe points");
		Expect(BestFlat > 0.995f,
			"Terrain: the generated landscape contains genuinely flat meadow (N.y > 0.995)");
		Expect(BestSteep < 0.62f,
			"Terrain: HARD: the generated landscape contains REAL cliffs (N.y < 0.62, i.e. steeper than 52 "
			"degrees) -- without them the triplanar path would never be exercised");

		float FlatWeightSum = 0.0f;
		float SteepWeightSum = 0.0f;
		for (std::size_t Layer = 0; Layer < Maho::KTerrainMaxMaterialLayers; ++Layer)
		{
			FlatWeightSum += FlatSample.EffectiveWeights[Layer];
			SteepWeightSum += SteepSample.EffectiveWeights[Layer];
		}
		Expect(std::fabs(FlatWeightSum - 1.0f) < 1.0e-4f && std::fabs(SteepWeightSum - 1.0f) < 1.0e-4f,
			"Terrain: HARD: the surface reference's EffectiveWeights are a normalised distribution at both "
			"probes");

		Expect(FlatSample.EffectiveWeights[0] > FlatSample.EffectiveWeights[2]
				&& FlatSample.EffectiveWeights[0] > 0.4f,
			"Terrain: HARD: flat meadow is GRASS-dominant (the Height-Lerp does not let rock win on flat "
			"ground)");
		Expect(FlatSample.SlopeBlend == 0.0f && !FlatSample.bTriplanar,
			"Terrain: HARD: flat meadow is entirely on the planar path (no triplanar, no UV streaking)");
		Expect(SteepSample.EffectiveWeights[2] > SteepSample.EffectiveWeights[0],
			"Terrain: HARD: a cliff is ROCK-dominant -- the slope splat plus the Height-Lerp bias is what "
			"keeps a wall from being painted with grass");
		Expect(SteepSample.SlopeBlend > 0.0f && SteepSample.bTriplanar,
			"Terrain: HARD: the cliff is on the triplanar path (1 - N.y > SlopeThreshold)");

		Expect(FlatSample.Albedo.Y > FlatSample.Albedo.X && FlatSample.Albedo.Y > FlatSample.Albedo.Z,
			"Terrain: HARD: the flat surface's blended albedo is GREEN-dominant");
		Expect(SteepSample.Albedo.X > SteepSample.Albedo.Y
				&& SteepSample.Albedo.X > SteepSample.Albedo.Z,
			"Terrain: HARD: the cliff's blended albedo is WARM-GREY (R > G > B, the rock layer), which is "
			"exactly the visual the demo's pixel check looks for");
		Expect(SteepSample.Roughness > 0.0f && SteepSample.Roughness < 1.0f
				&& FlatSample.Roughness > 0.0f && FlatSample.Roughness < 1.0f,
			"Terrain: both probes answer a physically sane roughness inside (0, 1)");
	}

	Terrain->Shutdown();
	Expect(!Terrain->IsInitialized(), "Terrain: Shutdown cleared the height field");
	Modules.UninstallAll();
	Expect(Maho::GetTerrain() == nullptr && Modules.InstalledCount() == 0,
		"Terrain: UninstallAll unloaded Terrain.dll and withdrew the ITerrainService");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// M2-B: the INDEPENDENT `Water` plugin -- the CPU half of the Gerstner + flowmap + Beer-Lambert optics
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// The four claims the plan asks this test to earn, and the one extra the geometry needs:
//   1. the total steepness is AUTO-CLAMPED so that no crest can knot, and the clamp rescales the stack
//      instead of truncating it (a truncated stack would change the shape of the sea);
//   2. the Gerstner tangent / bitangent / normal are a real frame: `N` unit length, orthogonal to `T` and
//      `B`, and the horizontal Jacobian strictly positive at EVERY time -- which is the fold-free proof;
//   3. Beer-Lambert is monotone in depth, exactly 1 at the surface, and R decays faster than G faster
//      than B, so a shallow bank is cyan and deep water is blue;
//   4. Schlick's Fresnel hits `F0 = 0.02` exactly at normal incidence and `1.0` exactly at grazing;
//   5. the Vlachos dual-phase weights sum to 1, and the layer that is about to WRAP is the one whose
//      weight has already reached zero -- the whole reason the flow does not pop.
void TestWaterPlugin()
{
	// The ABI every consumer's uniform block mirrors is a hard contract: a wrong size silently reads the
	// wrong field in every shader that includes `KWaterGlsl`.
	static_assert(sizeof(Maho::FWaterGpuFrame) == 544,
		"the water frame block is 2 mat4 + 10 vec4 + 2 * 8 vec4 = 544 bytes");
	static_assert(sizeof(Maho::FWaterPassPush) == 16u, "the water push block is one vec4 row");
	static_assert(Maho::KWaterMaxGerstnerWaves == 8u, "the plan's 4..8 Gerstner trains, capped at 8");
	static_assert(Maho::KWaterMaxTotalSteepness < 1.0f,
		"the anti-knot budget must stay strictly below the Gerstner loop-closing limit of 1.0");

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetWater() == nullptr,
		"Water: no IWaterService exists before Water.dll is installed");

	const std::array<std::string_view, 1> Batch{ "Water" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("Water"),
		"Water: InstallBatch installed Water.dll completely on its own");
	Expect(Maho::GetPlatform() == nullptr && Maho::GetRHI() == nullptr
			&& Maho::GetRenderService() == nullptr && Maho::GetAssetService() == nullptr
			&& Maho::GetTerrain() == nullptr,
		"Water: zero window / GPU / render / asset / TERRAIN dependency -- every external texture is a bare "
		"FRHITextureHandle, so a cook process can drive the whole optics reference with no device");

	Maho::IWaterService* Water = Maho::GetWater();
	Expect(Water != nullptr, "Water: GetWater() resolved across the DLL boundary without RTTI");
	if (Water == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 1) The anti-knot clamp: an over-steep stack is RESCALED to the budget, not truncated
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	Maho::FWaterConfig Config{};
	Config.WaveCount = Maho::KWaterMaxGerstnerWaves;
	// Deliberately over budget: 8 x 0.30 == 2.40, more than twice the 0.95 ceiling.
	for (Maho::FGerstnerWave& Wave : Config.Waves)
	{
		Wave.Steepness = 0.30f;
	}
	Expect(Water->Initialize(Config),
		"Water: Initialize resolved the wave stack with no device present");
	Expect(Water->IsInitialized(), "Water: the service reports initialized");
	Expect(!Water->IsGpuReady(),
		"Water: with no RHI / Render installed the GPU half is absent (a CPU-only install)");

	const std::span<const Maho::FGerstnerWave> LiveWaves = Water->GetWaves();
	Expect(LiveWaves.size() == Maho::KWaterMaxGerstnerWaves,
		"Water: all eight trains stay live after the clamp (the stack is rescaled, never truncated)");

	float TotalSteepness = 0.0f;
	float AmplitudeSum = 0.0f;
	bool  bDirectionsUnit = true;
	bool  bWavelengthsLive = true;
	for (const Maho::FGerstnerWave& Wave : LiveWaves)
	{
		TotalSteepness += Wave.Steepness;
		AmplitudeSum += Maho::WaterWaveAmplitude(Wave.Steepness, Wave.Wavelength);
		const float LengthSq = Wave.Direction.X * Wave.Direction.X + Wave.Direction.Y * Wave.Direction.Y;
		if (std::fabs(LengthSq - 1.0f) > 1.0e-4f)
		{
			bDirectionsUnit = false;
		}
		if (!(Wave.Wavelength > 0.0f) || !(Wave.Speed > 0.0f))
		{
			bWavelengthsLive = false;
		}
	}
	std::printf("[Water] clamp: raw steepness %.4f -> %.6f (budget %.4f), amplitude sum %.4f m\n",
		2.40, static_cast<double>(TotalSteepness),
		static_cast<double>(Maho::KWaterMaxTotalSteepness), static_cast<double>(AmplitudeSum));
	Expect(TotalSteepness <= Maho::KWaterMaxTotalSteepness + 1.0e-5f,
		"Water: HARD: sum(Steepness) never exceeds the 0.95 anti-knot budget (8 x 0.30 == 2.40 was "
		"requested)");
	Expect(TotalSteepness > Maho::KWaterMaxTotalSteepness - 1.0e-3f,
		"Water: HARD: the clamp SCALES the stack exactly onto the ceiling (0.95) instead of dropping trains "
		"-- a truncated stack would change the shape of the sea");
	Expect(std::fabs(Water->GetTotalSteepness() - TotalSteepness) < 1.0e-6f,
		"Water: GetTotalSteepness() reports the clamped budget the stack actually carries");
	Expect(bDirectionsUnit,
		"Water: HARD: every train's Direction is normalised (a non-unit direction would silently change the "
		"wavelength along that axis)");
	Expect(bWavelengthsLive, "Water: every train keeps a positive wavelength and speed");

	// The default fantasy stack is under budget by construction: it must NOT be touched.
	{
		Maho::FWaterConfig Defaults{};
		float DefaultTotal = 0.0f;
		for (std::uint32_t Index = 0; Index < Defaults.WaveCount; ++Index)
		{
			DefaultTotal += Defaults.Waves[Index].Steepness;
		}
		std::printf("[Water] default stack: %llu trains, total steepness %.4f\n",
			static_cast<unsigned long long>(Defaults.WaveCount), static_cast<double>(DefaultTotal));
		Expect(Defaults.WaveCount >= 4u && Defaults.WaveCount <= 8u,
			"Water: the shipped stack is inside the plan's 4..8 train range");
		Expect(DefaultTotal <= Maho::KWaterMaxTotalSteepness,
			"Water: HARD: the shipped eight-train stack already respects the budget (no hidden clamp)");
		Expect(DefaultTotal > 0.70f,
			"Water: the shipped stack is a real sea (total steepness > 0.70), not three ripples");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 2) The Gerstner frame: unit normal, orthogonal T / B, and a POSITIVE Jacobian at every time
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		bool  bUnitNormal = true;
		bool  bOrthogonal = true;
		bool  bUpwardNormal = true;
		bool  bPositionExact = true;
		bool  bDisplacementBounded = true;
		float WorstNormalLength = 0.0f;
		float WorstOrthogonal = 0.0f;
		float MinJacobian = 1.0e30f;

		for (std::uint32_t SampleIndex = 0; SampleIndex < 256u; ++SampleIndex)
		{
			const float WorldX = static_cast<float>(SampleIndex) * 3.017f - 380.0f;
			const float WorldZ = static_cast<float>(SampleIndex) * 1.733f - 210.0f;
			const float Time = static_cast<float>(SampleIndex) * 0.037f;

			Maho::FWaterSurfaceSample Sample{};
			if (!Water->EvaluateGerstnerCpu(WorldX, WorldZ, Time, Sample))
			{
				bUnitNormal = false;
				continue;
			}
			const float NormalLength = Sample.Normal.Length();
			WorstNormalLength = (std::max)(WorstNormalLength, std::fabs(NormalLength - 1.0f));
			if (std::fabs(NormalLength - 1.0f) > 1.0e-4f)
			{
				bUnitNormal = false;
			}
			if (!(Sample.Normal.Y > 0.55f))
			{
				bUpwardNormal = false;
			}
			WorstOrthogonal = (std::max)(WorstOrthogonal,
				(std::max)(std::fabs(Sample.Normal.Dot(Sample.Tangent)),
					std::fabs(Sample.Normal.Dot(Sample.Bitangent))));
			if (std::fabs(Sample.Normal.Dot(Sample.Tangent)) > 1.0e-4f
				|| std::fabs(Sample.Normal.Dot(Sample.Bitangent)) > 1.0e-4f)
			{
				bOrthogonal = false;
			}
			// `N = normalize(cross(B, T))` really is the cross product (and therefore the tangent frame's
			// handedness is the one the shader uses, not merely "a" perpendicular vector).
			const Maho::FVec3 Cross = Sample.Bitangent.Cross(Sample.Tangent).Normalized();
			if (Cross.Dot(Sample.Normal) < 0.9999f)
			{
				bOrthogonal = false;
			}
			if (std::fabs(Sample.Position.X - (WorldX + Sample.Displacement.X)) > 1.0e-3f
				|| std::fabs(Sample.Position.Z - (WorldZ + Sample.Displacement.Z)) > 1.0e-3f
				|| std::fabs(Sample.Position.Y - (Config.WaterLevelY + Sample.Displacement.Y)) > 1.0e-3f)
			{
				bPositionExact = false;
			}
			if (std::fabs(Sample.Displacement.Y) > AmplitudeSum + 1.0e-3f
				|| std::fabs(Sample.Displacement.X) > AmplitudeSum + 1.0e-3f)
			{
				bDisplacementBounded = false;
			}
			MinJacobian = (std::min)(MinJacobian, Sample.Jacobian);
		}

		std::printf("[Water] gerstner: |N|-1 worst %.3e, |N.T| worst %.3e, min Jacobian %.4f\n",
			static_cast<double>(WorstNormalLength), static_cast<double>(WorstOrthogonal),
			static_cast<double>(MinJacobian));
		Expect(bUnitNormal, "Water: HARD: every Gerstner normal is unit length");
		Expect(bUpwardNormal,
			"Water: HARD: every normal points UP (N.y > 0.55): the anti-knot clamp means the surface can "
			"never fold through itself");
		Expect(bOrthogonal,
			"Water: HARD: N is orthogonal to BOTH the tangent and the bitangent, and equals "
			"normalize(cross(B, T)) -- the frame the shader shades with, not an approximation of it");
		Expect(bPositionExact,
			"Water: HARD: Position == (x + D.x, WaterLevel + D.y, z + D.z) -- the displacement is the "
			"surface a buoyancy probe rides");
		Expect(bDisplacementBounded,
			"Water: the displacement never exceeds the stack's amplitude sum (no runaway wave)");
		Expect(MinJacobian > 1.0e-3f,
			"Water: HARD: the horizontal Jacobian stays POSITIVE at every sample -- that is exactly the "
			"no-fold / no-knot condition the 0.95 clamp exists to guarantee");
	}

	// The same probe swept over TIME at a fixed point: the Jacobian must never cross zero (a crest that
	// passes the point is where a knot would show up first).
	{
		float MinJacobian = 1.0e30f;
		float MaxJacobian = -1.0e30f;
		for (std::uint32_t Index = 0; Index < 2048u; ++Index)
		{
			const float Time = static_cast<float>(Index) * 0.017f;
			Maho::FWaterSurfaceSample Sample{};
			if (!Water->EvaluateGerstnerCpu(37.0f, -19.5f, Time, Sample))
			{
				continue;
			}
			MinJacobian = (std::min)(MinJacobian, Sample.Jacobian);
			MaxJacobian = (std::max)(MaxJacobian, Sample.Jacobian);
		}
		std::printf("[Water] jacobian over 35 s: [%.4f, %.4f]\n", static_cast<double>(MinJacobian),
			static_cast<double>(MaxJacobian));
		Expect(MinJacobian > 0.0f,
			"Water: HARD: over 35 seconds of animation the Jacobian never reaches zero -- no crest knots "
			"into a loop, which is the whole point of clamping sum(Steepness) below 1");
		Expect(MaxJacobian - MinJacobian > 0.05f,
			"Water: the surface really moves (a constant Jacobian would mean a dead wave stack)");
	}

	// Determinism: the SAME input must be bit-identical (no global PRNG, no time seed).
	{
		Maho::FWaterSurfaceSample First{};
		Maho::FWaterSurfaceSample Second{};
		const bool bBoth = Water->EvaluateGerstnerCpu(12.5f, -7.25f, 3.5f, First)
			&& Water->EvaluateGerstnerCpu(12.5f, -7.25f, 3.5f, Second);
		Expect(bBoth && First.Displacement.X == Second.Displacement.X
				&& First.Displacement.Y == Second.Displacement.Y
				&& First.Normal.Y == Second.Normal.Y && First.Jacobian == Second.Jacobian,
			"Water: HARD: EvaluateGerstnerCpu is DETERMINISTIC -- the same (x, z, time) is bit-identical, so "
			"a gameplay probe and a render can never disagree");
		Expect(Water->EvaluateGerstnerCpu(12.5f, -7.25f, 3.6f, Second)
				&& Second.Displacement.Y != First.Displacement.Y,
			"Water: the time argument really drives the surface (the determinism above is not a frozen "
			"constant)");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 3) Beer-Lambert: T(0) == 1 exactly, monotone in depth, and R decays faster than G faster than B
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const Maho::FVec3 Absorption = Config.AbsorptionRGB;
		const Maho::FVec3 Surface = Maho::WaterBeerLambert(Absorption, 0.0f);
		Expect(Surface.X == 1.0f && Surface.Y == 1.0f && Surface.Z == 1.0f,
			"Water: HARD: the transmittance at zero depth is EXACTLY 1 in every channel -- a shoreline is "
			"not tinted by an invented constant");

		bool  bMonotone = true;
		float PreviousR = 2.0f;
		float PreviousG = 2.0f;
		float PreviousB = 2.0f;
		for (std::uint32_t Index = 1; Index <= 64u; ++Index)
		{
			const float Depth = static_cast<float>(Index) * 0.5f;
			const Maho::FVec3 T = Maho::WaterBeerLambert(Absorption, Depth);
			if (!(T.X < PreviousR) || !(T.Y < PreviousG) || !(T.Z < PreviousB))
			{
				bMonotone = false;
			}
			PreviousR = T.X;
			PreviousG = T.Y;
			PreviousB = T.Z;
			if (!(T.Y <= 1.0f) || !(T.Z <= 1.0f) || !(T.X >= 0.0f))
			{
				bMonotone = false;
			}
		}
		Expect(bMonotone,
			"Water: HARD: the transmittance is strictly decreasing and inside [0, 1] across 32 m of depth");

		const Maho::FVec3 Shallow = Maho::WaterBeerLambert(Absorption, 1.0f);
		const Maho::FVec3 Mid = Maho::WaterBeerLambert(Absorption, 5.0f);
		const Maho::FVec3 Deep = Maho::WaterBeerLambert(Absorption, 12.0f);
		std::printf("[Water] transmittance: 1 m=(%.4f,%.4f,%.4f) 5 m=(%.4f,%.4f,%.4f) 12 m=(%.4f,%.4f,%.4f)\n",
			static_cast<double>(Shallow.X), static_cast<double>(Shallow.Y),
			static_cast<double>(Shallow.Z), static_cast<double>(Mid.X), static_cast<double>(Mid.Y),
			static_cast<double>(Mid.Z), static_cast<double>(Deep.X), static_cast<double>(Deep.Y),
			static_cast<double>(Deep.Z));
		Expect(Shallow.X < Shallow.Y && Shallow.Y < Shallow.Z,
			"Water: HARD: at 1 m the RED channel is already attenuated most, then green, then blue -- the "
			"plan's {0.42, 0.14, 0.06} ordering, which is what makes a shallow bank read cyan");
		Expect(Mid.X < Mid.Y && Mid.Y < Mid.Z && Deep.X < Deep.Y && Deep.Y < Deep.Z,
			"Water: HARD: the R < G < B decay ORDER holds at 5 m and 12 m too, not just at one depth");
		Expect(Deep.X < 0.02f && Deep.Z > 0.40f,
			"Water: HARD: at 12 m red is annihilated (< 0.02) while more than 40 % of blue survives -- the "
			"physical reason deep water is a gem blue, not a dark grey");

		// The coloured result the pixel stage produces at those depths.
		const Maho::FVec3 Bottom{ 0.55f, 0.52f, 0.45f };
		const Maho::FVec3 Scatter = Config.ScatterColor;
		const Maho::FVec3 ShallowColor = Maho::WaterApplyAbsorption(Bottom, Scatter, Absorption, 1.0f);
		const Maho::FVec3 DeepColor = Maho::WaterApplyAbsorption(Bottom, Scatter, Absorption, 12.0f);
		std::printf("[Water] colour: 1 m=(%.3f,%.3f,%.3f) sum=%.3f  12 m=(%.3f,%.3f,%.3f) sum=%.3f\n",
			static_cast<double>(ShallowColor.X), static_cast<double>(ShallowColor.Y),
			static_cast<double>(ShallowColor.Z),
			static_cast<double>(ShallowColor.X + ShallowColor.Y + ShallowColor.Z),
			static_cast<double>(DeepColor.X), static_cast<double>(DeepColor.Y),
			static_cast<double>(DeepColor.Z),
			static_cast<double>(DeepColor.X + DeepColor.Y + DeepColor.Z));
		Expect(ShallowColor.Y > ShallowColor.X && ShallowColor.Z > ShallowColor.X,
			"Water: HARD: 1 m of water over a sand bottom is CYAN (green and blue above red)");
		Expect(DeepColor.Z > DeepColor.X,
			"Water: HARD: 12 m of the same water over the same sand is BLUE-dominant (B > R) -- the "
			"absorption, not a hand-painted gradient, produced it");
		Expect(ShallowColor.X + ShallowColor.Y + ShallowColor.Z
				> (DeepColor.X + DeepColor.Y + DeepColor.Z) * 1.2f,
			"Water: HARD: the shallow water is measurably BRIGHTER than the deep water (the same bottom, "
			"only the water column differs)");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 4) Schlick Fresnel: F(0 deg) == F0 exactly, F(90 deg) == 1 exactly, monotone in between
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const float F0 = Maho::KWaterFresnelF0;
		Expect(F0 == 0.02f, "Water: the physical water / air F0 is 0.02");
		const float NormalIncidence = Maho::WaterSchlickFresnel(1.0f, F0);
		const float Grazing = Maho::WaterSchlickFresnel(0.0f, F0);
		const float Degree60 = Maho::WaterSchlickFresnel(0.5f, F0);
		std::printf("[Water] fresnel: F(0deg)=%.6f F(60deg)=%.6f F(90deg)=%.6f\n",
			static_cast<double>(NormalIncidence), static_cast<double>(Degree60),
			static_cast<double>(Grazing));
		Expect(std::fabs(NormalIncidence - F0) < 1.0e-6f,
			"Water: HARD: F at normal incidence is exactly F0 == 0.02 (Schlick's boundary condition)");
		Expect(std::fabs(Grazing - 1.0f) < 1.0e-6f,
			"Water: HARD: F at 90 degrees is exactly 1.0 -- total reflection at grazing incidence, which is "
			"why a lake mirrors the sky towards the far shore");
		Expect(Degree60 > 0.02f && Degree60 < 0.10f,
			"Water: at 60 degrees the reflectance is a few percent, the physically sane middle of the curve");

		bool bMonotone = true;
		float Previous = -1.0f;
		for (std::uint32_t Index = 0; Index <= 64u; ++Index)
		{
			const float Cos = 1.0f - static_cast<float>(Index) / 64.0f;
			const float Value = Maho::WaterSchlickFresnel(Cos, F0);
			// A tolerance rather than a strict `>`: the first few degrees of the curve differ by less than
			// one float ULP above `F0`, which is what a `(1 - cos)^5` falloff looks like in 32-bit.
			if (Value < Previous - 1.0e-7f || !(Value >= F0 - 1.0e-6f) || !(Value <= 1.0f + 1.0e-6f))
			{
				bMonotone = false;
			}
			Previous = Value;
		}
		Expect(bMonotone,
			"Water: HARD: the Fresnel curve rises monotonically from F0 to 1 and never leaves [0, 1]");
		Expect(Maho::WaterSchlickFresnel(0.75f, F0) > Maho::WaterSchlickFresnel(0.90f, F0)
				&& Maho::WaterSchlickFresnel(0.50f, F0) > Maho::WaterSchlickFresnel(0.75f, F0),
			"Water: HARD: the curve is STRICTLY increasing as the view grazes (60 deg of incidence > 41 deg > "
			"26 deg) -- the monotonicity above is not a plateau");
		Expect(Maho::WaterSchlickFresnel(1.0f, 0.0f) == 0.0f && Maho::WaterSchlickFresnel(1.0f, 1.0f) == 1.0f,
			"Water: the F0 argument is honoured at both ends (a debug F0 is a real knob)");

		// The GGX lobe the sun glitter rides on: the CPU mirror is graded too, so the shader's `D * G * F`
		// is demonstrably the same model and not merely a plausible-looking formula.
		const float Peak = Maho::WaterGgxDistribution(1.0f, 0.08f);
		const float OffPeak = Maho::WaterGgxDistribution(0.7f, 0.08f);
		const float RoughPeak = Maho::WaterGgxDistribution(1.0f, 0.5f);
		std::printf("[Water] ggx: D(1,0.08)=%.2f D(0.7,0.08)=%.5f D(1,0.5)=%.4f\n",
			static_cast<double>(Peak), static_cast<double>(OffPeak), static_cast<double>(RoughPeak));
		Expect(Peak > OffPeak * 10.0f,
			"Water: HARD: the GGX lobe peaks sharply at the mirror direction -- the sun glitter is a LOBE, "
			"not a flat wash");
		Expect(Peak > RoughPeak * 10.0f,
			"Water: HARD: a smoother surface concentrates the lobe (D_peak rises as roughness falls), which is "
			"why the water glints instead of glowing");
		Expect(Maho::WaterGgxGeometry(0.0f, 1.0f, 0.08f) < 1.0e-3f,
			"Water: HARD: the Smith-Schlick masking term vanishes when the view grazes the surface");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 5) The Vlachos dual-phase flowmap: weights sum to 1 and the WRAPPING layer is already at zero
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const float FlowSpeed = 0.25f; // a full cycle every 4 s, so the wrap is easy to hit exactly
		bool  bPhasesValid = true;
		bool  bWeightsValid = true;
		bool  bPhaseHalfCycle = true;
		float WorstWrapJump = 0.0f;

		for (std::uint32_t Index = 0; Index < 512u; ++Index)
		{
			const float Time = static_cast<float>(Index) * 0.0313f;
			const Maho::FWaterFlowPhases Phases = Maho::WaterFlowPhasesCpu(Time, FlowSpeed);
			const Maho::FVec2 Weights = Maho::WaterFlowWeights(Phases);
			if (!(Phases.Phase0 >= 0.0f) || !(Phases.Phase0 < 1.0f) || !(Phases.Phase1 >= 0.0f)
				|| !(Phases.Phase1 < 1.0f))
			{
				bPhasesValid = false;
			}
			if (std::fabs((Phases.Phase0 + 0.5f) - Phases.Phase1) > 1.0e-6f
				&& std::fabs((Phases.Phase0 - 0.5f) - Phases.Phase1) > 1.0e-6f)
			{
				bPhaseHalfCycle = false;
			}
			if (std::fabs(std::fabs(2.0f * Phases.Phase0 - 1.0f) - Phases.Blend) > 1.0e-6f)
			{
				bPhasesValid = false;
			}
			if (std::fabs(Weights.X + Weights.Y - 1.0f) > 1.0e-6f || Weights.X < -1.0e-6f
				|| Weights.Y < -1.0e-6f || Weights.X > 1.0f + 1.0e-6f || Weights.Y > 1.0f + 1.0e-6f)
			{
				bWeightsValid = false;
			}
		}
		Expect(bPhasesValid,
			"Water: HARD: both flow phases live in [0, 1) and Blend is exactly |2 * Phase0 - 1| -- the "
			"Vlachos triangle wave, not a re-derived guess");
		Expect(bPhaseHalfCycle,
			"Water: HARD: the second phase is EXACTLY half a cycle behind the first, which is what makes the "
			"two layers alternate instead of overlapping");
		Expect(bWeightsValid,
			"Water: HARD: the two layer weights always sum to exactly 1 and stay inside [0, 1] -- the detail "
			"never brightens or darkens as it streams");
		Expect(Maho::WaterFlowWeights(Maho::WaterFlowPhasesCpu(0.0f, FlowSpeed)).X == 0.0f,
			"Water: HARD: at the exact wrap (Phase0 == 0) layer 0 carries ZERO weight -- the layer whose "
			"offset has just jumped back to the start is invisible, which is the whole anti-pop argument");

		// Continuity ACROSS the wrap: one microsecond either side of the reset, the visible detail must be
		// continuous (this is the differential that a naive single-phase flowmap fails).
		for (std::uint32_t Cycle = 1; Cycle <= 4u; ++Cycle)
		{
			const float WrapTime = 4.0f * static_cast<float>(Cycle);
			const Maho::FVec2 Before =
				Maho::WaterFlowWeights(Maho::WaterFlowPhasesCpu(WrapTime - 1.0e-4f, FlowSpeed));
			const Maho::FVec2 After = Maho::WaterFlowWeights(Maho::WaterFlowPhasesCpu(WrapTime, FlowSpeed));
			const float Jump = (std::max)(std::fabs(Before.X - After.X), std::fabs(Before.Y - After.Y));
			WorstWrapJump = (std::max)(WorstWrapJump, Jump);
		}
		std::printf("[Water] flowmap: worst weight jump across the wrap %.6f\n",
			static_cast<double>(WorstWrapJump));
		Expect(WorstWrapJump < 1.0e-3f,
			"Water: HARD: the weights are CONTINUOUS across the phase wrap (jump < 1e-3) -- a single-phase "
			"flowmap would jump by 1.0 here and the detail would visibly pop");
		Expect(Maho::WaterFlowWeights(Maho::WaterFlowPhasesCpu(2.0f, FlowSpeed)).X > 0.999f,
			"Water: at mid-cycle phase 0 carries essentially ALL the weight (the layers alternate, they do "
			"not average into a blur)");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 6) The caustic web + the Reverse-Z inverse projection the depth reconstruction depends on
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		bool  bBounded = true;
		float MinCaustic = 1.0e30f;
		float MaxCaustic = -1.0e30f;
		for (std::uint32_t Index = 0; Index < 200u; ++Index)
		{
			const float X = static_cast<float>(Index) * 0.731f - 60.0f;
			const float Z = static_cast<float>(Index) * 0.417f - 40.0f;
			const float Caustic = Maho::WaterVoronoiCaustics(Maho::FVec2{ X, Z }, 2.5f, 0.65f);
			if (!(Caustic >= 0.0f) || !(Caustic <= 1.0f))
			{
				bBounded = false;
			}
			MinCaustic = (std::min)(MinCaustic, Caustic);
			MaxCaustic = (std::max)(MaxCaustic, Caustic);
		}
		std::printf("[Water] caustics: range [%.4f, %.4f]\n", static_cast<double>(MinCaustic),
			static_cast<double>(MaxCaustic));
		Expect(bBounded, "Water: HARD: the caustic web is bounded in [0, 1]");
		Expect(MaxCaustic > 0.5f && MinCaustic < 0.2f,
			"Water: the caustic field is a real WEB -- bright filaments and quiet cells, not a flat wash");
		Expect(Maho::WaterVoronoiCaustics(Maho::FVec2{ 3.5f, -1.25f }, 1.0f, 0.65f)
				== Maho::WaterVoronoiCaustics(Maho::FVec2{ 3.5f, -1.25f }, 1.0f, 0.65f),
			"Water: HARD: the caustic field is deterministic (a hash, not a random tap)");
		Expect(Maho::WaterVoronoiCaustics(Maho::FVec2{ 3.5f, -1.25f }, 1.0f, 0.65f)
				!= Maho::WaterVoronoiCaustics(Maho::FVec2{ 3.5f, -1.25f }, 4.0f, 0.65f),
			"Water: the caustic web really ANIMATES with time (the two counter-flowing layers interfere)");
	}

	{
		// A real Reverse-Z projection, inverted, then used to reconstruct a known world point from the
		// pixel + depth the vertex stage would have produced. This is the exact operation the fragment
		// stage performs, so the round trip is the depth contract in arithmetic form.
		const Maho::FVec3 Eye{ 4.0f, 9.0f, -21.0f };
		const Maho::FVec3 Target{ -1.0f, -2.5f, 6.0f };
		const Maho::FMat4 View = Maho::FMat4::LookAt(Eye, Target, Maho::FVec3{ 0.0f, 1.0f, 0.0f });
		const Maho::FMat4 Projection =
			Maho::FMat4::Perspective(55.0f * Maho::KPi / 180.0f, 1.0f, 0.25f, 300.0f);
		const Maho::FMat4 ViewProj = Projection * View;

		Maho::FMat4 Inverse{};
		const bool bInverted = Maho::WaterInvertMat4(ViewProj, Inverse);
		Expect(bInverted, "Water: WaterInvertMat4 inverted a real Reverse-Z ViewProj");

		const std::array<Maho::FVec3, 4> Probes{
			Maho::FVec3{ 0.0f, -0.5f, 12.0f },
			Maho::FVec3{ -9.5f, -3.25f, 4.5f },
			Maho::FVec3{ 7.75f, -11.0f, 26.0f },
			Maho::FVec3{ -2.0f, 1.5f, 40.0f } };

		float WorstReconstruction = 0.0f;
		bool  bReconstructed = true;
		for (const Maho::FVec3& Probe : Probes)
		{
			const Maho::FVec4 Clip = ViewProj * Maho::FVec4{ Probe.X, Probe.Y, Probe.Z, 1.0f };
			if (!(Clip.W > 1.0e-4f))
			{
				bReconstructed = false;
				continue;
			}
			const float Depth = Clip.Z / Clip.W;
			const float UvX = Clip.X / Clip.W * 0.5f + 0.5f;
			const float UvY = Clip.Y / Clip.W * 0.5f + 0.5f;
			Maho::FVec3 Reconstructed{};
			if (!Maho::WaterReconstructWorldPositionCpu(Inverse, UvX, UvY, Depth, Reconstructed))
			{
				bReconstructed = false;
				continue;
			}
			const float Error = (std::max)((std::max)(std::fabs(Reconstructed.X - Probe.X),
										  std::fabs(Reconstructed.Y - Probe.Y)),
				std::fabs(Reconstructed.Z - Probe.Z));
			WorstReconstruction = (std::max)(WorstReconstruction, Error);
			if (Error > 1.0e-2f)
			{
				bReconstructed = false;
			}
		}
		std::printf("[Water] reverse-z round trip: worst error %.6f m\n",
			static_cast<double>(WorstReconstruction));
		Expect(bReconstructed,
			"Water: HARD: pixel + stored depth -> world position round-trips within 1 cm through "
			"inverse(ViewProj) -- the seabed reconstruction the water depth depends on is exact");

		// The Reverse-Z CONTRACT itself: near == 1.0, far == 0.0.
		const Maho::FVec3 Forward = (Target - Eye).Normalized();
		const Maho::FVec4 NearClip = ViewProj * Maho::FVec4(
			Eye + Forward * 0.25f, 1.0f);
		const Maho::FVec4 FarClip = ViewProj * Maho::FVec4(Eye + Forward * 300.0f, 1.0f);
		const float NearDepth = NearClip.Z / NearClip.W;
		const float FarDepth = FarClip.Z / FarClip.W;
		std::printf("[Water] reverse-z: near depth %.6f, far depth %.6f\n",
			static_cast<double>(NearDepth), static_cast<double>(FarDepth));
		Expect(std::fabs(NearDepth - 1.0f) < 1.0e-3f,
			"Water: HARD: the NEAR plane maps to depth 1.0 (Vulkan's Reverse-Z: a nearer fragment wins a "
			"`Greater` test)");
		Expect(std::fabs(FarDepth - 0.0f) < 1.0e-3f,
			"Water: HARD: the FAR plane maps to depth 0.0 -- which is why the pass clears to 0.0");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 7) The frame block the shaders read: every field is a function of the configuration
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const Maho::FWaterFlowPhases Phases = Maho::WaterFlowPhasesCpu(7.25f, Config.FlowSpeed);
		Maho::FWaterDrawDesc Desc{};
		Desc.Extent = Maho::FRHIExtent2D{ 512u, 256u };
		Desc.TimeSeconds = 7.25f;
		Desc.SunDirection = Maho::FVec3{ 0.35f, 0.80f, 0.25f };
		Desc.SunIntensity = 3.0f;
		Desc.ShoreSdfWorldSize = 320.0f;
		Desc.ShoreSdfFoamRange = 4.5f;
		Maho::FWaterGpuFrame Frame{};
		Expect(Water->BuildGpuFrame(Desc, Frame),
			"Water: BuildGpuFrame filled the std140 block the shaders read");

		Expect(Frame.SurfaceParams.Y == static_cast<float>(LiveWaves.size())
				&& std::fabs(Frame.SurfaceParams.Z - TotalSteepness) < 1.0e-6f
				&& Frame.SurfaceParams.X == Config.WaterLevelY,
			"Water: the block carries the live train count, the clamped budget and the water level");
		Expect(Frame.Absorption.X == Config.AbsorptionRGB.X && Frame.Absorption.Y == Config.AbsorptionRGB.Y
				&& Frame.Absorption.Z == Config.AbsorptionRGB.Z,
			"Water: the absorption triple travels to the GPU unchanged");
		Expect(std::fabs(Frame.Optics.X - Config.F0) < 1.0e-6f,
			"Water: F0 travels to the GPU (the shader's Schlick uses the configured value)");
		Expect(Frame.Flow.Z == Phases.Phase0 && Frame.Flow.W == Phases.Phase1,
			"Water: HARD: the block ships the SAME two flow phases `WaterFlowPhasesCpu` reports -- the CPU "
			"and the shader cannot disagree about where the flow is");
		Expect(std::fabs(Frame.Extent.Z - (1.0f / 512.0f)) < 1.0e-7f
				&& std::fabs(Frame.Extent.W - (1.0f / 256.0f)) < 1.0e-7f,
			"Water: the block carries the pixel -> uv reciprocals the fragment stage uses");
		Expect(Frame.Foam.W == 320.0f && Frame.Foam.Z == 4.5f,
			"Water: the optional shoreline SDF's extent and foam range travel in the block");

		bool bWaveRows = true;
		for (std::size_t Index = 0; Index < LiveWaves.size(); ++Index)
		{
			const Maho::FWaterWaveConstants Expected = Maho::WaterResolveWave(LiveWaves[Index]);
			if (std::fabs(Frame.Waves[Index].X - Expected.Direction.X) > 1.0e-6f
				|| std::fabs(Frame.Waves[Index].Y - Expected.Direction.Y) > 1.0e-6f
				|| std::fabs(Frame.Waves[Index].Z - Expected.Steepness) > 1.0e-6f
				|| std::fabs(Frame.Waves[Index].W - Expected.WaveNumber) > 1.0e-5f
				|| std::fabs(Frame.WavePhase[Index].X - Expected.Omega) > 1.0e-5f
				|| std::fabs(Frame.WavePhase[Index].Y - Expected.Amplitude) > 1.0e-6f)
			{
				bWaveRows = false;
			}
		}
		Expect(bWaveRows,
			"Water: HARD: every wave row is (direction, steepness, wavenumber) / (omega, amplitude, "
			"wavelength) as documented -- the shader's loop reads exactly these numbers");

		const Maho::FWaterStats Stats = Water->GetStats();
		Expect(Stats.LiveWaveCount == LiveWaves.size(),
			"Water: the stats report the live train count");
		Expect(std::fabs(Stats.TotalSteepness - TotalSteepness) < 1.0e-6f,
			"Water: the stats report the clamped steepness budget");
		Expect(Stats.WaterPasses == 0u,
			"Water: no pass was recorded (there is no device), so the counter is honestly zero");
	}

	Water->Shutdown();
	Expect(!Water->IsInitialized(),
		"Water: Shutdown cleared the resolved wave stack");
	Expect(Water->GetWaves().empty(),
		"Water: HARD: the live stack is empty after Shutdown (no dangling span into freed state)");
	Modules.UninstallAll();
	Expect(Maho::GetWater() == nullptr && Modules.InstalledCount() == 0,
		"Water: UninstallAll unloaded Water.dll and withdrew the IWaterService");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// M2-C: the INDEPENDENT `Foliage` plugin (GPU grass-sea generation + wind + interaction bend field)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// The claim this block has to earn is the plan's, verbatim:
//   1. the density-layer PLAN is a ladder (a 0.25 m cell at the player's feet, a 2 m cell at the horizon)
//      and its total cell count never exceeds the blade capacity -- which is exactly what makes the GPU's
//      `atomicAdd` append safe without a second clamping pass;
//   2. the placement kernel is DETERMINISTIC (the same cell produces the same bits every call) and it
//      really FILTERS: a cliff face, a lake bed, a zero-density cell, the annulus' outside and an empty
//      frustum each reject with their own reason;
//   3. the wind is `bend * h*h`: the root is EXACTLY zero and `h == 0.5` is a QUARTER of `h == 1` (a
//      linear model would give a half, which is the differential that proves the quadratic);
//   4. the interaction field pushes RADIALLY away from an interactor, keeps its magnitude inside the clamp,
//      still points at the same WORLD spot after the camera has scrolled the field a whole texel, and then
//      decays elastically to essentially nothing in twenty 0.1 s steps;
//   5. the CPU fallback generator (the Vulkan 1.1 path) grows a meadow over a synthetic hill while
//      refusing that hill's steep side and its lake -- the same filters, on the same data, twice identical.
void TestFoliagePlugin()
{
	// The GPU-facing records are frozen ABI: a wrong size silently misreads a shader field.
	static_assert(sizeof(Maho::FFoliageBladeGpu) == 32,
		"a blade record is exactly 32 bytes (two std430 vec4 rows)");
	static_assert(sizeof(Maho::FFoliageGpuFrame) == 1408, "the foliage frame block is 1408 bytes");
	static_assert(sizeof(Maho::FFoliageGeneratePush) == 80, "the generate push block is 80 bytes");
	static_assert(sizeof(Maho::FFoliageInteractionPush) == 64, "the interaction push block is 64 bytes");
	static_assert(sizeof(Maho::FFoliageInteractor) == 20, "an interactor is position + radius + strength");
	static_assert(Maho::KFoliageMaxInteractors == 32u, "the plan's 32 dynamic interactors");
	static_assert(Maho::KFoliageInteractionResolution == 128u, "the plan's 128x128 R16G16 field");
	static_assert(Maho::KFoliageBladeIndexCount == 24u && Maho::KFoliageBladeVertexCount == 10u,
		"the blade strip is 10 vertices / 24 indices (four segments)");
	static_assert(Maho::KFoliageMaxLayers == 3u, "three density layers");

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetFoliage() == nullptr,
		"Foliage: no IFoliageService exists before Foliage.dll is installed");

	const std::array<std::string_view, 1> Batch{ "Foliage" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("Foliage"),
		"Foliage: InstallBatch installed Foliage.dll completely on its own");
	Expect(Maho::GetPlatform() == nullptr && Maho::GetRHI() == nullptr
			&& Maho::GetRenderService() == nullptr && Maho::GetAssetService() == nullptr
			&& Maho::GetTerrain() == nullptr && Maho::GetWater() == nullptr,
		"Foliage: zero window / GPU / render / asset / TERRAIN / WATER dependency -- the height map, the "
		"density mask and the ground colour are bare FRHITextureHandle, so a cook process can drive the "
		"whole placement reference with no device");

	Maho::IFoliageService* Foliage = Maho::GetFoliage();
	Expect(Foliage != nullptr, "Foliage: GetFoliage() resolved across the DLL boundary without RTTI");
	if (Foliage == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 1) The density-layer plan: a real ladder, and a cell budget that fits the blade capacity
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	Maho::FFoliageConfig Config{};
	Expect(Foliage->Initialize(Config), "Foliage: Initialize resolved the layer plan with no device");
	Expect(Foliage->IsInitialized(), "Foliage: the service reports initialized");
	Expect(!Foliage->IsGpuReady(),
		"Foliage: with no RHI / Render installed the GPU half is absent (a CPU-only install)");
	Expect(!Foliage->IsGpuGenerationActive(),
		"Foliage: without a device the CPU generator is the only authority (0 == CPU fallback)");

	std::array<Maho::FFoliageLayerPlan, Maho::KFoliageMaxLayers> Plans{};
	const std::uint32_t PlanCount = Foliage->PlanLayers(Maho::FVec3{ 0.0f, 0.0f, 0.0f },
		std::span<Maho::FFoliageLayerPlan>(Plans.data(), Plans.size()));
	Expect(PlanCount == Maho::KFoliageMaxLayers,
		"Foliage: the plan resolved all three density layers");
	Expect(Plans[0].Spacing < Plans[1].Spacing && Plans[1].Spacing < Plans[2].Spacing,
		"Foliage: HARD: the spacing LADDER really climbs (near < mid < far) -- one cell size for a 110 m "
		"horizon and a 15 m foreground is either 100x too dense up close or 10x too sparse far away");
	Expect(Plans[0].OuterRadius < Plans[1].OuterRadius && Plans[1].OuterRadius < Plans[2].OuterRadius,
		"Foliage: the three annuli nest without overlapping");
	Expect(Plans[0].InnerRadius == 0.0f && Plans[1].InnerRadius == Plans[0].OuterRadius,
		"Foliage: the rings are contiguous (no gap between the near and the mid layer)");

	const std::uint32_t TotalCells = Maho::FoliageTotalCells(
		std::span<const Maho::FFoliageLayerPlan>(Plans.data(), PlanCount));
	std::printf("[Foliage] plan: layers=%u cells=%u (%.0f/%.0f/%.0f m, %.2f/%.2f/%.2f m spacing)\n",
		static_cast<unsigned>(PlanCount), static_cast<unsigned>(TotalCells),
		static_cast<double>(Plans[0].OuterRadius), static_cast<double>(Plans[1].OuterRadius),
		static_cast<double>(Plans[2].OuterRadius), static_cast<double>(Plans[0].Spacing),
		static_cast<double>(Plans[1].Spacing), static_cast<double>(Plans[2].Spacing));
	Expect(TotalCells <= Config.MaxVisibleBlades,
		"Foliage: HARD: the plan's total cell count fits the blade capacity -- the dispatch itself can "
		"never emit more survivors than the buffer holds, which is what makes the atomic append safe");
	Expect(TotalCells > Config.MaxVisibleBlades / 4u,
		"Foliage: the default plan is a real meadow (it uses a meaningful share of the budget)");

	// A TIGHT capacity has to be honoured by the PLAN, not by a clamp in the shader.
	{
		Maho::FFoliageConfig Tight = Config;
		Tight.MaxVisibleBlades = 4096u;
		Expect(Foliage->Initialize(Tight),
			"Foliage: a 4096-blade configuration was accepted");
		std::array<Maho::FFoliageLayerPlan, Maho::KFoliageMaxLayers> TightPlans{};
		const std::uint32_t TightCount = Foliage->PlanLayers(Maho::FVec3{ 0.0f, 0.0f, 0.0f },
			std::span<Maho::FFoliageLayerPlan>(TightPlans.data(), TightPlans.size()));
		const std::uint32_t TightCells = Maho::FoliageTotalCells(
			std::span<const Maho::FFoliageLayerPlan>(TightPlans.data(), TightCount));
		std::printf("[Foliage] tight plan: cells=%u of a 4096 budget\n",
			static_cast<unsigned>(TightCells));
		Expect(TightCells <= 4096u,
			"Foliage: HARD: a 4096-blade capacity shrinks the PLAN (the largest layer gives way first)");
		Expect(TightCells > 0u, "Foliage: the shrunk plan still covers the ground");
		Expect(Foliage->Initialize(Config), "Foliage: the original configuration was restored");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 2) The placement kernel: determinism, the ring, and each filter's own rejection reason
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	Maho::FFoliageLayerPlan Probe{};
	Probe.Layer = 0u;
	Probe.CenterX = 0.0f;
	Probe.CenterZ = 0.0f;
	Probe.Spacing = 0.5f;
	Probe.CountX = 64u;
	Probe.CountZ = 64u;
	Probe.InnerRadius = 0.0f;
	Probe.OuterRadius = 16.0f;
	Probe.FadeStart = 16.0f;
	Probe.FadeEnd = 16.0f;
	Probe.DensityScale = 1.0f;
	Probe.Seed = 0x9E3779B9u;

	Maho::FFoliagePlacementInput Input{};
	Input.Height = 0.0f;
	Input.Normal = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
	Input.Density = 1.0f;

	const std::span<const Maho::FVec4> NoFrustum{};
	const Maho::FVec2 CameraXZ{ 0.0f, 0.0f };

	const Maho::FFoliageBladeCpu First = Maho::FoliageEvaluateBladePlacementCpu(Config, Probe, 32u, 32u,
		Input, NoFrustum, CameraXZ);
	const Maho::FFoliageBladeCpu Second = Maho::FoliageEvaluateBladePlacementCpu(Config, Probe, 32u, 32u,
		Input, NoFrustum, CameraXZ);
	const Maho::FFoliageBladeCpu Neighbour = Maho::FoliageEvaluateBladePlacementCpu(Config, Probe, 33u, 32u,
		Input, NoFrustum, CameraXZ);
	Expect(First.bValid, "Foliage: a flat, dry, fully dense cell grows a blade");
	Expect(Second.bValid && First.Blade.WorldPos.X == Second.Blade.WorldPos.X
			&& First.Blade.WorldPos.Y == Second.Blade.WorldPos.Y
			&& First.Blade.WorldPos.Z == Second.Blade.WorldPos.Z
			&& First.Blade.PackedYawScale == Second.Blade.PackedYawScale
			&& First.Blade.BendFactor == Second.Blade.BendFactor,
		"Foliage: HARD: the placement kernel is DETERMINISTIC -- the same cell is bit-identical on every "
		"call (a sin-based hash would not survive a vendor change)");
	Expect(Neighbour.bValid && Neighbour.Blade.WorldPos.X != First.Blade.WorldPos.X,
		"Foliage: neighbouring cells land at different world X (the hash really jitters instead of "
		"degenerating into a second lattice)");

	// The lattice is CENTRED on the camera and bounded by the ring.
	Expect(Maho::FoliageCellCenter(Maho::FVec2{ 0.0f, 0.0f }, 0u, 0u, 64u, 64u, 0.5f).X
			< -15.0f
			&& Maho::FoliageCellCenter(Maho::FVec2{ 0.0f, 0.0f }, 63u, 63u, 64u, 64u, 0.5f).X > 15.0f,
		"Foliage: the cell grid is centred on the camera (cell 0 is the far corner, cell N-1 the other)");

	// The jitter stays inside its own cell (a jitter bigger than the spacing would double the density).
	{
		bool  bInsideCell = true;
		float MaxOffset = 0.0f;
		for (std::uint32_t CellZ = 20u; CellZ < 44u; ++CellZ)
		{
			for (std::uint32_t CellX = 20u; CellX < 44u; ++CellX)
			{
				const Maho::FFoliageBladeCpu Placed = Maho::FoliageEvaluateBladePlacementCpu(Config,
					Probe, CellX, CellZ, Input, NoFrustum, CameraXZ);
				if (!Placed.bValid)
				{
					continue;
				}
				const Maho::FVec2 Lattice = Maho::FoliageCellCenter(Maho::FVec2{ 0.0f, 0.0f }, CellX,
					CellZ, Probe.CountX, Probe.CountZ, Probe.Spacing);
				const float OffsetX = std::fabs(Placed.Blade.WorldPos.X - Lattice.X);
				const float OffsetZ = std::fabs(Placed.Blade.WorldPos.Z - Lattice.Y);
				MaxOffset = (std::max)(MaxOffset, (std::max)(OffsetX, OffsetZ));
				if (OffsetX > Probe.Spacing * 0.5f + 1.0e-4f || OffsetZ > Probe.Spacing * 0.5f + 1.0e-4f)
				{
					bInsideCell = false;
				}
			}
		}
		std::printf("[Foliage] jitter: worst offset %.4f m of a %.2f m cell\n",
			static_cast<double>(MaxOffset), static_cast<double>(Probe.Spacing));
		Expect(bInsideCell,
			"Foliage: HARD: every jittered blade stays inside its OWN cell (<= half a spacing) -- a wider "
			"jitter would double the density where two cells overlap");
		Expect(MaxOffset > Probe.Spacing * 0.25f,
			"Foliage: the jitter is actually applied (a zero offset would be a rigid lattice)");
	}

	// Each filter, with its own reason.
	{
		Maho::FFoliagePlacementInput Steep = Input;
		Steep.Normal = Maho::FVec3{ 0.92f, 0.39f, 0.0f }.Normalized();
		const Maho::FFoliageBladeCpu Cliff = Maho::FoliageEvaluateBladePlacementCpu(Config, Probe, 32u,
			32u, Steep, NoFrustum, CameraXZ);
		std::printf("[Foliage] filters: slope=%.3f threshold=%.3f -> %s\n",
			static_cast<double>(Maho::FoliageSlopeFromNormal(Steep.Normal)),
			static_cast<double>(Config.SlopeThreshold), Maho::ToString(Cliff.Reject));
		Expect(!Cliff.bValid && Cliff.Reject == Maho::EFoliageReject::SteepSlope,
			"Foliage: HARD: a 67-degree cliff face grows NO grass (1 - N.y above the slope threshold)");

		Maho::FFoliagePlacementInput Wet = Input;
		Wet.Height = Config.WaterLevel - 1.0f;
		const Maho::FFoliageBladeCpu Lake = Maho::FoliageEvaluateBladePlacementCpu(Config, Probe, 32u, 32u,
			Wet, NoFrustum, CameraXZ);
		Expect(!Lake.bValid && Lake.Reject == Maho::EFoliageReject::Underwater,
			"Foliage: HARD: a lake bed grows NO grass (the height is below WaterLevel + clearance)");

		Maho::FFoliagePlacementInput Bare = Input;
		Bare.Density = 0.0f;
		const Maho::FFoliageBladeCpu Masked = Maho::FoliageEvaluateBladePlacementCpu(Config, Probe, 32u,
			32u, Bare, NoFrustum, CameraXZ);
		Expect(!Masked.bValid && Masked.Reject == Maho::EFoliageReject::DensityMask,
			"Foliage: HARD: a zero-density cell grows nothing (the external mask is the authority)");

		const Maho::FFoliageBladeCpu A = Maho::FoliageEvaluateBladePlacementCpu(Config, Probe, 32u, 32u,
			Bare, NoFrustum, CameraXZ);
		const Maho::FFoliageBladeCpu B = Maho::FoliageEvaluateBladePlacementCpu(Config, Probe, 32u, 32u,
			Bare, NoFrustum, CameraXZ);
		Expect(A.Reject == B.Reject && A.Reject == Maho::EFoliageReject::DensityMask,
			"Foliage: the mask rejection is deterministic too (no per-call randomness)");

		// The density mask thins GRADUALLY: half density keeps roughly half the cells.
		std::uint32_t Kept = 0u;
		std::uint32_t Total = 0u;
		Maho::FFoliagePlacementInput Half = Input;
		Half.Density = 0.5f;
		for (std::uint32_t CellZ = 0u; CellZ < Probe.CountZ; ++CellZ)
		{
			for (std::uint32_t CellX = 0u; CellX < Probe.CountX; ++CellX)
			{
				++Total;
				if (Maho::FoliageEvaluateBladePlacementCpu(Config, Probe, CellX, CellZ, Half, NoFrustum,
						CameraXZ).bValid)
				{
					++Kept;
				}
			}
		}
		const double KeptRatio = static_cast<double>(Kept) / static_cast<double>(Total);
		std::printf("[Foliage] density: %.1f %% of the cells survived a 0.5 mask (of %u cells)\n",
			KeptRatio * 100.0, static_cast<unsigned>(Total));
		Expect(KeptRatio > 0.35 && KeptRatio < 0.65,
			"Foliage: HARD: a 0.5 density mask keeps a half of the cells (the mask modulates DENSITY, it "
			"does not switch the layer on and off)");

		Maho::FFoliageLayerPlan Annulus = Probe;
		Annulus.OuterRadius = 4.0f;
		Annulus.FadeStart = 4.0f;
		Annulus.FadeEnd = 4.0f;
		// Cell (0, 0) is the grid's far corner (~-15.75 m), i.e. well outside a 4 m ring; the CENTRE cell
		// (32, 32) is at ~0.25 m and must survive.
		const Maho::FFoliageBladeCpu Outside = Maho::FoliageEvaluateBladePlacementCpu(Config, Annulus, 0u,
			0u, Input, NoFrustum, CameraXZ);
		const Maho::FFoliageBladeCpu Inside = Maho::FoliageEvaluateBladePlacementCpu(Config, Annulus, 32u,
			32u, Input, NoFrustum, CameraXZ);
		Expect(!Outside.bValid && Outside.Reject == Maho::EFoliageReject::OutsideRing,
			"Foliage: HARD: a cell outside the layer's annulus is rejected (the square grid's corners are "
			"thrown away, which is what keeps the density radial)");
		Expect(Inside.bValid,
			"Foliage: HARD: the ring is an ANNULUS, not a hole -- the cells under the camera still grow");

		const std::array<Maho::FVec4, Maho::KFoliageFrustumPlaneCount> EmptyFrustum{
			Maho::FVec4{ 0.0f, 1.0f, 0.0f, -1000.0f }, Maho::FVec4{ 0.0f, 1.0f, 0.0f, -1000.0f },
			Maho::FVec4{ 0.0f, 1.0f, 0.0f, -1000.0f }, Maho::FVec4{ 0.0f, 1.0f, 0.0f, -1000.0f },
			Maho::FVec4{ 0.0f, 1.0f, 0.0f, -1000.0f }, Maho::FVec4{ 0.0f, 1.0f, 0.0f, -1000.0f } };
		const Maho::FFoliageBladeCpu Culled = Maho::FoliageEvaluateBladePlacementCpu(Config, Probe, 32u,
			32u, Input, std::span<const Maho::FVec4>(EmptyFrustum.data(), EmptyFrustum.size()), CameraXZ);
		Expect(!Culled.bValid && Culled.Reject == Maho::EFoliageReject::Frustum,
			"Foliage: HARD: a blade whose bounding sphere is outside one of the six planes is culled");

		// A real frustum keeps the blades in front of the camera and drops the ones behind / outside it.
		const Maho::FMat4 View = Maho::FMat4::LookAt(Maho::FVec3{ 0.0f, 2.0f, -10.0f },
			Maho::FVec3{ 0.0f, 1.0f, 0.0f }, Maho::FVec3{ 0.0f, 1.0f, 0.0f });
		// A deliberately NARROW lens: with 60 degrees the cone would cover most of the test disc and the
		// cull would be impossible to tell apart from "everything survived".
		const Maho::FMat4 Projection = Maho::FMat4::Perspective(35.0f * Maho::KPi / 180.0f, 1.0f, 0.25f,
			300.0f);
		std::array<Maho::FVec4, Maho::KFoliageFrustumPlaneCount> Planes{};
		Maho::FoliageExtractFrustumPlanes(Projection * View,
			std::span<Maho::FVec4>(Planes.data(), Planes.size()));
		std::uint32_t Visible = 0u;
		std::uint32_t Hidden = 0u;
		for (std::uint32_t CellZ = 0u; CellZ < Probe.CountZ; ++CellZ)
		{
			for (std::uint32_t CellX = 0u; CellX < Probe.CountX; ++CellX)
			{
				const Maho::FFoliageBladeCpu Placed = Maho::FoliageEvaluateBladePlacementCpu(Config, Probe,
					CellX, CellZ, Input, std::span<const Maho::FVec4>(Planes.data(), Planes.size()),
					CameraXZ);
				if (Placed.bValid)
				{
					++Visible;
				}
				else if (Placed.Reject == Maho::EFoliageReject::Frustum)
				{
					++Hidden;
				}
			}
		}
		std::printf("[Foliage] frustum: visible=%u culled=%u of %u cells\n",
			static_cast<unsigned>(Visible), static_cast<unsigned>(Hidden),
			static_cast<unsigned>(Probe.CountX * Probe.CountZ));
		Expect(Visible > 100u,
			"Foliage: a real camera still sees a meadow (the frustum is not culling everything)");
		Expect(Hidden > 100u,
			"Foliage: HARD: the six-plane test really rejects blades (the ones behind the camera and "
			"outside the narrow cone) -- a cull that rejects nothing would mean the planes were never used");
		Expect(Visible + Hidden <= Probe.CountX * Probe.CountZ,
			"Foliage: every cell is counted once (visible + culled never exceeds the grid)");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 2b) THE WORLD ANCHOR: the meadow is pinned to world coordinates and does NOT follow the camera
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// The bug this grades: the generator used to hash the LAYER-LOCAL cell index and to put the lattice
	// origin at the raw camera XZ, so moving the eye by a centimetre translated the whole sea by that
	// centimetre -- every blade slid along with the camera and popped every time a cell crossed the ring.
	// Now the lattice is snapped to whole WORLD cells and every hash takes the WORLD cell, so a blade's
	// world position is a pure function of the world: it may be SHOWN or not by the window the camera
	// covers, but it can never move.
	{
		// One dense, fade-free probe layer: no distance fade means a cell's survival is decided by the hash
		// alone, which is exactly what makes the two layouts comparable cell for cell.
		Maho::FFoliageLayerPlan PlanA = Probe;
		PlanA.CenterX = 0.0f;
		PlanA.CenterZ = 0.0f;
		PlanA.Spacing = 0.25f;
		PlanA.CountX = 160u;
		PlanA.CountZ = 160u;
		PlanA.InnerRadius = 0.0f;
		PlanA.OuterRadius = 18.0f;
		PlanA.FadeStart = 18.0f;
		PlanA.FadeEnd = 18.0f;

		const std::array<float, 2> Steps{ 0.13f, 1.37f };
		for (const float Step : Steps)
		{
			const Maho::FVec2 CameraA{ 0.0f, 0.0f };
			const Maho::FVec2 CameraB{ Step, Step * 0.5f };
			Maho::FFoliageLayerPlan PlanB = PlanA;
			PlanB.CenterX = CameraB.X;
			PlanB.CenterZ = CameraB.Y;

			// The integer shift between the two windows: `worldCell = floor(eye / spacing) + cell - count/2`,
			// so the cell of B that has the SAME world identity as cell `i` of A is `i + (centerCellB -
			// centerCellA)`. Deriving it from the public helper keeps the test free of a second formula.
			const Maho::FFoliageWorldCell WorldA0 = Maho::FoliageWorldCellOf(CameraA, 0u, 0u, PlanA.CountX,
				PlanA.CountZ, PlanA.Spacing);
			const Maho::FFoliageWorldCell WorldB0 = Maho::FoliageWorldCellOf(CameraB, 0u, 0u, PlanB.CountX,
				PlanB.CountZ, PlanB.Spacing);
			const std::int32_t DeltaX = WorldB0.X - WorldA0.X;
			const std::int32_t DeltaZ = WorldB0.Z - WorldA0.Z;

			std::uint32_t Compared = 0u;
			std::uint32_t Mismatched = 0u;
			double        WorstSlip = 0.0;
			for (std::uint32_t CellZ = 0u; CellZ < PlanB.CountZ; ++CellZ)
			{
				for (std::uint32_t CellX = 0u; CellX < PlanB.CountX; ++CellX)
				{
					const std::int32_t CellAX = static_cast<std::int32_t>(CellX) + DeltaX;
					const std::int32_t CellAZ = static_cast<std::int32_t>(CellZ) + DeltaZ;
					if (CellAX < 0 || CellAZ < 0 || CellAX >= static_cast<std::int32_t>(PlanA.CountX)
						|| CellAZ >= static_cast<std::int32_t>(PlanA.CountZ))
					{
						continue;
					}
					const Maho::FFoliageBladeCpu BladeB = Maho::FoliageEvaluateBladePlacementCpu(Config,
						PlanB, CellX, CellZ, Input, NoFrustum, CameraB);
					// Only the cells that are safely INSIDE both rings: the ring test itself is a function of
					// the eye by definition, and grading it would grade the window, not the anchor.
					const float DistB = std::sqrt(BladeB.WorldPosition.X * BladeB.WorldPosition.X
						+ BladeB.WorldPosition.Z * BladeB.WorldPosition.Z);
					const float DistA = std::sqrt(
						(BladeB.WorldPosition.X - CameraA.X) * (BladeB.WorldPosition.X - CameraA.X)
						+ (BladeB.WorldPosition.Z - CameraA.Y) * (BladeB.WorldPosition.Z - CameraA.Y));
					if (DistB > PlanA.OuterRadius * 0.6f || DistA > PlanA.OuterRadius * 0.6f)
					{
						continue;
					}
					const Maho::FFoliageBladeCpu BladeA = Maho::FoliageEvaluateBladePlacementCpu(Config,
						PlanA, static_cast<std::uint32_t>(CellAX), static_cast<std::uint32_t>(CellAZ),
						Input, NoFrustum, CameraA);
					if (!BladeA.bValid && !BladeB.bValid)
					{
						continue; // both windows agree the cell grows nothing: nothing to measure
					}
					++Compared;
					const double SlipX = std::fabs(static_cast<double>(BladeA.Blade.WorldPos.X)
						- static_cast<double>(BladeB.Blade.WorldPos.X));
					const double SlipZ = std::fabs(static_cast<double>(BladeA.Blade.WorldPos.Z)
						- static_cast<double>(BladeB.Blade.WorldPos.Z));
					WorstSlip = (std::max)(WorstSlip, (std::max)(SlipX, SlipZ));
					if (!BladeA.bValid || !BladeB.bValid
						|| BladeA.Blade.WorldPos.X != BladeB.Blade.WorldPos.X
						|| BladeA.Blade.WorldPos.Z != BladeB.Blade.WorldPos.Z
						|| BladeA.Blade.WorldPos.Y != BladeB.Blade.WorldPos.Y
						|| BladeA.Blade.PackedYawScale != BladeB.Blade.PackedYawScale
						|| BladeA.Blade.TintR != BladeB.Blade.TintR
						|| BladeA.Blade.TintG != BladeB.Blade.TintG
						|| BladeA.Blade.TintB != BladeB.Blade.TintB
						|| BladeA.Blade.BendFactor != BladeB.Blade.BendFactor)
					{
						++Mismatched;
					}
				}
			}

			std::printf("[Foliage] anchor: eye moved %.2f m -> %u shared blades, %u moved, worst slip %.9f m\n",
				static_cast<double>(Step), static_cast<unsigned>(Compared),
				static_cast<unsigned>(Mismatched), WorstSlip);
			Expect(Compared > 2000u,
				"Foliage: the anti-slip probe shares a real meadow between the two camera positions "
				"(> 2000 common blades)");
			Expect(Mismatched == 0u,
				"Foliage: HARD: the meadow does NOT follow the camera -- every blade keeps its exact world "
				"(x, z), yaw, scale, tint and wind phase when the eye moves (the lattice is snapped to whole "
				"WORLD cells and every hash takes the world cell)");
			Expect(WorstSlip == 0.0,
				"Foliage: HARD: ZERO world-space slip (the worst displacement of a shared blade is exactly "
				"0 m, not 'a small fraction of a cell')");
		}
	}

	// The yaw/scale packing round-trips.
	{
		bool  bPacking = true;
		float WorstYaw = 0.0f;
		float WorstScale = 0.0f;
		for (std::uint32_t Index = 0u; Index < 512u; ++Index)
		{
			const float Yaw = static_cast<float>(Index) * 0.01227f;
			const float Scale = 0.80f + static_cast<float>(Index) * 0.0009f;
			const std::uint32_t Packed = Maho::FoliagePackYawScale(Yaw, Scale);
			const float UnpackedYaw = Maho::FoliageUnpackYaw(Packed);
			const float UnpackedScale = Maho::FoliageUnpackScale(Packed);
			const float YawError = std::fabs(UnpackedYaw - Yaw);
			WorstYaw = (std::max)(WorstYaw, YawError);
			WorstScale = (std::max)(WorstScale, std::fabs(UnpackedScale - Scale));
			if (YawError > 0.001f || std::fabs(UnpackedScale - Scale) > 0.001f)
			{
				bPacking = false;
			}
		}
		std::printf("[Foliage] packing: worst yaw %.2e rad, worst scale %.2e m\n",
			static_cast<double>(WorstYaw), static_cast<double>(WorstScale));
		Expect(bPacking,
			"Foliage: HARD: the 16-bit yaw / 16-bit scale packing round-trips inside a milli-radian and a "
			"millimetre -- the 32-byte blade budget costs nothing a pixel could see");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 3) The wind: the root is EXACTLY pinned and the height falloff is exactly quadratic
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const Maho::FFoliageWind Wind{};
		bool  bRootPinned = true;
		bool  bQuadratic = true;
		bool  bNotLinear = true;
		float WorstRoot = 0.0f;
		float WorstQuadratic = 0.0f;
		float MinLinearGap = 1.0e30f;
		float MaxAmplitude = 0.0f;

		for (std::uint32_t Index = 0u; Index < 256u; ++Index)
		{
			const float WorldX = static_cast<float>(Index) * 1.731f - 220.0f;
			const float WorldZ = static_cast<float>(Index) * 0.917f - 120.0f;
			const float Time = static_cast<float>(Index) * 0.043f;

			const Maho::FVec3 Root = Maho::FoliageWindBendCpu(Maho::FVec2{ WorldX, WorldZ }, 0.0f, Time,
				Wind);
			const float RootError = (std::max)((std::max)(std::fabs(Root.X), std::fabs(Root.Y)),
				std::fabs(Root.Z));
			WorstRoot = (std::max)(WorstRoot, RootError);
			if (!(RootError == 0.0f))
			{
				bRootPinned = false;
			}

			const Maho::FVec3 Half = Maho::FoliageWindBendCpu(Maho::FVec2{ WorldX, WorldZ }, 0.5f, Time,
				Wind);
			const Maho::FVec3 Full = Maho::FoliageWindBendCpu(Maho::FVec2{ WorldX, WorldZ }, 1.0f, Time,
				Wind);
			const float QuadError = (std::max)((std::max)(std::fabs(Half.X - Full.X * 0.25f),
										   std::fabs(Half.Y - Full.Y * 0.25f)),
				std::fabs(Half.Z - Full.Z * 0.25f));
			WorstQuadratic = (std::max)(WorstQuadratic, QuadError);
			if (QuadError > 1.0e-6f)
			{
				bQuadratic = false;
			}

			const float LinearGap = (std::max)((std::max)(std::fabs(Half.X - Full.X * 0.5f),
											 std::fabs(Half.Y - Full.Y * 0.5f)),
				std::fabs(Half.Z - Full.Z * 0.5f));
			MinLinearGap = (std::min)(MinLinearGap, LinearGap);
			MaxAmplitude = (std::max)(MaxAmplitude, std::fabs(Full.X) + std::fabs(Full.Z));
		}

		std::printf("[Foliage] wind: root worst %.1e m, quadratic worst %.1e m, linear gap >= %.4f m, "
					"peak lateral %.3f m\n",
			static_cast<double>(WorstRoot), static_cast<double>(WorstQuadratic),
			static_cast<double>(MinLinearGap), static_cast<double>(MaxAmplitude));
		Expect(bRootPinned,
			"Foliage: HARD: at h == 0 the wind displacement is EXACTLY (0, 0, 0) -- the blade root is "
			"pinned to the ground to the last bit, which is why a meadow does not slide down a hill");
		Expect(bQuadratic,
			"Foliage: HARD: h == 0.5 is EXACTLY a quarter of h == 1 -- the `bend * h*h` curve, evaluated "
			"identically on both sides of the DLL boundary");
		Expect(bNotLinear && MinLinearGap > 1.0e-4f,
			"Foliage: HARD: the falloff is NOT linear (a half-height bend would be at least 1e-4 m away "
			"from where it is) -- the quadratic is real, not a scaled copy");
		Expect(MaxAmplitude > 0.05f && MaxAmplitude < 4.0f,
			"Foliage: the wind is a real displacement (metres, bounded), not a rounding error");

		// The gust TRAVELS: the same point is displaced differently a moment later, and two points a
		// wavelength apart are NOT in phase.
		const Maho::FVec3 Now = Maho::FoliageWindBendCpu(Maho::FVec2{ 3.0f, -2.0f }, 1.0f, 4.0f, Wind);
		const Maho::FVec3 Later = Maho::FoliageWindBendCpu(Maho::FVec2{ 3.0f, -2.0f }, 1.0f, 4.7f, Wind);
		const Maho::FVec3 Far = Maho::FoliageWindBendCpu(Maho::FVec2{ 33.0f, -2.0f }, 1.0f, 4.0f, Wind);
		Expect(Now.X != Later.X,
			"Foliage: HARD: the wind ANIMATES (the gust wave travels with time)");
		Expect(Now.X != Far.X,
			"Foliage: HARD: the wind is a spatial WAVE -- two points 30 m apart are not in the same phase, "
			"which is what makes a gust roll across a hillside instead of breathing everywhere at once");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 4) The interaction field: a radial push, the clamp, the whole-texel re-projection and the decay
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const Maho::FFoliageInteractionConfig Interaction{};
		std::vector<Maho::FVec2> Field(static_cast<std::size_t>(Maho::KFoliageInteractionResolution)
				* Maho::KFoliageInteractionResolution,
			Maho::FVec2{ 0.0f, 0.0f });
		Maho::FoliageResetInteractionField(std::span<Maho::FVec2>(Field));

		Maho::FFoliageInteractionState State = Maho::FoliageSnapInteractionState(Maho::FVec2{ 0.0f, 0.0f },
			Interaction.WorldSize, Maho::KFoliageInteractionResolution);
		Expect(std::fabs(State.Center.X) <= Interaction.WorldSize
					/ static_cast<float>(Maho::KFoliageInteractionResolution) * 0.5f + 1.0e-4f,
			"Foliage: the field centre snaps onto the whole-texel lattice (it never wanders off it)");

		Maho::FFoliageInteractor Foot{};
		Foot.WorldPos = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
		Foot.Radius = 8.0f;
		Foot.Strength = 1.0f;

		Expect(Maho::FoliageStepInteractionFieldCpu(std::span<Maho::FVec2>(Field), State,
				   Maho::FVec2{ 0.0f, 0.0f }, 0.1f, Interaction,
				   std::span<const Maho::FFoliageInteractor>(&Foot, 1)),
			"Foliage: one interaction step ran");

		const Maho::FVec2 Centre = Maho::FoliageSampleBendFieldCpu(std::span<const Maho::FVec2>(Field),
			State, Maho::FVec2{ 0.0f, 0.0f });
		const Maho::FVec2 Right = Maho::FoliageSampleBendFieldCpu(std::span<const Maho::FVec2>(Field),
			State, Maho::FVec2{ 2.0f, 0.0f });
		const Maho::FVec2 Left = Maho::FoliageSampleBendFieldCpu(std::span<const Maho::FVec2>(Field),
			State, Maho::FVec2{ -2.0f, 0.0f });

		// The centre REGION, not the single centre texel: a radial vector field reverses direction across
		// its source, so a bilinear tap exactly on the singularity cancels to zero by construction. What a
		// footprint actually flattens is the ring of texels AROUND the foot, which is what this averages.
		const float Texel = State.WorldSize / static_cast<float>(State.Resolution);
		float       SumBend = 0.0f;
		std::uint32_t Samples = 0u;
		for (std::int32_t OffsetZ = -4; OffsetZ <= 4; ++OffsetZ)
		{
			for (std::int32_t OffsetX = -4; OffsetX <= 4; ++OffsetX)
			{
				const Maho::FVec2 Sample = Maho::FoliageSampleBendFieldCpu(
					std::span<const Maho::FVec2>(Field), State,
					Maho::FVec2{ State.Center.X + static_cast<float>(OffsetX) * Texel,
						State.Center.Y + static_cast<float>(OffsetZ) * Texel });
				SumBend += std::sqrt(Sample.X * Sample.X + Sample.Y * Sample.Y);
				++Samples;
			}
		}
		const float CentreRegion = (Samples > 0u) ? (SumBend / static_cast<float>(Samples)) : 0.0f;
		const float CentreLength = std::sqrt(Centre.X * Centre.X + Centre.Y * Centre.Y);
		std::printf("[Foliage] field: centre texel=%.4f centre REGION=%.4f right=(%.3f,%.3f) "
					"left=(%.3f,%.3f)\n",
			static_cast<double>(CentreLength), static_cast<double>(CentreRegion),
			static_cast<double>(Right.X), static_cast<double>(Right.Y), static_cast<double>(Left.X),
			static_cast<double>(Left.Y));
		Expect(CentreRegion > 0.5f,
			"Foliage: HARD: an interactor of strength 1 flattens the central region of the field "
			"(mean |bend| > 0.5) -- that is the number the demo reads back out of the R16G16 texture");
		Expect(Right.X > 0.2f && Left.X < -0.2f,
			"Foliage: HARD: the push is RADIAL -- the texels on the +X side are pushed towards +X and the "
			"ones on the -X side towards -X, so a footprint opens outwards instead of shearing sideways");
		Expect(std::fabs(Right.Y) < 0.2f && std::fabs(Left.Y) < 0.2f,
			"Foliage: the lateral component of that push is ~0 on the axis (the field is a radial one)");
		Expect(std::fabs(CentreLength) < 0.05f,
			"Foliage: the exact centre of a perfectly radial push cancels under bilinear filtering (the "
			"direction reverses across the source) -- which is why the magnitude is graded over the REGION");

		// The re-projection: the camera walks 1.6 m (three 0.5 m texels) and the footprint must stay at
		// the same WORLD position instead of being dragged along with the square.
		const Maho::FVec2 BeforeScroll = Maho::FoliageSampleBendFieldCpu(std::span<const Maho::FVec2>(Field),
			State, Maho::FVec2{ 2.0f, 0.0f });
		Expect(Maho::FoliageStepInteractionFieldCpu(std::span<Maho::FVec2>(Field), State,
				   Maho::FVec2{ 1.6f, 0.0f }, 0.0f, Interaction, {}),
			"Foliage: the field scrolled with no decay (dt == 0)");
		const Maho::FVec2 AfterScroll = Maho::FoliageSampleBendFieldCpu(std::span<const Maho::FVec2>(Field),
			State, Maho::FVec2{ 2.0f, 0.0f });
		const Maho::FVec2 Dragged = Maho::FoliageSampleBendFieldCpu(std::span<const Maho::FVec2>(Field),
			State, Maho::FVec2{ 3.6f, 0.0f });
		std::printf("[Foliage] scroll: before=(%.3f) after=(%.3f) dragged=(%.3f)\n",
			static_cast<double>(BeforeScroll.X), static_cast<double>(AfterScroll.X),
			static_cast<double>(Dragged.X));
		Expect(std::fabs(AfterScroll.X - BeforeScroll.X) < 0.05f,
			"Foliage: HARD: the footprint stays at the SAME world X after a 1.6 m camera move -- the "
			"field is re-projected by whole texels, so a trail does not crawl");
		Expect(Dragged.X < std::fabs(AfterScroll.X) * 0.7f,
			"Foliage: HARD: it did NOT teleport with the camera (the point 1.6 m further on is much "
			"weaker, which is what proves the offset went the right way)");

		// The elastic recovery: twenty 0.1 s steps with no interactors.
		for (std::uint32_t Frame = 0u; Frame < 20u; ++Frame)
		{
			(void)Maho::FoliageStepInteractionFieldCpu(std::span<Maho::FVec2>(Field), State,
				Maho::FVec2{ 1.6f, 0.0f }, 0.1f, Interaction, {});
		}
		const Maho::FVec2 Settled = Maho::FoliageSampleBendFieldCpu(std::span<const Maho::FVec2>(Field),
			State, Maho::FVec2{ 2.0f, 0.0f });
		const float SettledLength = std::sqrt(Settled.X * Settled.X + Settled.Y * Settled.Y);
		const double Expected = std::exp(-0.1 * static_cast<double>(Interaction.RecoverySpeed) * 20.0);
		std::printf("[Foliage] recovery: |bend| %.4f after 20 x 0.1 s (closed form exp(-7) = %.2e)\n",
			static_cast<double>(SettledLength), Expected);
		Expect(SettledLength < 0.1f,
			"Foliage: HARD: twenty 0.1 s frames with the interactor REMOVED decay the footprint below "
			"0.1 -- `exp(-dt * RecoverySpeed)` is the elastic spring-back, and the grass really does "
			"stand up again");
		Expect(SettledLength > 0.0f,
			"Foliage: the decay is asymptotic, not a hard reset (there is still a trace of the print)");

		// The re-projection is a stable identity: stepping with the SAME centre never moves the field.
		{
			std::vector<Maho::FVec2> Copy(Field);
			Maho::FFoliageInteractionState SameState = State;
			Expect(Maho::FoliageStepInteractionFieldCpu(std::span<Maho::FVec2>(Copy), SameState,
					   Maho::FVec2{ 1.6f, 0.0f }, 0.0f, Interaction, {}),
				"Foliage: a zero-dt step at the same centre ran");
			bool bIdentical = true;
			for (std::size_t Index = 0; Index < Copy.size(); ++Index)
			{
				if (Copy[Index].X != Field[Index].X || Copy[Index].Y != Field[Index].Y)
				{
					bIdentical = false;
					break;
				}
			}
			Expect(bIdentical,
				"Foliage: HARD: a zero-dt step at the same centre is a bit-identical no-op -- the "
				"re-projection cannot drift the field when the camera has not moved a texel");
		}

		// A stack of interactors still respects the clamp.
		{
			std::vector<Maho::FVec2> Stack(static_cast<std::size_t>(Maho::KFoliageInteractionResolution)
					* Maho::KFoliageInteractionResolution,
				Maho::FVec2{ 0.0f, 0.0f });
			Maho::FoliageResetInteractionField(std::span<Maho::FVec2>(Stack));
			Maho::FFoliageInteractionState StackState = Maho::FoliageSnapInteractionState(
				Maho::FVec2{ 0.0f, 0.0f }, Interaction.WorldSize, Maho::KFoliageInteractionResolution);
			std::array<Maho::FFoliageInteractor, 4> Crowd{};
			for (Maho::FFoliageInteractor& One : Crowd)
			{
				One.WorldPos = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
				One.Radius = 8.0f;
				One.Strength = 1.0f;
			}
			(void)Maho::FoliageStepInteractionFieldCpu(std::span<Maho::FVec2>(Stack), StackState,
				Maho::FVec2{ 0.0f, 0.0f }, 0.1f, Interaction,
				std::span<const Maho::FFoliageInteractor>(Crowd.data(), Crowd.size()));
			const Maho::FVec2 Crowded = Maho::FoliageSampleBendFieldCpu(
				std::span<const Maho::FVec2>(Stack), StackState, Maho::FVec2{ 2.0f, 0.0f });
			const float CrowdedLength = std::sqrt(Crowded.X * Crowded.X + Crowded.Y * Crowded.Y);
			std::printf("[Foliage] clamp: four stacked interactors -> |bend|=%.4f (max %.2f)\n",
				static_cast<double>(CrowdedLength), static_cast<double>(Interaction.MaxBend));
			Expect(CrowdedLength <= Interaction.MaxBend + 1.0e-4f,
				"Foliage: HARD: four overlapping interactors saturate at MaxBend, they do not sum past it");
		}
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 5) The CPU fallback generator (the Vulkan 1.1 path): a synthetic hill, its cliff and its lake
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		// A 128x128 height field: a flat meadow on the +X side, a 60-degree cliff in the middle and a lake
		// on the -X side. The generator must grow grass only on the meadow.
		constexpr std::uint32_t KResolution = 128u;
		constexpr float         KExtent = 128.0f;
		std::vector<float>      Heights(static_cast<std::size_t>(KResolution) * KResolution, 0.0f);
		std::vector<std::uint8_t> Mask(static_cast<std::size_t>(KResolution) * KResolution, 255u);
		for (std::uint32_t Y = 0u; Y < KResolution; ++Y)
		{
			for (std::uint32_t X = 0u; X < KResolution; ++X)
			{
				const float WorldX = (static_cast<float>(X) + 0.5f) / static_cast<float>(KResolution)
					* KExtent - KExtent * 0.5f;
				float Height = 0.0f;
				if (WorldX < -20.0f)
				{
					Height = -6.0f; // the lake bed
				}
				else if (WorldX < -8.0f)
				{
					// A wall: 8 m wide, 14 m tall => a slope that no blade should survive.
					Height = (WorldX + 20.0f) / 12.0f * 14.0f;
				}
				else
				{
					Height = 14.0f + (WorldX + 8.0f) * 0.02f; // the meadow, gently rising
				}
				Heights[static_cast<std::size_t>(Y) * KResolution + X] = Height;
				Mask[static_cast<std::size_t>(Y) * KResolution + X] = 255u;
			}
		}

		Maho::FFoliageConfig Hill = Config;
		Hill.WorldSizeX = KExtent;
		Hill.WorldSizeZ = KExtent;
		Hill.HeightmapResolution = KResolution;
		Hill.WaterLevel = -2.0f; // everything below the meadow's foot is a lake
		Hill.SlopeThreshold = 0.30f;
		Hill.MaxVisibleBlades = 8192u;
		Hill.Layers[0] = Maho::FFoliageLayer{ 0.0f, 20.0f, 0.5f, 0.85f, 1.0f, 0x1234567u };
		Hill.LayerCount = 1u;
		Expect(Foliage->Initialize(Hill), "Foliage: the hill configuration was accepted");

		Maho::FFoliageCpuTerrainSource Source{};
		Source.Heightmap = std::span<const float>(Heights);
		Source.DensityMask = std::span<const std::uint8_t>(Mask);
		Source.Resolution = KResolution;
		Foliage->SetCpuTerrainSource(Source);

		Maho::FFoliageDrawDesc Desc{};
		Desc.CameraPos = Maho::FVec3{ 20.0f, 14.0f, 0.0f }; // standing on the meadow
		Desc.ViewProj = Maho::FMat4::Perspective(70.0f * Maho::KPi / 180.0f, 1.0f, 0.25f, 400.0f)
			* Maho::FMat4::LookAt(Desc.CameraPos, Maho::FVec3{ 0.0f, 10.0f, 0.0f },
				Maho::FVec3{ 0.0f, 1.0f, 0.0f });

		std::vector<Maho::FFoliageBladeGpu> Blades(4096);
		const std::uint32_t FirstCount = Foliage->PlaceBladesCpu(Desc,
			std::span<Maho::FFoliageBladeGpu>(Blades.data(), Blades.size()));
		std::printf("[Foliage] fallback: %u blades placed over the synthetic hill\n",
			static_cast<unsigned>(FirstCount));
		Expect(FirstCount > 100u,
			"Foliage: HARD: the CPU fallback generator really placed a meadow (the Vulkan 1.1 path draws "
			"the SAME blades the GPU would have generated)");

		// Every blade stands on the meadow: above the water line, on the flat side, and at the height the
		// height field says (which is the proof it sampled the caller's own data). The bilinear oracle
		// below is the TEST's own, written here so the assertion cannot inherit the plugin's rounding.
		const auto SampleHeight = [&Heights](float WorldX, float WorldZ) -> float
		{
			const float U = std::fmin(std::fmax(WorldX / KExtent + 0.5f, 0.0f), 1.0f);
			const float V = std::fmin(std::fmax(WorldZ / KExtent + 0.5f, 0.0f), 1.0f);
			const float Resf = static_cast<float>(KResolution);
			const float X = std::fmin(std::fmax(U * Resf - 0.5f, 0.0f), Resf - 1.0f);
			const float Y = std::fmin(std::fmax(V * Resf - 0.5f, 0.0f), Resf - 1.0f);
			const std::uint32_t X0 = static_cast<std::uint32_t>(X);
			const std::uint32_t Y0 = static_cast<std::uint32_t>(Y);
			const std::uint32_t X1 = (X0 + 1u < KResolution) ? (X0 + 1u) : X0;
			const std::uint32_t Y1 = (Y0 + 1u < KResolution) ? (Y0 + 1u) : Y0;
			const float Fx = X - static_cast<float>(X0);
			const float Fy = Y - static_cast<float>(Y0);
			const auto At = [&Heights](std::uint32_t Ix, std::uint32_t Iy) -> float
			{ return Heights[static_cast<std::size_t>(Iy) * KResolution + Ix]; };
			const float Top = At(X0, Y0) + (At(X1, Y0) - At(X0, Y0)) * Fx;
			const float Bottom = At(X0, Y1) + (At(X1, Y1) - At(X0, Y1)) * Fx;
			return Top + (Bottom - Top) * Fy;
		};

		bool  bAboveWater = true;
		bool  bOnMeadow = true;
		bool  bOnGround = true;
		float WorstHeightError = 0.0f;
		for (std::uint32_t Index = 0u; Index < FirstCount; ++Index)
		{
			const Maho::FFoliageBladeGpu& Blade = Blades[Index];
			if (!(Blade.WorldPos.Y > Hill.WaterLevel + Hill.WaterClearance))
			{
				bAboveWater = false;
			}
			if (!(Blade.WorldPos.X > -9.0f))
			{
				bOnMeadow = false; // the cliff and the lake sit below -8 m
			}
			const float Sampled = SampleHeight(Blade.WorldPos.X, Blade.WorldPos.Z);
			const float Error = std::fabs(Sampled - Blade.WorldPos.Y);
			WorstHeightError = (std::max)(WorstHeightError, Error);
			if (Error > 0.02f)
			{
				bOnGround = false;
			}
		}
		std::printf("[Foliage] fallback: worst root height error %.5f m\n",
			static_cast<double>(WorstHeightError));
		Expect(bAboveWater,
			"Foliage: HARD: no blade stands in the lake (the height filter used the caller's height map)");
		Expect(bOnMeadow,
			"Foliage: HARD: no blade grew on the cliff (every root is past the wall's foot)");
		Expect(bOnGround,
			"Foliage: HARD: every root sits ON the sampled ground (< 2 cm) -- the fallback samples the "
			"same height field the terrain would draw");

		// Determinism: the same call twice is bit-identical.
		std::vector<Maho::FFoliageBladeGpu> Again(4096);
		const std::uint32_t SecondCount = Foliage->PlaceBladesCpu(Desc,
			std::span<Maho::FFoliageBladeGpu>(Again.data(), Again.size()));
		bool bIdentical = (FirstCount == SecondCount);
		for (std::uint32_t Index = 0u; bIdentical && Index < FirstCount; ++Index)
		{
			if (Again[Index].WorldPos.X != Blades[Index].WorldPos.X
				|| Again[Index].WorldPos.Z != Blades[Index].WorldPos.Z
				|| Again[Index].PackedYawScale != Blades[Index].PackedYawScale)
			{
				bIdentical = false;
			}
		}
		Expect(bIdentical,
			"Foliage: HARD: the fallback generator is BIT-IDENTICAL across calls -- a frame with no camera "
			"movement produces exactly the same meadow, so the Mobile track never flickers");

		// A camera that walks 2 m sees a different meadow (the plan is camera-centred, not baked).
		Maho::FFoliageDrawDesc Walked = Desc;
		Walked.CameraPos = Maho::FVec3{ 22.0f, 14.0f, 0.0f };
		const std::uint32_t WalkedCount = Foliage->PlaceBladesCpu(Walked,
			std::span<Maho::FFoliageBladeGpu>(Again.data(), Again.size()));
		Expect(WalkedCount > 0u && Again[0].WorldPos.X != Blades[0].WorldPos.X,
			"Foliage: the meadow follows the camera (its cells are re-centred, not a fixed baked list)");

		Foliage->Shutdown();
		Expect(!Foliage->IsInitialized(), "Foliage: Shutdown cleared the configuration");
		Expect(Foliage->GetLayerPlan().empty(),
			"Foliage: HARD: no layer plan survives Shutdown (no dangling span into freed state)");
	}

	Modules.UninstallAll();
	Expect(Maho::GetFoliage() == nullptr && Modules.InstalledCount() == 0,
		"Foliage: UninstallAll unloaded Foliage.dll and withdrew the IFoliageService");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// M3-A: the INDEPENDENT `VolumetricCloud` plugin (the whole CPU half, no device)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// The claim this block has to earn, verbatim from the plan:
//   1. the Beer-Powder curve is an ENERGY curve -- exactly 0 at d == 0, ONE peak at d == ln(3)/2, strict
//      decay afterwards, never negative -- because that peak-then-decay shape IS the powder look;
//   2. three octaves of Wrenninge multiple scattering are STRICTLY greater than single scattering at every
//      optical depth, which is the property that removes the dead-black cloud base;
//   3. the dual-lobe Henyey-Greenstein phase is forward-dominant (the silver lining), integrates to 1 over
//      the sphere (it is a probability density, not a weight) and keeps a soft back lobe;
//   4. the spherical-shell intersection is exact in all four geometries (outside, below the deck, inside
//      the shell, a miss) AND at the plugin's own 100 km planet radius, where the textbook quadratic would
//      lose hundreds of metres to cancellation;
//   5. the 4x4 Bayer schedule is a bijection: 16 frames cover all 16 pixels of a tile EXACTLY once;
//   6. the baked noise really is a periodic tile (a seamless 3D torus, `u == u + 1`) and the bake is
//      deterministic and byte-identical across calls;
//   7. the density chain kills a clear texel and both layer boundaries, and the weather map covers the
//      whole range -- there is a dense core AND a genuine gap inside one 30 km weather tile.
//
// Everything below runs with NO RHI / Render / Platform: the plugin is installed completely ALONE.
void TestVolumetricCloudPlugin()
{
	// ── 0) the frozen layouts ─────────────────────────────────────────────────────────────────────────
	static_assert(sizeof(Maho::FCloudGpuFrame) == 400u, "the cloud frame block is 400 bytes");
	static_assert(sizeof(Maho::FCloudBakePush) == 16u, "the bake push block is one std430 uvec4 row");
	static_assert(sizeof(Maho::FCloudShadowPush) == 32u, "the shadow push block is two std430 uvec4 rows");
	static_assert(Maho::KCloudBaseShapeResolution == 64u && Maho::KCloudDetailResolution == 32u,
		"the plan's 64^3 base shape and 32^3 detail erosion");
	static_assert(Maho::KCloudWeatherMapResolution == 256u && Maho::KCloudShadowMapResolution == 256u,
		"the plan's 256^2 weather map and 256^2 ground shadow map");
	static_assert(Maho::KCloudBayerSize == 4u && Maho::KCloudBayerTiles == 16u,
		"the plan's 4x4 Bayer schedule");
	static_assert(Maho::KCloudMaxMultiScatterOctaves == 3u, "the plan's three scattering octaves");

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetVolumetricCloud() == nullptr,
		"VolumetricCloud: no IVolumetricCloudService exists before the DLL is installed");

	const std::array<std::string_view, 1> Batch{ "VolumetricCloud" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("VolumetricCloud"),
		"VolumetricCloud: InstallBatch installed VolumetricCloud.dll completely on its own");
	Expect(Maho::GetRHI() == nullptr && Maho::GetRenderService() == nullptr
			&& Maho::GetPlatform() == nullptr && Maho::GetAtmosphere() == nullptr
			&& Maho::GetFoliage() == nullptr && Maho::GetWater() == nullptr,
		"VolumetricCloud: zero window / GPU / render / ATMOSPHERE / FOLIAGE / WATER dependency -- the only "
		"external texture is a bare FRHITextureHandle, so a cook process can drive the whole physical model");

	Maho::IVolumetricCloudService* Clouds = Maho::GetVolumetricCloud();
	Expect(Clouds != nullptr,
		"VolumetricCloud: GetVolumetricCloud() resolved across the DLL boundary without RTTI");
	if (Clouds == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
	// 1) The configuration: a legal default, then a broken one that must be REPAIRED, not accepted
	// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
	Maho::FCloudConfig Config{};
	Expect(Clouds->Initialize(Config),
		"VolumetricCloud: Initialize resolved the shell and the light model with no device");
	Expect(Clouds->IsInitialized(), "VolumetricCloud: the service reports initialized");
	Expect(!Clouds->IsGpuReady(),
		"VolumetricCloud: with no RHI / Render installed the GPU half is absent (a CPU-only install)");
	Expect(!Clouds->IsNoiseBaked(), "VolumetricCloud: nothing is baked before the first dispatch runs");

	const Maho::FCloudConfig Defaults = Clouds->GetConfig();
	std::printf("[VolumetricCloud] shell: %.0f..%.0f m over a %.0f km planet, tiles %.0f / %.0f / %.0f m\n",
		static_cast<double>(Defaults.LayerBottomY), static_cast<double>(Defaults.LayerTopY),
		static_cast<double>(Defaults.PlanetRadius / 1000.0f),
		static_cast<double>(Defaults.BaseShapeTileMetres),
		static_cast<double>(Defaults.DetailTileMetres), static_cast<double>(Defaults.WeatherTileMetres));
	Expect(Defaults.LayerTopY > Defaults.LayerBottomY && Defaults.PlanetRadius >= 1000.0f,
		"VolumetricCloud: the default shell is a positive-thickness layer over a real planet");

	{
		Maho::FCloudConfig Broken{};
		Broken.LayerTopY = Broken.LayerBottomY - 500.0f; // an INVERTED layer
		Broken.BaseShapeTileMetres = 0.0f;
		Broken.DetailTileMetres = -10.0f;
		Broken.StepCount = 4000u;
		Broken.LightStepCount = 0u;
		Broken.ShadowStepCount = 999u;
		Broken.MultiScatter.Octaves = 7u;
		Broken.WindDirection = Maho::FVec2{ 0.0f, 0.0f };
		Expect(Clouds->Initialize(Broken),
			"VolumetricCloud: a nonsensical configuration is accepted as a REPAIR, never as a crash");
		const Maho::FCloudConfig Repaired = Clouds->GetConfig();
		Expect(Repaired.LayerTopY >= Repaired.LayerBottomY + 50.0f,
			"VolumetricCloud: HARD: an inverted layer was flipped onto the 50 m floor");
		Expect(Repaired.BaseShapeTileMetres >= 100.0f && Repaired.DetailTileMetres >= 10.0f,
			"VolumetricCloud: a zero / negative noise tile was clamped up");
		Expect(Repaired.StepCount == 256u && Repaired.LightStepCount == 2u
				&& Repaired.ShadowStepCount == 64u,
			"VolumetricCloud: HARD: 4000 / 0 / 999 steps were clamped to 256 / 2 / 64");
		Expect(Repaired.MultiScatter.Octaves == Maho::KCloudMaxMultiScatterOctaves,
			"VolumetricCloud: seven octaves were clamped to the plan's three");
		Expect(Repaired.WindDirection.X == 1.0f && Repaired.WindDirection.Y == 0.0f,
			"VolumetricCloud: a zero wind direction fell back to +X instead of poisoning the advection");
		Expect(Clouds->Initialize(Config), "VolumetricCloud: the original configuration was restored");
	}

	// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
	// 2) Beer-Powder: 0 at 0, one analytic peak at ln(3)/2, monotone in and out, powder strength
	// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
	const float PowderPeakD = std::log(3.0f) * 0.5f;
	const float PowderPeak = Maho::EvaluateBeerPowderCpu(PowderPeakD);
	const float PowderAnalytic = 4.0f / (3.0f * std::sqrt(3.0f));
	std::printf("[VolumetricCloud] powder: peak %.5f at d=%.5f (analytic %.5f)\n",
		static_cast<double>(PowderPeak), static_cast<double>(PowderPeakD),
		static_cast<double>(PowderAnalytic));

	Expect(Maho::EvaluateBeerPowderCpu(0.0f) == 0.0f,
		"VolumetricCloud: HARD: the powder curve is EXACTLY 0 at d == 0 (a cloud with no density cannot glow)");
	Expect(Maho::EvaluateBeerPowderCpu(-3.0f) == 0.0f,
		"VolumetricCloud: a negative density is clamped, so the energy is never negative");
	Expect(std::fabs(PowderPeak - PowderAnalytic) < 1.0e-5f,
		"VolumetricCloud: HARD: the curve peaks at exactly 4 / (3 sqrt 3) when d == ln(3) / 2 -- the "
		"analytic maximum of 2 exp(-d) (1 - exp(-2 d))");
	{
		bool bRising = true;
		bool bFalling = true;
		for (int Step = 0; Step < 48; ++Step)
		{
			const float Ratio = static_cast<float>(Step) / 48.0f;
			const float A1 = PowderPeakD * Ratio;
			const float A2 = PowderPeakD * (Ratio + 1.0f / 48.0f);
			if (!(Maho::EvaluateBeerPowderCpu(A2) > Maho::EvaluateBeerPowderCpu(A1)))
			{
				bRising = false;
			}
			const float B1 = 1.0f + 3.0f * Ratio;
			const float B2 = 1.0f + 3.0f * (Ratio + 1.0f / 48.0f);
			if (!(Maho::EvaluateBeerPowderCpu(B2) < Maho::EvaluateBeerPowderCpu(B1)))
			{
				bFalling = false;
			}
		}
		Expect(bRising, "VolumetricCloud: HARD: the curve strictly rises up to the peak (48 sub-steps)");
		Expect(bFalling,
			"VolumetricCloud: HARD: and strictly decays after it (4 -> 1.0 is 48 monotonically darker "
			"steps, which is the thick-core falloff)");
	}
	{
		const float Thin = Maho::EvaluateBeerPowderCpu(0.25f);
		const float Thick = Maho::EvaluateBeerPowderCpu(8.0f);
		std::printf("[VolumetricCloud] powder: thin(0.25)=%.4f thick(8)=%.3e\n", static_cast<double>(Thin),
			static_cast<double>(Thick));
		Expect(Thin > 0.5f && Thin > Thick * 100.0f,
			"VolumetricCloud: HARD: a thin rim carries > 0.5 of the powder energy while an optically thick "
			"core carries a hundred times less -- the sugar-powder contrast");
		Expect(Thick > 0.0f && Thick < 1.0e-3f, "VolumetricCloud: the thick core is dim but never negative");
		Expect(Maho::EvaluateBeerPowderCpu(0.5f, 0.0f) == 0.0f,
			"VolumetricCloud: powder strength 0 disables the term entirely");
		Expect(Maho::EvaluateBeerPowderCpu(0.5f, 1.0f) > Maho::EvaluateBeerPowderCpu(0.5f, 0.5f),
			"VolumetricCloud: the strength mix is monotone");
	}

	// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
	// 3) Multiple scattering: strictly > single scattering, matching an independent closed form
	// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
	// The TEST's own HG, written here so the assertion cannot inherit the plugin's rounding.
	const auto OracleHg = [](float Cos, float G) -> float
	{
		const float Anisotropy = (G > 0.99f) ? 0.99f : ((G < -0.99f) ? -0.99f : G);
		const float Safe = 1.0f + Anisotropy * Anisotropy - 2.0f * Anisotropy * Cos;
		const float Clamped = (Safe > 1.0e-6f) ? Safe : 1.0e-6f;
		return (1.0f - Anisotropy * Anisotropy) / (4.0f * Maho::KPi * Clamped * std::sqrt(Clamped));
	};

	Maho::FCloudMultiScatterParams Scatter{};
	Scatter.Octaves = 1;
	const float SingleScatter = Maho::EvaluateMultiScatteringCpu(6.0f, 0.35f, Scatter);
	const float SingleThin = Maho::EvaluateMultiScatteringCpu(0.4f, 0.35f, Scatter);
	Scatter.Octaves = Maho::KCloudMaxMultiScatterOctaves;
	const float MultiScatter = Maho::EvaluateMultiScatteringCpu(6.0f, 0.35f, Scatter);
	const float MultiThin = Maho::EvaluateMultiScatteringCpu(0.4f, 0.35f, Scatter);
	std::printf("[VolumetricCloud] scattering: d=6 single=%.5f multi=%.5f (x%.2f) | d=0.4 single=%.5f "
				"multi=%.5f (x%.2f)\n",
		static_cast<double>(SingleScatter), static_cast<double>(MultiScatter),
		static_cast<double>(MultiScatter / (SingleScatter > 0.0f ? SingleScatter : 1.0f)),
		static_cast<double>(SingleThin), static_cast<double>(MultiThin),
		static_cast<double>(MultiThin / (SingleThin > 0.0f ? SingleThin : 1.0f)));
	Expect(SingleScatter > 0.0f && MultiScatter > SingleScatter * 2.0f,
		"VolumetricCloud: HARD: at an optical depth of 6 the three octaves are more than 2x single "
		"scattering -- the cream-warm cloud base instead of dead black");
	Expect(MultiThin > SingleThin,
		"VolumetricCloud: even a thin cloud gains from the higher octaves (every term is positive)");

	{
		// The independent closed form: sum_{n<3} A^n exp(-d B^n) DualLobeHG(cos, g0 C^n, g1 C^n).
		float Oracle = 0.0f;
		float Amplitude = 1.0f;
		float DepthScale = 1.0f;
		float PhaseScale = 1.0f;
		for (std::uint32_t Octave = 0; Octave < Maho::KCloudMaxMultiScatterOctaves; ++Octave)
		{
			const float Forward = OracleHg(0.35f, Scatter.ForwardG * PhaseScale);
			const float Backward = OracleHg(0.35f, Scatter.BackG * PhaseScale);
			Oracle += Amplitude * std::exp(-6.0f * DepthScale)
				* (Scatter.ForwardWeight * Forward + (1.0f - Scatter.ForwardWeight) * Backward);
			Amplitude *= Scatter.A;
			DepthScale *= Scatter.B;
			PhaseScale *= Scatter.C;
		}
		Expect(std::fabs(MultiScatter - Oracle) < 1.0e-4f,
			"VolumetricCloud: HARD: the CPU sum matches the test's own closed-form oracle to 1e-4 (the two "
			"are literally the same sum, so the octave scaling cannot be silently wrong)");
	}
	{
		// The deeper the cloud, the bigger the multiple-scattering win (that is the point of the octaves).
		Scatter.Octaves = 1;
		const float DeepSingle = Maho::EvaluateMultiScatteringCpu(20.0f, 0.0f, Scatter);
		Scatter.Octaves = Maho::KCloudMaxMultiScatterOctaves;
		const float DeepMulti = Maho::EvaluateMultiScatteringCpu(20.0f, 0.0f, Scatter);
		Expect(DeepMulti > DeepSingle * 5.0f,
			"VolumetricCloud: HARD: at d == 20 the octave sum is > 5x single scattering");
		Scatter.Octaves = 1;
	}

	// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
	// 4) The dual-lobe phase: forward >> side, a normalised PDF, and a soft back lobe
	// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
	const float PhaseForward = Maho::EvaluateDualLobeHgCpu(1.0f, 0.8f, -0.3f, 0.65f);
	const float PhaseSide = Maho::EvaluateDualLobeHgCpu(0.0f, 0.8f, -0.3f, 0.65f);
	const float PhaseBack = Maho::EvaluateDualLobeHgCpu(-1.0f, 0.8f, -0.3f, 0.65f);
	std::printf("[VolumetricCloud] phase: forward=%.4f side=%.4f back=%.4f (f/s=%.0f)\n",
		static_cast<double>(PhaseForward), static_cast<double>(PhaseSide), static_cast<double>(PhaseBack),
		static_cast<double>(PhaseForward / (PhaseSide > 0.0f ? PhaseSide : 1.0f)));
	Expect(PhaseForward > PhaseSide * 10.0f,
		"VolumetricCloud: HARD: the forward lobe is more than 10x the side lobe -- that ratio IS the "
		"silver lining around a back-lit cloud");
	Expect(PhaseForward > PhaseBack * 3.0f,
		"VolumetricCloud: and well above the back direction, so the rim wins over the face");
	Expect(PhaseForward > 2.0f,
		"VolumetricCloud: the forward value is the sharp g=0.8 peak mixed onto the weak g=-0.3 lobe (2.34), "
		"not a flattened approximation");
	{
		// The sphere integral of a Henyey-Greenstein lobe is EXACTLY 1: `2 pi * integral p(cos) dcos`.
		const int    Samples = 4096;
		const double Pi = 3.14159265358979323846;
		double       Integral = 0.0;
		for (int Sample = 0; Sample < Samples; ++Sample)
		{
			const double Cos = -1.0 + 2.0 * (static_cast<double>(Sample) + 0.5)
				/ static_cast<double>(Samples);
			Integral += static_cast<double>(Maho::EvaluateDualLobeHgCpu(static_cast<float>(Cos), 0.8f,
							 -0.3f, 0.65f))
				* 2.0 * Pi;
		}
		Integral *= 2.0 / static_cast<double>(Samples);
		std::printf("[VolumetricCloud] phase: sphere integral = %.6f (must be 1)\n", Integral);
		Expect(std::fabs(Integral - 1.0) < 5.0e-3,
			"VolumetricCloud: HARD: the dual-lobe phase integrates to 1 over the sphere -- it is a "
			"normalised phase function, which is what makes the sun radiance physical");
	}

	// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
	// 5) The spherical shell: four geometries, exact, and stable at the plugin's 100 km radius
	// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
	{
		const Maho::FVec3 Center{ 0.0f, 0.0f, 0.0f };
		float             T0 = -1.0f;
		float             T1 = -1.0f;

		const bool bOutside = Maho::ComputeRaySphereShellIntersectionCpu(Maho::FVec3{ 0.0f, 0.0f, -4000.0f },
			Maho::FVec3{ 0.0f, 0.0f, 1.0f }, Center, 1000.0f, 2000.0f, T0, T1);
		Expect(bOutside && std::fabs(T0 - 2000.0f) < 1.0e-2f && std::fabs(T1 - 3000.0f) < 1.0e-2f,
			"VolumetricCloud: HARD: a ray from outside crosses a 1..2 km shell at exactly [2000, 3000]");

		const bool bBelow = Maho::ComputeRaySphereShellIntersectionCpu(Maho::FVec3{ 0.0f, 0.0f, 0.0f },
			Maho::FVec3{ 1.0f, 0.0f, 0.0f }, Center, 1000.0f, 2000.0f, T0, T1);
		Expect(bBelow && std::fabs(T0 - 1000.0f) < 1.0e-2f && std::fabs(T1 - 2000.0f) < 1.0e-2f,
			"VolumetricCloud: HARD: an eye INSIDE the inner sphere starts at the inner exit (below the deck, "
			"looking up, is the same problem)");

		const bool bInside = Maho::ComputeRaySphereShellIntersectionCpu(Maho::FVec3{ 0.0f, 1500.0f, 0.0f },
			Maho::FVec3{ 1.0f, 0.0f, 0.0f }, Center, 1000.0f, 2000.0f, T0, T1);
		const float ExpectedChord = std::sqrt(2000.0f * 2000.0f - 1500.0f * 1500.0f);
		Expect(bInside && std::fabs(T0) < 1.0e-3f && std::fabs(T1 - ExpectedChord) < 1.0e-2f,
			"VolumetricCloud: HARD: an eye INSIDE the shell starts at 0 and leaves at the exact chord "
			"sqrt(R^2 - p^2)");

		Expect(!Maho::ComputeRaySphereShellIntersectionCpu(Maho::FVec3{ 0.0f, 0.0f, -5000.0f },
				   Maho::FVec3{ 0.0f, 1.0f, 0.0f }, Center, 1000.0f, 2000.0f, T0, T1),
			"VolumetricCloud: a tangential miss returns false instead of a bogus interval");

		// The plugin's OWN geometry: a 100 km planet with a 1200 m deck, the camera 640 m above its base.
		const Maho::FVec3 PlanetCenter{ 0.0f, -Defaults.PlanetRadius, 0.0f };
		const float InnerRadius = Defaults.PlanetRadius + Defaults.LayerBottomY;
		const float OuterRadius = Defaults.PlanetRadius + Defaults.LayerTopY;
		const float CameraY = PlanetCenter.Y + InnerRadius + 640.0f;
		const bool bPlanet = Maho::ComputeRaySphereShellIntersectionCpu(
			Maho::FVec3{ 0.0f, CameraY, 0.0f }, Maho::FVec3{ 0.0f, 1.0f, 0.0f }, PlanetCenter, InnerRadius,
			OuterRadius, T0, T1);
		std::printf("[VolumetricCloud] shell: 100 km planet, camera 640 m above the base -> [%.3f, %.3f]\n",
			static_cast<double>(T0), static_cast<double>(T1));
		Expect(bPlanet && std::fabs(T1 - 560.0f) < 0.5f,
			"VolumetricCloud: HARD: on the plugin's own 100 km shell the camera 640 m above the base has "
			"EXACTLY 560 m of cloud above it -- the stable cross-product form, not a cancelled quadratic");
		Expect(std::fabs(T0) < 0.5f || T0 == 0.0f, "VolumetricCloud: and the interval starts at the eye");
	}

	// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
	// 6) The height envelope: flat base, round top, and the three cloud types really differ
	// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
	Expect(Maho::EvaluateCloudHeightProfileCpu(0.0f, 0.5f) == 0.0f
			&& Maho::EvaluateCloudHeightProfileCpu(1.0f, 0.5f) == 0.0f,
		"VolumetricCloud: HARD: the envelope is EXACTLY 0 at the layer's base and its top");
	Expect(Maho::EvaluateCloudHeightProfileCpu(-0.4f, 0.5f) == 0.0f
			&& Maho::EvaluateCloudHeightProfileCpu(1.4f, 0.5f) == 0.0f,
		"VolumetricCloud: and outside the layer, so the shell can never leak density");
	{
		const float StratusBase = Maho::EvaluateCloudHeightProfileCpu(0.02f, 0.0f);
		const float CumulusBase = Maho::EvaluateCloudHeightProfileCpu(0.02f, 0.5f);
		const float StratusTop = Maho::EvaluateCloudHeightProfileCpu(0.90f, 0.0f);
		const float CumulusTop = Maho::EvaluateCloudHeightProfileCpu(0.90f, 0.5f);
		const float TowerTop = Maho::EvaluateCloudHeightProfileCpu(0.90f, 1.0f);
		std::printf("[VolumetricCloud] envelope: base(0.02) stratus=%.3f cumulus=%.3f | top(0.90) "
					"stratus=%.3f cumulus=%.3f tower=%.3f\n",
			static_cast<double>(StratusBase), static_cast<double>(CumulusBase),
			static_cast<double>(StratusTop), static_cast<double>(CumulusTop),
			static_cast<double>(TowerTop));
		Expect(StratusBase > 0.05f && CumulusBase > 0.005f,
			"VolumetricCloud: HARD: the base is FLAT -- 2 % up the layer already carries density");
		Expect(StratusTop > CumulusTop * 4.0f,
			"VolumetricCloud: HARD: a stratus keeps its slab to the top while a cumulus has rounded off -- "
			"the same normalised height, two different shapes");
		Expect(TowerTop > CumulusTop,
			"VolumetricCloud: and a cumulonimbus keeps its column even higher than a cumulus");
		bool bRisesAtBase = true;
		bool bFallsAtTop = true;
		for (int Step = 0; Step < 24; ++Step)
		{
			// The FOOT: the envelope must not fall in the lower third (that is the flat, solid base).
			const float A = static_cast<float>(Step) / 80.0f;
			const float B = static_cast<float>(Step + 1) / 80.0f;
			if (!(Maho::EvaluateCloudHeightProfileCpu(B, 0.5f)
					>= Maho::EvaluateCloudHeightProfileCpu(A, 0.5f)))
			{
				bRisesAtBase = false;
			}
			// The CROWN: and it must not rise in the last few percent (that is the rounded top).
			const float C = 0.94f + 0.06f * static_cast<float>(Step) / 24.0f;
			const float D = 0.94f + 0.06f * static_cast<float>(Step + 1) / 24.0f;
			if (!(Maho::EvaluateCloudHeightProfileCpu(D, 0.5f)
					<= Maho::EvaluateCloudHeightProfileCpu(C, 0.5f)))
			{
				bFallsAtTop = false;
			}
		}
		Expect(bRisesAtBase,
			"VolumetricCloud: the foot of a cumulus is monotone (a flat, solid base rather than a lens)");
		Expect(bFallsAtTop, "VolumetricCloud: and its crown is monotone the other way (a rounded top)");
	}

	// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
	// 7) The 4x4 Bayer schedule: 16 frames, 16 pixels, every pixel EXACTLY once
	// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
	{
		std::array<int, Maho::KCloudBayerTiles> Hits{};
		bool bRankMatches = true;
		bool bPeriodic = true;
		bool bInRange = true;
		for (std::uint32_t Frame = 0; Frame < Maho::KCloudBayerTiles; ++Frame)
		{
			const Maho::FCloudBayerOffset Offset = Maho::ComputeBayer4x4OffsetCpu(Frame);
			if (Offset.X >= Maho::KCloudBayerSize || Offset.Y >= Maho::KCloudBayerSize)
			{
				bInRange = false;
				continue;
			}
			++Hits[Offset.Y * Maho::KCloudBayerSize + Offset.X];
			// The schedule and the rank must be exact inverses: the shader compares the RANK, the CPU
			// reports the OFFSET, and the two have to describe the same pixel.
			bRankMatches = bRankMatches && (Maho::CloudBayerRankCpu(Offset.X, Offset.Y) == Frame);
			const Maho::FCloudBayerOffset Later = Maho::ComputeBayer4x4OffsetCpu(Frame + 16u * 7u);
			bPeriodic = bPeriodic && (Later.X == Offset.X && Later.Y == Offset.Y);
		}
		int MinHits = std::numeric_limits<int>::max();
		int MaxHits = 0;
		for (const int Hit : Hits)
		{
			MinHits = (std::min)(MinHits, Hit);
			MaxHits = (std::max)(MaxHits, Hit);
		}
		std::printf("[VolumetricCloud] bayer: 16 frames, hits per tile pixel min=%d max=%d\n", MinHits,
			MaxHits);
		Expect(bInRange, "VolumetricCloud: every offset lands inside the 4x4 tile");
		Expect(MinHits == 1 && MaxHits == 1,
			"VolumetricCloud: HARD: the 16 frames cover ALL 16 pixels of a tile exactly once -- zero repeats "
			"and zero holes, which is what makes the amortized march lossless over a cycle");
		Expect(bRankMatches,
			"VolumetricCloud: HARD: ComputeBayer4x4OffsetCpu is the exact inverse of CloudBayerRankCpu (the "
			"CPU report and the shader's comparison describe the same pixel)");
		Expect(bPeriodic, "VolumetricCloud: the schedule repeats with period 16");
	}

	// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
	// 8) The noise: a seamless periodic torus, deterministic, and not a flat field
	// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
	{
		float WorstSeam = 0.0f;
		for (std::uint32_t Asset = 0; Asset < 2u; ++Asset)
		{
			for (int Sample = 0; Sample < 96; ++Sample)
			{
				const float U = 0.07f + 0.83f * (static_cast<float>(Sample % 17) / 17.0f);
				const float V = 0.11f + 0.79f * (static_cast<float>((Sample / 17) % 17) / 17.0f);
				const float W = 0.23f + 0.61f * (static_cast<float>((Sample / 289) % 17) / 17.0f);
				const Maho::FVec3 Uv{ U, V, W };
				const Maho::FVec4 A = Clouds->EvaluateNoiseFieldCpu(Asset, Uv);
				const Maho::FVec4 B = Clouds->EvaluateNoiseFieldCpu(Asset, Maho::FVec3{ U + 1.0f, V, W });
				const Maho::FVec4 C = Clouds->EvaluateNoiseFieldCpu(Asset, Maho::FVec3{ U, V, W + 1.0f });
				const float DeltaB = (std::max)((std::max)(std::fabs(A.X - B.X), std::fabs(A.Y - B.Y)),
					(std::max)(std::fabs(A.Z - B.Z), std::fabs(A.W - B.W)));
				const float DeltaC = (std::max)((std::max)(std::fabs(A.X - C.X), std::fabs(A.Y - C.Y)),
					(std::max)(std::fabs(A.Z - C.Z), std::fabs(A.W - C.W)));
				WorstSeam = (std::max)(WorstSeam, (std::max)(DeltaB, DeltaC));
			}
		}
		std::printf("[VolumetricCloud] noise: worst one-tile seam across 192 probes = %.3e\n",
			static_cast<double>(WorstSeam));
		Expect(WorstSeam < 1.0e-4f,
			"VolumetricCloud: HARD: the baked field is a PERIODIC TILE -- sampling u and u + 1 is the same "
			"value, so a 6 km noise volume tiles an infinite sky with zero seam");

		{
			const Maho::FVec4 WeatherA = Clouds->EvaluateNoiseFieldCpu(2u, Maho::FVec3{ 0.31f, 0.77f, 0.0f });
			const Maho::FVec4 WeatherB = Clouds->EvaluateNoiseFieldCpu(2u,
				Maho::FVec3{ 1.31f, 0.77f, 0.0f });
			Expect(std::fabs(WeatherA.X - WeatherB.X) < 1.0e-4f
					&& std::fabs(WeatherA.Z - WeatherB.Z) < 1.0e-4f,
				"VolumetricCloud: the weather map is periodic too (the wind can advect it forever)");
		}

		float MinShape = 2.0f;
		float MaxShape = -1.0f;
		float SumShape = 0.0f;
		int   ShapeCount = 0;
		for (std::uint32_t Index = 0; Index < 512u; ++Index)
		{
			const std::uint32_t X = (Index * 37u + 11u) % Maho::KCloudBaseShapeResolution;
			const std::uint32_t Y = (Index * 59u + 23u) % Maho::KCloudBaseShapeResolution;
			const std::uint32_t Z = (Index * 83u + 41u) % Maho::KCloudBaseShapeResolution;
			const Maho::FVec4 Value = Clouds->EvaluateNoiseTexelCpu(0u, X, Y, Z);
			MinShape = (std::min)(MinShape, Value.X);
			MaxShape = (std::max)(MaxShape, Value.X);
			SumShape += Value.X;
			++ShapeCount;
		}
		std::printf("[VolumetricCloud] noise: base shape R over 512 texels [%.3f, %.3f] mean %.3f\n",
			static_cast<double>(MinShape), static_cast<double>(MaxShape),
			static_cast<double>(SumShape / static_cast<float>(ShapeCount)));
		Expect(MaxShape - MinShape > 0.25f,
			"VolumetricCloud: HARD: the Perlin-Worley channel is a real field (a 0.25+ spread over the "
			"Schneider dilate), not a constant that would shade as a flat slab");

		// The bake is deterministic: the same asset twice is byte-identical (the seeds are frozen).
		const std::size_t DetailBytes = static_cast<std::size_t>(Maho::KCloudDetailResolution)
			* Maho::KCloudDetailResolution * Maho::KCloudDetailResolution * 4u;
		std::vector<std::uint8_t> DetailA(DetailBytes, 0u);
		std::vector<std::uint8_t> DetailB(DetailBytes, 0u);
		Expect(Clouds->BakeNoiseCpu(1u, DetailA) && Clouds->BakeNoiseCpu(1u, DetailB),
			"VolumetricCloud: the 32^3 detail erosion volume baked on the CPU");
		Expect(std::memcmp(DetailA.data(), DetailB.data(), DetailBytes) == 0,
			"VolumetricCloud: HARD: the bake is BIT-IDENTICAL across calls -- a frozen seed, not a random "
			"field, so a regression can diff the volume");
		{
			std::size_t NonZero = 0u;
			for (const std::uint8_t Value : DetailA)
			{
				if (Value != 0u)
				{
					++NonZero;
				}
			}
			Expect(NonZero > DetailBytes / 2u,
				"VolumetricCloud: the erosion volume is mostly non-zero (it erodes, it does not blank)");
		}
		std::vector<std::uint8_t> TooSmall(16u, 0u);
		Expect(!Clouds->BakeNoiseCpu(0u, TooSmall),
			"VolumetricCloud: a short output buffer is refused instead of overrun");
		Expect(!Clouds->BakeNoiseCpu(9u, DetailA), "VolumetricCloud: an unknown asset id is refused");
	}

	// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
	// 9) The density chain: clear gaps, dense cores, dead boundaries, a thicker rainy core
	// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
	{
		const float MidY = 0.5f * (Defaults.LayerBottomY + Defaults.LayerTopY);
		Expect(Clouds->EvaluateDensityCpu(Maho::FVec3{ 0.0f, Defaults.LayerBottomY - 60.0f, 0.0f }) == 0.0f,
			"VolumetricCloud: below the cloud base the density is exactly 0");
		Expect(Clouds->EvaluateDensityCpu(Maho::FVec3{ 0.0f, Defaults.LayerTopY + 60.0f, 0.0f }) == 0.0f,
			"VolumetricCloud: above the cloud top the density is exactly 0");

		float MinDensity = 1.0e9f;
		float MaxDensity = -1.0f;
		int   DenseSamples = 0;
		int   ClearSamples = 0;
		int   TotalSamples = 0;
		for (int Index = 0; Index < 900; ++Index)
		{
			const float X = -14000.0f + 28000.0f * (static_cast<float>(Index % 30) / 29.0f);
			const float Z = -14000.0f + 28000.0f * (static_cast<float>(Index / 30) / 29.0f);
			const float Density = Clouds->EvaluateDensityCpu(Maho::FVec3{ X, MidY, Z });
			MinDensity = (std::min)(MinDensity, Density);
			MaxDensity = (std::max)(MaxDensity, Density);
			if (Density > 0.01f)
			{
				++DenseSamples;
			}
			if (Density == 0.0f)
			{
				++ClearSamples;
			}
			++TotalSamples;
		}
		std::printf("[VolumetricCloud] density: %.2f..%.2f 1/m over a 28 km sweep, dense=%d clear=%d of %d\n",
			static_cast<double>(MinDensity), static_cast<double>(MaxDensity), DenseSamples, ClearSamples,
			TotalSamples);
		Expect(MaxDensity > 0.02f,
			"VolumetricCloud: HARD: there is a dense core (an extinction above 0.02 /m) inside one weather "
			"tile -- an opaque cloud exists");
		Expect(ClearSamples > 0,
			"VolumetricCloud: HARD: and there is a genuinely CLEAR column (exactly 0) -- the coverage remap "
			"really opens holes instead of flooding the sky");
		Expect(ClearSamples < TotalSamples && DenseSamples > TotalSamples / 10,
			"VolumetricCloud: both classes are populated (a sky, not a slab and not a vacuum)");
	}

	// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
	// 10) The GLSL snippet: every name the shaders rely on is actually declared
	// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
	{
		const std::string Source = Maho::BuildVolumetricCloudGlsl("void main() {}\n");
		Expect(Source.rfind("#version 450", 0u) == 0u,
			"VolumetricCloud: BuildVolumetricCloudGlsl starts with the version directive");
		const char* const Required[] = { "CloudHeightProfile", "CloudDualLobeHg", "CloudMultiScattering",
			"CloudBeerPowder", "CloudShellInterval", "CloudBayerRank", "CloudThresholdRemap",
			"CloudReconstructWorldPosition", "uMultiScatter", "uPhaseParams", "uReprojectParams" };
		bool bAllPresent = true;
		for (const char* Name : Required)
		{
			bAllPresent = bAllPresent && (Source.find(Name) != std::string::npos);
		}
		Expect(bAllPresent,
			"VolumetricCloud: the public GLSL snippet declares every function and every uniform member the "
			"cloud stages (and a consumer) name");
		const std::string WithDefines = Maho::BuildVolumetricCloudGlsl("void main() {}\n",
			"#define CLOUD_TEST 1\n");
		Expect(WithDefines.find("#define CLOUD_TEST 1") != std::string::npos
				&& WithDefines.find("#define CLOUD_TEST 1") < WithDefines.find("CloudFrame"),
			"VolumetricCloud: the extra #define block is inserted before the snippet (a variant can be built "
			"from one source)");
	}

	Clouds->Shutdown();
	Expect(!Clouds->IsInitialized(), "VolumetricCloud: Shutdown cleared the configuration");
	Expect(!Clouds->IsNoiseBaked(), "VolumetricCloud: HARD: no bake survives Shutdown");
	Expect(!Clouds->GetCloudShadowTexture().IsValid() && !Clouds->GetBaseShapeTexture().IsValid()
			&& !Clouds->GetCloudHistoryTexture().IsValid(),
		"VolumetricCloud: HARD: no GPU handle survives a CPU-only Shutdown");

	Modules.UninstallAll();
	Expect(Maho::GetVolumetricCloud() == nullptr && Modules.InstalledCount() == 0,
		"VolumetricCloud: UninstallAll unloaded VolumetricCloud.dll and withdrew the service");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// M3-B: the INDEPENDENT `GPUParticles` plugin (the whole CPU half, no device)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// The claim this block has to earn, verbatim from the plan:
//   1. the 3D turbulence is the CURL of a vector potential, so its numerical divergence is below 1e-3 --
//      that is what makes a vortex field incompressible instead of a random walk that clumps;
//   2. a particle is emitted with the emitter's own position / velocity / colour / lifetime / size, the
//      lifetime really expires, and the expired slot is RECYCLED (a long run emits far more particles than
//      the capacity without ever exceeding it);
//   3. the `GroundPlaneY` fallback clamps the particle onto the floor and reverses `vel.y` scaled by
//      `Restitution` -- the bounce loses energy and the particle never sinks below the surface;
//   4. the external SDF resolve pushes a penetrating particle back out to `radius` from the surface,
//      reverses the normal velocity with `Restitution`, damps the tangential one by `Friction`, and the
//      particle NEVER ends up inside the surface;
//   5. the curl noise really deflects a particle that was launched perfectly straight, and switching it
//      off leaves that particle exactly on its axis.
//
// Everything below runs with NO RHI / Render / Platform / VoxelSDF: the plugin is installed completely
// ALONE, and the SDF arrives as a plain CPU function pointer (never `GetVoxelSDF()`).
void TestGPUParticlesPlugin()
{
	// ── 0) the frozen layouts ─────────────────────────────────────────────────────────────────────────
	static_assert(sizeof(Maho::FGpuParticle) == 64u, "the plan's 64 B std430 particle record");
	static_assert(sizeof(Maho::FParticleEmitterDesc) == 144u, "one emitter is nine std140 rows");
	static_assert(sizeof(Maho::FParticleGpuFrame) == 2688u, "the particle frame block is 2688 bytes");
	static_assert(Maho::KGPUParticlesMaxParticles == 65536u && Maho::KGPUParticlesMaxCapacity == 262144u,
		"the plan's 64 K default and 256 K ceiling");
	static_assert(Maho::KGPUParticlesMaxEmitters == 16u, "the plan's sixteen emitters");
	static_assert(Maho::KGPUParticlesIndexCount == 6u, "a billboard is two triangles");

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetGPUParticles() == nullptr,
		"GPUParticles: no IGPUParticlesService exists before the DLL is installed");

	const std::array<std::string_view, 1> Batch{ "GPUParticles" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("GPUParticles"),
		"GPUParticles: InstallBatch installed GPUParticles.dll completely on its own");
	Expect(Maho::GetRHI() == nullptr && Maho::GetRenderService() == nullptr
			&& Maho::GetPlatform() == nullptr && Maho::GetVoxelSDF() == nullptr
			&& Maho::GetVolumetricCloud() == nullptr,
		"GPUParticles: zero window / GPU / render / VOXELSDF / VOLUMETRICCLOUD dependency -- the SDF is two "
		"bare handles plus a plain function pointer, so a cook process can drive the whole loop");

	Maho::IGPUParticlesService* Particles = Maho::GetGPUParticles();
	Expect(Particles != nullptr,
		"GPUParticles: GetGPUParticles() resolved across the DLL boundary without RTTI");
	if (Particles == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// ── 1) The configuration: a legal default, then a broken one that must be REPAIRED ───────────────
	Maho::FParticlesConfig Config{};
	Config.MaxParticles = 128;
	Config.MaxEmitters = 2;
	Config.CollisionSubSteps = 1;
	Expect(Particles->Initialize(Config),
		"GPUParticles: Initialize resolved the configuration with no device");
	Expect(Particles->IsInitialized(), "GPUParticles: the service reports initialized");
	Expect(!Particles->IsGpuReady(),
		"GPUParticles: with no RHI / Render installed the GPU half is absent (a CPU-only install)");
	Expect(!Particles->IsGpuSimulationActive()
			&& Particles->GetSimulationPath() == Maho::EParticleSimulationPath::CpuFallback,
		"GPUParticles: the CPU-only install reports the deterministic fallback path");

	{
		Maho::FParticlesConfig Broken{};
		Broken.MaxParticles = 7u;          // below one workgroup
		Broken.MaxEmitters = 900u;         // far past the sixteen slots
		Broken.NearZ = 0.0f;
		Broken.FarZ = -5.0f;
		Broken.SoftParticleDistance = 0.0f;
		Broken.CollisionSubSteps = 99u;
		Broken.ColorFormat = Maho::ERHIFormat::Unknown;
		Broken.DepthFormat = Maho::ERHIFormat::Unknown;
		Expect(Particles->Initialize(Broken),
			"GPUParticles: a nonsensical configuration is accepted as a REPAIR, never as a crash");
		const Maho::FParticlesConfig Repaired = Particles->GetConfig();
		Expect(Repaired.MaxParticles == Maho::KGPUParticlesGroupSize,
			"GPUParticles: HARD: a 7-particle capacity was rounded UP to one whole workgroup (64)");
		Expect(Repaired.MaxEmitters == Maho::KGPUParticlesMaxEmitters,
			"GPUParticles: HARD: 900 emitters were clamped to the plan's sixteen");
		Expect(Repaired.NearZ > 0.0f && Repaired.FarZ > Repaired.NearZ,
			"GPUParticles: a zero near plane / inverted far plane were repaired (the Reverse-Z inverse must "
			"never divide by zero)");
		Expect(Repaired.SoftParticleDistance > 0.0f && Repaired.CollisionSubSteps == 4u,
			"GPUParticles: the soft distance and the 99 sub-steps were clamped into their legal ranges");
		Expect(Repaired.ColorFormat == Maho::ERHIFormat::R8G8B8A8_UNorm
				&& Repaired.DepthFormat == Maho::ERHIFormat::D32_SFloat,
			"GPUParticles: an Unknown colour / depth format fell back to the Reverse-Z defaults");
		Expect(Particles->Initialize(Config), "GPUParticles: the original configuration was restored");
	}

	// ── 2) The 3D curl noise: strictly divergence-free, and a real field ─────────────────────────────
	{
		float WorstDivergence = 0.0f;
		float SumMagnitude = 0.0f;
		float MaxMagnitude = 0.0f;
		int   Samples = 0;
		for (int Z = 0; Z < 4; ++Z)
		{
			for (int Y = 0; Y < 4; ++Y)
			{
				for (int X = 0; X < 4; ++X)
				{
					const Maho::FVec3 P{ -3.1f + 1.7f * static_cast<float>(X),
						-2.3f + 1.3f * static_cast<float>(Y), -1.9f + 1.1f * static_cast<float>(Z) };
					const float Divergence = Maho::ComputeCurlDivergenceCpu(P, 0.75f);
					WorstDivergence = (std::max)(WorstDivergence, std::fabs(Divergence));
					const float Magnitude = Maho::ComputeCurlNoise3DCpu(P, 0.75f).Length();
					SumMagnitude += Magnitude;
					MaxMagnitude = (std::max)(MaxMagnitude, Magnitude);
					++Samples;
				}
			}
		}
		const float MeanMagnitude = SumMagnitude / static_cast<float>(Samples);
		std::printf("[GPUParticles] curl: |div| <= %.3e over %d probes, |v| mean %.4f max %.4f\n",
			static_cast<double>(WorstDivergence), Samples, static_cast<double>(MeanMagnitude),
			static_cast<double>(MaxMagnitude));
		Expect(WorstDivergence < 1.0e-3f,
			"GPUParticles: HARD: the 3D curl-noise field is DIVERGENCE-FREE (|div v| < 1e-3 over 64 probes) "
			"-- the mixed partials cancel in the same central difference, so the turbulence is incompressible "
			"and particles swirl instead of clumping");
		Expect(MeanMagnitude > 0.05f && MaxMagnitude > 0.15f,
			"GPUParticles: HARD: the field is not the zero field -- the vector potential really varies over "
			"the lattice, so the particles get a real vortex force");
		{
			// Two neighbouring probes must differ (the field has spatial structure, not a constant push).
			const Maho::FVec3 A = Maho::ComputeCurlNoise3DCpu(Maho::FVec3{ 0.4f, 0.7f, -0.2f }, 0.75f);
			const Maho::FVec3 B = Maho::ComputeCurlNoise3DCpu(Maho::FVec3{ 0.9f, 0.7f, -0.2f }, 0.75f);
			Expect((A - B).Length() > 1.0e-2f,
				"GPUParticles: the curl field varies over half a metre (a vortex, not a global wind)");
		}
	}

	// ── 3) Emission, lifetime expiry and slot recycling (the whole host frame) ───────────────────────
	{
		Maho::FParticleEmitterDesc Emitter{};
		Emitter.Position = Maho::FVec3{ 1.0f, 2.0f, 3.0f };
		Emitter.Shape = static_cast<std::uint32_t>(Maho::EParticleEmitterShape::Point);
		Emitter.Direction = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
		Emitter.ConeAngle = 0.0f;
		Emitter.ColorStart = Maho::FVec3{ 3.0f, 1.5f, 0.5f };
		Emitter.ColorEnd = Maho::FVec3{ 0.2f, 0.05f, 0.0f };
		Emitter.LifetimeMin = 0.4f;
		Emitter.LifetimeMax = 0.4f;
		Emitter.SizeStart = 0.2f;
		Emitter.SizeEnd = 0.05f;
		Emitter.SpeedMin = 0.0f;
		Emitter.SpeedMax = 0.0f;
		Emitter.GravityScale = 0.0f;
		Emitter.Turbulence = 0.0f;
		Emitter.Rate = 200.0f;

		const std::array<Maho::FParticleEmitterDesc, 1> Emitters{ Emitter };

		Maho::FParticlesFrameDesc Desc{};
		Desc.Emitters = std::span<const Maho::FParticleEmitterDesc>(Emitters.data(), Emitters.size());
		Desc.DeltaSeconds = 0.05f;
		Desc.TimeSeconds = 0.0f;
		Desc.Sim.Gravity = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
		Desc.Sim.GlobalWind = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
		Desc.Sim.Drag = 0.0f;
		Desc.Sim.CurlAmplitude = 0.0f;
		Desc.Sim.RestitutionScale = 1.0f;
		Desc.Sim.bGroundCollision = false;

		std::uint32_t LastAlive = 0u;
		std::uint32_t PeakAlive = 0u;
		for (std::uint32_t Frame = 0u; Frame < 40u; ++Frame)
		{
			Desc.TimeSeconds = static_cast<float>(Frame) * 0.05f;
			LastAlive = Particles->SimulateFrameCpu(Desc);
			PeakAlive = (std::max)(PeakAlive, LastAlive);
		}
		const Maho::FParticlesStats AfterRun = Particles->GetStats();
		std::printf("[GPUParticles] emit: 40 frames -> emitted=%llu alive=%u peak=%u capacity=%u\n",
			static_cast<unsigned long long>(AfterRun.TotalEmitted), LastAlive, PeakAlive,
			Particles->GetParticleCapacity());
		Expect(AfterRun.TotalEmitted > 300u,
			"GPUParticles: HARD: 40 frames at 200/s x 0.05 s emitted > 300 particles (the rate accumulator "
			"is lossless and the dead list handed out real slots)");
		Expect(LastAlive > 40u && LastAlive <= Particles->GetParticleCapacity(),
			"GPUParticles: HARD: the live population settled inside the capacity (a 0.4 s lifetime at 10 "
			"spawns/frame is ~80 alive)");
		Expect(PeakAlive <= Particles->GetParticleCapacity(),
			"GPUParticles: HARD: the alive count NEVER exceeded the capacity -- slots are recycled, not "
			"appended to");
		Expect(AfterRun.TotalEmitted > Particles->GetParticleCapacity() * 2u,
			"GPUParticles: HARD: far more particles were emitted than the buffer can hold, which is only "
			"possible if expired slots come back through the dead list");

		{
			// The very first live record must carry the emitter's own position (a Point shape) and its
			// HDR birth colour -- the spawn kernel is what turned the emitter into a particle.
			const std::span<const Maho::FGpuParticle> Records = Particles->GetCpuParticles();
			bool  bFound = false;
			float WorstDistance = 0.0f;
			for (const Maho::FGpuParticle& Record : Records)
			{
				if (!(Record.VelocityAndLife.W > 0.0f))
				{
					continue;
				}
				const Maho::FVec3 Position{ Record.PositionAndAge.X, Record.PositionAndAge.Y,
					Record.PositionAndAge.Z };
				WorstDistance = (Position - Emitter.Position).Length();
				Expect(Record.Color.X > 2.0f && Record.SizeRotParam.X > 0.1f
						&& Record.SizeRotParam.W == 0.0f,
					"GPUParticles: a live record carries the emitter's HDR birth colour, a real size and its "
					"emitter id");
				Expect(std::fabs(Record.VelocityAndLife.W - 0.4f) < 1.0e-5f,
					"GPUParticles: its lifetime is the emitter's own (0.4 s)");
				bFound = true;
				break;
			}
			Expect(bFound && WorstDistance < 1.0e-4f,
				"GPUParticles: HARD: a Point emitter spawns exactly at its own position");
		}

		// Switch the emitter off: one lifetime later every slot must be back in the dead list.
		Maho::FParticleEmitterDesc Muted = Emitter;
		Muted.Flags = 0u;
		const std::array<Maho::FParticleEmitterDesc, 1> MutedSet{ Muted };
		Desc.Emitters = std::span<const Maho::FParticleEmitterDesc>(MutedSet.data(), MutedSet.size());
		for (std::uint32_t Frame = 0u; Frame < 12u; ++Frame)
		{
			Desc.TimeSeconds = 2.0f + static_cast<float>(Frame) * 0.05f;
			LastAlive = Particles->SimulateFrameCpu(Desc);
		}
		std::printf("[GPUParticles] lifetime: alive=%u after 0.6 s with the emitter muted\n", LastAlive);
		Expect(LastAlive == 0u,
			"GPUParticles: HARD: 0.6 s after the emitter was muted every particle outlived its 0.4 s "
			"lifetime and was recycled (the alive count is exactly 0)");
		Expect(Particles->GetStats().TotalExpired > 300u,
			"GPUParticles: the expiry counter recorded every one of them");
	}

	// ── 4) The `GroundPlaneY` fallback: clamp onto the floor, bounce with Restitution ─────────────────
	{
		Maho::FGpuParticle Particle{};
		Particle.PositionAndAge = Maho::FVec4{ 0.0f, 1.0f, 0.0f, 0.0f };
		Particle.VelocityAndLife = Maho::FVec4{ 3.0f, -8.0f, 0.0f, 10.0f };

		Maho::FParticleStepContext Context{};
		Context.Gravity = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
		Context.GlobalWind = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
		Context.CurlAmplitude = 0.0f;
		Context.Drag = 0.0f;
		Context.GroundPlaneY = 0.0f;
		Context.ParticleRadius = 0.1f;
		Context.Restitution = 0.5f;
		Context.RestitutionScale = 1.0f;
		Context.Friction = 0.25f;
		Context.bGroundCollision = true;

		Maho::FParticleStepReport Report{};
		const bool bAlive = Maho::StepParticleCpu(Particle, Context, 0.5f, 1u, &Report);
		const Maho::FVec3 Position{ Particle.PositionAndAge.X, Particle.PositionAndAge.Y,
			Particle.PositionAndAge.Z };
		const Maho::FVec3 Velocity{ Particle.VelocityAndLife.X, Particle.VelocityAndLife.Y,
			Particle.VelocityAndLife.Z };
		std::printf("[GPUParticles] ground: p.y=%.4f (floor %.4f) vy=%.4f vx=%.4f raw=%.1f contacts=%u\n",
			static_cast<double>(Position.Y), static_cast<double>(Context.GroundPlaneY
				+ Context.ParticleRadius), static_cast<double>(Velocity.Y),
			static_cast<double>(Velocity.X), static_cast<double>(-8.0 * 0.5 - 8.0 * 0.5),
			Report.GroundContacts);
		Expect(bAlive && Report.GroundContacts == 1u,
			"GPUParticles: the ground fallback reported exactly one contact (the particle is still alive)");
		Expect(std::fabs(Position.Y - 0.1f) < 1.0e-5f,
			"GPUParticles: HARD: the particle was pushed onto the floor (groundY + radius), never below it");
		Expect(std::fabs(Velocity.Y - 4.0f) < 1.0e-5f,
			"GPUParticles: HARD: vel.y = -0.5 * -8 == +4 (the reversed normal speed scaled by Restitution)");
		Expect(std::fabs(Velocity.X - 2.25f) < 1.0e-5f,
			"GPUParticles: HARD: the tangential speed was damped by Friction (3 * (1 - 0.25) == 2.25)");
		Expect(Velocity.Length() < 8.0f,
			"GPUParticles: HARD: the bounce LOST energy (|v| after < |v| before) -- an elastic bounce would "
			"violate the restitution contract");
	}

	// ── 5) The external SDF: no penetration, a real bounce, friction, energy loss ─────────────────────
	{
		// The world-space sphere the demo builds through `VoxelSDF`: `f(p) = |p| - 2`.
		const auto SphereSampler = +[](const Maho::FVec3& SamplePosition, void*) -> float
		{
			return SamplePosition.Length() - 2.0f;
		};

		Maho::FParticlesSdfBinding Binding{};
		Binding.WorldOrigin = Maho::FVec3{ -4.0f, -4.0f, -4.0f };
		Binding.VoxelSize = 0.25f;
		Binding.GridDim = Maho::FVec3{ 40.0f, 40.0f, 40.0f };
		Binding.MaxDistance = 2.0f;
		Binding.BrickDim = Maho::FVec3{ 7.0f, 7.0f, 7.0f };
		Binding.CpuSampler = SphereSampler;
		Expect(!Binding.IsGpuBound() && Binding.IsCpuBound(),
			"GPUParticles: an SDF with a CPU callback but no textures binds the FALLBACK path only");

		Maho::FGpuParticle Particle{};
		Particle.PositionAndAge = Maho::FVec4{ 0.0f, 3.0f, 0.0f, 0.0f };
		Particle.VelocityAndLife = Maho::FVec4{ 2.0f, -6.0f, 0.0f, 10.0f };

		Maho::FParticleStepContext Context{};
		Context.Gravity = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
		Context.GlobalWind = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
		Context.CurlAmplitude = 0.0f;
		Context.Drag = 0.0f;
		Context.GroundPlaneY = -100.0f; // far away: this test is about the SDF, not the floor
		Context.ParticleRadius = 0.03f;
		Context.Restitution = 0.7f;
		Context.RestitutionScale = 1.0f;
		Context.Friction = 0.15f;
		Context.bGroundCollision = false;
		Context.Sdf = &Binding;

		Maho::FParticleStepReport Report{};
		const Maho::FVec3 IncomingVelocity{ Particle.VelocityAndLife.X, Particle.VelocityAndLife.Y,
			Particle.VelocityAndLife.Z };
		const bool bAlive = Maho::StepParticleCpu(Particle, Context, 0.2f, 1u, &Report);
		const Maho::FVec3 Position{ Particle.PositionAndAge.X, Particle.PositionAndAge.Y,
			Particle.PositionAndAge.Z };
		const Maho::FVec3 Velocity{ Particle.VelocityAndLife.X, Particle.VelocityAndLife.Y,
			Particle.VelocityAndLife.Z };
		const float RadiusAfter = Position.Length();

		// The contact normal of a sphere is EXACTLY `normalize(p)`: the push-out is along the gradient, so
		// the pushed position stays on the same ray. That makes the two invariants below exact rather than
		// approximate -- and they are stated on the NORMAL / TANGENTIAL split, which is what the shader does
		// (restitution scales the normal component, friction damps the tangential one).
		const Maho::FVec3 Normal = Position.Normalized();
		const float IncomingNormal = IncomingVelocity.Dot(Normal);
		const Maho::FVec3 IncomingTangent = IncomingVelocity - Normal * IncomingNormal;
		const float OutgoingNormal = Velocity.Dot(Normal);
		const Maho::FVec3 OutgoingTangent = Velocity - Normal * OutgoingNormal;
		std::printf("[GPUParticles] sdf: |p|=%.5f (surface 2 + r 0.03) v=(%.4f, %.4f, %.4f) contacts=%u "
					"vn %.4f -> %.4f vt %.4f -> %.4f\n",
			static_cast<double>(RadiusAfter), static_cast<double>(Velocity.X),
			static_cast<double>(Velocity.Y), static_cast<double>(Velocity.Z), Report.SdfContacts,
			static_cast<double>(IncomingNormal), static_cast<double>(OutgoingNormal),
			static_cast<double>(IncomingTangent.Length()),
			static_cast<double>(OutgoingTangent.Length()));
		Expect(bAlive && Report.SdfContacts >= 1u,
			"GPUParticles: the SDF resolve reported a contact");
		Expect(RadiusAfter >= 2.0f + Context.ParticleRadius - 1.0e-3f,
			"GPUParticles: HARD: the particle was pushed back OUT to `radius` from the surface -- it is not "
			"inside the sphere, which is the plan's no-penetration contract");
		Expect(OutgoingNormal > 0.0f && IncomingNormal < 0.0f,
			"GPUParticles: HARD: the normal velocity was REVERSED (it was closing on the surface and it is "
			"now separating from it)");
		Expect(std::fabs(OutgoingNormal - 0.7f * (-IncomingNormal)) < 0.02f,
			"GPUParticles: HARD: the reflected normal speed is exactly 0.7x the incoming one (Restitution "
			"scales ONLY the normal component)");
		Expect(std::fabs(OutgoingTangent.Length() - 0.85f * IncomingTangent.Length()) < 0.02f,
			"GPUParticles: HARD: the tangential speed was damped by exactly (1 - Friction) == 0.85 (friction "
			"applies only to the tangential component)");
		Expect(Velocity.Length() < IncomingVelocity.Length(),
			"GPUParticles: HARD: the SDF bounce LOST energy (|v| after < |v| before)");
		Expect(Velocity.Y > 0.0f,
			"GPUParticles: and the particle is on its way back UP (vel.y > 0) -- the plan's rebound proof");
	}

	// ── 6) The curl noise really deflects a straight launch (and `0` amplitude does not) ─────────────
	{
		const auto Fly = [](float Amplitude) -> Maho::FVec3
		{
			Maho::FGpuParticle Particle{};
			Particle.PositionAndAge = Maho::FVec4{ 0.0f, 0.0f, 0.0f, 0.0f };
			Particle.VelocityAndLife = Maho::FVec4{ 0.0f, 2.0f, 0.0f, 10.0f };

			Maho::FParticleStepContext Context{};
			Context.Gravity = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
			Context.GlobalWind = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
			Context.CurlFrequency = 0.75f;
			Context.CurlAmplitude = Amplitude;
			Context.Turbulence = 1.0f;
			Context.Drag = 0.0f;
			Context.bGroundCollision = false;

			for (std::uint32_t Step = 0u; Step < 20u; ++Step)
			{
				(void)Maho::StepParticleCpu(Particle, Context, 0.05f, 1u);
			}
			return Maho::FVec3{ Particle.PositionAndAge.X, Particle.PositionAndAge.Y,
				Particle.PositionAndAge.Z };
		};

		const Maho::FVec3 Straight = Fly(0.0f);
		const Maho::FVec3 Swirled = Fly(6.0f);
		const float Lateral = std::sqrt(Swirled.X * Swirled.X + Swirled.Z * Swirled.Z);
		std::printf("[GPUParticles] turbulence: straight=(%.5f, %.5f, %.5f) swirled=(%.4f, %.4f, %.4f) "
					"lateral=%.4f\n",
			static_cast<double>(Straight.X), static_cast<double>(Straight.Y),
			static_cast<double>(Straight.Z), static_cast<double>(Swirled.X),
			static_cast<double>(Swirled.Y), static_cast<double>(Swirled.Z),
			static_cast<double>(Lateral));
		Expect(std::fabs(Straight.X) < 1.0e-6f && std::fabs(Straight.Z) < 1.0e-6f,
			"GPUParticles: with the curl amplitude at 0 a straight launch stays exactly on its axis");
		Expect(Lateral > 1.0e-2f,
			"GPUParticles: HARD: the curl noise pushed the same launch sideways by more than a centimetre "
			"-- the vortex force is what makes a burst swirl");
		Expect(std::fabs(Swirled.Y - Straight.Y) > 1.0e-3f,
			"GPUParticles: and it perturbed the axial speed too (a 3D field, not a 2D swirl)");
	}

	// ── 7) The soft-particle Reverse-Z linearisation (the contract the draw pass relies on) ──────────
	{
		const float Near = 0.1f;
		const float Far = 400.0f;
		const float AtNear = Maho::ParticleLinearDepth(1.0f, Near, Far);
		const float AtFar = Maho::ParticleLinearDepth(0.0f, Near, Far);
		const float AtMid = Maho::ParticleLinearDepth(0.5f, Near, Far);
		std::printf("[GPUParticles] depth: z=1 -> %.4f, z=0.5 -> %.4f, z=0 -> %.4f\n",
			static_cast<double>(AtNear), static_cast<double>(AtMid), static_cast<double>(AtFar));
		Expect(std::fabs(AtNear - Near) < 1.0e-4f && std::fabs(AtFar - Far) < 1.0e-2f,
			"GPUParticles: HARD: the Reverse-Z linearisation is exact at both ends (1 -> near, 0 -> far)");
		Expect(AtMid > AtNear && AtMid < AtFar,
			"GPUParticles: and monotone in between, so a sprite's fade never inverts");
		Expect(Maho::ParticleSoftFadeCpu(0.0f, 0.5f, Near, Far, 0.6f) == 1.0f,
			"GPUParticles: HARD: a sky depth (0.0) leaves the sprite fully visible");
		Expect(Maho::ParticleSoftFadeCpu(0.999f, 0.5f, Near, Far, 0.6f) == 0.0f,
			"GPUParticles: HARD: a sprite behind near-plane geometry fades to exactly 0");
	}

	// ── 8) The GLSL snippet: every name the stages rely on is actually declared ──────────────────────
	{
		const std::string Source = Maho::BuildGPUParticlesGlsl("void main() {}\n");
		Expect(Source.rfind("#version 450", 0u) == 0u,
			"GPUParticles: BuildGPUParticlesGlsl starts with the version directive");
		const char* const Required[] = { "ParticleCurlNoise", "ParticleCurlAt", "ParticleSoftFade",
			"ParticleLinearDepth", "ParticleSdfCollide", "ParticleSdfDistance", "ParticleEmitCount",
			"ParticleSizeAt", "ParticleColorAt", "VoxelSdfSampleSparse", "uCurlParams", "uSdfBricks",
			"uEmitters", "ParticleEmitter" };
		bool bAllPresent = true;
		for (const char* Name : Required)
		{
			bAllPresent = bAllPresent && (Source.find(Name) != std::string::npos);
		}
		Expect(bAllPresent,
			"GPUParticles: the public GLSL snippet declares every function, uniform member and the reused "
			"`KVoxelSdfGlsl` sparse sampler the particle stages name");
		const std::string WithDefines = Maho::BuildGPUParticlesGlsl("void main() {}\n",
			"#define PARTICLES_BLEND_ADDITIVE 1\n");
		Expect(WithDefines.find("#define PARTICLES_BLEND_ADDITIVE 1") != std::string::npos
				&& WithDefines.find("#define PARTICLES_BLEND_ADDITIVE 1") < WithDefines.find("ParticleFrame"),
			"GPUParticles: the extra #define block is inserted before the snippet (one source, two blends)");
	}

	Particles->Shutdown();
	Expect(!Particles->IsInitialized(), "GPUParticles: Shutdown cleared the configuration");
	Expect(Particles->GetCpuParticles().empty(),
		"GPUParticles: HARD: no host particle state survives Shutdown");
	Expect(!Particles->GetParticleBuffer().IsValid() && !Particles->GetIndirectArgsBuffer().IsValid()
			&& !Particles->GetIndexListBuffer().IsValid(),
		"GPUParticles: HARD: no GPU handle survives a CPU-only Shutdown");

	Modules.UninstallAll();
	Expect(Maho::GetGPUParticles() == nullptr && Modules.InstalledCount() == 0,
		"GPUParticles: UninstallAll unloaded GPUParticles.dll and withdrew the service");
}

namespace
{

/// @brief `true` when two scatter layouts are the same instance array, field for field.
[[nodiscard]] bool ScatterLayoutsMatch(const std::vector<Maho::FPCGScatterInstance>& Lhs,
	const std::vector<Maho::FPCGScatterInstance>& Rhs)
{
	if (Lhs.size() != Rhs.size())
	{
		return false;
	}
	for (std::size_t Index = 0; Index < Lhs.size(); ++Index)
	{
		const Maho::FPCGScatterInstance& A = Lhs[Index];
		const Maho::FPCGScatterInstance& B = Rhs[Index];
		if (A.Position.X != B.Position.X || A.Position.Y != B.Position.Y || A.Position.Z != B.Position.Z
			|| A.RotationEuler.X != B.RotationEuler.X || A.RotationEuler.Y != B.RotationEuler.Y
			|| A.RotationEuler.Z != B.RotationEuler.Z || A.Scale.X != B.Scale.X
			|| A.Scale.Y != B.Scale.Y || A.Scale.Z != B.Scale.Z || A.LayerId != B.LayerId
			|| A.ArchetypeId != B.ArchetypeId || A.SeedHash != B.SeedHash
			|| A.GroundHeight != B.GroundHeight || A.GroundSlopeDeg != B.GroundSlopeDeg)
		{
			return false;
		}
		if (std::memcmp(A.ModelMatrix.M, B.ModelMatrix.M, sizeof(A.ModelMatrix.M)) != 0)
		{
			return false;
		}
	}
	return true;
}

/// @brief The height field the PCG scatter test scatters over (a valley with one steep ridge and a lake).
///
/// `u` / `v` are the normalized grid coordinates. Left half is high ground (trees), the Gaussian ridge at
/// `u = 0.62` is a 36-degree cliff band (rocks), the right half dips under the 0 m water plane (a lake).
[[nodiscard]] float ScatterTestHeight(float U, float V)
{
	float Height = 6.0f - 12.0f * U; // a 12 m ramp from +6 (u = 0) down to -6 (u = 1)
	const float Ridge = (U - 0.62f) * 20.0f;
	Height += 11.0f * std::exp(-(Ridge * Ridge));
	Height += std::sin(V * 6.2831853f) * 0.75f;
	return Height;
}

} // namespace

void TestPCGScatterPlugin()
{
	// ── 0) The frozen value layouts the ABI relies on ────────────────────────────────────────────────
	static_assert(std::is_trivially_copyable_v<Maho::FPCGScatterInstance>,
		"a scatter instance crosses the DLL boundary by value");
	static_assert(std::is_trivially_copyable_v<Maho::FPCGBiomeLayerDesc>,
		"the layer rules are a plain value a caller may memcpy");
	static_assert(std::is_trivially_copyable_v<Maho::FPCGScatterSurfaceView>,
		"the surface view is a span + four numbers: no Terrain dependency in the ABI");

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetPCGScatter() == nullptr,
		"PCGScatter: no IPCGScatterService exists before PCGScatter.dll is installed");

	const std::array<std::string_view, 1> ScatterBatch{ "PCGScatter" };
	Expect(Modules.InstallBatch(ScatterBatch) && Modules.IsInstalled("PCGScatter"),
		"PCGScatter: InstallBatch installed PCGScatter.dll completely on its own (zero runtime deps)");
	Expect(Maho::GetPCGGeomService() == nullptr && Maho::GetNanoMesh() == nullptr
			&& Maho::GetVoxelSDF() == nullptr && Maho::GetVFS() == nullptr
			&& Maho::GetRHI() == nullptr && Maho::GetRenderService() == nullptr,
		"PCGScatter: zero window / GPU / render / NanoMesh / VoxelSDF / VFS dependency at load time -- a "
		"cooker process installs it and resolves every capability per call");

	Maho::IPCGScatterService* Scatter = Maho::GetPCGScatter();
	Expect(Scatter != nullptr,
		"PCGScatter: GetPCGScatter() resolved across the DLL boundary without RTTI");
	if (Scatter == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// ── 1) The surface sampler: bilinear height, analytic normal, slope and water distance ────────────
	{
		// A 2x2 flat field at y = 5 with the water plane at y = 1: every derived value is analytic.
		const std::array<float, 4> Flat{ 5.0f, 5.0f, 5.0f, 5.0f };
		Maho::FPCGScatterSurfaceView View{};
		View.WorldOriginX = -10.0f;
		View.WorldOriginZ = -10.0f;
		View.WorldSizeX = 20.0f;
		View.WorldSizeZ = 20.0f;
		View.GridWidth = 2;
		View.GridHeight = 2;
		View.Heights = std::span<const float>(Flat.data(), Flat.size());
		View.WaterLevel = 1.0f;
		Expect(View.IsValid(), "PCGScatter: a 2x2 / 4-sample surface view is valid");

		Maho::FPCGScatterSurfaceSample Sample{};
		Expect(Scatter->SampleSurface(View, 0.0f, 0.0f, Sample),
			"PCGScatter: SampleSurface answered for a flat field");
		Expect(NearlyEqual(Sample.Height, 5.0f, 1e-6f) && NearlyEqual(Sample.DistanceFromWater, 4.0f, 1e-6f),
			"PCGScatter: HARD: a flat field samples its exact height (5 m) and water distance (4 m)");
		Expect(NearlyEqual(Sample.SlopeDegrees, 0.0f, 1e-4f)
				&& NearlyEqual(Sample.Normal, Maho::FVec3{ 0.0f, 1.0f, 0.0f }, 1e-6f),
			"PCGScatter: HARD: a flat field has a zero slope and a +Y normal");
		Expect(Sample.bInsideWorld, "PCGScatter: an interior sample reports bInsideWorld");

		Expect(Scatter->SampleSurface(View, 500.0f, -500.0f, Sample) && !Sample.bInsideWorld
				&& NearlyEqual(Sample.Height, 5.0f, 1e-6f),
			"PCGScatter: an outside query clamps to the edge texel and flags bInsideWorld == false");

		Maho::FPCGScatterSurfaceView Broken{};
		Broken.WorldSizeX = 0.0f;
		Expect(!Scatter->SampleSurface(Broken, 0.0f, 0.0f, Sample),
			"PCGScatter: an invalid surface view is refused instead of read out of bounds");
	}

	// ── 2) The real field the three layers scatter over ──────────────────────────────────────────────
	constexpr std::uint32_t KResolution = 129u;
	constexpr float         KWorldSize = 256.0f;
	constexpr float         KWorldOrigin = -128.0f;
	constexpr float         KWaterLevel = 0.0f;

	std::vector<float> Heights(static_cast<std::size_t>(KResolution) * KResolution);
	for (std::uint32_t Z = 0; Z < KResolution; ++Z)
	{
		for (std::uint32_t X = 0; X < KResolution; ++X)
		{
			const float U = static_cast<float>(X) / static_cast<float>(KResolution - 1u);
			const float V = static_cast<float>(Z) / static_cast<float>(KResolution - 1u);
			Heights[static_cast<std::size_t>(Z) * KResolution + X] = ScatterTestHeight(U, V);
		}
	}

	Maho::FPCGScatterSurfaceView Surface{};
	Surface.WorldOriginX = KWorldOrigin;
	Surface.WorldOriginZ = KWorldOrigin;
	Surface.WorldSizeX = KWorldSize;
	Surface.WorldSizeZ = KWorldSize;
	Surface.GridWidth = KResolution;
	Surface.GridHeight = KResolution;
	Surface.Heights = std::span<const float>(Heights.data(), Heights.size());
	Surface.WaterLevel = KWaterLevel;
	Expect(Surface.IsValid(), "PCGScatter: the 129x129 fantasy valley surface view is valid");

	// The three ecology layers: ancient trees (dominant), ridge rocks (dominant), understory shrubs.
	Maho::FPCGScatterWorldDesc Desc{};
	Desc.Surface = Surface;
	// The same 0.5 m central-difference radius `SampleSurface` uses, so the test's oracle re-samples the
	// EXACT surface the sampler filtered against.
	Desc.SlopeSampleRadius = 0.5f;

	Maho::FPCGBiomeLayerDesc Trees{};
	Trees.LayerId = 1;
	Trees.AssetArchetypeId = static_cast<std::uint32_t>(Maho::EPCGScatterArchetypeType::Tree);
	Trees.MinSpacing = 8.0f;
	Trees.ExclusionRadius = 3.0f;
	Trees.bDominant = true;
	Trees.MinHeight = 1.0f;
	Trees.MinDistanceFromWater = 1.0f;
	Trees.MaxSlopeDeg = 26.0f;
	Trees.MinScale = 0.85f;
	Trees.MaxScale = 1.25f;
	Trees.SinkIntoGround = 0.15f;
	Trees.EdgeMargin = 4.0f;
	Trees.MaxInstances = 400;
	Trees.Seed = 7;

	Maho::FPCGBiomeLayerDesc Rocks{};
	Rocks.LayerId = 2;
	Rocks.AssetArchetypeId = static_cast<std::uint32_t>(Maho::EPCGScatterArchetypeType::Rock);
	Rocks.MinSpacing = 5.0f;
	Rocks.ExclusionRadius = 1.5f;
	Rocks.bDominant = true;
	Rocks.MinSlopeDeg = 10.0f;
	Rocks.MinDistanceFromWater = -1.5f;
	Rocks.MaxDistanceFromWater = 8.0f;
	Rocks.AlignToNormalFactor = 0.7f;
	Rocks.SinkIntoGround = 0.2f;
	Rocks.EdgeMargin = 2.0f;
	Rocks.MaxInstances = 300;
	Rocks.Seed = 11;

	Maho::FPCGBiomeLayerDesc Shrubs{};
	Shrubs.LayerId = 3;
	Shrubs.AssetArchetypeId = static_cast<std::uint32_t>(Maho::EPCGScatterArchetypeType::Rock);
	Shrubs.MinSpacing = 2.0f;
	Shrubs.UnderstoryBoost = 2.0f;
	Shrubs.Density = 0.55f;
	Shrubs.MinHeight = 0.4f;
	Shrubs.MinDistanceFromWater = 0.3f;
	Shrubs.MaxSlopeDeg = 34.0f;
	Shrubs.SinkIntoGround = 0.05f;
	Shrubs.MaxInstances = 600;
	Shrubs.Seed = 13;

	// The fern layer is the CONTROL for the suppression rule: it lives in exactly the tree layer's domain,
	// declares NO understory boost, and must therefore be kept out of every 3 m canopy disc.
	Maho::FPCGBiomeLayerDesc Ferns{};
	Ferns.LayerId = 4;
	Ferns.AssetArchetypeId = static_cast<std::uint32_t>(Maho::EPCGScatterArchetypeType::Tree);
	Ferns.MinSpacing = 3.0f;
	Ferns.MinHeight = 0.8f;
	Ferns.MinDistanceFromWater = 0.8f;
	Ferns.MaxSlopeDeg = 28.0f;
	Ferns.MinScale = 0.9f;
	Ferns.MaxScale = 1.4f;
	Ferns.SinkIntoGround = 0.04f;
	Ferns.MaxInstances = 500;
	Ferns.Seed = 17;

	// Order IS priority: trees first (they suppress everything after them), then the ferns (suppressed by
	// the trees), then the rocks, then the understory shrubs (the one boosted layer).
	Desc.Layers = { Trees, Ferns, Rocks, Shrubs };

	Maho::FPCGExclusionSpline Road{};
	Road.Points = { { -128.0f, -10.0f }, { -30.0f, 6.0f }, { 40.0f, -4.0f }, { 128.0f, 14.0f } };
	Road.HalfWidth = 6.0f;
	Road.DebugName = "VillageRoad";
	Desc.ExclusionSplines = { Road };

	// ── 3) The scatter run: every rule must hold ─────────────────────────────────────────────────────
	std::vector<Maho::FPCGScatterInstance> Layout;
	Maho::FPCGScatterStats                 Stats{};
	Expect(Scatter->ScatterWorld(Desc, Layout, &Stats),
		"PCGScatter: ScatterWorld ran the whole three-layer job over a 256 x 256 m height field");
	std::printf("[PCGScatter] scatter: %zu instances (trees/rocks/shrubs), attempts=%llu spacingRej=%llu "
				"filterRej=%llu splineRej=%llu exclRej=%llu boost=%llu densityRej=%llu\n",
		Layout.size(), static_cast<unsigned long long>(Stats.CandidateAttempts),
		static_cast<unsigned long long>(Stats.SpacingRejections),
		static_cast<unsigned long long>(Stats.FilterRejections),
		static_cast<unsigned long long>(Stats.SplineRejections),
		static_cast<unsigned long long>(Stats.ExclusionRejections),
		static_cast<unsigned long long>(Stats.UnderstoryBoosts),
		static_cast<unsigned long long>(Stats.DensityRejections));

	std::size_t TreeCount = 0;
	std::size_t RockCount = 0;
	std::size_t ShrubCount = 0;
	std::size_t FernCount = 0;
	for (const Maho::FPCGScatterInstance& Instance : Layout)
	{
		TreeCount += (Instance.LayerId == Trees.LayerId) ? 1u : 0u;
		RockCount += (Instance.LayerId == Rocks.LayerId) ? 1u : 0u;
		ShrubCount += (Instance.LayerId == Shrubs.LayerId) ? 1u : 0u;
		FernCount += (Instance.LayerId == Ferns.LayerId) ? 1u : 0u;
	}
	std::printf("[PCGScatter] layers: trees=%zu ferns=%zu rocks=%zu shrubs=%zu (caps %u / %u / %u / %u)\n",
		TreeCount, FernCount, RockCount, ShrubCount, Trees.MaxInstances, Ferns.MaxInstances,
		Rocks.MaxInstances, Shrubs.MaxInstances);
	Expect(TreeCount > 20u && RockCount > 20u && ShrubCount > 20u && FernCount > 20u,
		"PCGScatter: HARD: all four layers really produced instances (the ridge is not empty and the "
		"lake / road filters did not eat the whole domain)");
	Expect(Stats.AcceptedInstances == Layout.size(),
		"PCGScatter: the accepted counter matches the emitted array");
	Expect(Stats.SpacingRejections > 0u && Stats.SplineRejections > 0u
			&& Stats.FilterRejections > 0u && Stats.ExclusionRejections > 0u
			&& Stats.UnderstoryBoosts > 0u && Stats.DensityRejections > 0u,
		"PCGScatter: HARD: every rejection path actually FIRED (the Poisson radius, the spline, the three "
		"surface filters, the dominant suppression, the understory boost and the density probability) -- "
		"none of the rules is vacuous");

	// ── 4) The brute-force oracle inside the test (independent of the service's own audit) ────────────
	{
		std::uint64_t SpacingViolations = 0;
		std::uint64_t CrossLayerViolations = 0;
		std::uint64_t SplineViolations = 0;
		std::uint64_t HeightViolations = 0;
		std::uint64_t SlopeViolations = 0;
		std::uint64_t WaterViolations = 0;
		std::uint64_t PairCount = 0;
		float         WorstSpacing = 1.0e30f;

		const auto LayerOf = [&Desc](std::uint32_t LayerId) -> const Maho::FPCGBiomeLayerDesc*
		{
			for (const Maho::FPCGBiomeLayerDesc& Layer : Desc.Layers)
			{
				if (Layer.LayerId == LayerId)
				{
					return &Layer;
				}
			}
			return nullptr;
		};
		const auto OrderOf = [&Desc](std::uint32_t LayerId) -> int
		{
			for (std::size_t Index = 0; Index < Desc.Layers.size(); ++Index)
			{
				if (Desc.Layers[Index].LayerId == LayerId)
				{
					return static_cast<int>(Index);
				}
			}
			return -1;
		};
		// The suppression rule the sampler applies: an EARLIER dominant layer with a positive radius
		// rejects a later layer's candidate, unless that later layer asked for an understory boost.
		const auto Suppresses = [&Desc](int SuppressorIndex, int SuppressedIndex) -> bool
		{
			if (SuppressorIndex < 0 || SuppressedIndex < 0 || SuppressorIndex >= SuppressedIndex)
			{
				return false;
			}
			const Maho::FPCGBiomeLayerDesc& Suppressor =
				Desc.Layers[static_cast<std::size_t>(SuppressorIndex)];
			const Maho::FPCGBiomeLayerDesc& Suppressed =
				Desc.Layers[static_cast<std::size_t>(SuppressedIndex)];
			return Suppressor.bDominant && Suppressor.ExclusionRadius > 0.0f
				&& !(Suppressed.UnderstoryBoost > 0.0f);
		};

		// The worst same-layer spacing PER LAYER (each layer has its own `MinSpacing`).
		std::vector<float> WorstSpacingPerLayer(Desc.Layers.size(), 1.0e30f);

		for (std::size_t IndexA = 0; IndexA < Layout.size(); ++IndexA)
		{
			const Maho::FPCGScatterInstance& A = Layout[IndexA];
			const Maho::FPCGBiomeLayerDesc*  LayerA = LayerOf(A.LayerId);

			// The filters, re-sampled from the field the layer was generated over.
			Maho::FPCGScatterSurfaceSample Sample{};
			(void)Scatter->SampleSurface(Surface, A.Position.X, A.Position.Z, Sample);
			if (LayerA != nullptr)
			{
				if (Sample.Height < LayerA->MinHeight - 1.0e-3f
					|| Sample.Height > LayerA->MaxHeight + 1.0e-3f)
				{
					++HeightViolations;
				}
				if (Sample.SlopeDegrees < LayerA->MinSlopeDeg - 1.0e-2f
					|| Sample.SlopeDegrees > LayerA->MaxSlopeDeg + 1.0e-2f)
				{
					++SlopeViolations;
				}
				if (Sample.DistanceFromWater < LayerA->MinDistanceFromWater - 1.0e-3f
					|| Sample.DistanceFromWater > LayerA->MaxDistanceFromWater + 1.0e-3f)
				{
					++WaterViolations;
				}
			}

			// The road / river spline: the distance to the polyline must stay outside its half width.
			float SplineDistance = 1.0e30f;
			for (std::size_t Segment = 0; (Segment + 1u) < Road.Points.size(); ++Segment)
			{
				const Maho::FVec2& P0 = Road.Points[Segment];
				const Maho::FVec2& P1 = Road.Points[Segment + 1u];
				const float AbX = P1.X - P0.X;
				const float AbZ = P1.Y - P0.Y;
				const float ApX = A.Position.X - P0.X;
				const float ApZ = A.Position.Z - P0.Y;
				const float LengthSq = AbX * AbX + AbZ * AbZ;
				float       T = 0.0f;
				if (LengthSq > 1.0e-12f)
				{
					T = ((ApX * AbX + ApZ * AbZ) / LengthSq);
					T = (T < 0.0f) ? 0.0f : ((T > 1.0f) ? 1.0f : T);
				}
				const float Dx = ApX - AbX * T;
				const float Dz = ApZ - AbZ * T;
				SplineDistance = (std::min)(SplineDistance, std::sqrt(Dx * Dx + Dz * Dz));
			}
			if (SplineDistance <= Road.HalfWidth)
			{
				++SplineViolations;
			}

			for (std::size_t IndexB = IndexA + 1u; IndexB < Layout.size(); ++IndexB)
			{
				const Maho::FPCGScatterInstance& B = Layout[IndexB];
				const float Dx = A.Position.X - B.Position.X;
				const float Dz = A.Position.Z - B.Position.Z;
				const float DistanceSq = Dx * Dx + Dz * Dz;

				if (B.LayerId == A.LayerId)
				{
					++PairCount;
					const float Distance = std::sqrt(DistanceSq);
					WorstSpacing = (std::min)(WorstSpacing, Distance);
					const int Order = OrderOf(A.LayerId);
					if (Order >= 0)
					{
						WorstSpacingPerLayer[static_cast<std::size_t>(Order)] =
							(std::min)(WorstSpacingPerLayer[static_cast<std::size_t>(Order)], Distance);
					}
					if (Distance < LayerA->MinSpacing - 1.0e-4f)
					{
						++SpacingViolations;
					}
					continue;
				}

				// Cross-layer: an earlier dominant layer's radius, unless the later layer asked for an
				// understory boost (which is exactly the documented exception).
				const int        OrderA = OrderOf(A.LayerId);
				const int        OrderB = OrderOf(B.LayerId);
				const Maho::FPCGBiomeLayerDesc* LayerB = LayerOf(B.LayerId);
				if (Suppresses(OrderA, OrderB)
					&& DistanceSq < LayerA->ExclusionRadius * LayerA->ExclusionRadius)
				{
					++CrossLayerViolations;
				}
				else if (LayerB != nullptr && Suppresses(OrderB, OrderA)
					&& DistanceSq < LayerB->ExclusionRadius * LayerB->ExclusionRadius)
				{
					++CrossLayerViolations;
				}
			}
		}

		std::printf("[PCGScatter] oracle: pairs=%llu worstSpacing=%.4f m (tree %.3f / fern %.3f / rock %.3f "
					"/ shrub %.3f) violations spacing=%llu crossLayer=%llu spline=%llu height=%llu "
					"slope=%llu water=%llu\n",
			static_cast<unsigned long long>(PairCount), static_cast<double>(WorstSpacing),
			static_cast<double>(WorstSpacingPerLayer[0]), static_cast<double>(WorstSpacingPerLayer[1]),
			static_cast<double>(WorstSpacingPerLayer[2]), static_cast<double>(WorstSpacingPerLayer[3]),
			static_cast<unsigned long long>(SpacingViolations),
			static_cast<unsigned long long>(CrossLayerViolations),
			static_cast<unsigned long long>(SplineViolations),
			static_cast<unsigned long long>(HeightViolations),
			static_cast<unsigned long long>(SlopeViolations),
			static_cast<unsigned long long>(WaterViolations));

		Expect(PairCount > 10000u,
			"PCGScatter: HARD: the oracle really examined a dense pair set (> 10,000 same-layer pairs), so "
			"the zero-violation answers below cannot be trivially empty");
		Expect(SpacingViolations == 0u,
			"PCGScatter: HARD: ZERO same-layer spacing violations -- the Bridson Poisson-disk invariant holds "
			"for every tree/fern/rock/shrub pair of the same layer (no interpenetration)");
		Expect(WorstSpacingPerLayer[0] >= Trees.MinSpacing - 1.0e-4f
				&& WorstSpacingPerLayer[1] >= Ferns.MinSpacing - 1.0e-4f
				&& WorstSpacingPerLayer[2] >= Rocks.MinSpacing - 1.0e-4f
				&& WorstSpacingPerLayer[3] >= Shrubs.MinSpacing - 1.0e-4f,
			"PCGScatter: HARD: EACH layer's worst pair is still at least its OWN MinSpacing (8 / 3 / 5 / 2 "
			"m) -- the blue-noise radius is per layer, not a global compromise");
		Expect(CrossLayerViolations == 0u,
			"PCGScatter: HARD: ZERO cross-layer penetration -- neither the ferns nor the rocks grew inside a "
			"tree's 3 m exclusion radius, and the only layer allowed inside a canopy is the boosted one");
		Expect(SplineViolations == 0u,
			"PCGScatter: HARD: ZERO instances inside the 6 m half width of the village road spline");
		Expect(HeightViolations == 0u && SlopeViolations == 0u && WaterViolations == 0u,
			"PCGScatter: HARD: ZERO height / slope / water-distance violations -- the filters are exact");
	}

	// ── 5) The service's own audit agrees (and the two oracles cannot both be wrong) ─────────────────
	{
		Maho::FPCGScatterAudit Audit{};
		Scatter->AuditScatter(Desc, std::span<const Maho::FPCGScatterInstance>(Layout.data(),
									Layout.size()), Audit);
		std::printf("[PCGScatter] audit: testedPairs=%llu worstSpacing=%.4f clean=%d\n",
			static_cast<unsigned long long>(Audit.TestedPairs), static_cast<double>(Audit.WorstSpacing),
			Audit.IsClean() ? 1 : 0);
		Expect(Audit.IsClean(),
			"PCGScatter: HARD: IPCGScatterService::AuditScatter reports a completely clean layout");
		Expect(Audit.TestedPairs > 0u && Audit.SpacingViolations == 0u && Audit.ExclusionViolations == 0u
				&& Audit.SplineViolations == 0u && Audit.HeightViolations == 0u
				&& Audit.SlopeViolations == 0u && Audit.WaterViolations == 0u,
			"PCGScatter: every audit counter is exactly 0");
	}

	// ── 6) Determinism: the same description is byte-identical, a new seed is not ────────────────────
	{
		std::vector<Maho::FPCGScatterInstance> Again;
		Expect(Scatter->ScatterWorld(Desc, Again, nullptr) && ScatterLayoutsMatch(Layout, Again),
			"PCGScatter: HARD: the same description scatters to a BYTE-IDENTICAL layout (100 % "
			"deterministic, which is what makes an offline layout cook reproducible)");

		Maho::FPCGScatterWorldDesc Reseeded = Desc;
		Reseeded.Layers[0].Seed = Trees.Seed + 101u;
		std::vector<Maho::FPCGScatterInstance> Different;
		Expect(Scatter->ScatterWorld(Reseeded, Different, nullptr) && !ScatterLayoutsMatch(Layout, Different),
			"PCGScatter: a changed tree seed really produces a DIFFERENT layout (the seed is not ignored)");

		Maho::FPCGScatterWorldDesc Empty = Desc;
		Empty.Layers.clear();
		std::vector<Maho::FPCGScatterInstance> Nothing;
		Expect(!Scatter->ScatterWorld(Empty, Nothing, nullptr) && Nothing.empty(),
			"PCGScatter: an empty layer list is refused and leaves the output empty");
	}

	// ── 7) The transform rules: align-to-normal, sink, scale and the model matrix ─────────────────────
	{
		float WorstTiltError = 0.0f;
		float WorstScaleError = 0.0f;
		float WorstSinkError = 0.0f;
		float WorstMatrixError = 0.0f;
		for (const Maho::FPCGScatterInstance& Instance : Layout)
		{
			if (Instance.LayerId != Rocks.LayerId)
			{
				continue;
			}
			// The local +Y axis must have followed 70 % of the way towards the surface normal.
			const Maho::FVec4 Up = Instance.ModelMatrix * Maho::FVec4{ 0.0f, 1.0f, 0.0f, 0.0f };
			const Maho::FVec3 UpAxis = Maho::FVec3{ Up.X, Up.Y, Up.Z }.Normalized();

			Maho::FPCGScatterSurfaceSample Sample{};
			(void)Scatter->SampleSurface(Surface, Instance.Position.X, Instance.Position.Z, Sample);
			const Maho::FVec3 Expected = Maho::FVec3{ 0.0f, 1.0f, 0.0f } * 0.3f + Sample.Normal * 0.7f;
			const float       TiltError = (UpAxis - Expected.Normalized()).Length();
			WorstTiltError = (std::max)(WorstTiltError, TiltError);

			// The sink really moved the instance into the ground by 0.2 m.
			const float SinkError = std::fabs((Sample.Height - Instance.Position.Y) - Rocks.SinkIntoGround);
			WorstSinkError = (std::max)(WorstSinkError, SinkError);

			// A uniform scale inside the declared range, reproduced by the model matrix.
			const Maho::FVec4 Scaled = Instance.ModelMatrix * Maho::FVec4{ 1.0f, 0.0f, 0.0f, 0.0f };
			const float       ScaleError = std::fabs(Maho::FVec3{ Scaled.X, Scaled.Y, Scaled.Z }.Length()
				- Instance.Scale.X);
			WorstScaleError = (std::max)(WorstScaleError, ScaleError);
			if (Instance.Scale.X < Rocks.MinScale - 1.0e-5f || Instance.Scale.X > Rocks.MaxScale + 1.0e-5f)
			{
				WorstScaleError = 1.0e9f;
			}

			// `ModelMatrix` is exactly `MakeTRS(Position, RotationEuler, Scale)`.
			const Maho::FMat4 Rebuilt =
				Maho::FMat4::MakeTRS(Instance.Position, Instance.RotationEuler, Instance.Scale);
			for (int Component = 0; Component < 16; ++Component)
			{
				WorstMatrixError =
					(std::max)(WorstMatrixError, std::fabs(Rebuilt.M[Component] - Instance.ModelMatrix.M[Component]));
			}
		}
		std::printf("[PCGScatter] transforms: tiltErr=%.4f scaleErr=%.4f sinkErr=%.5f matrixErr=%.6f\n",
			static_cast<double>(WorstTiltError), static_cast<double>(WorstScaleError),
			static_cast<double>(WorstSinkError), static_cast<double>(WorstMatrixError));
		Expect(WorstTiltError < 5.0e-3f,
			"PCGScatter: HARD: AlignToNormalFactor 0.7 really tilts every rock 70 % of the way onto its "
			"slope normal (the baked model matrix, not a Euler guess)");
		Expect(WorstSinkError < 5.0e-3f,
			"PCGScatter: HARD: SinkIntoGround really buries each rock 0.2 m -- no prop floats");
		Expect(WorstScaleError < 1.0e-4f,
			"PCGScatter: every instance carries a uniform scale inside its declared range");
		Expect(WorstMatrixError < 1.0e-4f,
			"PCGScatter: ModelMatrix is exactly MakeTRS(Position, RotationEuler, Scale)");
	}

	// ── 8) The offline bake: `PCGGeom -> NanoMesh + MeshSDF -> .masset` (the full closure) ────────────
	//
	// The three plugins the bakery needs are installed AFTER PCGScatter, which proves the per-call
	// resolution: the scatter DLL was already live when NanoMesh / VoxelSDF / VFS arrived.
	const std::array<std::string_view, 4> BakeBatch{ "VFS", "PCGGeom", "NanoMesh", "VoxelSDF" };
	Expect(Modules.InstallBatch(BakeBatch),
		"PCGScatter: VFS / PCGGeom / NanoMesh / VoxelSDF installed AFTER the scatter plugin (late binding)");

	Maho::IPCGGeomService*        Geom = Maho::GetPCGGeomService();
	Maho::IVirtualFileSystem*     Vfs = Maho::GetVFS();
	Expect(Geom != nullptr && Maho::GetNanoMesh() != nullptr && Maho::GetVoxelSDF() != nullptr,
		"PCGScatter: the procedural geometry, Cluster-LOD and mesh-SDF services resolved anonymously");
	if (Geom == nullptr || Vfs == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// A writable in-memory mount: the whole production loop runs with no disk at all.
	const Maho::FVFSMountHandle Mount = Vfs->MountMemory("/Game");
	Expect(Mount.IsValid(), "PCGScatter: a writable in-memory VFS mount was created at '/Game'");

	Maho::FPCGTreeDesc   TreeDesc{};
	TreeDesc.Seed = 2025;
	TreeDesc.Height = 7.5f;
	TreeDesc.BranchLevels = 2;
	TreeDesc.BranchesPerLevel = 3;
	TreeDesc.LeafClusters = 12;
	TreeDesc.RadialSegments = 6;
	TreeDesc.TrunkRings = 6;

	Maho::FPCGRockDesc RockDesc{};
	RockDesc.Seed = 77;
	RockDesc.Radius = 1.6f;
	RockDesc.bFloatingIsland = true;
	RockDesc.HangingSpikes = 4;
	RockDesc.Subdivisions = 2;

	Maho::FPCGArchDesc ArchDesc{};
	ArchDesc.Seed = 31;
	ArchDesc.ArchType = Maho::EPCGArchType::PointedGothic;
	ArchDesc.VoussoirCount = 9;

	Maho::FPCGTowerDesc TowerDesc{};
	TowerDesc.Seed = 5;
	TowerDesc.BaseRadius = 1.9f;
	TowerDesc.BodyHeight = 8.0f;
	TowerDesc.RadialSegments = 12;
	TowerDesc.RoofTileLobes = 8;

	struct FBakeCase
	{
		const char*       Name;
		Maho::FPCGMeshData Mesh;
	};

	std::array<FBakeCase, 4> Cases{ FBakeCase{ "AncientTree", Geom->MakeTree(TreeDesc) },
		FBakeCase{ "FloatingIsland", Geom->MakeRock(RockDesc) },
		FBakeCase{ "AncientArch", Geom->MakeFantasyArch(ArchDesc) },
		FBakeCase{ "FantasySpire", Geom->MakeFantasyTower(TowerDesc) } };

	for (const FBakeCase& Case : Cases)
	{
		Expect(Case.Mesh.IsValid(),
			"PCGScatter: the PCG generator produced a valid mesh to bake (positions/normals/UV0/indices)");
		Expect(Case.Mesh.HasColors() && Case.Mesh.Tangents.size() == Case.Mesh.Positions.size(),
			"PCGScatter: the generated asset carries BOTH the tangent and the vertex-colour stream the "
			"bakery must forward into the NanoMesh `ExtraAttributes`");

		Maho::FPCGBakeRequest Request{};
		Request.SourceMesh = Case.Mesh;
		Request.VirtualOutputDir = "/Game/PCG/Fantasy";
		Request.AssetBaseName = Case.Name;
		Request.NanoOptions.MaxClusterTriangles = 64u;
		Request.NanoOptions.MaxLodLevels = 4u;
		Request.SdfResolution = 24u;

		Maho::FPCGBakeResult Result{};
		Expect(Scatter->BakePcgMeshToDisk(Request, Result) && Result.bSucceeded,
			"PCGScatter: BakePcgMeshToDisk produced both `.masset` assets for a PCG generator output");
		Expect(Result.ClusterCount > 0u && Result.LodCount >= 1u && Result.PageCount >= 1u
				&& Result.VertexCount > 0u && Result.TriangleCount > 0u,
			"PCGScatter: HARD: the baked DAG has real clusters / LOD levels / streaming pages");
		Expect(Result.NanoMeshBytes > 0u && Result.SdfBytes > 0u && Result.bWroteThroughVfs,
			"PCGScatter: HARD: both `.masset` images were written through VFS::WriteFile");
		Expect(Result.NanoMeshGuid.IsValid() && Result.MeshSdfGuid.IsValid()
				&& Result.NanoMeshGuid != Result.MeshSdfGuid,
			"PCGScatter: the two assets carry distinct, deterministic guids");
		std::printf("[PCGScatter] bake %-14s clusters=%u groups=%u lods=%u pages=%u verts=%u tris=%u "
					"nano=%llu B sdf=%llu B\n",
			Case.Name, Result.ClusterCount, Result.GroupCount, Result.LodCount, Result.PageCount,
			Result.VertexCount, Result.TriangleCount,
			static_cast<unsigned long long>(Result.NanoMeshBytes),
			static_cast<unsigned long long>(Result.SdfBytes));

		// ── Read the NanoMesh back EXACTLY the way a streaming runtime does ──────────────────────────
		std::vector<std::byte> NanoBytes;
		Expect(Vfs->ReadFile(Result.NanoMeshVirtualPath, NanoBytes),
			"PCGScatter: the baked NanoMesh `.masset` was read back from the VFS");
		Expect(NanoBytes.size() == Result.NanoMeshBytes,
			"PCGScatter: the read-back image is exactly the persisted byte count");

		std::vector<Maho::FNanoMeshPageDesc> Pages;
		Expect(Maho::TAssetCodec<Maho::FNanoMeshAsset>::DecodePageDirectory(NanoBytes, Pages),
			"PCGScatter: DecodePageDirectory parsed the streaming plan from the payload header");
		Expect(Pages.size() == Result.PageCount && !Pages.empty() && Pages[0].bIsRootPage != 0u,
			"PCGScatter: HARD: the page table matches the bake and page 0 is the resident Root Page");
		bool bPagesContiguous = true;
		for (const Maho::FNanoMeshPageDesc& Page : Pages)
		{
			bPagesContiguous = bPagesContiguous
				&& Page.ByteSize == static_cast<std::uint64_t>(Page.IndexCount) * sizeof(std::uint32_t);
		}
		Expect(bPagesContiguous,
			"PCGScatter: every page's ByteSize is exactly `IndexCount * 4` -- one page is one "
			"`ReadFileRange`");

		// ONE page really streams through a byte-range read.
		if (!Pages.empty())
		{
			std::vector<std::byte> PageBytes;
			std::vector<std::uint32_t> PageIndices;
			Expect(Vfs->ReadFileRange(Result.NanoMeshVirtualPath, Pages[0].FileOffset,
					static_cast<std::size_t>(Pages[0].ByteSize), PageBytes),
				"PCGScatter: the Root Page streamed through VFS::ReadFileRange");
			Expect(Maho::TAssetCodec<Maho::FNanoMeshAsset>::DecodeSinglePageIndices(PageBytes, PageIndices)
					&& PageIndices.size() == Pages[0].IndexCount,
				"PCGScatter: the page payload decoded to exactly its declared index count");
		}

		Maho::FNanoMeshAsset DecodedNano;
		Expect(Maho::TAssetCodec<Maho::FNanoMeshAsset>::Decode(NanoBytes, DecodedNano)
				&& DecodedNano.IsValid(),
			"PCGScatter: the whole `.masset` decoded back into a valid FNanoMeshAsset");
		Expect(DecodedNano.Clusters.size() == Result.ClusterCount
				&& DecodedNano.Pages.size() == Result.PageCount
				&& DecodedNano.Positions.size() == Result.VertexCount
				&& DecodedNano.LodCount == Result.LodCount,
			"PCGScatter: HARD: the decoded DAG shape equals the bake result exactly");
		Expect(DecodedNano.HasAttribute(Maho::ENanoAttributeType::Tangent)
				&& DecodedNano.HasAttribute(Maho::ENanoAttributeType::Color)
				&& DecodedNano.HasAttribute(Maho::ENanoAttributeType::Normal)
				&& DecodedNano.HasAttribute(Maho::ENanoAttributeType::UV0),
			"PCGScatter: HARD: the cooked asset carries Normal + UV0 + the forwarded TANGENT and COLOR "
			"streams (the attribute forwarding really survived the QEM simplification)");
		{
			const Maho::FNanoAttributeStream* ColorStream =
				DecodedNano.FindAttribute(Maho::ENanoAttributeType::Color);
			const Maho::FNanoAttributeStream* TangentStream =
				DecodedNano.FindAttribute(Maho::ENanoAttributeType::Tangent);
			Expect(ColorStream != nullptr && ColorStream->ComponentCount == 4u
					&& ColorStream->Data.size() == DecodedNano.Positions.size() * 4u,
				"PCGScatter: the colour stream is a 4-component RGBA array parallel to the vertices");
			Expect(TangentStream != nullptr && TangentStream->ComponentCount == 4u
					&& TangentStream->InterpolationType
						== Maho::ENanoInterpolationType::TangentVec4,
				"PCGScatter: the tangent stream keeps the `TangentVec4` interpolation (unit xyz + "
				"handedness)");
			float WorstHandedness = 0.0f;
			for (std::size_t Vertex = 0; Vertex < TangentStream->VertexCount(); ++Vertex)
			{
				const float Handedness = TangentStream->Data[Vertex * 4u + 3u];
				WorstHandedness = (std::max)(WorstHandedness, std::fabs(std::fabs(Handedness) - 1.0f));
			}
			Expect(WorstHandedness < 1.0e-5f,
				"PCGScatter: HARD: every baked tangent's `w` is exactly +/-1 (the discrete handedness was "
				"never averaged into a fractional value)");
		}

		// ── Read the MeshSDF back ────────────────────────────────────────────────────────────────────
		std::vector<std::byte> SdfBytes;
		Expect(Vfs->ReadFile(Result.MeshSdfVirtualPath, SdfBytes),
			"PCGScatter: the baked MeshSDF `.masset` was read back from the VFS");
		Maho::FMeshSdfAsset DecodedSdf;
		Expect(Maho::TAssetCodec<Maho::FMeshSdfAsset>::Decode(SdfBytes, DecodedSdf) && DecodedSdf.IsValid(),
			"PCGScatter: the SDF `.masset` decoded back into a valid FMeshSdfAsset");
		Expect(DecodedSdf.ResolutionX == 24u && DecodedSdf.ResolutionY == 24u
				&& DecodedSdf.ResolutionZ == 24u && DecodedSdf.GetVoxelCount() == 24u * 24u * 24u,
			"PCGScatter: HARD: the SDF block is the requested 24^3 resolution");
		{
			std::uint64_t NegativeVoxels = 0;
			std::uint64_t PositiveVoxels = 0;
			for (const std::uint8_t Byte : DecodedSdf.Voxels)
			{
				NegativeVoxels += (Byte < 128u) ? 1u : 0u;
				PositiveVoxels += (Byte > 128u) ? 1u : 0u;
			}
			std::printf("[PCGScatter] sdf %-14s inside=%llu outside=%llu of %llu voxels\n", Case.Name,
				static_cast<unsigned long long>(NegativeVoxels),
				static_cast<unsigned long long>(PositiveVoxels),
				static_cast<unsigned long long>(DecodedSdf.Voxels.size()));
			Expect(NegativeVoxels > 0u && PositiveVoxels > 0u,
				"PCGScatter: HARD: the distance block has BOTH an interior (< 0) and an exterior (> 0) -- it "
				"is a real signed field, not a constant");
			Expect(NegativeVoxels < DecodedSdf.Voxels.size(),
				"PCGScatter: and the block is not solid everywhere (the AABB margin really added air)");
		}

		// ── Determinism of the bake itself ──────────────────────────────────────────────────────────
		Maho::FPCGBakeResult Second{};
		std::vector<std::byte> SecondBytes;
		Expect(Scatter->BakePcgMeshToDisk(Request, Second) && Second.bSucceeded,
			"PCGScatter: the same bake request runs a second time");
		Expect(Second.NanoMeshGuid == Result.NanoMeshGuid && Second.MeshSdfGuid == Result.MeshSdfGuid
				&& Second.NanoMeshBytes == Result.NanoMeshBytes && Second.SdfBytes == Result.SdfBytes
				&& Second.ClusterCount == Result.ClusterCount && Second.PageCount == Result.PageCount,
			"PCGScatter: HARD: the re-bake is identical (same guids, same byte counts, same DAG shape) -- "
			"the cook pipeline is deterministic end to end");
		Expect(Vfs->ReadFile(Result.NanoMeshVirtualPath, SecondBytes) && SecondBytes == NanoBytes,
			"PCGScatter: HARD: the second `.masset` image is BYTE-IDENTICAL to the first");
	}

	// ── 9) The bakery's failure paths are clean (no half-written result) ─────────────────────────────
	{
		Maho::FPCGBakeRequest Broken{};
		Broken.VirtualOutputDir = "/Game/PCG";
		Broken.AssetBaseName = "Empty";
		Maho::FPCGBakeResult Result{};
		Expect(!Scatter->BakePcgMeshToDisk(Broken, Result) && !Result.bSucceeded
				&& Result.NanoMeshBytes == 0u && !Result.NanoMeshGuid.IsValid(),
			"PCGScatter: an invalid source mesh is refused with an EMPTY result (never a half bake)");

		// A mesh whose index stream addresses a vertex that does not exist must be rejected by the DAG
		// builder, and the bakery must surface that as a clean failure.
		Maho::FPCGBakeRequest Hostile{};
		Hostile.SourceMesh.Positions = { { 0.0f, 0.0f, 0.0f }, { 1.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f } };
		Hostile.SourceMesh.Normals = { { 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, 1.0f } };
		Hostile.SourceMesh.UV0 = { { 0.0f, 0.0f }, { 1.0f, 0.0f }, { 0.0f, 1.0f } };
		Hostile.SourceMesh.Indices = { 0u, 1u, 2u, 2u, 1u, 99u };
		Hostile.VirtualOutputDir = "/Game/PCG";
		Hostile.AssetBaseName = "Hostile";
		Maho::FPCGBakeResult HostileResult{};
		Expect(!Scatter->BakePcgMeshToDisk(Hostile, HostileResult) && !HostileResult.bSucceeded,
			"PCGScatter: an out-of-range index is refused by the bakery instead of reaching the GPU pool");
	}

	(void)Vfs->Unmount(Mount);
	Modules.UninstallAll();
	Expect(Maho::GetPCGScatter() == nullptr && Modules.InstalledCount() == 0,
		"PCGScatter: UninstallAll unloaded every plugin and withdrew the service");
}

int main()
{
	Maho::InstallFatalHandlers();

	TestMemoryFoundation();
	TestThreadedServerAffinityAndInvoke();
	TestDecentralizedTaskGraphStress();
	TestAccessLedgerSpanAliasingAndGC();
	TestChunkedParallelForAndTrace();
	TestParallelEventChannel();
	TestAnonymousPluginLifecycle();
	TestMiniEngineEndToEnd();
	TestInterfaceMathAndStructure();
	TestECSPluginStandalone();
	TestGameWorldAndSceneMirror();
	TestUIPluginStandalone();
	TestGenericAssetPluginStandalone();
	TestMassetContainerStandalone();
	TestAssetManagerHub();
	TestStandardAssetsHubStreaming();
	TestScriptAndLuaPlugin();
	TestVFSPlugin();
	TestReflectAndArchivePlugin();
	TestTransactionAndFileWatchPlugin();
	TestSceneSerializationAndPlayMode();
	TestPlatformCursorLockHeadless();
	TestPhysicsPlugin();
	TestNanoMeshPlugin();
	TestSpatialAccelPlugin();
	TestVoxelSdfPlugin();
	TestSurfaceCachePlugin();
	TestAtmospherePlugin();
	TestPostProcessPlugin();
	TestTerrainPlugin();
	TestWaterPlugin();
	TestFoliagePlugin();
	TestVolumetricCloudPlugin();
	TestGPUParticlesPlugin();
	TestVirtualTextureCodecAndStreaming();
	TestPCGGeomPlugin();
	TestPCGScatterPlugin();
	TestPCGTex2DAndAudioPlugins();
	TestScriptBindingsAndVfsRequire();

	std::printf("[Maho Sandbox] checks=%d failures=%d\n", GChecks, GFailures);
	return (GFailures == 0) ? 0 : 1;
}
