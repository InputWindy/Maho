/// @file
/// @brief The INDEPENDENT GPU-particle mechanism (`IGPUParticlesService`): a 64 B `std430` particle
///        record, up to sixteen emitters, a pure-GPU `Emit -> Simulate -> Compact -> DrawIndexedIndirect`
///        compute loop whose velocity field is a 3D divergence-free CURL NOISE plus gravity / drag / a
///        global wind, full-scene no-penetration collision against an EXTERNAL `VoxelSDF` sparse brick
///        volume (plus a `GroundPlaneY` fallback), and a two-mode soft billboard draw (Additive for HDR
///        magic dust / fireflies, AlphaBlend for petals / water mist).
///
/// The five ideas this header has to get right, and why each one is not negotiable:
///
///   1. **The turbulence is `curl(psi)`, never a random push.** A vector potential `psi(P)` is sampled at
///      six symmetric neighbours and the CURL of that sampled field is the force. Because the SAME central
///      difference operator that differentiates `psi` is used to differentiate the resulting velocity, the
///      discrete divergence telescopes to exactly zero (the mixed partials cancel pairwise). That is what
///      makes petals and fireflies swirl in real air vortices instead of clumping into a blob -- an
///      ordinary random-walk turbulence has a positive divergence and its particles pile up.
///      `ComputeCurlDivergenceCpu` is the observable a regression grades (`< 1e-3`).
///
///   2. **Collision is a signed DISTANCE, not a screen-space depth test.** When the caller binds a
///      `VoxelSDF` L1/L2 pair, the particle shader evaluates `d = VoxelSdfSampleSparse(pos)`, and when
///      `d < ParticleRadius` it central-differences the same field for the surface normal, pushes the
///      particle back out to the surface and reflects the normal velocity scaled by `Restitution` with a
///      tangential friction term. A particle that flies behind the camera still collides correctly -- the
///      classic "screen-space depth collision" tear is structurally impossible.
///
///   3. **The 64 B record is the whole particle.** `xyz` position + age, `xyz` velocity + lifetime,
///      HDR RGBA, and size / rotation / angular velocity / emitter id. `lifetime <= 0` IS the dead flag,
///      so a dead slot needs no side table; the per-emitter physics parameters live in the frame block and
///      are reached through the record's emitter id, which is why 64 B is enough for everything the
///      simulation and the draw need.
///
///   4. **The alive / dead lists are parity double-buffered.** A pass can never atomically append to a
///      counter it is also resetting, so each frame appends into parity `p` while it reads the list parity
///      `p ^ 1` produced by the previous frame -- and it zeroes the counters Compact will append to on the
///      NEXT frame. That is the smallest schedule that keeps the whole loop on the device with ZERO
///      readbacks: no host ever learns a count, and the indirect draw reads the instance count the GPU
///      produced.
///
///   5. **Soft particles are a Reverse-Z LINEAR depth difference.** The scene depth (`0.0` == sky) and the
///      fragment depth are both converted with `near * far / (z * (far - near) + near)` -- the exact
///      analytic inverse of `FMat4::Perspective`'s Reverse-Z projection -- and the sprite fades over that
///      distance, so a particle intersecting geometry dissolves instead of showing a hard cut line.
///
/// @note This header is PURE MECHANISM: `Math` + the header-only `RHI.Interfaces` + the header-only
///       `VoxelSDF.Interfaces`. It names NO `VolumetricCloud` / `Atmosphere` / `PostProcess` / `Terrain` /
///       `Water` / `Foliage` / `VirtualTexture` / `NanoMesh` / `GPUDriven` / `SurfaceCache` / `Projects/*`
///       symbol, and it never calls `GetVoxelSDF()`: the sparse volume arrives as TWO bare
///       `FRHITextureHandle`s plus a plain CPU function pointer, so `GPUParticles.dll` imports nothing but
///       `MahoCore.dll + CRT + KERNEL32.dll` and keeps working with `VoxelSDF.dll` absent (the ground-plane
///       fallback is the zero-dependency path).
#pragma once

#include <Math/IMath.h>
#include <RHI/IRHI.h>
#include <VoxelSDF/IVoxelSDF.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) Frozen constants
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The plan's default particle ceiling (`65 536` records == 4 MiB of 64 B particles).
inline constexpr std::uint32_t KGPUParticlesMaxParticles = 65536;

/// @brief The configurable ceiling (`262 144` -- four times the default, still only 16 MiB).
inline constexpr std::uint32_t KGPUParticlesMaxCapacity = 262144;

/// @brief How many emitters one system can drive concurrently (the plan's sixteen).
inline constexpr std::uint32_t KGPUParticlesMaxEmitters = 16;

/// @brief Bytes of one particle (`4 x vec4` == one 16-byte-aligned `std430` row quad).
inline constexpr std::uint32_t KGPUParticlesParticleBytes = 64;

/// @brief `vec4` rows per particle record (`64 / 16`).
inline constexpr std::uint32_t KGPUParticlesParticleRows = KGPUParticlesParticleBytes / 16u;

/// @brief Corners of the billboard quad (`4`) and triangles' index count (`6`).
inline constexpr std::uint32_t KGPUParticlesQuadVertices = 4;
inline constexpr std::uint32_t KGPUParticlesIndexCount = 6;

/// @brief The compute workgroup edge every particle kernel is compiled with.
inline constexpr std::uint32_t KGPUParticlesGroupSize = 64;

/// @brief The alive / dead list double buffer depth (`p` and `p ^ 1`, see the file comment).
inline constexpr std::uint32_t KGPUParticlesParities = 2;

/// @brief Counter words per parity: `AliveCount`, `DeadCount`, `DeadPop`, `EmittedCount`.
inline constexpr std::uint32_t KGPUParticlesCounterWords = 4;

/// @brief The central-difference step of the curl operator, in POTENTIAL LATTICE units.
///
/// The same constant differentiates the potential (the curl) and the resulting velocity (the divergence
/// test), which is what makes `div(curl)` cancel exactly instead of merely being small.
inline constexpr float KGPUParticlesCurlStep = 0.4f;

/// @brief `pi`, spelled out so the GLSL and the C++ share one literal.
inline constexpr float KGPUParticlesPi = 3.14159265358979323846f;

/// @brief Bit flags of `FParticleGpuFrame::FlagsAndCounts`-adjacent rows (see `FParticleGpuFrame`).
inline constexpr std::uint32_t KGPUParticlesFlagSdf = 1u << 0u;

/// @brief The `GroundPlaneY` fallback is active this frame.
inline constexpr std::uint32_t KGPUParticlesFlagGround = 1u << 1u;

/// @brief Soft particles are active (the caller supplied a readable scene depth).
inline constexpr std::uint32_t KGPUParticlesFlagSoft = 1u << 2u;

