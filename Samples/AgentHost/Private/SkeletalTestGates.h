/// @file
/// @brief The AgentHosts four SKELETAL / CHARACTER acceptance gates: the constants they grade, the
///        code-built character fixture, the pixel measurements they assert on, and the shared helpers
///        (R16 blocking-upload window, TAA history budget) the gates added by the P0 route-A
///        remediation need.
///
/// WHY THIS IS A SEPARATE HEADER: these gates used to be ~3 100 lines inside `Main.cpp`, mixed in with
/// the MCP matrix, the 100-agent swarm and the 48-cube default scene. They are a TEST SURFACE with their
/// own physics (fixed 1/30 s steps), their own fixture (a code-built 2-bone character) and their own
/// units (pixels, metres, seconds), so keeping them next to the host frame loop made every one of them
/// hard to review and easy to break by accident. `Main.cpp` now keeps only the switch parsing and the
/// glue calls.
///
/// Boundaries: HOST-private header. It links nothing (no plugin `.lib`), it includes only header-only
/// interface targets, and every service it needs is reached through `Maho::Get*()` -- exactly like
/// `WorldPlayMode.h` next to it, which is the pattern this file follows.
#pragma once

#include <Components/StandardComponents.h>
#include <ECS/EntityQuery.h>
#include <GameWorld/IGameWorld.h>
#include <Math/IMath.h>
#include <Paths/IPaths.h>
#include <Physics/IPhysics.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <RenderKit/IRenderKit.h>
#include <SceneMirror/ISceneMirror.h>
#include <SkeletalRuntime/ISkeletalRuntime.h>
#include <SkeletalRuntime/ISkeletalWorldBridge.h>
#include <StandardAssets/SkeletalAssets.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace MahoSkeletalTestGates
{

/// @brief The UTF-8 text of a `std::filesystem::path` (`u8string`, no locale).
///
/// A local copy of the host helper on purpose: this header must be usable from a translation unit that
/// does not have `Main.cpp`s own helpers in scope (the extraction boundary is exactly that).
[[nodiscard]] inline std::string SkeletalGateToUtf8(const std::filesystem::path& Path)
{
	const std::u8string Utf8 = Path.u8string();
	return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// P0 route-A: the two HARD gates the remediation added to every skeletal / character run
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief How many TAA history resets a steady-state run may count (`--test-factory-character`).
///
/// `FPostProcessStats::TaaHistoryResets` is CUMULATIVE, and the ONE authority for a reset is
/// `FPostProcessFrameDesc::bResetTaaHistory` (`bTaaNeedsReset`: the first frame, a camera cut, a resize).
/// The 30-frame factory run therefore has exactly one legitimate reset; the second is headroom for a cut
/// the host really performs. Before the P0 fix `RenderKitModule.cpp` assigned `Params.Taa.bResetHistory`
/// from `bTaa` on every frame, so the same run counted 30 -- i.e. no TAA-fed pass ever had history to
/// reuse, which is what "the background never settles" looked like from the inside.
inline constexpr std::uint64_t KTaaHistoryResetsPerSteadyStateRun = 2u;

/// @brief The R16 gate of the GPU-skinned character: the steady-state framing that must cost ZERO
///        blocking uploads.
///
/// R16 forbids a blocking GPU readback / staging round trip on the per-frame path, and the character
/// pipeline is where it used to happen: `ISkeletalRuntime::EvaluateSkinnedVertices` +
/// `IGPUDrivenService::UpdateMeshVertices` performed the LBS on the CPU and then staged 4-7 stream
/// uploads per frame (`CopyThroughStaging` -> `WaitFence`). The replacement records ONE GPU compute
/// dispatch into the engine skinner's own `GpuOnly` cache and lets `GPUDriven.PackSkinnedPool` quantize
/// it into the pool window, so a steady-state frame's only CPU-side write is a `CpuToGpu` palette memcpy.
///
/// This gate makes that a NUMBER instead of a claim. Usage:
/// @code
///   UploadGate.Begin(*RHI);              // registration frame: the one-time mesh upload is legal
///   ...                                  // (registration frame runs here)
///   UploadGate.BeginSteadyState();       // after registration: the window that must be free of uploads
///   ...  every later frame  ->  UploadGate.Observe(*RHI);
///   UploadGate.GetSteadyStateDelta()     // must be 0
/// @endcode
///
/// WHY the baseline is taken AFTER registration instead of at frame 0: `FGpuSkinningContext::
/// UploadSourceVertices` is a `GpuOnly` upload of the bind-pose stream, and it happens exactly once per
/// character (`SceneRenderer` does it on the frame that registers the dynamic mesh window). That upload
/// is a LOAD-TIME cost by contract (`Render/GpuSkinning.h`: "a mesh is uploaded once, never per frame"),
/// so counting it as a steady-state violation would make the gate impossible to pass for the wrong
/// reason. What must be zero is every frame AFTER it -- and, in particular, the frames in which the pose
/// really moves (the re-skin path), which is where the pre-fix code uploaded 4-7 streams per frame.
class FSkeletalUploadGate final
{
public:
	/// @brief Opens the tracker (call it as soon as a device exists).
	void Begin(Maho::IRHI& InRhi) noexcept
	{
		Rhi             = &InRhi;
		BaselineUploads = InRhi.GetBlockingUploadCount();
		SteadyUploads   = BaselineUploads;
		MaxFrameDelta   = 0u;
		Frames          = 0u;
		bSteady         = false;
		bHaveObserved   = false;
	}

	/// @brief Opens the STEADY-STATE window: everything before this line is registration / load cost.
	void BeginSteadyState() noexcept
	{
		if (Rhi == nullptr)
		{
			return;
		}
		SteadyUploads = Rhi->GetBlockingUploadCount();
		MaxFrameDelta = 0u;
		Frames        = 0u;
		ExcludedFrames  = 0u;
		ExcludedUploads = 0u;
		bSteady       = true;
		bHaveObserved = false;
		std::printf("[R16] steady-state window opened at blockingUploads=%llu\n",
			static_cast<unsigned long long>(SteadyUploads));
		std::fflush(stdout);
	}

	/// @brief Marks the CURRENT frame as an excluded one: the gate itself changed the mesh TOPOLOGY.
	///
	/// Hiding or showing the character registers / unregisters its `GPUDriven` mesh RANGE, and the plugin
	/// answers that by re-uploading its whole mesh-range table (`UploadMeshRanges`: one `GpuOnly`
	/// `UploadBuffer`, i.e. exactly one blocking upload) -- plus, on a re-registration, the six streams of
	/// a fresh dynamic-mesh window. That is a TOPOLOGY-CHANGE cost, the same class as the one-time source
	/// upload: `RegisterMesh` / `UnregisterMesh` are load / unload calls by contract, not per-frame work.
	///
	/// The exclusion is declared on the frame that REALLY re-uploaded the table, which is not necessarily
	/// the frame the gate wrote `bVisible` on: the ECS -> render hand-off is task-published
	/// (`FSceneMirrorPublishSystem`, `PostSimulation`) while `SceneRenderer` reads the newest snapshot
	/// synchronously during recording, so on a large level the recording of frame N sees frame N-1's scene
	/// (measured: the factory gate re-uploads on `Hidden + 1` / `Shown + 1`, the small demo scenes on the
	/// switch frame itself). Callers therefore key this on the CAUSE -- the frame whose `GPUDriven` mesh-range
	/// count really changed -- instead of on a frame number.
	///
	/// The exclusion is PRINTED so it can never hide a frame that re-skinned instead: everything that is
	/// not declared here must report +0.
	///
	/// @param Reason A short label printed with the excluded delta (e.g. `"hide (range released)"`).
	void NoteTopologyChangeFrame(std::string_view Reason) noexcept
	{
		ExcludedFrameReason = Reason;
	}

/// @brief Samples the counter for ONE frame (call it once per frame, after the frame's submit).
	///
	/// @param Frame The host's frame number, printed ONLY when this frame moved the counter -- a gate that
	///        fails has to say WHICH frame did it and by how much, otherwise the failure is a number with
	///        no story (and the "0 blocking uploads" contract would have no way to be diagnosed).
	void Observe(std::uint64_t Frame) noexcept
	{
		if (Rhi == nullptr || !bSteady)
		{
			return;
		}
		const std::uint64_t Now = Rhi->GetBlockingUploadCount();
		if (bHaveObserved && Now != LastUploads)
		{
			const std::uint64_t Delta = Now - LastUploads;
			if (!ExcludedFrameReason.empty())
			{
				// Declared by the caller: a mesh-range table re-upload on a topology change. Reported, not
				// silently swallowed -- and subtracted from the steady-state delta, because it is a
				// load / unload cost (register / unregister) and not a per-frame vertex upload.
				++ExcludedFrames;
				ExcludedUploads += Delta;
				std::printf("[R16] frame %llu: +%llu blocking upload(s) EXCLUDED (%s) -- a mesh-range table "
							"re-upload on a topology change, not a per-frame vertex upload\n",
					static_cast<unsigned long long>(Frame), static_cast<unsigned long long>(Delta),
					std::string(ExcludedFrameReason).c_str());
				std::fflush(stdout);
			}
			else
			{
				MaxFrameDelta = (std::max)(MaxFrameDelta, Delta);
				std::printf("[R16] frame %llu: +%llu blocking upload(s) inside the steady-state window\n",
					static_cast<unsigned long long>(Frame), static_cast<unsigned long long>(Delta));
				std::fflush(stdout);
			}
		}
		ExcludedFrameReason = {};
		LastUploads        = Now;
		bHaveObserved      = true;
		++Frames;
	}

	/// @brief Blocking uploads ATTRIBUTED to the steady-state frame path (`0` is the pass).
	///
	/// The raw counter delta minus the frames the caller explicitly DECLARED as a topology change
	/// (`NoteTopologyChangeFrame`): those re-upload `GPUDriven`'s mesh-range table when a character is
	/// registered / unregistered, i.e. a load / unload cost. Every other frame must contribute nothing --
	/// which is exactly the claim "a steady-state character costs zero blocking uploads", and the
	/// `[R16]` lines make each excluded upload visible instead of hidden.
	[[nodiscard]] std::uint64_t GetSteadyStateDelta() const noexcept
	{
		if (Rhi == nullptr || !bSteady)
		{
			return 0u;
		}
		const std::uint64_t Raw = Rhi->GetBlockingUploadCount() - SteadyUploads;
		return (Raw > ExcludedUploads) ? (Raw - ExcludedUploads) : 0u;
	}

	/// @brief The largest single-frame increment inside the steady-state window (`0` is the pass).
	[[nodiscard]] std::uint64_t GetMaxFrameDelta() const noexcept { return MaxFrameDelta; }

	/// @brief Blocking uploads performed since `Begin` (registration included; diagnostics only).
	[[nodiscard]] std::uint64_t GetTotalDelta() const noexcept
	{
		return (Rhi != nullptr) ? (Rhi->GetBlockingUploadCount() - BaselineUploads) : 0u;
	}

	/// @brief How many frames the steady-state window really sampled (`0` would make the gate vacuous).
	[[nodiscard]] std::uint64_t GetSteadyFrameCount() const noexcept { return Frames; }

	/// @brief How many frames were EXCLUDED because the gate itself changed the mesh topology.
	[[nodiscard]] std::uint64_t GetExcludedFrameCount() const noexcept { return ExcludedFrames; }

	[[nodiscard]] bool IsSteadyStateOpen() const noexcept { return bSteady; }

private:
	Maho::IRHI*      Rhi             = nullptr;
	std::uint64_t    BaselineUploads = 0u;
	std::uint64_t    SteadyUploads   = 0u;
	std::uint64_t    LastUploads     = 0u;
	std::uint64_t    MaxFrameDelta   = 0u;
	std::uint64_t    Frames          = 0u;
	std::uint64_t    ExcludedFrames  = 0u;
	std::uint64_t    ExcludedUploads = 0u;
	bool             bSteady         = false;
	bool             bHaveObserved   = false;
	std::string_view ExcludedFrameReason{};
};

// ── Wave B2b-2 / §11.5: the frames the `--test-skeletal` gate captures and grades ──────────────────
//
/// @brief S3's first half: the first frame in which the character's pose has been evaluated at all.
///
/// NOT frame 1, and the reason is measured rather than assumed: frame 1 is this host's first-ever submit
/// (the pipeline, the temporal resolve and the shadow chain all arm around it), so `frame1 vs frame12`
/// reports ~11 000 changed pixels inside the character's rectangle while `frame2 vs frame12` reports
/// ~4 300 -- i.e. a frame-1 baseline would satisfy S3 mostly because the RENDERER warmed up, not because
/// the pose moved. Frame 2 is the first image of the finished stack, which is what makes this assertion a
/// statement about the character.
constexpr std::uint64_t KFrameSkeletalFirstPose = 2;
/// @brief S3's second half (the spec's "frame 12").
constexpr std::uint64_t KFrameSkeletalMotion    = 12;
/// @brief S1's reference frame: §11.5's "after 24 consecutive frames".
constexpr std::uint64_t KFrameSkeletalVisible   = 24;
/// @brief The CONTROL frame: one frame before S1's, with the character still visible.
///
/// S2 asks "did the static background move?" and the only honest way to answer it on a renderer with a
/// temporal resolve and a virtual shadow map is to measure what the background does between two frames of
/// the SAME scene. That number is the noise floor the hidden-frame comparison is graded against.
constexpr std::uint64_t KFrameSkeletalControl   = 23;
/// @brief S2's hidden half: the frame on which `FSkeletalMeshComponent::bVisible` is turned off.
constexpr std::uint64_t KFrameSkeletalHidden    = 25;
/// @brief The fixed simulation step the skeletal gate ticks its bridge with (deterministic poses).
constexpr float         KSkeletalTestDeltaSeconds = 1.0f / 30.0f;
/// @brief Per-channel delta (0..255) that counts as "this pixel changed" (well above dithering).
constexpr int           KSkeletalPixelThreshold   = 8;

// ── Wave C1 / §12.4: the frames and values the `--test-character` gate grades ──────────────────────
//
// The whole gate is ONE 40-frame deterministic run at a FIXED 1/30 s step, split into five windows so
// every assertion is measured on a window that is about it and nothing else:
//
//   frames 1..2   SETTLE   no wish: the capsule falls the last millimetre onto the physics floor and
//                          reports `bOnGround`, which is the precondition of C2/C6.
//   frames 3..32  WALK     wish +X 2 m/s for exactly 30 frames == 1.00 s (§12.4 C2). The jump edge (C5)
//                          is fired inside this window because a jump does not change the horizontal
//                          displacement -- which is itself part of what the walk assertion proves.
//   frames 33..38 WALL     a static box is placed 0.5 m ahead of the capsule (§12.4 C6). The character
//                          pushes into it for the rest of the run and never moves again.
//   frame  36|37  PIXELS   the character + weapon are hidden for ONE frame (36) and shown again on 37:
//                          the differences between those two read-backs ARE the "non-background pixels"
//                          of §12.4 C8 (the same A/B the skeletal gate's S1/S2 use, and the reason the
//                          camera and the ground are frozen).
//   frames 39..40 DELETE   the weapon entity is destroyed (§12.4 C7) and the character is asked to walk
//                          +Z: it must keep moving, and the bridge's counters must not leak.
//
/// @brief The last SETTLE frame (the capsule is grounded from here on).
constexpr std::uint64_t KFrameCharacterSettled = 2;
/// @brief The first WALK frame; `KFrameCharacterWalkEnd - KFrameCharacterWalkStart + 1 == 30` frames.
constexpr std::uint64_t KFrameCharacterWalkStart = 3;
/// @brief The last WALK frame: exactly one second of +X 2 m/s later (§12.4 C2).
constexpr std::uint64_t KFrameCharacterWalkEnd = 32;
/// @brief The frame the jump EDGE is raised on (§12.4 C5).
constexpr std::uint64_t KFrameCharacterJump = 12;
/// @brief The first WALL frame: the static box is added and the +X wish resumes (§12.4 C6).
constexpr std::uint64_t KFrameCharacterWallStart = 33;
/// @brief The hidden half of the C8 A/B (character + weapon switched off for exactly one frame).
constexpr std::uint64_t KFrameCharacterHidden = 36;
/// @brief The visible half of the C8 A/B: `Saved/CharacterVisible.png` is written from this frame.
constexpr std::uint64_t KFrameCharacterVisible = 37;
/// @brief The frame the weapon entity is destroyed on (§12.4 C7).
constexpr std::uint64_t KFrameCharacterDeleteWeapon = 39;
/// @brief The fixed simulation step the character gate ticks its bridge with (deterministic physics).
constexpr float         KCharacterTestDeltaSeconds = 1.0f / 30.0f;
/// @brief The wish speed of the WALK window (§12.4 C2: "+X 2 m/s for 1 s == ~2.0 m").
constexpr float         KCharacterWalkSpeed = 2.0f;
/// @brief The fixed step (1/30 s) is the same for `--test-skeletal`; kept separate so tuning one gate can
///        never silently move the other's numbers.
static_assert(KCharacterTestDeltaSeconds == KSkeletalTestDeltaSeconds,
	"the two real-device gates share ONE fixed step so their frame numbers mean the same thing");
/// @brief The physics floor's top surface: the default scene's ground plane is authored at y = -1.
constexpr float         KCharacterGroundY = -1.0f;
/// @brief The capsule radius the test authors (`FCharacterMovementConfig`'s own documented default) --
///        named here because §12.4 C6's "0.5 m ahead" is measured from the crop of the capsule, and the
///        radius is half of that geometry.
constexpr float         KCharacterCapsuleRadius = 0.38f;
/// @brief §12.4 C6: the static box's near face sits this far ahead of the capsule's ROOT.
constexpr float         KCharacterWallAhead = 0.5f;
/// @brief §12.4 C8: the minimum number of non-background pixels the character + weapon must cover.
constexpr std::uint64_t KCharacterPixelThreshold = 800;

// ── Wave C2a / §16.3: the frames and the inline Lua the `--test-character-lua` gate injects ─────────
//
// The SCENE, the camera, the fixture and the fixed 1/30 s step are the ones `--test-character` uses;
// only the SOURCE of the motion changes. The gate therefore reuses the C1 frame numbers, so both gates
// grade the same moments of the same assembly:
//
//   frames 1..2   SETTLE   no chunk: the capsule falls the last millimetre onto the physics floor.
//   frames 3..32  WALK     chunk #1 (`Character.Find` -> `SetDesiredVelocity(2,0,0)`) drives 1.00 s.
//   frame  12     JUMP     chunk #2 (`Character.Find` -> `Character.Jump(e)`) raises the edge.
//   frame  33     STOP     chunk #3 writes a zero wish, so the 36/37 A/B photographs a still character.
//   frames 36|37  PIXELS   hidden / visible A/B -> `Saved/CharacterLua.png` and L6's pixel count.
//
// The chunk texts are string literals ON PURPOSE (never a file under `Saved/`): the gate proves the
// BINDING surface, so a fixture that could go missing would turn "Lua drove the character" into a
// statement about an external file.
/// @brief §16.3 L2's first fragment: one `Find`, one wish, and the entity handle returned for L1.
constexpr const char* KCharacterLuaDriveScript = R"LUA(-- Maho P0 C2a: the walk is the script's decision.
local e = Character.Find()
if e then
  Character.SetDesiredVelocity(e, 2, 0, 0)
  return e
end
return nil
)LUA";
/// @brief §16.3 L3's fragment: the SECOND chunk, injected on frame 12, raises the jump edge once.
constexpr const char* KCharacterLuaJumpScript = R"LUA(-- one edge; the next Phase 0 consumes it.
local e = Character.Find()
if e then
  Character.Jump(e)
  return e
end
return nil
)LUA";
/// @brief The stop fragment: a zero wish keeps the 36/37 A/B of a STATIONARY character.
constexpr const char* KCharacterLuaStopScript = R"LUA(local e = Character.Find()
if e then
  Character.SetDesiredVelocity(e, 0, 0, 0)
  return e
end
return nil
)LUA";
/// @brief The read-back behind L4's walking / airborne / landed answers (`true` / `false` / `true`).
constexpr const char* KCharacterLuaGroundProbe = R"LUA(local e = Character.Find()
if e then
  return Character.IsOnGround(e)
end
return nil
)LUA";
/// @brief L5's read-back: the THREE scalar getters, one chunk each (`FScriptValue` carries one value).
constexpr const char* KCharacterLuaPosXProbe = R"LUA(local e = Character.Find()
if e then
  return Character.GetPositionX(e)
end
return nil
)LUA";
constexpr const char* KCharacterLuaPosYProbe = R"LUA(local e = Character.Find()
if e then
  return Character.GetPositionY(e)
end
return nil
)LUA";
constexpr const char* KCharacterLuaPosZProbe = R"LUA(local e = Character.Find()
if e then
  return Character.GetPositionZ(e)
end
return nil
)LUA";
/// @brief The frame the stop chunk is injected: the frame AFTER the graded one-second walk window.
constexpr std::uint64_t KFrameCharacterLuaStop = KFrameCharacterWalkEnd + 1u;

// ── Wave C2b / §17: the REAL-LEVEL range shot the `--test-factory-character` gate grades ────────────
//
// §17 fixes TWO numbers that have to agree with each other: the world bridge is ticked 24 times, and the
// character must advance ≈1.0 m at +X 1 m/s. Both are true simultaneously only at a 1/24 s step
// (24 × 1/24 s == 1.00 s), which is why THIS gate states its own fixed step instead of reusing the
// 1/30 s one the two demo-scene gates share. Nothing about those two moves: their numbers are frozen.
//
/// @brief The fixed simulation step of the factory gate (24 frames == exactly one second, §17.1.4).
constexpr float         KFactoryTestDeltaSeconds = 1.0f / 24.0f;
/// @brief §17.1.4's wish: +X 1 m/s.
constexpr float         KFactoryWalkSpeed        = 1.0f;
/// @brief §17.2 F3: the distance that wish must produce over the 24-frame window.
constexpr float         KFactoryWalkDistance     = 1.0f;
/// @brief §17.2 F3's tolerance on that distance (`1e-2`).
constexpr float         KFactoryWalkTolerance    = 1.0e-2f;
/// @brief §17.2 F2: how far the settled feet may sit from the raycast hit point.
constexpr float         KFactoryFeetTolerance    = 0.1f;
/// @brief §17.2 F4/F6: the minimum number of pixels the character must own inside its own rectangle.
constexpr std::uint64_t KFactoryPixelThreshold   = 500;
/// @brief §17.2 F4: the share of pixels OUTSIDE the character's rectangle that may change (§17 widens the
///        skeletal gate's 1% to 5%, because this level's background carries real geometry, TAA and VSM).
constexpr double        KFactoryBackgroundLimit  = 0.05;
/// @brief F6's luma floor: a pixel this dark is a black silhouette, not a lit surface (0..255).
constexpr int           KFactoryLitLumaFloor     = 8;
/// @brief The eye height the camera arm pivots around (metres above the feet).
constexpr float         KFactoryEyeHeight        = 1.55f;
/// @brief How far above the PlayerStart the downward ground probe starts (§17.1.2 "from above its head").
///        The character fixture is 1.8 m tall, so a probe that starts there can never begin INSIDE the
///        floor slab it is supposed to find.
constexpr float         KFactoryProbeHeight      = 1.8f;
/// @brief The downward probe's reach: a converted level is ~200 m across, and a miss is a hard error.
constexpr float         KFactoryProbeLength      = 200.0f;
/// @brief The third-person arm's nominal length (the same 5 m the play-mode spring arm uses).
constexpr float         KFactoryArmLength        = 5.0f;
/// @brief The gap the arm keeps from a wall it hits behind the character (metres).
constexpr float         KFactoryArmPadding       = 0.30f;
/// @brief The arm never collapses closer than this (a camera inside the body would photograph nothing).
constexpr float         KFactoryArmMinimum       = 1.50f;
/// @brief The frame the capsule is left alone on so it settles onto the level's own collision (F2).
constexpr std::uint64_t KFrameFactorySettled     = 1;
/// @brief The first graded walk frame (24 ticks from here through `KFrameFactoryWalkEnd`).
constexpr std::uint64_t KFrameFactoryWalkStart   = KFrameFactorySettled + 1u;
/// @brief The last walk frame: `WalkEnd - WalkStart + 1 == 24` ticks of +X 1 m/s (§17.1.4 / F3).
constexpr std::uint64_t KFrameFactoryWalkEnd     = KFrameFactoryWalkStart + 23u;
/// @brief F4's hidden half: the character + weapon are switched off for exactly one frame.
constexpr std::uint64_t KFrameFactoryHidden      = KFrameFactoryWalkEnd + 1u;
/// @brief The frame the HIDDEN image is read back on.
///
/// One frame AFTER the switch, on purpose ($17.2 F4's "the background did not move" is only answerable on
/// a frame that has finished reacting to the change): the visible half below is captured on the second
/// frame after ITS switch too, so the two images are the same AGE. Comparing a scene that has 25 frames of
/// temporal history against one that has 1 measures the renderer's history length, not the character.
constexpr std::uint64_t KFrameFactoryHiddenCaptured = KFrameFactoryHidden + 1u;
/// @brief The frame `bVisible` goes back to true.
constexpr std::uint64_t KFrameFactoryShown       = KFrameFactoryHiddenCaptured + 1u;
/// @brief F4/F6's visible half: `Saved/FactoryCharacterVisible.png` is written from this frame.
constexpr std::uint64_t KFrameFactoryVisible     = KFrameFactoryShown + 1u;
/// @brief The CONTROL frame: the same visible scene one frame later.
///
/// The identical instrument the skeletal gate's S2 uses: two frames of the SAME scene bound the level's
/// own frame-to-frame noise, which is what makes "the pixels outside the character changed because the
/// character went away" a measurement rather than an assumption. It is printed, never asserted, so the
/// §17.2 threshold keeps its full strength.
constexpr std::uint64_t KFrameFactoryControl     = KFrameFactoryVisible + 1u;
static_assert(KFrameFactoryWalkEnd - KFrameFactoryWalkStart + 1u == 24u,
	"§17.1.4 states 24 driven frames, and F3 grades exactly that window");