/// @brief The frame is drawn through the `AlphaBlend` variant (informational; the pipeline bakes it).
inline constexpr std::uint32_t KGPUParticlesFlagAlphaBlend = 1u << 3u;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The 64 B particle record (the plan's frozen layout, mirrored row for row in GLSL)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One GPU particle: exactly 64 B, exactly four `vec4` rows, `std430`-clean.
///
/// @note `VelocityAndLife.W <= 0` IS the dead flag. A dead slot therefore costs no side table, and the
///       Compact pass classifies a particle with one comparison.
/// @note `SizeRotParam.W` carries the EMITTER INDEX as an exact float (`0 .. 15`), so the per-emitter
///       gravity / turbulence / restitution / colour-gradient live once in the frame block instead of once
///       per particle -- that is how the record stays 64 B.
struct alignas(16) FGpuParticle
{
	/// @brief `xyz` = world position, `w` = current age in seconds.
	FVec4 PositionAndAge{ 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief `xyz` = world velocity, `w` = maximum lifetime (`<= 0` means DEAD).
	FVec4 VelocityAndLife{ 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief Linear HDR RGBA (the birth colour; the draw blends to the emitter's death colour).
	FVec4 Color{ 0.0f, 0.0f, 0.0f, 1.0f };

	/// @brief `x` = birth size (metres), `y` = rotation (rad), `z` = angular velocity, `w` = emitter id.
	FVec4 SizeRotParam{ 0.0f, 0.0f, 0.0f, 0.0f };
};

static_assert(sizeof(FGpuParticle) == 64 && alignof(FGpuParticle) == 16,
	"the plan's particle record is 64 B, one 16-byte-aligned std430 row quad");
static_assert(std::is_trivially_copyable_v<FGpuParticle>
		&& offsetof(FGpuParticle, VelocityAndLife) == 16 && offsetof(FGpuParticle, Color) == 32
		&& offsetof(FGpuParticle, SizeRotParam) == 48,
	"the four rows are the GLSL `vec4` declaration, field for field");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The emitter / simulation / blending vocabulary
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Where a burst is born (`FParticleEmitterDesc::Shape`).
enum class EParticleEmitterShape : std::uint32_t
{
	Point  = 0, ///< the emitter position itself (sparks, an impact flash)
	Sphere = 1, ///< a uniform point inside `Radius` (a fireball, a puff of dust)
	Box    = 2, ///< a uniform point inside `BoxExtent` (a rubble plume, a magic circle)
	Ring   = 3, ///< a circle of `Radius` in the emitter's local XZ plane (an aura, a portal)
};

/// @brief How the billboard blends into the caller's target.
enum class EParticleBlendMode : std::uint32_t
{
	/// @brief `One / One`: HDR magic dust, fireflies, sparks, embers (glow accumulates).
	Additive = 0,
	/// @brief `SrcAlpha / OneMinusSrcAlpha`: petals, leaves, water mist, smoke.
	AlphaBlend = 1,
};

/// @brief Which simulation path actually ran this session (a diagnostic, never a quality setting).
enum class EParticleSimulationPath : std::uint32_t
{
	GpuCompute = 0, ///< `Emit -> Simulate -> Compact` on the device + ONE `DrawIndexedIndirect`
	CpuFallback = 1, ///< the deterministic host mirror + ONE `DrawIndexed` (Vulkan 1.1 / Mobile)
};

/// @brief One emitter: `9 x 16 B == 144 B`, `std140`-clean (three `vec3` + scalar slots, then floats).
///
/// The `vec3` + scalar pairing is deliberate: in `std140` a `vec3` is 16-byte aligned and occupies 12
/// bytes, so a following scalar lands at `+12` and each pair fills exactly one `vec4` row -- the C++
/// offsets and the GLSL offsets are therefore identical with no padding to reason about.
struct alignas(16) FParticleEmitterDesc
{
	/// @brief World-space origin of the burst + the sphere / ring radius.
	FVec3 Position{ 0.0f, 0.0f, 0.0f };
	float Radius = 0.0f;

	/// @brief Half extents of the `Box` shape + the shape id (`EParticleEmitterShape`).
	FVec3 BoxExtent{ 0.0f, 0.0f, 0.0f };
	std::uint32_t Shape = 0;

	/// @brief The cone axis + its half angle in radians (`0` == a straight jet, `pi` == a full sphere).
	FVec3 Direction{ 0.0f, 1.0f, 0.0f };
	float ConeAngle = 0.0f;

	/// @brief HDR birth colour + the per-channel brightness jitter (`0..1`).
	FVec3 ColorStart{ 1.0f, 1.0f, 1.0f };
	float ColorJitter = 0.0f;

	/// @brief HDR death colour (the draw blends `ColorStart -> ColorEnd` over the life) + lifetime floor.
	FVec3 ColorEnd{ 1.0f, 1.0f, 1.0f };
	float LifetimeMin = 1.0f;

	/// @brief Lifetime ceiling, then the birth / death size in metres and the spin rate (rad/s).
	float LifetimeMax = 1.0f;
	float SizeStart    = 0.1f;
	float SizeEnd      = 0.1f;
	float RotationSpeed = 0.0f;

	/// @brief Initial speed window (m/s), the gravity multiplier and the turbulence multiplier.
	float SpeedMin     = 1.0f;
	float SpeedMax     = 1.0f;
	float GravityScale = 1.0f;
	float Turbulence   = 1.0f;

	/// @brief Bounce coefficient, per-emitter air drag (1/s), spawn rate (per second) and the seed.
	float        Restitution = 0.5f;
	float        Drag        = 0.0f;
	float        Rate        = 100.0f;
	std::uint32_t Seed       = 0x9E3779B9u;

	/// @brief Bit 0 = enabled; the three reserved words keep the row 16 B.
	std::uint32_t Flags     = 1u;
	std::uint32_t Reserved0 = 0u;
	std::uint32_t Reserved1 = 0u;
	std::uint32_t Reserved2 = 0u;

	/// @brief `true` when the emitter actually spawns anything this frame.
	[[nodiscard]] constexpr bool IsEnabled() const noexcept
	{
		return (Flags & 1u) != 0u && Rate > 0.0f;
	}
};

static_assert(sizeof(FParticleEmitterDesc) == 144 && alignof(FParticleEmitterDesc) == 16,
	"one emitter is nine std140 rows (144 B): the vec3 + scalar pairs fill each row exactly");
static_assert(offsetof(FParticleEmitterDesc, Radius) == 12
		&& offsetof(FParticleEmitterDesc, Shape) == 28
		&& offsetof(FParticleEmitterDesc, ConeAngle) == 44
		&& offsetof(FParticleEmitterDesc, LifetimeMin) == 76
		&& offsetof(FParticleEmitterDesc, LifetimeMax) == 80
		&& offsetof(FParticleEmitterDesc, SpeedMin) == 96
		&& offsetof(FParticleEmitterDesc, Restitution) == 112
		&& offsetof(FParticleEmitterDesc, Flags) == 128,
	"the GLSL `ParticleEmitter` struct declares these exact std140 offsets");

/// @brief The per-frame physical environment every emitter shares.
struct FParticleSimParams
{
	/// @brief World gravity (m/s^2); each emitter scales it with `GravityScale`.
	FVec3 Gravity{ 0.0f, -9.81f, 0.0f };

	/// @brief The global wind velocity (m/s) added to every particle before the drag.
	FVec3 GlobalWind{ 0.0f, 0.0f, 0.0f };

	/// @brief Global air drag (1/s); the emitter's own `Drag` is added on top.
	float Drag = 0.2f;

	/// @brief Curl-noise feature frequency (1 / metres of feature size).
	float CurlFrequency = 0.75f;

	/// @brief Curl-noise acceleration amplitude (m/s^2 at `Turbulence == 1`).
	float CurlAmplitude = 2.6f;

	/// @brief How fast the noise field is advected by the wind (a `0` field is frozen in space).
	float CurlAdvection = 1.0f;

	/// @brief The `GroundPlaneY` fallback (only read when `bGroundCollision` is set).
	float GroundPlaneY = 0.0f;

	/// @brief Global restitution multiplier applied to every emitter's own coefficient.
	float RestitutionScale = 1.0f;

	/// @brief Tangential friction applied on a bounce (`0` == frictionless, `1` == fully stopped).
	float Friction = 0.15f;

	/// @brief The particle's own radius used by both collision paths (metres).
	float ParticleRadius = 0.03f;

	/// @brief Collision sub-steps per frame (`1..4`): what stops a fast particle tunnelling a thin shell.
	std::uint32_t CollisionSubSteps = 2;

	/// @brief Enables the `GroundPlaneY` fallback (the zero-dependency path with no `VoxelSDF` bound).
	bool bGroundCollision = true;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The optional external SDF (TWO bare handles + a plain CPU callback -- zero VoxelSDF symbols)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The CPU distance field the deterministic fallback (and a cook-time probe) calls.
///
/// A PLAIN function pointer, not `std::function`: the callback may be invoked inside the plugin, so a
/// heap-allocated closure would have to be destroyed in the caller's module. `UserData` is passed back
/// verbatim, which is enough for a `FSparseVoxelVolume*` or any analytic primitive.
using FParticlesSdfSamplerFn = float (*)(const FVec3& WorldPos, void* UserData);

/// @brief The caller's sparse SDF volume, described exactly the way `VoxelSdfVolume` in GLSL is.
///
/// Every field is a plain value: this plugin never dereferences a `FSparseVoxelVolume`, never calls
/// `GetVoxelSDF()` and never links `VoxelSDF.lib`. The two texture handles are the L1 `R32_UInt`
/// indirection and the L2 `R8_UNorm` brick pool the caller uploaded; the five scalars are the same
/// `(origin, voxel size, grid, max distance, bricks)` tuple the caller built them with.
struct FParticlesSdfBinding
{
	/// @brief L1 `R32_UInt` brick indirection (`Texture3D`, `Sampled`).
	FRHITextureHandle IndirectionTexture{};

	/// @brief L2 `R8_UNorm` physical brick pool (`Texture3D`, `Sampled`).
	FRHITextureHandle BrickPoolTexture{};

	/// @brief World position of usable voxel `(0, 0, 0)`.
	FVec3 WorldOrigin{ -6.0f, -6.0f, -6.0f };

	/// @brief World size of one usable voxel (metres).
	float VoxelSize = 0.25f;

	/// @brief Usable voxels per axis.
	FVec3 GridDim{ 48.0f, 48.0f, 48.0f };

	/// @brief The `R8_UNorm` decode range of the brick pool.
	float MaxDistance = 2.0f;

	/// @brief Bricks per axis (`ceil(GridDim / 6)`).
	FVec3 BrickDim{ 8.0f, 8.0f, 8.0f };

	/// @brief The CPU mirror of the same field (the Mobile fallback / a cook probe); may be null.
	FParticlesSdfSamplerFn CpuSampler = nullptr;

	/// @brief Passed back to `CpuSampler` verbatim.
	void* CpuUserData = nullptr;

	/// @brief `true` when the two GPU handles are live AND the descriptor is self-consistent.
	[[nodiscard]] bool IsGpuBound() const noexcept
	{
		return IndirectionTexture.IsValid() && BrickPoolTexture.IsValid() && (VoxelSize > 0.0f)
			&& (MaxDistance > 0.0f) && (GridDim.X > 0.0f) && (GridDim.Y > 0.0f) && (GridDim.Z > 0.0f);
	}

	/// @brief `true` when the host mirror can answer distance queries.
	[[nodiscard]] bool IsCpuBound() const noexcept
	{
		return CpuSampler != nullptr;
	}
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The configuration block
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Everything `Initialize` resolves once (a device-less install keeps the CPU half live).
struct FParticlesConfig
{
	/// @brief Live particle ceiling (`64 .. KGPUParticlesMaxCapacity`, rounded up to a workgroup).
	std::uint32_t MaxParticles = KGPUParticlesMaxParticles;

	/// @brief How many of the sixteen emitter slots the system accepts (`1 .. 16`).
	std::uint32_t MaxEmitters = KGPUParticlesMaxEmitters;

	/// @brief Colour format the billboard pipeline is built for (the caller's HDR / LDR target).
	ERHIFormat ColorFormat = ERHIFormat::R8G8B8A8_UNorm;

	/// @brief Depth format of the draw pass's Reverse-Z attachment.
	ERHIFormat DepthFormat = ERHIFormat::D32_SFloat;

	/// @brief Near / far of the reverse projection the soft-particle linearisation inverts.
	float NearZ = 0.1f;
	float FarZ  = 400.0f;

	/// @brief The world distance over which an intersecting sprite fades out.
	float SoftParticleDistance = 0.6f;

	/// @brief The default particle radius the collision paths inflate a surface by.
	float ParticleRadius = 0.03f;

	/// @brief Default collision sub-steps (`1..4`).
	std::uint32_t CollisionSubSteps = 2;

	/// @brief `true` mutes the soft-particle tap (a caller with no scene depth still gets a draw).
	bool bEnableSoftParticles = true;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) The GPU-facing frame block (frozen std140 layout, mirrored field for field in `KParticlesGlsl`)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The whole per-frame particle block (`2688 B`, `std140`-compatible field for field).
///
/// Layout: one `mat4` (64) + seventeen `vec4` rows (272) + four `vec4` emit-count rows (64) + sixteen
/// `144 B` emitters (2304) = 2688. Every scalar that is not part of a `vec3` lives in the `w` of its row,
/// so the C++ offsets ARE the GLSL offsets.
struct FParticleGpuFrame
{
	/// @brief The frame's Reverse-Z `ViewProj` (the billboard clip position).
	FMat4 ViewProj;

	/// @brief `xyz` = eye position, `w` = time in seconds.
	FVec4 CameraPosition{ 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief `xyz` = the camera's right axis (the billboard's local X).
	FVec4 CameraRight{ 1.0f, 0.0f, 0.0f, 0.0f };

	/// @brief `xyz` = the camera's up axis (the billboard's local Y).
	FVec4 CameraUp{ 0.0f, 1.0f, 0.0f, 0.0f };

	/// @brief `xyz` = unit vector TOWARDS the sun, `w` = sun intensity.
	FVec4 SunDirection{ 0.0f, 1.0f, 0.0f, 1.0f };

	/// @brief `x` / `y` = target extent, `z` / `w` = its reciprocal (the pixel -> uv mapping).
	FVec4 ScreenParams{ 1.0f, 1.0f, 1.0f, 1.0f };

	/// @brief `x` = near, `y` = far, `z` = soft distance, `w` = the fade bias a caller may add.
	FVec4 DepthParams{ 0.1f, 400.0f, 0.6f, 0.0f };

	/// @brief `xyz` = gravity, `w` = the frame's `dt` in seconds.
	FVec4 GravityAndDelta{ 0.0f, -9.81f, 0.0f, 0.0f };

	/// @brief `xyz` = global wind, `w` = global drag.
	FVec4 WindAndDrag{ 0.0f, 0.0f, 0.0f, 0.2f };

	/// @brief `x` = curl frequency, `y` = curl amplitude, `z` = advection, `w` = reserved.
	FVec4 CurlParams{ 0.75f, 2.6f, 1.0f, 0.0f };

	/// @brief `xyz` = the world-space travel of the noise field (`wind * time * advection`).
	FVec4 CurlOffset{ 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief `x` = ground Y, `y` = restitution scale, `z` = friction, `w` = particle radius.
	FVec4 GroundParams{ 0.0f, 1.0f, 0.15f, 0.03f };

	/// @brief `xyz` = the SDF volume's world origin, `w` = its voxel size.
	FVec4 SdfOriginAndVoxel{ -6.0f, -6.0f, -6.0f, 0.25f };

	/// @brief `xyz` = the SDF grid dimensions (usable voxels), `w` = the `R8_UNorm` decode range.
	FVec4 SdfGridAndMax{ 48.0f, 48.0f, 48.0f, 2.0f };

	/// @brief `xyz` = bricks per axis, `w` = the `KGPUParticlesFlag*` bits.
	FVec4 SdfBricksAndFlags{ 8.0f, 8.0f, 8.0f, 0.0f };

	/// @brief `x` = capacity, `y` = live emitter count, `z` = this frame's list parity, `w` = spawn bound.
	FVec4 Counts{ 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief `x` = collision sub-steps, `y` / `z` / `w` = reserved.
	FVec4 SimParams{ 2.0f, 0.0f, 0.0f, 0.0f };

	/// @brief The sixteen per-emitter spawn counts of THIS frame (`[0]..[3]`, `[4]..[7]`, ...).
	FVec4 EmitCounts[4];

	/// @brief The emitters themselves (the particle's `SizeRotParam.W` indexes this array).
	FParticleEmitterDesc Emitters[KGPUParticlesMaxEmitters];
};

static_assert(sizeof(FParticleGpuFrame) == 2688,
	"the frame block is one mat4 (64) + 17 vec4 (272) + 4 vec4 (64) + 16 emitters (2304) = 2688 bytes");
static_assert(offsetof(FParticleGpuFrame, CameraPosition) == 64
		&& offsetof(FParticleGpuFrame, DepthParams) == 144
		&& offsetof(FParticleGpuFrame, GroundParams) == 224
		&& offsetof(FParticleGpuFrame, Counts) == 288
		&& offsetof(FParticleGpuFrame, EmitCounts) == 320
		&& offsetof(FParticleGpuFrame, Emitters) == 384,
	"the GLSL block declares these exact std140 offsets");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 7) Pure CPU reference helpers (the SAME expression tree as the GLSL -- MahoSandbox grades them)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `clamp(x, 0, 1)` (spelled out so the GLSL `clamp` and this are one expression).
[[nodiscard]] inline float ParticleSaturate(float Value) noexcept
{
	return (Value > 0.0f) ? ((Value < 1.0f) ? Value : 1.0f) : 0.0f;
}

/// @brief The GLSL `fract` (C++ `x - floor(x)`, which is what the shader emits for a non-negative `x`).
[[nodiscard]] inline float ParticleFract(float Value) noexcept
{
	return Value - std::floor(Value);
}

/// @brief The 32-bit avalanche every particle hash is built on (bit-identical to the GLSL).
[[nodiscard]] inline std::uint32_t ParticleHashUint(std::uint32_t X) noexcept
{
	X ^= X >> 16u;
	X *= 0x7feb352du;
	X ^= X >> 15u;
	X *= 0x846ca68bu;
	X ^= X >> 16u;
	return X;
}

/// @brief A hash word -> `[0, 1]` (24 bits of mantissa: exact in a float, so the GLSL and C++ agree).
[[nodiscard]] inline float ParticleHashFloat(std::uint32_t Hash) noexcept
{
	return static_cast<float>(Hash & 0x00ffffffu) / 16777215.0f;
}

/// @brief A lattice cell + seed -> `[0, 1)` (the value-noise corner hash).
[[nodiscard]] inline float ParticleHashCell(std::int32_t X, std::int32_t Y, std::int32_t Z,
	std::uint32_t Seed) noexcept
{
	return ParticleHashFloat(ParticleHashUint(static_cast<std::uint32_t>(X) * 0x9e3779b1u
		^ static_cast<std::uint32_t>(Y) * 0x85ebca77u ^ static_cast<std::uint32_t>(Z) * 0xc2b2ae3du
		^ Seed));
}

/// @brief The GLSL `hash33` (Hoskins): fract / add / multiply only, so no vendor's `sin` splits it.
[[nodiscard]] inline FVec3 ParticleHash3(const FVec3& P) noexcept
{
	const float X = ParticleFract(P.X * 0.1031f);
	const float Y = ParticleFract(P.Y * 0.1030f);
	const float Z = ParticleFract(P.Z * 0.0973f);
	const float D = X * (Y + 33.33f) + Y * (Z + 33.33f) + Z * (X + 33.33f);
	const float Hx = X + D;
	const float Hy = Y + D;
	const float Hz = Z + D;
	return FVec3{ ParticleFract((Hx + Hy) * Hz), ParticleFract((Hx + Hz) * Hy),
		ParticleFract((Hy + Hz) * Hx) };
}

/// @brief A hash word -> three decorrelated `[0, 1)` channels (a spawn's position / velocity / colour).
[[nodiscard]] inline FVec3 ParticleRandom3(std::uint32_t Seed) noexcept
{
	const std::uint32_t H = ParticleHashUint(Seed);
	return FVec3{ ParticleHashFloat(H), ParticleHashFloat(ParticleHashUint(H ^ 0x68bc21ebu)),
		ParticleHashFloat(ParticleHashUint(H ^ 0x02e5be93u)) };
}

/// @brief The quintic fade (`C2`-continuous, so the potential leaves no crease in the curl field).
[[nodiscard]] inline float ParticleFade(float T) noexcept
{
	return T * T * T * (T * (T * 6.0f - 15.0f) + 10.0f);
}

/// @brief Trilinear value noise in `[0, 1]` -- the scalar ingredient of the vector potential.
[[nodiscard]] inline float ParticleValueNoise(const FVec3& P, std::uint32_t Seed) noexcept
{
	const float FloorX = std::floor(P.X);
	const float FloorY = std::floor(P.Y);
	const float FloorZ = std::floor(P.Z);
	const std::int32_t BaseX = static_cast<std::int32_t>(FloorX);
	const std::int32_t BaseY = static_cast<std::int32_t>(FloorY);
	const std::int32_t BaseZ = static_cast<std::int32_t>(FloorZ);
	const float FracX = P.X - FloorX;
	const float FracY = P.Y - FloorY;
	const float FracZ = P.Z - FloorZ;
	const float Ux = ParticleFade(FracX);
	const float Uy = ParticleFade(FracY);
	const float Uz = ParticleFade(FracZ);

	float Accum = 0.0f;
	for (std::int32_t Corner = 0; Corner < 8; ++Corner)
	{
		const std::int32_t OffsetX = Corner & 1;
		const std::int32_t OffsetY = (Corner >> 1) & 1;
		const std::int32_t OffsetZ = (Corner >> 2) & 1;
		const float Weight = ((OffsetX != 0) ? Ux : (1.0f - Ux)) * ((OffsetY != 0) ? Uy : (1.0f - Uy))
			* ((OffsetZ != 0) ? Uz : (1.0f - Uz));
		Accum += Weight * ParticleHashCell(BaseX + OffsetX, BaseY + OffsetY, BaseZ + OffsetZ, Seed);
	}
	return Accum;
}

/// @brief The vector potential `psi(P)` whose CURL is the turbulence field.
///
/// Three decorrelated value-noise channels, each offset into a different region of the lattice so the
/// three components are independent. `curl(psi)` is divergence-free for ANY sufficiently smooth `psi`,
/// which is exactly why the turbulence cannot pile particles up.
[[nodiscard]] inline FVec3 ParticleCurlPotential(const FVec3& Q) noexcept
{
	return FVec3{ ParticleValueNoise(Q, 0x9e3779b9u),
		ParticleValueNoise(FVec3{ Q.X + 31.7f, Q.Y + 17.3f, Q.Z + 47.1f }, 0x68bc21ebu),
		ParticleValueNoise(FVec3{ Q.X - 19.3f, Q.Y + 53.7f, Q.Z - 7.9f }, 0x02e5be93u) };
}

/// @brief `curl(psi)` at a potential-lattice coordinate, central-differenced with `Step`.
///
/// This is the one operator both sides of the engine use: the shader calls it for the FORCE and the
/// regression calls `ParticleCurlDivergenceAt` (the same step) for the DIVERGENCE of that force, which is
/// why the divergence cancels to float noise instead of merely being small.
[[nodiscard]] inline FVec3 ParticleCurlAt(const FVec3& Q, float Step) noexcept
{
	const float H = (Step > 1.0e-5f) ? Step : 1.0e-5f;
	const float Inv = 1.0f / (2.0f * H);

	FVec3 Dx = ParticleCurlPotential(FVec3{ Q.X + H, Q.Y, Q.Z })
		- ParticleCurlPotential(FVec3{ Q.X - H, Q.Y, Q.Z });
	FVec3 Dy = ParticleCurlPotential(FVec3{ Q.X, Q.Y + H, Q.Z })
		- ParticleCurlPotential(FVec3{ Q.X, Q.Y - H, Q.Z });
	FVec3 Dz = ParticleCurlPotential(FVec3{ Q.X, Q.Y, Q.Z + H })
		- ParticleCurlPotential(FVec3{ Q.X, Q.Y, Q.Z - H });
	Dx *= Inv;
	Dy *= Inv;
	Dz *= Inv;

	return FVec3{ Dy.Z - Dz.Y, Dz.X - Dx.Z, Dx.Y - Dy.X };
}

/// @brief The 3D divergence-free curl-noise field at a WORLD position (`Frequency` = 1 / feature size).
///
/// The field is evaluated at the scaled coordinate `Q = P * Frequency`, so `Frequency` only selects the
/// eddy size; the world-space strength is `FParticleSimParams::CurlAmplitude`. Multiplying the result by a
/// positive scalar preserves the zero divergence, which is why the frequency is not folded into the value.
[[nodiscard]] inline FVec3 ComputeCurlNoise3DCpu(const FVec3& P, float Frequency) noexcept
{
	const float SafeFrequency = (Frequency > 1.0e-4f) ? Frequency : 1.0e-4f;
	return ParticleCurlAt(FVec3{ P.X * SafeFrequency, P.Y * SafeFrequency, P.Z * SafeFrequency },
		KGPUParticlesCurlStep);
}

/// @brief `div(curl(psi))` at a world position, with the SAME central-difference step as the curl.
///
/// The observable the plan's `|div v| < 1e-3` gate grades. It is ~1e-7 rather than merely small because
/// the six mixed partial derivatives cancel pairwise in the same discrete operator.
[[nodiscard]] inline float ComputeCurlDivergenceCpu(const FVec3& P, float Frequency) noexcept
{
	const float SafeFrequency = (Frequency > 1.0e-4f) ? Frequency : 1.0e-4f;
	const FVec3  Q = FVec3{ P.X * SafeFrequency, P.Y * SafeFrequency, P.Z * SafeFrequency };
	const float H = KGPUParticlesCurlStep;
	const float Inv = 1.0f / (2.0f * H);

	const FVec3 X1 = ParticleCurlAt(FVec3{ Q.X + H, Q.Y, Q.Z }, H);
	const FVec3 X0 = ParticleCurlAt(FVec3{ Q.X - H, Q.Y, Q.Z }, H);
	const FVec3 Y1 = ParticleCurlAt(FVec3{ Q.X, Q.Y + H, Q.Z }, H);
	const FVec3 Y0 = ParticleCurlAt(FVec3{ Q.X, Q.Y - H, Q.Z }, H);
	const FVec3 Z1 = ParticleCurlAt(FVec3{ Q.X, Q.Y, Q.Z + H }, H);
	const FVec3 Z0 = ParticleCurlAt(FVec3{ Q.X, Q.Y, Q.Z - H }, H);

	return (X1.X - X0.X) * Inv + (Y1.Y - Y0.Y) * Inv + (Z1.Z - Z0.Z) * Inv;
}

/// @brief The exact inverse of `FMat4::Perspective`'s Reverse-Z depth (`1` == near, `0` == far).
///
/// `z_ndc = (A * z_view + B) / -z_view` with `A = n/(f-n)`, `B = f n/(f-n)`, so the view distance is
/// `n f / (z (f - n) + n)` -- no reciprocal of a difference of large numbers anywhere.
[[nodiscard]] inline float ParticleLinearDepth(float DepthValue, float NearZ, float FarZ) noexcept
{
	const float Near = (NearZ > 1.0e-6f) ? NearZ : 1.0e-6f;
	const float Far  = (FarZ > Near + 1.0e-3f) ? FarZ : (Near + 1.0e-3f);
	const float Denom = DepthValue * (Far - Near) + Near;
	return (Near * Far) / ((Denom > 1.0e-9f) ? Denom : 1.0e-9f);
}

/// @brief The soft-particle fade: `1` in front of the scene, `0` where the sprite meets geometry.
[[nodiscard]] inline float ParticleSoftFadeCpu(float SceneDepth, float FragmentDepth, float NearZ,
	float FarZ, float SoftDistance, float FadeBias = 0.0f) noexcept
{
	// `0.0` is the sky under Reverse-Z: nothing is in front of the sprite, so it is fully visible.
	if (!(SceneDepth > 0.0f))
	{
		return 1.0f;
	}
	const float Scene = ParticleLinearDepth(SceneDepth, NearZ, FarZ);
	const float Frag  = ParticleLinearDepth(FragmentDepth, NearZ, FarZ);
	const float Width = (SoftDistance > 1.0e-4f) ? SoftDistance : 1.0e-4f;
	return ParticleSaturate((Scene - Frag) / Width + FadeBias);
}

/// @brief The `GroundPlaneY` bounce, on the CPU (the zero-dependency collision path).
///
/// @param OutRestitutionSpeed The normal speed AFTER the bounce (always `>= 0`).
/// @return `true` when the particle really hit the floor.
[[nodiscard]] inline bool ParticleGroundCollideCpu(FVec3& Position, FVec3& Velocity, float GroundY,
	float Radius, float Restitution, float Friction, float& OutRestitutionSpeed) noexcept
{
	OutRestitutionSpeed = 0.0f;
	const float Floor = GroundY + ((Radius > 0.0f) ? Radius : 0.0f);
	if (!(Position.Y < Floor))
	{
		return false;
	}
	Position.Y = Floor;
	const float SafeRestitution = ParticleSaturate(Restitution);
	const float SafeFriction = ParticleSaturate(Friction);
	if (Velocity.Y < 0.0f)
	{
		Velocity.Y = -Velocity.Y * SafeRestitution;
		Velocity.X *= 1.0f - SafeFriction;
		Velocity.Z *= 1.0f - SafeFriction;
		OutRestitutionSpeed = Velocity.Y;
	}
	return true;
}

/// @brief The per-axis gradient of an SDF sampler (central differences over one voxel).
[[nodiscard]] inline FVec3 ParticleSdfNormalCpu(const FParticlesSdfBinding& Binding, const FVec3& P,
	float Step) noexcept
{
	if (!Binding.IsCpuBound())
	{
		return FVec3{ 0.0f, 1.0f, 0.0f };
	}
	const float H = (Step > 1.0e-4f) ? Step : 1.0e-4f;
	const float Dx = Binding.CpuSampler(FVec3{ P.X + H, P.Y, P.Z }, Binding.CpuUserData)
		- Binding.CpuSampler(FVec3{ P.X - H, P.Y, P.Z }, Binding.CpuUserData);
	const float Dy = Binding.CpuSampler(FVec3{ P.X, P.Y + H, P.Z }, Binding.CpuUserData)
		- Binding.CpuSampler(FVec3{ P.X, P.Y - H, P.Z }, Binding.CpuUserData);
	const float Dz = Binding.CpuSampler(FVec3{ P.X, P.Y, P.Z + H }, Binding.CpuUserData)
		- Binding.CpuSampler(FVec3{ P.X, P.Y, P.Z - H }, Binding.CpuUserData);
	return FVec3{ Dx, Dy, Dz }.Normalized();
}

/// @brief The full-scene no-penetration SDF collision, on the CPU (the Mobile / deterministic mirror).
///
/// Contract, identical to the shader's `ParticleSdfCollide`:
///   1. sample `d`; a particle with `d >= Radius` is untouched;
///   2. push the particle out along `normalize(grad d)` until the surface is `Radius` away AGAIN;
///   3. reflect the normal velocity scaled by `Restitution` and damp the tangential one by `Friction`.
/// The push-out (not the velocity) is what makes a penetration structurally impossible, which is the
/// property the plan's "no particle inside the sphere" assertion measures.
/// @return `true` when a contact was resolved.
[[nodiscard]] inline bool ParticleSdfCollideCpu(FVec3& Position, FVec3& Velocity,
	const FParticlesSdfBinding& Binding, float Radius, float Restitution, float Friction,
	float& OutImpactSpeed) noexcept
{
	OutImpactSpeed = 0.0f;
	if (!Binding.IsCpuBound())
	{
		return false;
	}
	const float SafeRadius = (Radius > 0.0f) ? Radius : 0.0f;
	const float Step = (Binding.VoxelSize > 0.0f) ? Binding.VoxelSize : 0.25f;

	for (std::uint32_t Iteration = 0; Iteration < 2u; ++Iteration)
	{
		const float Distance = Binding.CpuSampler(Position, Binding.CpuUserData);
		if (Distance >= SafeRadius)
		{
			return Iteration > 0u;
		}
		FVec3 Normal = ParticleSdfNormalCpu(Binding, Position, Step);
		if (!(Normal.LengthSq() > 1.0e-8f))
		{
			Normal = FVec3{ 0.0f, 1.0f, 0.0f };
		}
		Position += Normal * (SafeRadius - Distance);
		const float NormalSpeed = Velocity.Dot(Normal);
		if (NormalSpeed < 0.0f)
		{
			OutImpactSpeed = -NormalSpeed;
			const FVec3 Tangential = Velocity - Normal * NormalSpeed;
			const float SafeRestitution = ParticleSaturate(Restitution);
			const float SafeFriction = ParticleSaturate(Friction);
			Velocity = Tangential * (1.0f - SafeFriction)
				+ Normal * (-NormalSpeed * SafeRestitution);
		}
	}
	return true;
}

/// @brief Three `[0, 1)` hashes -> a unit direction (the `Sphere` shape's ray).
///
/// The degenerate centre of the cube is folded onto +Y instead of producing a NaN, so a hash collision in
/// the middle of a burst can never poison a particle's velocity.
[[nodiscard]] inline FVec3 ParticleUnitVectorFromRandom(const FVec3& Random) noexcept
{
	const FVec3 Vector{ Random.X * 2.0f - 1.0f, Random.Y * 2.0f - 1.0f, Random.Z * 2.0f - 1.0f };
	const float LengthSq = Vector.LengthSq();
	if (!(LengthSq > 1.0e-6f))
	{
		return FVec3{ 0.0f, 1.0f, 0.0f };
	}
	return Vector / std::sqrt(LengthSq);
}

/// @brief An orthonormal `(tangent, bitangent)` pair around `Axis` (the cone's two spread axes).
///
/// The helper axis flips away from +Y when the cone already points along it, which is the standard trick
/// that keeps `cross` away from a zero length for EVERY input direction.
inline void ParticleConeBasis(const FVec3& Axis, FVec3& OutTangent, FVec3& OutBitangent) noexcept
{
	FVec3 Normal = Axis.Normalized();
	if (!(Normal.LengthSq() > 1.0e-6f))
	{
		Normal = FVec3{ 0.0f, 1.0f, 0.0f };
	}
	const FVec3 Helper = (std::fabs(Normal.Y) < 0.9f) ? FVec3{ 0.0f, 1.0f, 0.0f }
													 : FVec3{ 1.0f, 0.0f, 0.0f };
	OutTangent = Normal.Cross(Helper).Normalized();
	if (!(OutTangent.LengthSq() > 1.0e-6f))
	{
		OutTangent = FVec3{ 1.0f, 0.0f, 0.0f };
	}
	OutBitangent = Normal.Cross(OutTangent).Normalized();
}

/// @brief Everything one CPU simulation step of one particle needs (the shader's uniform rows).
struct FParticleStepContext
{
	/// @brief `FParticleGpuFrame::GravityAndDelta`'s `xyz` (already scaled by the emitter, if the caller
	///        prefers that; `GravityScale` below is applied on top and is normally `1`).
	FVec3 Gravity{ 0.0f, -9.81f, 0.0f };

	/// @brief `FParticleSimParams::GlobalWind`.
	FVec3 GlobalWind{ 0.0f, 0.0f, 0.0f };

	/// @brief The world-space travel of the noise field (`wind * time * advection`).
	FVec3 CurlOffset{ 0.0f, 0.0f, 0.0f };

	/// @brief Global + per-emitter drag (1/s).
	float Drag = 0.2f;

	/// @brief Curl-noise frequency (1 / feature size).
	float CurlFrequency = 0.75f;

	/// @brief Curl-noise acceleration amplitude (m/s^2).
	float CurlAmplitude = 2.6f;

	/// @brief The emitter's turbulence multiplier.
	float Turbulence = 1.0f;

	/// @brief The emitter's gravity multiplier.
	float GravityScale = 1.0f;

	/// @brief The emitter's bounce coefficient, scaled by the global scale below.
	float Restitution = 0.5f;

	/// @brief The global restitution multiplier.
	float RestitutionScale = 1.0f;

	/// @brief Tangential friction on a bounce.
	float Friction = 0.15f;

	/// @brief The particle radius both collision paths inflate by.
	float ParticleRadius = 0.03f;

	/// @brief `GroundPlaneY`.
	float GroundPlaneY = 0.0f;

	/// @brief Enables the ground fallback.
	bool bGroundCollision = true;

	/// @brief The optional external SDF (only `CpuSampler` is consulted here).
	const FParticlesSdfBinding* Sdf = nullptr;
};

/// @brief What one `StepParticleCpu` call observed (the contacts a regression can count).
struct FParticleStepReport
{
	std::uint32_t SdfContacts    = 0; ///< contacts resolved against the external SDF
	std::uint32_t GroundContacts = 0; ///< contacts resolved against `GroundPlaneY`
	float         LastImpactSpeed = 0.0f; ///< the normal speed of the LAST contact (m/s)
};

/// @brief One deterministic CPU integration step (`dt`) of one particle -- the shader's mirror.
///
/// `true` while the particle is alive afterwards; a lifetime overflow marks it DEAD
/// (`VelocityAndLife.W == 0`) exactly the way the Compact pass expects.
[[nodiscard]] inline bool StepParticleCpu(FGpuParticle& Particle, const FParticleStepContext& Context,
	float DeltaSeconds, std::uint32_t SubSteps, FParticleStepReport* OutReport = nullptr) noexcept
{
	const std::uint32_t Steps = (SubSteps < 1u) ? 1u : ((SubSteps > 4u) ? 4u : SubSteps);
	const float Lifetime = Particle.VelocityAndLife.W;
	if (!(Lifetime > 0.0f))
	{
		return false;
	}

	const float Dt = (DeltaSeconds > 0.0f) ? DeltaSeconds : 0.0f;
	const float Step = Dt / static_cast<float>(Steps);
	const float SafeFrequency = (Context.CurlFrequency > 1.0e-4f) ? Context.CurlFrequency : 1.0e-4f;
	const float CurlGain = Context.CurlAmplitude * Context.Turbulence;
	const float Drag = (Context.Drag > 0.0f) ? Context.Drag : 0.0f;

	FVec3 Position{ Particle.PositionAndAge.X, Particle.PositionAndAge.Y, Particle.PositionAndAge.Z };
	FVec3 Velocity{ Particle.VelocityAndLife.X, Particle.VelocityAndLife.Y, Particle.VelocityAndLife.Z };
	float Age = Particle.PositionAndAge.W;
	bool  bAlive = true;

	for (std::uint32_t Index = 0; Index < Steps; ++Index)
	{
		Age += Step;
		if (Age >= Lifetime)
		{
			Age = Lifetime;
			bAlive = false;
			break;
		}

		// 1) gravity (scaled per emitter) + the global wind.
		Velocity += (Context.Gravity * Context.GravityScale + Context.GlobalWind) * Step;

		// 2) the divergence-free curl-noise acceleration.
		if (CurlGain > 0.0f)
		{
			const FVec3 Field = ComputeCurlNoise3DCpu(Position - Context.CurlOffset, SafeFrequency);
			Velocity += Field * (CurlGain * Step);
		}

		// 3) the exponential air drag (`exp(-drag dt)`, the same expression the shader uses).
		if (Drag > 0.0f)
		{
			Velocity *= std::exp(-Drag * Step);
		}

		// 4) integrate.
		Position += Velocity * Step;

		// 5) collision: the full-scene SDF first, then the ground fallback.
		if (Context.Sdf != nullptr && Context.Sdf->IsCpuBound())
		{
			float Impact = 0.0f;
			if (ParticleSdfCollideCpu(Position, Velocity, *Context.Sdf, Context.ParticleRadius,
					Context.Restitution * Context.RestitutionScale, Context.Friction, Impact))
			{
				if (OutReport != nullptr)
				{
					++OutReport->SdfContacts;
					OutReport->LastImpactSpeed = Impact;
				}
			}
		}
		if (Context.bGroundCollision)
		{
			float Impact = 0.0f;
			if (ParticleGroundCollideCpu(Position, Velocity, Context.GroundPlaneY,
					Context.ParticleRadius, Context.Restitution * Context.RestitutionScale,
					Context.Friction, Impact))
			{
				if (OutReport != nullptr)
				{
					++OutReport->GroundContacts;
					OutReport->LastImpactSpeed = Impact;
				}
			}
		}
	}

	Particle.PositionAndAge = FVec4{ Position.X, Position.Y, Position.Z, Age };
	Particle.VelocityAndLife = FVec4{ Velocity.X, Velocity.Y, Velocity.Z,
		bAlive ? Lifetime : 0.0f };
	return bAlive;
}

/// @brief The emitter's size over the particle's normalised age (`t` in `[0, 1]`).
[[nodiscard]] inline float ParticleSizeAtCpu(float BirthSize, float SizeStart, float SizeEnd,
	float AgeFraction) noexcept
{
	const float Scale = (SizeStart > 1.0e-4f) ? (SizeEnd / SizeStart) : 1.0f;
	const float T = ParticleSaturate(AgeFraction);
	return BirthSize * (1.0f + (Scale - 1.0f) * T);
}

/// @brief The emitter's HDR colour over the particle's normalised age (birth -> death gradient).
[[nodiscard]] inline FVec3 ParticleColorAtCpu(const FVec3& BirthColor, const FVec3& DeathColor,
	float AgeFraction) noexcept
{
	const float T = ParticleSaturate(AgeFraction);
	return BirthColor + (DeathColor - BirthColor) * T;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 8) The live counters / the pass descriptions / the service
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Live counters; every field is an observable a regression can assert on.
struct FParticlesStats
{
	std::uint64_t EmitPasses     = 0; ///< recorded / stepped emit passes
	std::uint64_t SimulatePasses = 0; ///< recorded simulate passes (physics)
	std::uint64_t CompactPasses  = 0; ///< recorded compaction passes
	std::uint64_t DrawPasses     = 0; ///< recorded billboard draws
	std::uint64_t IndirectDraws  = 0; ///< `DrawIndexedIndirect` submissions (HighEnd / Desktop)
	std::uint64_t CpuDraws       = 0; ///< `DrawIndexed` submissions (Vulkan 1.1 / Mobile)
	std::uint64_t GpuInitializations = 0; ///< `EnsureGpuResources` successes
	std::uint64_t TotalEmitted   = 0; ///< host-side accumulator of every spawned particle
	std::uint64_t TotalExpired   = 0; ///< host-side accumulator of every lifetime overflow
	std::uint32_t MaxParticles   = 0; ///< the resolved capacity
	std::uint32_t LastEmitCount  = 0; ///< particles spawned by the last emit pass
	std::uint32_t LastAliveCount = 0; ///< alive count the last pass observed (CPU path / a probe mirror)
	std::uint32_t SdfCollisions  = 0; ///< CPU-path contacts resolved against the external SDF
	std::uint32_t GroundCollisions = 0; ///< CPU-path contacts resolved against `GroundPlaneY`
	bool          bGpuSimulation = false; ///< this session simulates on the device
	bool          bSdfBound      = false; ///< the last frame had a bound SDF volume
};

/// @brief One particle frame: the camera, the emitters, the physics, the optional SDF and the targets.
///
/// Every external resource is a PLAIN HANDLE. The caller owns each texture's state on entry (and its
/// barriers); the passes only write the targets they are handed and their own buffers.
struct FParticlesFrameDesc
{
	/// @brief The frame's Reverse-Z `ViewProj`.
	FMat4 ViewProj;

	/// @brief Eye position (the billboard basis is derived from `CameraRight` / `CameraUp`).
	FVec3 CameraPos{ 0.0f, 0.0f, 0.0f };

	/// @brief The camera's right / up axes (unit length; normalised on use).
	FVec3 CameraRight{ 1.0f, 0.0f, 0.0f };
	FVec3 CameraUp{ 0.0f, 1.0f, 0.0f };

	/// @brief Unit vector TOWARDS the sun (the additive glow is tinted with it) + its intensity.
	FVec3 SunDirection{ 0.30f, 0.35f, 0.88f };
	float SunIntensity = 1.0f;

	/// @brief Animation time (advects the curl-noise field) and the integration step.
	float TimeSeconds = 0.0f;
	float DeltaSeconds = 0.0f;

	/// @brief The active emitters this frame (at most `KGPUParticlesMaxEmitters`; extra entries ignored).
	std::span<const FParticleEmitterDesc> Emitters{};

	/// @brief The shared physical environment.
	FParticleSimParams Sim{};

	/// @brief The optional external distance field (unbound == the ground-plane fallback only).
	FParticlesSdfBinding Sdf{};

	/// @brief The billboard's colour target (HDR or LDR, must match `FParticlesConfig::ColorFormat`).
	FRHITextureHandle ColorTarget{};

	/// @brief The draw pass's Reverse-Z depth attachment (the `Greater` compare needs a real target).
	FRHITextureHandle DepthTarget{};

	/// @brief The opaque scene's Reverse-Z depth, sampled for the soft-particle fade (`0.0` == sky).
	FRHITextureHandle SceneDepthTexture{};

	/// @brief Render area of the draw pass.
	FRHIExtent2D Extent{ 0, 0 };

	/// @brief The colour the target is cleared to when `bClearColor` is set.
	FRHIClearColor ClearColor{ 0.0f, 0.0f, 0.0f, 1.0f };

	/// @brief States the two attachments are in on entry.
	ERHITextureState ColorCurrentState = ERHITextureState::Undefined;
	ERHITextureState DepthCurrentState = ERHITextureState::Undefined;

	/// @brief Clear the two attachments before drawing.
	bool  bClearColor = true;
	bool  bClearDepth = true;

	/// @brief Reverse-Z: `0.0` is the far plane.
	float ClearDepth = 0.0f;

	/// @brief Which blend variant to draw with.
	EParticleBlendMode BlendMode = EParticleBlendMode::Additive;

	/// @brief `false` draws the previous simulation state without advancing it.
	bool bSimulate = true;
};

/// @brief The GPU-particle mechanism (implemented by the anonymous `GPUParticles.dll`).
///
/// Two halves, and the split is load-bearing:
///   - the CPU half (`Initialize`, `BuildGpuFrame`, `SimulateFrameCpu`, the pure value math in this
///     header) needs NO device, so a cook / server / headless process installs the DLL and grades the
///     curl field, the emitter placement, the lifetime recycling and both collision paths;
///   - the GPU half (`RecordEmitPass` / `RecordSimulatePass` / `RecordCompactPass` / `RecordDrawPass`,
///     or the `RecordFrame` shortcut) is explicit recording into the CALLER's command list -- never a
///     hidden frame hook, never a blocking upload, never a readback.
///
/// @note Threading: the emitter accumulators and the parity counter are per-system state, so one system's
///       passes must be recorded from one thread, one frame at a time. Everything else is `const`.
class IGPUParticlesService
{
public:
	virtual ~IGPUParticlesService() = default;

	// ── CPU half ──────────────────────────────────────────────────────────────────────────────

	/// @brief Clamps the configuration and, when an RHI and a renderer are installed, creates the whole
	///        GPU half (buffers, pipelines, the dummy SDF / depth fallbacks and the uniform ring).
	///
	/// A cook process (no RHI) gets `true` with a fully live CPU half and `IsGpuReady() == false`.
	virtual bool Initialize(const FParticlesConfig& Config) = 0;

	/// @brief Releases every GPU object (idempotent) and keeps the clamped configuration alive.
	virtual void ReleaseResources() = 0;

	/// @brief Releases everything (idempotent).
	virtual void Shutdown() = 0;

	[[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

	/// @brief `true` when the GPU half (buffers, pipelines, ring) is live.
	[[nodiscard]] virtual bool IsGpuReady() const noexcept = 0;

	/// @brief `true` when this system simulates on the device (`false` == the deterministic CPU mirror).
	[[nodiscard]] virtual bool IsGpuSimulationActive() const noexcept = 0;

	/// @brief The CLAMPED configuration the system runs with.
	[[nodiscard]] virtual FParticlesConfig GetConfig() const noexcept = 0;

	/// @brief The simulation path this device resolved (a diagnostic; the API is identical either way).
	[[nodiscard]] virtual EParticleSimulationPath GetSimulationPath() const noexcept = 0;

	/// @brief Fills the std140 frame block a consumer (or its own probe) uploads.
	[[nodiscard]] virtual bool BuildGpuFrame(const FParticlesFrameDesc& Desc,
		FParticleGpuFrame& OutFrame) = 0;

	/// @brief The deterministic host simulation: emit, integrate, compact -- with NO device at all.
	///
	/// This is what the Vulkan 1.1 / Mobile track records (the same numbers `RecordEmitPass` and
	/// `RecordSimulatePass` would produce on the device) and what a cook / test drives directly.
	/// @return The number of ALIVE particles after the step.
	virtual std::uint32_t SimulateFrameCpu(const FParticlesFrameDesc& Desc) = 0;

	/// @brief The host state after the last `SimulateFrameCpu` (the CPU-path mirror; empty on a GPU path
	///        until `SimulateFrameCpu` has been called at least once).
	[[nodiscard]] virtual std::span<const FGpuParticle> GetCpuParticles() const noexcept = 0;

	// ── GPU half ─────────────────────────────────────────────────────────────────────────────

	/// @brief `GPUParticles.Emit`: spawns this frame's particles into the dead list's slots.
	[[nodiscard]] virtual bool RecordEmitPass(IRHI& Rhi, IRHICommandList& List,
		const FParticlesFrameDesc& Desc) = 0;

	/// @brief `GPUParticles.Simulate`: age, curl noise, gravity / wind / drag, both collision paths.
	[[nodiscard]] virtual bool RecordSimulatePass(IRHI& Rhi, IRHICommandList& List,
		const FParticlesFrameDesc& Desc) = 0;

	/// @brief `GPUParticles.Compact`: appends every survivor to the alive list and the draw's instance
	///        count, and every corpse to the next frame's dead list.
	[[nodiscard]] virtual bool RecordCompactPass(IRHI& Rhi, IRHICommandList& List,
		const FParticlesFrameDesc& Desc) = 0;

	/// @brief `GPUParticles.Draw`: ONE `DrawIndexedIndirect` (HighEnd / Desktop) or ONE `DrawIndexed`
	///        (Vulkan 1.1 / Mobile, where `DrawIndexedIndirect` is a documented no-op stub).
	[[nodiscard]] virtual bool RecordDrawPass(IRHI& Rhi, IRHICommandList& List,
		const FParticlesFrameDesc& Desc) = 0;

	/// @brief Emit + Simulate + Compact + Draw with the barriers between them (the one-call loop).
	[[nodiscard]] virtual bool RecordFrame(IRHI& Rhi, IRHICommandList& List,
		const FParticlesFrameDesc& Desc) = 0;

	/// @brief The 64 B particle record buffer (`Storage`; `CpuToGpu` on the fallback path).
	[[nodiscard]] virtual FRHIBufferHandle GetParticleBuffer() const noexcept = 0;

	/// @brief The indirect arguments + the parity-paired counters (`Indirect | Storage`).
	[[nodiscard]] virtual FRHIBufferHandle GetIndirectArgsBuffer() const noexcept = 0;

	/// @brief The dead / alive index lists (one buffer, `KGPUParticlesParities` parities each).
	[[nodiscard]] virtual FRHIBufferHandle GetIndexListBuffer() const noexcept = 0;

	/// @brief The resolved capacity (`FParticlesConfig::MaxParticles` after clamping).
	[[nodiscard]] virtual std::uint32_t GetParticleCapacity() const noexcept = 0;

	/// @brief The parity the NEXT frame will write into (the alive list a draw of it reads).
	[[nodiscard]] virtual std::uint32_t GetCurrentParity() const noexcept = 0;

	[[nodiscard]] virtual FParticlesStats GetStats() const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup (`nullptr` when `GPUParticles.dll` is not installed).
[[nodiscard]] inline IGPUParticlesService* GetGPUParticles() noexcept
{
	return GetService<IGPUParticlesService>();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 9) The standard GLSL snippet (`KParticlesGlsl`) every stage includes
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The particle model as GLSL, expression-for-expression identical to the CPU helpers above.
///
/// What a consuming stage must declare BEFORE this snippet: nothing -- it declares the Set 0 uniform
/// block itself (`binding = 0`, see `FParticleGpuFrame`). It DOES assume `KVoxelSdfGlsl` has already been
/// emitted (that is what `BuildGPUParticlesGlsl` arranges), because the SDF collision reuses the plugin's
/// own sparse-brick sampler instead of re-deriving the brick arithmetic.
///
/// It provides:
///   - `ParticleFract` / `ParticleHashUint` / `ParticleHashCell` / `ParticleHash3` / `ParticleRandom3`;
///   - `ParticleValueNoise` / `ParticleCurlPotential` / `ParticleCurlAt` / `ParticleCurlNoise`;
///   - `ParticleLinearDepth` / `ParticleSoftFade` / `ParticlePremultiply` (the Reverse-Z soft edge);
///   - `ParticleSdfVolume` / `ParticleSdfDistance` / `ParticleSdfNormal` / `ParticleSdfCollide`;
///   - `ParticleEmitCount` / `ParticleEmitterAt` (the spawn-count table);
///   - `ParticleSizeAt` / `ParticleColorAt` (the age curves the billboard vertex stage applies).
inline constexpr const char* KParticlesGlsl = R"GLSL(// Maho GPUParticles: curl-noise + SDF collision + soft billboard (from <GPUParticles/IGPUParticles.h>)
const uint  KParticlesMaxEmittersGLSL = 16u;
const float KParticlesPiGLSL          = 3.14159265358979323846;
const float KParticlesCurlStepGLSL    = 0.4;

// The std140 block mirrors `Maho::FParticleGpuFrame` field for field (2688 bytes).
struct ParticleEmitter
{
  vec3  Position;        float Radius;
  vec3  BoxExtent;       uint  Shape;
  vec3  Direction;       float ConeAngle;
  vec3  ColorStart;      float ColorJitter;
  vec3  ColorEnd;        float LifetimeMin;
  float LifetimeMax;     float SizeStart;      float SizeEnd;     float RotationSpeed;
  float SpeedMin;        float SpeedMax;       float GravityScale; float Turbulence;
  float Restitution;     float Drag;           float Rate;         uint  Seed;
  uint  Flags;           uint  Reserved0;      uint  Reserved1;    uint  Reserved2;
};

layout(set = 0, binding = 0) uniform ParticleFrame
{
  mat4  uViewProj;
  vec4  uCameraPosition;      // xyz = eye, w = time
  vec4  uCameraRight;         // xyz = camera right
  vec4  uCameraUp;            // xyz = camera up
  vec4  uSunDirection;        // xyz = towards the sun, w = intensity
  vec4  uScreenParams;        // x / y = extent, z / w = 1 / extent
  vec4  uDepthParams;         // x = near, y = far, z = soft distance, w = fade bias
  vec4  uGravityAndDelta;     // xyz = gravity, w = dt
  vec4  uWindAndDrag;         // xyz = wind, w = drag
  vec4  uCurlParams;          // x = frequency, y = amplitude, z = advection
  vec4  uCurlOffset;          // xyz = noise travel
  vec4  uGroundParams;        // x = ground Y, y = restitution scale, z = friction, w = radius
  vec4  uSdfOrigin;           // xyz = origin, w = voxel size
  vec4  uSdfGrid;             // xyz = grid dimensions, w = max distance
  vec4  uSdfBricks;           // xyz = bricks per axis, w = flags
  vec4  uCounts;              // x = capacity, y = emitters, z = parity, w = spawn bound
  vec4  uSimParams;           // x = collision sub-steps
  vec4  uEmitCounts[4];       // 16 per-emitter spawn counts
  ParticleEmitter uEmitters[16];
} uParticles;

float ParticleFract(float Value) { return Value - floor(Value); }

uint ParticleHashUint(uint X)
{
  X ^= X >> 16u; X *= 0x7feb352du; X ^= X >> 15u; X *= 0x846ca68bu; X ^= X >> 16u;
  return X;
}

float ParticleHashFloat(uint H) { return float(H & 0x00ffffffu) / 16777215.0; }

float ParticleHashCell(ivec3 Cell, uint Seed)
{
  return ParticleHashFloat(ParticleHashUint(uint(Cell.x) * 0x9e3779b1u
    ^ uint(Cell.y) * 0x85ebca77u ^ uint(Cell.z) * 0xc2b2ae3du ^ Seed));
}

// Dave Hoskins' `hash33`: pure fract / add / multiply, so the CPU mirror agrees bit for bit.
vec3 ParticleHash3(vec3 P)
{
  float X = ParticleFract(P.x * 0.1031);
  float Y = ParticleFract(P.y * 0.1030);
  float Z = ParticleFract(P.z * 0.0973);
  float D = X * (Y + 33.33) + Y * (Z + 33.33) + Z * (X + 33.33);
  float Hx = X + D;
  float Hy = Y + D;
  float Hz = Z + D;
  return vec3(ParticleFract((Hx + Hy) * Hz), ParticleFract((Hx + Hz) * Hy),
    ParticleFract((Hy + Hz) * Hx));
}

vec3 ParticleRandom3(uint Seed)
{
  uint H = ParticleHashUint(Seed);
  return vec3(ParticleHashFloat(H), ParticleHashFloat(ParticleHashUint(H ^ 0x68bc21ebu)),
    ParticleHashFloat(ParticleHashUint(H ^ 0x02e5be93u)));
}

float ParticleFade(float T) { return T * T * T * (T * (T * 6.0 - 15.0) + 10.0); }

float ParticleValueNoise(vec3 P, uint Seed)
{
  vec3  FloorP = floor(P);
  ivec3 Base   = ivec3(FloorP);
  vec3  Frac   = P - FloorP;
  vec3  U      = vec3(ParticleFade(Frac.x), ParticleFade(Frac.y), ParticleFade(Frac.z));
  float Sum    = 0.0;
  for (int Corner = 0; Corner < 8; ++Corner)
  {
    ivec3 Offset = ivec3(Corner & 1, (Corner >> 1) & 1, (Corner >> 2) & 1);
    float Weight = ((Offset.x != 0) ? U.x : (1.0 - U.x)) * ((Offset.y != 0) ? U.y : (1.0 - U.y))
      * ((Offset.z != 0) ? U.z : (1.0 - U.z));
    Sum += Weight * ParticleHashCell(Base + Offset, Seed);
  }
  return Sum;
}

vec3 ParticleCurlPotential(vec3 Q)
{
  return vec3(ParticleValueNoise(Q, 0x9e3779b9u),
    ParticleValueNoise(Q + vec3(31.7, 17.3, 47.1), 0x68bc21ebu),
    ParticleValueNoise(Q + vec3(-19.3, 53.7, -7.9), 0x02e5be93u));
}

// curl(psi) with the SAME central difference the divergence test uses: the mixed partials then cancel
// pairwise, so div(curl) is float noise rather than merely "small".
vec3 ParticleCurlAt(vec3 Q, float Step)
{
  float H   = max(Step, 1.0e-5);
  float Inv = 1.0 / (2.0 * H);
  vec3 Dx = (ParticleCurlPotential(Q + vec3(H, 0.0, 0.0))
    - ParticleCurlPotential(Q - vec3(H, 0.0, 0.0))) * Inv;
  vec3 Dy = (ParticleCurlPotential(Q + vec3(0.0, H, 0.0))
    - ParticleCurlPotential(Q - vec3(0.0, H, 0.0))) * Inv;
  vec3 Dz = (ParticleCurlPotential(Q + vec3(0.0, 0.0, H))
    - ParticleCurlPotential(Q - vec3(0.0, 0.0, H))) * Inv;
  return vec3(Dy.z - Dz.y, Dz.x - Dx.z, Dx.y - Dy.x);
}

vec3 ParticleCurlNoise(vec3 P)
{
  float Frequency = max(uParticles.uCurlParams.x, 1.0e-4);
  return ParticleCurlAt((P - uParticles.uCurlOffset.xyz) * Frequency, KParticlesCurlStepGLSL);
}

// Three [0, 1) hashes -> a unit direction (the Sphere shape's ray), degenerate centre -> +Y.
vec3 ParticleUnitVectorFromRandom(vec3 Random)
{
  vec3  Vector   = Random * 2.0 - vec3(1.0);
  float LengthSq = dot(Vector, Vector);
  return (LengthSq > 1.0e-6) ? (Vector * inversesqrt(LengthSq)) : vec3(0.0, 1.0, 0.0);
}

// An orthonormal (tangent, bitangent) pair around Axis: the helper axis flips away from +Y when the cone
// already points along it, which keeps `cross` away from a zero length for EVERY input direction.
void ParticleConeBasis(vec3 Axis, out vec3 OutTangent, out vec3 OutBitangent)
{
  vec3 Normal = Axis;
  float LengthSq = dot(Normal, Normal);
  Normal = (LengthSq > 1.0e-6) ? (Normal * inversesqrt(LengthSq)) : vec3(0.0, 1.0, 0.0);
  vec3 Helper = (abs(Normal.y) < 0.9) ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
  vec3 Tangent = cross(Normal, Helper);
  float TangentSq = dot(Tangent, Tangent);
  OutTangent = (TangentSq > 1.0e-6) ? (Tangent * inversesqrt(TangentSq)) : vec3(1.0, 0.0, 0.0);
  vec3 Bitangent = cross(Normal, OutTangent);
  float BitangentSq = dot(Bitangent, Bitangent);
  OutBitangent = (BitangentSq > 1.0e-6) ? (Bitangent * inversesqrt(BitangentSq)) : vec3(0.0, 0.0, 1.0);
}

// The exact inverse of the Reverse-Z projection: `1` is the near plane, `0` the far one.
float ParticleLinearDepth(float Z)
{
  float Near = max(uParticles.uDepthParams.x, 1.0e-6);
  float Far  = max(uParticles.uDepthParams.y, Near + 1.0e-3);
  return (Near * Far) / max(Z * (Far - Near) + Near, 1.0e-9);
}

float ParticleSoftFade(float SceneDepth, float FragmentDepth)
{
  if (!(SceneDepth > 0.0))
  {
    return 1.0;
  }
  float Width = max(uParticles.uDepthParams.z, 1.0e-4);
  return clamp((ParticleLinearDepth(SceneDepth) - ParticleLinearDepth(FragmentDepth)) / Width
    + uParticles.uDepthParams.w, 0.0, 1.0);
}

// ── The external sparse SDF (reuses `KVoxelSdfGlsl`, which must be emitted first) ────────────────
VoxelSdfVolume ParticleSdfVolume()
{
  VoxelSdfVolume V;
  V.IndirectionDim = ivec3(uParticles.uSdfBricks.xyz);
  V.PoolDim        = V.IndirectionDim * KVS_BRICK_PHYSICAL;
  V.WorldOrigin    = uParticles.uSdfOrigin.xyz;
  V.VoxelSize      = max(uParticles.uSdfOrigin.w, 1.0e-4);
  V.GridDim        = uParticles.uSdfGrid.xyz;
  V.MaxDistance    = max(uParticles.uSdfGrid.w, 1.0e-4);
  return V;
}

float ParticleSdfDistance(usampler3D Indirection, sampler3D Pool, vec3 P)
{
  uint State = 0u;
  return VoxelSdfSampleSparse(Indirection, Pool, ParticleSdfVolume(), P, State);
}

vec3 ParticleSdfNormal(usampler3D Indirection, sampler3D Pool, vec3 P)
{
  float H = max(uParticles.uSdfOrigin.w, 1.0e-4);
  vec3  N = vec3(ParticleSdfDistance(Indirection, Pool, P + vec3(H, 0.0, 0.0))
    - ParticleSdfDistance(Indirection, Pool, P - vec3(H, 0.0, 0.0)),
    ParticleSdfDistance(Indirection, Pool, P + vec3(0.0, H, 0.0))
    - ParticleSdfDistance(Indirection, Pool, P - vec3(0.0, H, 0.0)),
    ParticleSdfDistance(Indirection, Pool, P + vec3(0.0, 0.0, H))
    - ParticleSdfDistance(Indirection, Pool, P - vec3(0.0, 0.0, H)));
  return (dot(N, N) > 1.0e-12) ? normalize(N) : vec3(0.0, 1.0, 0.0);
}

// The no-penetration resolve: push out along the gradient, then reflect with restitution + friction.
// Returns 1 when a contact was resolved this call.
uint ParticleSdfCollide(usampler3D Indirection, sampler3D Pool, inout vec3 Position,
  inout vec3 Velocity, float Radius, float Restitution, float Friction)
{
  uint Contact = 0u;
  for (uint Iteration = 0u; Iteration < 2u; ++Iteration)
  {
    float Distance = ParticleSdfDistance(Indirection, Pool, Position);
    if (Distance >= Radius) { break; }
    vec3 Normal = ParticleSdfNormal(Indirection, Pool, Position);
    Position += Normal * (Radius - Distance);
    float NormalSpeed = dot(Velocity, Normal);
    if (NormalSpeed < 0.0)
    {
      vec3  Tangential  = Velocity - Normal * NormalSpeed;
      float SafeRest    = clamp(Restitution, 0.0, 1.0);
      float SafeFriction = clamp(Friction, 0.0, 1.0);
      Velocity = Tangential * (1.0 - SafeFriction) + Normal * (-NormalSpeed * SafeRest);
    }
    Contact = 1u;
  }
  return Contact;
}

// The 16 spawn counts live in four `vec4` rows, so a dynamic selection needs this component pick
// (a `vec4` cannot be indexed dynamically).
float ParticleEmitCount(uint Emitter)
{
  vec4 Row = uParticles.uEmitCounts[Emitter >> 2u];
  uint Slot = Emitter & 3u;
  return (Slot == 0u) ? Row.x : ((Slot == 1u) ? Row.y : ((Slot == 2u) ? Row.z : Row.w));
}

// An emitter by id, with a degenerate id clamped onto slot 0 (a dead record never indexes air).
ParticleEmitter ParticleEmitterAt(uint Emitter)
{
  return uParticles.uEmitters[min(Emitter, KParticlesMaxEmittersGLSL - 1u)];
}

float ParticleSizeAt(float BirthSize, float SizeStart, float SizeEnd, float T)
{
  float Scale = (SizeStart > 1.0e-4) ? (SizeEnd / SizeStart) : 1.0;
  return BirthSize * (1.0 + (Scale - 1.0) * clamp(T, 0.0, 1.0));
}

vec3 ParticleColorAt(vec3 BirthColor, vec3 DeathColor, float T)
{
  return mix(BirthColor, DeathColor, clamp(T, 0.0, 1.0));
}
)GLSL";

/// @brief `#version 450` + `KVoxelSdfGlsl` + `KParticlesGlsl` + `Body`, ready to compile.
///
/// The one canonical way to assemble a particle-consuming stage: the CPU reference in this header and
/// every shader share the snippet by text, so a `MahoRHIDemo` assertion and a rendered frame can never
/// disagree about the curl field, the soft edge or the SDF resolve.
/// @param ExtraDefines Optional `#define` block between the version line and the voxel snippet (the plugin
///        builds its Additive / AlphaBlend fragment variants from ONE source with it).
[[nodiscard]] inline std::string BuildGPUParticlesGlsl(std::string_view Body,
	std::string_view ExtraDefines = {})
{
	std::string Source;
	Source.reserve(std::strlen(KVoxelSdfGlsl) + std::strlen(KParticlesGlsl) + Body.size()
		+ ExtraDefines.size() + 64u);
	Source += "#version 450\n";
	Source += ExtraDefines;
	Source += KVoxelSdfGlsl;
	Source += KParticlesGlsl;
	Source += Body;
	return Source;
}

} // namespace Maho