static_assert(KFrameFactoryWalkEnd < KFrameFactoryHidden && KFrameFactoryHidden < KFrameFactoryShown,
	"the A/B pair follows the walk window, so the photograph is of a character that has stopped");
/// @brief The frame count the gate needs; the DoD invocation passes `--frames=30`, and a shorter budget
///        would silently skip the A/B -- so the gate asserts its own window was reached.
constexpr std::uint64_t KFactoryLastGradedFrame  = KFrameFactoryControl;
static_assert(KFactoryLastGradedFrame <= 30u,
	"§17.3's invocation is --frames=30, so the whole graded window has to fit inside it");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Wave B2b-2 -- `--test-skeletal`: the CODE-BUILT two-bone character and the pixel measurements
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// The whole fixture is constructed in code (§11.5: no `.gltf` on disk): a 2-bone skeleton with a
// `SOCKET_Hand`, a 48-vertex / 24-triangle mesh (a legs box weighted to the root bone and a torso box
// weighted to the spine), and a looping clip that swings the spine about +Y. It is registered through
// `ISkeletalRuntime` exactly like a cooked asset, so the entity is driven by the shipping pipeline and not
// by a test-only shortcut.

/// @brief A deterministic, non-zero guid for the fixture (the same scheme the Sandbox suites use).
[[nodiscard]] Maho::FAssetGuid MakeSkeletalTestGuid(std::uint64_t Tag) noexcept
{
	return Maho::FAssetGuid{ 0x4D41484F42326232ull /* "MAHOB2b2" */, Tag };
}

/// @brief The measured outputs of building the fixture (the assertions grade against THESE).
struct FSkeletalTestFixture
{
	Maho::FAssetGuid SkeletonGuid{};
	Maho::FAssetGuid MeshGuid{};
	Maho::FAssetGuid SequenceGuid{};

	/// @brief The asset's vertex / index counts (the dynamic window must carry exactly these + 8 corners).
	std::size_t VertexCount = 0;
	std::size_t IndexCount  = 0;

	/// @brief The BIND-pose AABB the registration quantization box is derived from.
	Maho::FVec3 BoundsMin{ 0.0f, 0.0f, 0.0f };
	Maho::FVec3 BoundsMax{ 0.0f, 0.0f, 0.0f };

	/// @brief The socket the fixture hangs on the spine (an attachment point, per §11.5).
	std::string SocketName = "SOCKET_Hand";
};

/// @brief Appends one axis-aligned box (24 flat-shaded vertices / 12 triangles) to `Mesh`.
///
/// 24 vertices, not 8, because every FACE needs its own normal: a shared-corner box shades like a lumpy
/// blob, and the S3 pose-difference measurement leans on the fact that a rotating torso really changes
/// how its faces are lit (a correct per-face normal is what makes that a large, unambiguous delta).
///
/// @param LocalBone the SECTION-LOCAL bone index of every vertex of this box (`BoneMap` resolves it).
void AppendSkeletalTestBox(Maho::FSkeletalMeshAsset& Mesh, Maho::FVec3 Min, Maho::FVec3 Max,
	std::uint32_t LocalBone)
{
	/// One quad of the box: four corners in counter-clockwise order as seen from `Normal`.
	struct FQuad
	{
		Maho::FVec3 Normal;
		Maho::FVec3 Corner[4];
	};
	const Maho::FVec3 Corners[8] = {
		{ Min.X, Min.Y, Min.Z }, { Max.X, Min.Y, Min.Z }, { Max.X, Max.Y, Min.Z }, { Min.X, Max.Y, Min.Z },
		{ Min.X, Min.Y, Max.Z }, { Max.X, Min.Y, Max.Z }, { Max.X, Max.Y, Max.Z }, { Min.X, Max.Y, Max.Z } };
	// +X, -X, +Y, -Y, +Z, -Z. The corner order of each quad is COUNTER-CLOCKWISE as seen from its own
	// normal, i.e. `(b - a) x (c - b)` reproduces the normal -- which is what makes the outward face the
	// FRONT face under the renderer's back-face culling. Getting that order backwards does not make the
	// box disappear: it makes every visible face an interior one, so the character renders lit-from-inside
	// (near black) and a picture review would have to guess why.
	const FQuad Quads[6] = {
		{ { 1.0f, 0.0f, 0.0f }, { Corners[2], Corners[6], Corners[5], Corners[1] } },
		{ { -1.0f, 0.0f, 0.0f }, { Corners[7], Corners[3], Corners[0], Corners[4] } },
		{ { 0.0f, 1.0f, 0.0f }, { Corners[7], Corners[6], Corners[2], Corners[3] } },
		{ { 0.0f, -1.0f, 0.0f }, { Corners[0], Corners[1], Corners[5], Corners[4] } },
		{ { 0.0f, 0.0f, 1.0f }, { Corners[6], Corners[7], Corners[4], Corners[5] } },
		{ { 0.0f, 0.0f, -1.0f }, { Corners[3], Corners[2], Corners[1], Corners[0] } } };

	for (const FQuad& Quad : Quads)
	{
		const std::uint32_t QuadBase = static_cast<std::uint32_t>(Mesh.Vertices.size());
		for (int Corner = 0; Corner < 4; ++Corner)
		{
			Maho::FSkeletalVertexAsset Vertex;
			Vertex.Position = Quad.Corner[Corner];
			Vertex.Normal   = Quad.Normal;
			// The tangent basis is unused by this fixture's neutral material, but the asset codec requires
			// a finite one, so it is the honest "+X, right-handed" default.
			Vertex.Tangent     = Maho::FVec4{ 1.0f, 0.0f, 0.0f, 1.0f };
			// A planar UV so the surface is not sampled at a single texel (the neutral material ignores it).
			Vertex.UV0 = Maho::FVec2{ (Vertex.Position.X - Min.X) / (std::max)(Max.X - Min.X, 0.01f),
				(Vertex.Position.Y - Min.Y) / (std::max)(Max.Y - Min.Y, 0.01f) };
			Vertex.NumInfluences           = 1u;
			Vertex.Influences[0].BoneIndex = LocalBone;
			Vertex.Influences[0].Weight    = 1.0f;
			Mesh.Vertices.push_back(Vertex);
		}
		Mesh.Indices.push_back(QuadBase + 0u);
		Mesh.Indices.push_back(QuadBase + 1u);
		Mesh.Indices.push_back(QuadBase + 2u);
		Mesh.Indices.push_back(QuadBase + 0u);
		Mesh.Indices.push_back(QuadBase + 2u);
		Mesh.Indices.push_back(QuadBase + 3u);
	}
}

/// @brief Builds the whole fixture INTO `Skeleton` / `Mesh` / `Sequence` (the caller registers them).
///
/// Layout (metres; the entity stands at the world origin and is placed on the ground by its transform):
///   * bone 0 `"Root"`  -- the legs box, `y in [0.0, 0.9]`;
///   * bone 1 `"Spine"` -- child at `(0, 0.9, 0)`, the torso box, `y in [0.9, 1.8]`;
///   * socket `SOCKET_Hand` on `Spine`.
///
/// The clip swings the spine 0 -> 110 degrees about +Y over 2 s (looping), which is a real skeletal
/// deformation: every torso vertex is re-skinned, so the picture changes without the entity moving.
[[nodiscard]] FSkeletalTestFixture BuildSkeletalTestFixture(Maho::FSkeletonAsset& Skeleton,
	Maho::FSkeletalMeshAsset& Mesh, Maho::FAnimSequenceAsset& Sequence)
{
	FSkeletalTestFixture Fixture;
	Fixture.SkeletonGuid = MakeSkeletalTestGuid(0x5C31ull);
	Fixture.MeshGuid     = MakeSkeletalTestGuid(0x5C32ull);
	Fixture.SequenceGuid = MakeSkeletalTestGuid(0x5C33ull);

	// ── the skeleton ────────────────────────────────────────────────────────────────────────────────
	Maho::FSkeletalBoneAsset Root;
	Root.Name        = "Root";
	Root.ParentIndex = Maho::KInvalidSkeletalBoneIndex;

	Maho::FSkeletalBoneAsset Spine;
	Spine.Name        = "Spine";
	Spine.ParentIndex = 0u;
	Spine.RefPosition = Maho::FVec3{ 0.0f, 0.9f, 0.0f };

	Skeleton.Bones = { Root, Spine };

	Maho::FSkeletalSocketAsset HandSocket;
	HandSocket.Name             = "SOCKET_Hand";
	HandSocket.BoneName         = "Spine";
	HandSocket.RelativeLocation = Maho::FVec3{ 0.35f, 0.7f, 0.0f };
	Skeleton.Sockets   = { HandSocket };
	Skeleton.BoundsMin = Maho::FVec3{ -0.35f, 0.0f, -0.2f };
	Skeleton.BoundsMax = Maho::FVec3{ 0.35f, 1.8f, 0.2f };
	// The INVERSE BIND table, derived from the reference pose exactly the way the importer derives it
	// (`SkeletalMesh.cpp:2852-2877`, "Composed[b] = RefPose[b] * Composed[parent]" then inverted). Both
	// bones are pure translations, so the inverse is the negated translation.
	//
	// It is NOT optional here: an empty table is `FSkeletonDesc`'s documented "the palette IS the
	// component-space transform" mode, in which every child bone's own offset is applied ON TOP of
	// geometry that already sits at that offset -- a torso authored at y in [0.9, 1.8] would be skinned to
	// y in [1.8, 2.7] and float above the legs. That is what an asset without inverse binds really means,
	// and this fixture is a complete asset, so it carries them.
	Skeleton.InverseBindMatrices = {
		Maho::FMat4::Identity(),
		Maho::FMat4::MakeTRS(Maho::FVec3{ 0.0f, -0.9f, 0.0f }, Maho::FQuat{ 0.0f, 0.0f, 0.0f, 1.0f },
			Maho::FVec3{ 1.0f, 1.0f, 1.0f }) };

	// ── the mesh: legs (root bone) + torso (spine bone) ─────────────────────────────────────────────
	Mesh.SkeletonGuid = Fixture.SkeletonGuid;
	Mesh.MaterialSlotGuids.push_back(MakeSkeletalTestGuid(0x5C34ull));
	AppendSkeletalTestBox(Mesh, Maho::FVec3{ -0.3f, 0.0f, -0.2f }, Maho::FVec3{ 0.3f, 0.9f, 0.2f }, 0u);
	AppendSkeletalTestBox(Mesh, Maho::FVec3{ -0.35f, 0.9f, -0.2f },
		Maho::FVec3{ 0.35f, 1.8f, 0.2f }, 1u);

	Maho::FSkeletalSectionAsset Section;
	Section.FirstVertex       = 0u;
	Section.NumVertices       = static_cast<std::uint32_t>(Mesh.Vertices.size());
	Section.FirstIndex        = 0u;
	Section.NumTriangles      = static_cast<std::uint32_t>(Mesh.Indices.size() / 3u);
	Section.MaterialSlot      = 0u;
	Section.MaxBoneInfluences = 1u;
	Section.BoneMap           = { 0u, 1u }; // local 0 -> root bone, local 1 -> spine bone
	Mesh.Sections.push_back(Section);

	Mesh.BoundsMin = Maho::FVec3{ -0.35f, 0.0f, -0.2f };
	Mesh.BoundsMax = Maho::FVec3{ 0.35f, 1.8f, 0.2f };

	Fixture.VertexCount = Mesh.Vertices.size();
	Fixture.IndexCount  = Mesh.Indices.size();
	Fixture.BoundsMin   = Mesh.BoundsMin;
	Fixture.BoundsMax   = Mesh.BoundsMax;

	// ── the clip: the spine swings about +Y, looping ───────────────────────────────────────────────
	Maho::FAnimTrackAsset Track;
	Track.BoneIndex = 1u; // "Spine"
	Track.Keys      = {
		Maho::FAnimKeyAsset{ 0.0f, Maho::FVec3{ 0.0f, 0.9f, 0.0f },
			Maho::FQuat{ 0.0f, 0.0f, 0.0f, 1.0f }, Maho::FVec3{ 1.0f, 1.0f, 1.0f } },
		Maho::FAnimKeyAsset{ 1.0f, Maho::FVec3{ 0.0f, 0.9f, 0.0f },
			Maho::FQuat::FromAxisAngle(Maho::FVec3{ 0.0f, 1.0f, 0.0f }, Maho::KPi * 0.3f),
			Maho::FVec3{ 1.0f, 1.0f, 1.0f } },
		Maho::FAnimKeyAsset{ 2.0f, Maho::FVec3{ 0.0f, 0.9f, 0.0f },
			Maho::FQuat::FromAxisAngle(Maho::FVec3{ 0.0f, 1.0f, 0.0f }, Maho::KPi * 0.61f),
			Maho::FVec3{ 1.0f, 1.0f, 1.0f } } };

	Sequence.SkeletonGuid       = Fixture.SkeletonGuid;
	Sequence.LengthSeconds      = 2.0f;
	Sequence.bLooping           = true;
	Sequence.bExtractRootMotion = false;
	Sequence.RootBoneIndex      = 0u;
	Sequence.Tracks             = { Track };
	return Fixture;
}

/// @brief §12.1's assembled character: a capsule ROOT, its SKINNED MESH child and the WEAPON prop.
struct FCharacterAssembly
{
	Maho::FEntity Root{};
	Maho::FEntity Mesh{};
	Maho::FEntity Weapon{};
	/// @brief `socketWorld * WeaponRelative` is the weapon's world matrix (§12.3 / C4).
	Maho::FMat4   WeaponRelative = Maho::FMat4::Identity();
};

/// @brief Builds the three-entity assembly from the shared fixture at `FeetPosition` / `YawRadians`.
///
/// ONE recipe, two gates (`--test-character` in the demo scene, `--test-factory-character` on the
/// converted level), because the assembly is the ENGINE's composition rule, not a test fixture:
///   1. `Root`   -- `FTransformComponent` + `FCharacterControllerComponent`. The capsule: collision, not
///                  geometry, so nothing is drawn for it. Its `State.FeetPosition` starts AT the feet the
///                  caller authored, in `Falling`, so the first step has real ground to report.
///   2. `Mesh`   -- `FSkeletalMeshComponent` + `FAttachmentComponent{Parent = root}`. The child's relative
///                  transform is the controller's `MeshFootOffset` (the host plays the assembly step,
///                  §12.1); the BRIDGE composes `rootWorld * relative` into `FWorldTransformComponent`.
///   3. `Weapon` -- `FMeshRenderComponent` (a builtin cube) + `FAttachmentComponent{Parent = mesh,
///                  SocketName = SOCKET_Hand}`. Its world matrix exists only after the bone pose advanced,
///                  which is the case §12.3's SceneMirror rule exists for.
///
/// The jump speed is authored to a DIFFERENT value on the component (`4.5`) than on the config (`7.5`)
/// on purpose: C5 uses that difference to prove the component is the authority.
[[nodiscard]] FCharacterAssembly BuildCharacterAssembly(Maho::IGameWorld& World,
	const FSkeletalTestFixture& Fixture, const Maho::FVec3& FeetPosition, float YawRadians)
{
	FCharacterAssembly Assembly;

	Maho::FTransformComponent RootPose;
	RootPose.Position      = FeetPosition;
	// A caller-authored yaw: §12.2.3 says the bridge writes the POSITION and leaves the facing alone, and
	// a non-zero yaw also makes C3's `rootWorld * MeshFootOffset` composition a real rotation rather than
	// a translation-only identity that any buggy order would reproduce.
	RootPose.RotationEuler = Maho::FVec3{ 0.0f, YawRadians, 0.0f };

	Maho::FCharacterControllerComponent Controller;
	Controller.State.FeetPosition = FeetPosition;
	Controller.State.MoveModeType = Maho::ECharacterMoveModeType::Falling;
	Controller.Config.JumpSpeed   = 7.5f;
	Controller.DesiredVelocity    = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	Controller.JumpSpeed          = 4.5f;
	Controller.bJumpRequested     = false;
	Controller.MeshFootOffset     = Maho::FVec3{ 0.0f, 0.0f, 0.0f }; // the fixture mesh is feet-at-origin

	Assembly.Root = World.CreateEntity<Maho::FTransformComponent,
		Maho::FCharacterControllerComponent>(RootPose, Controller);

	Maho::FSkeletalMeshComponent MeshChildSkeletal;
	MeshChildSkeletal.SkeletonGuid = Fixture.SkeletonGuid;
	MeshChildSkeletal.MeshGuid     = Fixture.MeshGuid;
	MeshChildSkeletal.SequenceGuid = Fixture.SequenceGuid;
	MeshChildSkeletal.PlayRate     = 1.0f;
	MeshChildSkeletal.bLooping     = true;
	MeshChildSkeletal.bPaused      = false;
	MeshChildSkeletal.bVisible     = true;

	Maho::FAttachmentComponent MeshChildAttachment;
	MeshChildAttachment.ParentIndex      = Assembly.Root.Index;
	MeshChildAttachment.ParentGeneration = Assembly.Root.Generation;
	MeshChildAttachment.RelativePosition = Controller.MeshFootOffset;

	Assembly.Mesh = World.CreateEntity<Maho::FSkeletalMeshComponent,
		Maho::FAttachmentComponent>(MeshChildSkeletal, MeshChildAttachment);

	Maho::FAttachmentComponent WeaponAttachment;
	WeaponAttachment.ParentIndex      = Assembly.Mesh.Index;
	WeaponAttachment.ParentGeneration = Assembly.Mesh.Generation;
	std::snprintf(WeaponAttachment.SocketName, sizeof(WeaponAttachment.SocketName), "%s",
		Fixture.SocketName.c_str());
	WeaponAttachment.RelativePosition = Maho::FVec3{ 0.10f, 0.02f, 0.00f };
	WeaponAttachment.RelativeRotation = Maho::FQuat{ 0.0f, 0.0f, 0.0f, 1.0f };
	// 26 cm: a chunky block on a 1.8 m body, i.e. a prop a human can pick out of the picture while
	// staying a plausible sidearm.
	WeaponAttachment.RelativeScale    = Maho::FVec3{ 0.26f, 0.26f, 0.26f };
	Assembly.WeaponRelative = Maho::FMat4::MakeTRS(WeaponAttachment.RelativePosition,
		WeaponAttachment.RelativeRotation, WeaponAttachment.RelativeScale);

	Maho::FMeshRenderComponent WeaponMesh;
	WeaponMesh.MeshId    = static_cast<std::uint32_t>(Maho::EBuiltinMesh::Cube);
	// A warm metal tone, so the weapon is distinguishable from the character's neutral material in the
	// picture AND from a flat backdrop by more than the pixel threshold.
	WeaponMesh.BaseColor = Maho::FVec4{ 0.95f, 0.72f, 0.20f, 1.0f };
	WeaponMesh.bVisible  = true;
	const Maho::FTransformComponent WeaponPose; // authoring only: the attachment owns the placement

	Assembly.Weapon = World.CreateEntity<Maho::FTransformComponent,
		Maho::FMeshRenderComponent, Maho::FAttachmentComponent>(WeaponPose, WeaponMesh,
		WeaponAttachment);
	return Assembly;
}

/// @brief A read-back frame as tightly packed RGBA8 (`IRenderKitService::CaptureFrameToRgba8`).
struct FRgbaFrame
{
	std::uint32_t             Width  = 0;
	std::uint32_t             Height = 0;
	std::vector<std::byte>    Pixels;

	[[nodiscard]] bool IsUsable() const noexcept
	{
		return Width > 0u && Height > 0u
			&& Pixels.size() == static_cast<std::size_t>(Width) * Height * 4u;
	}
};

/// @brief One rectangular region of the frame (HALF-OPEN, top-left origin, Y down).
struct FScreenRect
{
	int MinX = 0;
	int MinY = 0;
	int MaxX = -1;
	int MaxY = -2;

	[[nodiscard]] bool IsValid() const noexcept { return MaxX > MinX && MaxY > MinY; }
};

/// @brief Projects a WORLD-space box through the camera into a screen rectangle.
///
/// The matrix is rebuilt exactly the way `SceneRenderer` builds the main view (`FMat4::Perspective` with
/// the RENDER TARGET's aspect, then the snapshot's view matrix), MINUS the TAA projection jitter -- which
/// is at most one pixel, and the caller pads the rectangle by several pixels precisely so this stays a
/// conservative superset rather than "almost right".
///
/// @return `false` when the box is entirely behind the camera (no clip-space `w > 0` corner).
[[nodiscard]] bool ProjectWorldBoxToScreen(const Maho::FRenderCamera& Camera,
	const Maho::FRHIExtent2D& Extent, Maho::FVec3 BoxMin, Maho::FVec3 BoxMax, int Padding,
	FScreenRect& OutRect)
{
	if (Extent.Width == 0u || Extent.Height == 0u)
	{
		return false;
	}
	const float Aspect = static_cast<float>(Extent.Width) / static_cast<float>(Extent.Height);
	const Maho::FMat4 ViewProj =
		Maho::FMat4::Perspective(Camera.FovYRadians, Aspect, Camera.NearZ, Camera.FarZ)
		* Camera.ViewMatrix;

	float MinX = 1.0e30f;
	float MinY = 1.0e30f;
	float MaxX = -1.0e30f;
	float MaxY = -1.0e30f;
	bool  bAnyInFront = false;
	for (int Corner = 0; Corner < 8; ++Corner)
	{
		const Maho::FVec4 World{ ((Corner & 1) != 0) ? BoxMax.X : BoxMin.X,
			((Corner & 2) != 0) ? BoxMax.Y : BoxMin.Y, ((Corner & 4) != 0) ? BoxMax.Z : BoxMin.Z, 1.0f };
		const Maho::FVec4 Clip = ViewProj * World;
		if (!(Clip.W > 1.0e-4f))
		{
			continue; // behind / on the camera plane: this corner has no screen position
		}
		bAnyInFront = true;
		const float NdcX = Clip.X / Clip.W;
		const float NdcY = Clip.Y / Clip.W;
		MinX = (std::min)(MinX, NdcX);
		MaxX = (std::max)(MaxX, NdcX);
		MinY = (std::min)(MinY, NdcY);
		MaxY = (std::max)(MaxY, NdcY);
	}
	if (!bAnyInFront)
	{
		return false;
	}
	// Vulkan NDC is Y-DOWN (`FMat4::Perspective`: `At(1,1) = -Focal`), so `ndc.y == -1` is the TOP row of
	// the read-back image -- no vertical flip is needed here.
	const auto ToPixelX = [&Extent](float Ndc)
	{ return static_cast<int>((Ndc * 0.5f + 0.5f) * static_cast<float>(Extent.Width)); };
	const auto ToPixelY = [&Extent](float Ndc)
	{ return static_cast<int>((Ndc * 0.5f + 0.5f) * static_cast<float>(Extent.Height)); };

	OutRect.MinX = (std::max)(ToPixelX(MinX) - Padding, 0);
	OutRect.MinY = (std::max)(ToPixelY(MinY) - Padding, 0);
	OutRect.MaxX = (std::min)(ToPixelX(MaxX) + Padding, static_cast<int>(Extent.Width));
	OutRect.MaxY = (std::min)(ToPixelY(MaxY) + Padding, static_cast<int>(Extent.Height));
	return OutRect.IsValid();
}

/// @brief The WORLD-space AABB of a LOCAL-space box transformed by `Matrix`.
///
/// The screen projection only needs a SUPERSET of the shape, so transforming the eight corners and
/// taking the extents is exact for a box and conservative for whatever the box contains. It lives at
/// file scope because BOTH character gates measure their screen rectangles with it -- one shared
/// definition is what keeps the C1 and C2a pixel counts comparable.
void TransformWorldBoxToWorldExtents(const Maho::FMat4& Matrix, Maho::FVec3 LocalMin,
	Maho::FVec3 LocalMax, Maho::FVec3& OutMin, Maho::FVec3& OutMax)
{
	OutMin = Maho::FVec3{ 1.0e30f, 1.0e30f, 1.0e30f };
	OutMax = Maho::FVec3{ -1.0e30f, -1.0e30f, -1.0e30f };
	for (int Corner = 0; Corner < 8; ++Corner)
	{
		const Maho::FVec4 Local{ ((Corner & 1) != 0) ? LocalMax.X : LocalMin.X,
			((Corner & 2) != 0) ? LocalMax.Y : LocalMin.Y,
			((Corner & 4) != 0) ? LocalMax.Z : LocalMin.Z, 1.0f };
		const Maho::FVec4 World = Matrix * Local;
		OutMin = Maho::FVec3{ (std::min)(OutMin.X, World.X), (std::min)(OutMin.Y, World.Y),
			(std::min)(OutMin.Z, World.Z) };
		OutMax = Maho::FVec3{ (std::max)(OutMax.X, World.X), (std::max)(OutMax.Y, World.Y),
			(std::max)(OutMax.Z, World.Z) };
	}
}

/// @brief How two frames differ, split by the character's screen rectangle.
struct FSkeletalPixelReport
{
	std::uint64_t ComparedInRect  = 0; ///< pixels compared INSIDE `Rect`
	std::uint64_t ChangedTotal    = 0; ///< pixels of the WHOLE frame that differ
	std::uint64_t ChangedInRect   = 0; ///< pixels inside `Rect` that differ
	std::uint64_t ChangedOutRect  = 0; ///< pixels OUTSIDE `Rect` that differ (the static background)
	std::uint64_t ComparedOutRect = 0;
};

/// @brief Compares two frames of the same extent (`|a - b| > Threshold` per channel, 0..255).
[[nodiscard]] FSkeletalPixelReport MeasureSkeletalPixelDiff(const FRgbaFrame& Left,
	const FRgbaFrame& Right, const FScreenRect& Rect, int Threshold)
{
	FSkeletalPixelReport Report;
	if (!Left.IsUsable() || !Right.IsUsable() || Left.Width != Right.Width
		|| Left.Height != Right.Height)
	{
		return Report;
	}
	for (std::uint32_t Y = 0; Y < Left.Height; ++Y)
	{
		for (std::uint32_t X = 0; X < Left.Width; ++X)
		{
			const std::size_t Offset =
				(static_cast<std::size_t>(Y) * Left.Width + static_cast<std::size_t>(X)) * 4u;
			int MaxDelta = 0;
			for (std::size_t Channel = 0; Channel < 4u; ++Channel)
			{
				MaxDelta = (std::max)(MaxDelta,
					std::abs(std::to_integer<int>(Left.Pixels[Offset + Channel])
						- std::to_integer<int>(Right.Pixels[Offset + Channel])));
			}
			const bool bChanged = MaxDelta > Threshold;
			const bool bInRect  = Rect.IsValid() && static_cast<int>(X) >= Rect.MinX
				&& static_cast<int>(X) < Rect.MaxX && static_cast<int>(Y) >= Rect.MinY
				&& static_cast<int>(Y) < Rect.MaxY;
			if (bInRect)
			{
				++Report.ComparedInRect;
			}
			else
			{
				++Report.ComparedOutRect;
			}
			if (!bChanged)
			{
				continue;
			}
			++Report.ChangedTotal;
			if (bInRect)
			{
				++Report.ChangedInRect;
			}
			else
			{
				++Report.ChangedOutRect;
			}
		}
	}
	return Report;
}

/// @brief Counts the pixels INSIDE `Rect` that the A/B attributes to the character AND that are LIT.
///
/// §17.2 F6 exists because a large pixel DIFFERENCE alone cannot tell a shaded surface from a black
/// silhouette: hiding a character painted pure black still changes every one of its pixels. This measures
/// the second half of the claim -- of the pixels the hidden/visible pair attributes to the character, how
/// many carry a visible-frame luma above `LumaFloor` -- so "it is really lit" is a number and not a
/// reading of the picture.
[[nodiscard]] std::uint64_t CountLitPixelsInRect(const FRgbaFrame& Hidden, const FRgbaFrame& Visible,
	const FScreenRect& Rect, int Threshold, int LumaFloor)
{
	if (!Hidden.IsUsable() || !Visible.IsUsable() || Hidden.Width != Visible.Width
		|| Hidden.Height != Visible.Height || !Rect.IsValid())
	{
		return 0u;
	}
	std::uint64_t Lit = 0u;
	for (int Y = (std::max)(Rect.MinY, 0);
		Y < (std::min)(Rect.MaxY, static_cast<int>(Visible.Height)); ++Y)
	{
		for (int X = (std::max)(Rect.MinX, 0);
			X < (std::min)(Rect.MaxX, static_cast<int>(Visible.Width)); ++X)
		{
			const std::size_t Offset =
				(static_cast<std::size_t>(Y) * Visible.Width + static_cast<std::size_t>(X)) * 4u;
			int MaxDelta = 0;
			for (std::size_t Channel = 0; Channel < 4u; ++Channel)
			{
				MaxDelta = (std::max)(MaxDelta,
					std::abs(std::to_integer<int>(Hidden.Pixels[Offset + Channel])
						- std::to_integer<int>(Visible.Pixels[Offset + Channel])));
			}
			if (MaxDelta <= Threshold)
			{
				continue; // not this character's pixel
			}
			// Rec.601 luma in 0..255 integer arithmetic (the same weights the report's own colour
			// statistics use): no float, no rounding surprise between two machines.
			const int R = std::to_integer<int>(Visible.Pixels[Offset + 0u]);
			const int G = std::to_integer<int>(Visible.Pixels[Offset + 1u]);
			const int B = std::to_integer<int>(Visible.Pixels[Offset + 2u]);
			const int Luma = (299 * R + 587 * G + 114 * B) / 1000;
			if (Luma >= LumaFloor)
			{
				++Lit;
			}
		}
	}
	return Lit;
}

/// @brief The frame's mean Rec.601 luma (0..255), for the "did the whole picture move?" diagnostic.
///
/// A pixel A/B on a level whose exposure / GI still converges has to be able to SAY so: two frames that
/// differ by a global brightness shift produce a large "changed pixel" count without any geometry moving,
/// and this single number is what distinguishes the two cases.
[[nodiscard]] double MeanFrameLuma(const FRgbaFrame& Frame)
{
	if (!Frame.IsUsable())
	{
		return 0.0;
	}
	double Sum = 0.0;
	for (std::size_t Offset = 0; Offset < Frame.Pixels.size(); Offset += 4u)
	{
		const double R = static_cast<double>(std::to_integer<int>(Frame.Pixels[Offset + 0u]));
		const double G = static_cast<double>(std::to_integer<int>(Frame.Pixels[Offset + 1u]));
		const double B = static_cast<double>(std::to_integer<int>(Frame.Pixels[Offset + 2u]));
		Sum += 0.299 * R + 0.587 * G + 0.114 * B;
	}
	return Sum / static_cast<double>(Frame.Pixels.size() / 4u);
}

/// @brief A cheap FNV-1a hash over the SCENE ENVIRONMENT's values (the "did the light list move?" probe).
///
/// Prints as one number, so two consecutive frames can be compared by eye: an environment that is
/// republished every frame must produce the SAME hash for the same focus, or the frame-to-frame
/// brightness differences are the ranking's fault and not the renderer's.
[[nodiscard]] std::uint64_t HashSceneEnvironment(const Maho::FRenderSceneEnvironment& Environment)
{
	std::uint64_t Hash = 1469598103934665603ull;
	const auto MixBytes = [&Hash](const void* Data, std::size_t Bytes)
	{
		const auto* BytesPtr = static_cast<const unsigned char*>(Data);
		for (std::size_t Index = 0; Index < Bytes; ++Index)
		{
			Hash ^= static_cast<std::uint64_t>(BytesPtr[Index]);
			Hash *= 1099511628211ull;
		}
	};
	const auto MixFloat = [&MixBytes](float Value) { MixBytes(&Value, sizeof(Value)); };
	const auto MixVec   = [&MixFloat](const Maho::FVec3& Value)
	{
		MixFloat(Value.X);
		MixFloat(Value.Y);
		MixFloat(Value.Z);
	};
	MixVec(Environment.SunDirection);
	MixVec(Environment.SunColor);
	MixFloat(Environment.SunIntensity);
	MixVec(Environment.SkyColor);
	MixFloat(Environment.SkyIntensity);
	MixVec(Environment.GroundBounceColor);
	MixVec(Environment.FogColor);
	MixFloat(Environment.FogDensity);
	MixFloat(Environment.ExposureBias);
	MixFloat(Environment.BloomIntensity);
	MixFloat(Environment.FilmSlope);
	MixFloat(Environment.FilmShoulder);
	MixBytes(&Environment.bAutoExposure, sizeof(Environment.bAutoExposure));
	MixBytes(&Environment.bVolumetricFog, sizeof(Environment.bVolumetricFog));
	const std::uint64_t LightCount = static_cast<std::uint64_t>(Environment.Lights.size());
	MixBytes(&LightCount, sizeof(LightCount));
	for (const Maho::FRenderSceneLight& Light : Environment.Lights)
	{
		MixVec(Light.Position);
		MixVec(Light.Color);
		MixVec(Light.Direction);
		MixFloat(Light.Radius);
		MixFloat(Light.SourceRadius);
		MixBytes(&Light.Type, sizeof(Light.Type));
	}
	return Hash;
}

/// @brief Writes a captured frame to `Saved/` next to the executable and reports its path.
[[nodiscard]] std::string WriteSkeletalCapturePng(Maho::IRenderKitService& Kit, std::size_t Slot,
	std::string_view FileName)
{
	std::filesystem::path Destination{ std::string(FileName) };
	if (Maho::IPaths* const Paths = Maho::GetPaths())
	{
		Destination = Paths->GetExecutableDir() / "Saved" / Destination;
	}
	std::error_code ErrorCode;
	if (!Destination.parent_path().empty())
	{
		std::filesystem::create_directories(Destination.parent_path(), ErrorCode);
	}
	const std::string Text = SkeletalGateToUtf8(Destination);
	return Kit.CaptureFrameToPng(Slot, Text) ? Text : std::string{};
}

} // namespace MahoSkeletalTestGates
