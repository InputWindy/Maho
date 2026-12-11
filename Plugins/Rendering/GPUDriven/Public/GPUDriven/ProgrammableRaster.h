/// @file
/// @brief PROGRAMMABLE RASTER (Masked AlphaClip + World-Position-Offset) for the virtual-geometry path
///        (Wave 2B / W2B.4, closing M25), as a pure-CPU reference with the exact arithmetic the compute
///        kernel `GPUDriven.ProgrammableRaster` evaluates.
///
/// THE GAP THIS CLOSES
///   `GPUDriven`'s visibility / software-raster paths pulled a QUANTIZED position straight out of the pool and
///   projected it. Two whole classes of real material therefore could not be drawn by the virtual-geometry
///   pipeline at all:
///     * **Masked** (foliage cards, grates, chain-link, decals): the alpha test happened only in the FORWARD
///       fragment stage, so every masked instance had to abandon the visibility buffer -- and a level whose
///       foliage is masked therefore lost its virtual geometry exactly where it has the most triangles;
///     * **World Position Offset** (wind-blown grass / leaves / flags / cloth): the pool stores the REST
///       position, so a WPO material rendered as if the wind were dead, and -- worse -- the CULL bound was
///       the rest bounds, so the displaced geometry was culled by a bound that no longer enclosed it.
///
///   UE solves both in the vertex-deformation stage (`NaniteVertexDeformation.ush:12-40`: the material's
///   `WorldPositionOffset` runs on the quantized vertex, and the cluster's bounds are padded by the
///   material's own maximum displacement) and in the rasteriser (the masked bit discards a pixel before it
///   ever writes a visibility record).
///
/// WHAT THIS HEADER IS, AND IS NOT
///   It IS:
///     * the DETERMINISTIC wind model (`FGPUDrivenWpoParams` + `EvaluateWpoDisplacement`) the kernel mirrors
///       expression for expression -- same operand order, same `sin` calls, no branch on the sign;
///     * the CONSERVATIVE bounds padding (`ComputeWpoMaxDisplacement` / `ExpandClusterBoundsForWpo`): the
///       analytic maximum of the displacement field, so a WPO cluster's cull bound encloses every displaced
///       vertex by construction (not "by a fudge factor");
///     * the alpha-clip predicate and the CPU twin of the rasteriser's mask fetch, so a masked discard is
///       reproducible offline;
///     * the full CPU rasteriser (`RasterizeProgrammableClusters`) that writes the SAME `VisBuffer64` the
///       hardware/software visibility passes write, so a regression can diff the two pixel for pixel.
///   It is NOT a second rasteriser: it calls `SetupTriangleCpu` / `RasterizeTriangleRect` from `SwRaster.h`,
///   i.e. the exact fixed-point setup the kernel runs. Only the WPO / masked branches are new.
///
/// PORTED FROM UE 5.6 (read-only; never modified)
///   - `Engine/Shaders/Private/Nanite/NaniteVertexDeformation.ush:12-40` (the material WPO hook and its
///     bounds padding).
///   - `Engine/Shaders/Private/Nanite/NaniteRasterizer.ush:5-130` (the setup / fill rule, shared with
///     `SwRaster.h`).
#pragma once

#include <GPUDriven/IGPUDriven.h>
#include <GPUDriven/SwRaster.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>

namespace Maho
{

// ── The vertex record the programmable-raster kernel pulls ────────────────────────────────────────
//
// 16 B, `std430`-clean as ONE `uvec4`, exactly like `FGPUDrivenVisVertex` (so the same pool could feed
// either kernel). The layout is the ABI the GLSL `struct ProgrammableVertex { uvec4 uPacked; }` decodes:
//
//   x = PositionX | (PositionY << 16)   -- both UNORM16 inside the mesh's own AABB
//   y = PositionZ (low 16 bits)         -- UNORM16
//   z = PackUV(UV0)                     -- two IEEE binary16 (see `PackUV`)
//   w = reserved (0)

/// @brief One quantized vertex of the programmable-raster probe path (16 B, `uvec4` compatible).
struct alignas(16) FGPUDrivenProgrammableVertex
{
	/// @brief `PositionX | (PositionY << 16)`, each a `UNORM16` inside the job's `Min` / `Extent`.
	std::uint32_t PackedXY = 0;

	/// @brief The third `UNORM16` in the LOW 16 bits (the high half is reserved and always 0).
	std::uint32_t PackedZ = 0;

	/// @brief `PackUV(UV0)`: `U` in the low 16 bits, `V` in the high 16 bits (IEEE binary16 each).
	std::uint32_t PackedUV = 0;

	/// @brief Reserved (keeps the record `uvec4`-shaped so `std430` needs no padding decision).
	std::uint32_t Reserved = 0;

	/// @brief Builds one record from an object-space position + its UV0.
	[[nodiscard]] static FGPUDrivenProgrammableVertex FromLocal(const FVec3& Local, const FVec3& Min,
		const FVec3& Extent, const FVec2& UV) noexcept
	{
		const FGPUDrivenQuantizedPosition Quantized = QuantizePosition(Local, Min, Extent);
		FGPUDrivenProgrammableVertex    Vertex{};
		Vertex.PackedXY = static_cast<std::uint32_t>(Quantized.X)
			| (static_cast<std::uint32_t>(Quantized.Y) << 16u);
		Vertex.PackedZ  = static_cast<std::uint32_t>(Quantized.Z);
		Vertex.PackedUV = PackUV(UV);
		return Vertex;
	}

	/// @brief The object-space position this record decodes to (the kernel's `KDDecodePosition`).
	[[nodiscard]] FVec3 DecodePosition(const FVec3& Min, const FVec3& Extent) const noexcept
	{
		FGPUDrivenQuantizedPosition Quantized{};
		Quantized.X = static_cast<std::uint16_t>(PackedXY & 0xFFFFu);
		Quantized.Y = static_cast<std::uint16_t>((PackedXY >> 16u) & 0xFFFFu);
		Quantized.Z = static_cast<std::uint16_t>(PackedZ & 0xFFFFu);
		return DequantizePosition(Quantized, Min, Extent);
	}

	/// @brief The UV0 this record decodes to (`unpackHalf2x16` on the kernel side).
	[[nodiscard]] FVec2 DecodeUV() const noexcept
	{
		return DecodeUVHalf2(PackedUV);
	}
};

/// @brief Bytes of ONE `FGPUDrivenProgrammableVertex` -- `sizeof`, declared beside the record it measures.
///
/// The record itself is the only source: the kernels read the pool as `uvec4 uVertices[]`, so the pin below
/// states the FROZEN 16 B instead of a second hand-written copy of it.
inline constexpr std::uint32_t KGPUDrivenProgrammableVertexBytes =
	static_cast<std::uint32_t>(sizeof(FGPUDrivenProgrammableVertex));
static_assert(KGPUDrivenProgrammableVertexBytes == 16u,
	"the programmable vertex must stay exactly 16 B (one uvec4): the kernel reads it as `uvec4 uVertices[]`");

// ── The per-cluster JOB ──────────────────────────────────────────────────────────────────────────

/// @brief One cluster the programmable-raster kernel draws (std430, 160 B = `mat4` + six `vec4`).
///
/// Why the WPO / mask parameters ride in the JOB instead of being fetched from the material table: the job
/// is a SELF-CONTAINED work item, exactly like `FGPUDrivenSwJob`. A production pass fills it from the
/// material record + the instance's raster-flag bits (`MakeProgrammableRasterJob`), and the probe path fills
/// it from the caller's own array -- the kernel body is then ONE code path, not two that can disagree.
struct alignas(16) FGPUDrivenProgrammableRasterJob
{
	/// @brief Object-to-world transform.
	FMat4 Model = FMat4::Identity();

	/// @brief `xyz` = the cluster's object-space AABB minimum (the quantization origin).
	FVec4 Min{};

	/// @brief `xyz` = the cluster's object-space AABB extent.
	FVec4 Extent{};

	/// @brief `x` = wind amplitude (metres), `y` = frequency (rad/metre), `z` = speed (rad/second),
	///        `w` = phase (radians).
	FVec4 Wind{};

	/// @brief `xyz` = unit wind direction, `w` = bounds-padding scale (1 = the analytic padding).
	FVec4 WindDirection{ 1.0f, 0.0f, 0.0f, 1.0f };

	/// @brief `x` = first index, `y` = index count, `z` = vertex base, `w` = `InstanceId + 1` (`0` = EMPTY).
	FVec4 Range{};

	/// @brief `x` = `EGPUDrivenRasterFlagsType` bits, `y` = the alpha-clip threshold,
	///        `z` = the time in seconds, `w` = the triangle id base added to each triangle.
	FVec4 Flags{};

	/// @brief `true` when this job carries the `WorldPositionOffset` bit.
	[[nodiscard]] bool HasWorldPositionOffset() const noexcept
	{
		return (static_cast<std::uint32_t>(Flags.X) & RasterFlagBits(EGPUDrivenRasterFlagsType::WorldPositionOffset))
			!= 0u;
	}

	/// @brief `true` when this job carries the `MaskedAlphaClip` bit.
	[[nodiscard]] bool HasMaskedAlphaClip() const noexcept
	{
		return (static_cast<std::uint32_t>(Flags.X) & RasterFlagBits(EGPUDrivenRasterFlagsType::MaskedAlphaClip))
			!= 0u;
	}

	/// @brief The `InstanceId + 1` word (`0` = an empty job the kernel skips).
	[[nodiscard]] std::uint32_t EncodedInstance() const noexcept
	{
		return (Range.W > 0.0f) ? static_cast<std::uint32_t>(Range.W) : 0u;
	}
};

/// @brief The job's byte size the GLSL `struct RasterJob` must match -- `sizeof` of the record above.
inline constexpr std::uint32_t KGPUDrivenProgrammableRasterJobBytes =
	static_cast<std::uint32_t>(sizeof(FGPUDrivenProgrammableRasterJob));
static_assert(KGPUDrivenProgrammableRasterJobBytes == 160u,
	"the programmable-raster job must stay exactly 160 B: the kernel declares `mat4 + 6 vec4`");

/// @brief Fills a job from the ship-side inputs (the one place a production pass and a probe agree).
[[nodiscard]] inline FGPUDrivenProgrammableRasterJob MakeProgrammableRasterJob(const FMat4& Model,
	const FVec3& LocalMin, const FVec3& LocalExtent, std::uint32_t FirstIndex, std::uint32_t IndexCount,
	std::uint32_t VertexBase, std::uint32_t InstanceId, EGPUDrivenRasterFlagsType Flags,
	float AlphaClipThreshold, const FGPUDrivenWpoParams& Wpo, float TimeSeconds) noexcept
{
	FGPUDrivenProgrammableRasterJob Job{};
	Job.Model = Model;
	Job.Min   = FVec4{ LocalMin.X, LocalMin.Y, LocalMin.Z, 0.0f };
	Job.Extent = FVec4{ LocalExtent.X, LocalExtent.Y, LocalExtent.Z, 0.0f };
	Job.Wind  = FVec4{ Wpo.Wind.X, Wpo.Wind.Y, Wpo.Wind.Z, Wpo.Wind.W };
	Job.WindDirection = FVec4{ Wpo.WindDirection.X, Wpo.WindDirection.Y, Wpo.WindDirection.Z,
		Wpo.Tuning.X };
	Job.Range = FVec4{ static_cast<float>(FirstIndex), static_cast<float>(IndexCount),
		static_cast<float>(VertexBase),
		static_cast<float>((InstanceId < KGPUDrivenVisMaxInstances) ? (InstanceId + 1u) : 0u) };
	Job.Flags = FVec4{ static_cast<float>(RasterFlagBits(Flags)), AlphaClipThreshold, TimeSeconds, 0.0f };
	return Job;
}

// ── The determinism contract: the wind model ─────────────────────────────────────────────────────
//
// The kernel evaluates EXACTLY these three lines (same order, same multiplications), so the CPU reference and
// the GPU agree to float rounding rather than "approximately":
//
//     Phase = dot(LocalPosition, WindDirection) * Frequency + Phase + TimeSeconds * Speed
//     Disp  = WindDirection * (Amplitude * sin(Phase)) + vec3(0,1,0) * (Amplitude * 0.5 * sin(Phase * 2))
//
// A phase-dependent `sin` pair (not noise, not a hash) is deliberate: it is the same style of cheap
// vertex-shader wind a UE `SimpleGrassWind` material node evaluates, it is C1-continuous, and -- the reason
// it is the RIGHT model for a machine-checked test -- it has a CLOSED-FORM maximum, which is what makes the
// bounds expansion provably conservative instead of empirically "big enough".

/// @brief The object-space wind displacement of one vertex at `TimeSeconds` (the kernel's exact expression).
[[nodiscard]] inline FVec3 EvaluateWpoDisplacement(const FGPUDrivenWpoParams& Params,
	const FVec3& LocalPosition, float TimeSeconds) noexcept
{
	const float Amplitude = Params.Wind.X;
	const float Frequency = Params.Wind.Y;
	const float Speed     = Params.Wind.Z;
	const float Phase0    = Params.Wind.W;
	if (!(Amplitude != 0.0f))
	{
		return FVec3{};
	}
	FVec3 Direction = FVec3{ Params.WindDirection.X, Params.WindDirection.Y, Params.WindDirection.Z };
	const float DirectionLength = Direction.Length();
	Direction = (DirectionLength > 1.0e-8f) ? (Direction / DirectionLength) : FVec3{ 1.0f, 0.0f, 0.0f };

	const float Phase = (LocalPosition.Dot(Direction) * Frequency) + Phase0 + (TimeSeconds * Speed);
	const float Primary   = Amplitude * std::sin(Phase);
	const float Secondary = Amplitude * 0.5f * std::sin(Phase * 2.0f);
	return (Direction * Primary) + FVec3{ 0.0f, Secondary, 0.0f };
}

/// @brief The analytic maximum of `|EvaluateWpoDisplacement|` over every position and every time.
///
/// `|dir * A sin(p)| <= |A|` and `|up * 0.5 A sin(2p)| <= 0.5|A|`, and the two are orthogonal by
/// construction (`up` is not `dir` unless `dir` is vertical, in which case the second term is vertical too and
/// the triangle inequality still bounds the sum), so `1.5 * |A|` is a hard upper bound -- never a heuristic.
[[nodiscard]] inline float ComputeWpoMaxDisplacement(const FGPUDrivenWpoParams& Params) noexcept
{
	const float Amplitude = std::fabs(Params.Wind.X);
	const float Scale     = (Params.Tuning.X > 0.0f) ? Params.Tuning.X : 1.0f;
	return 1.5f * Amplitude * Scale;
}

/// @brief An axis-aligned box, `Min` / `Max` inclusive.
struct FGPUDrivenRasterBounds
{
	FVec3 Min{};
	FVec3 Max{};

	/// @brief How much the box grew to stay conservative (`0` = the rest bounds already enclosed the field).
	float Padding = 0.0f;

	/// @brief `true` when a WPO bit really grew the box (the observable the acceptance run asserts).
	bool bExpanded = false;

	[[nodiscard]] bool Encloses(const FVec3& Point) const noexcept
	{
		return Point.X >= Min.X && Point.X <= Max.X && Point.Y >= Min.Y && Point.Y <= Max.Y
			&& Point.Z >= Min.Z && Point.Z <= Max.Z;
	}

	[[nodiscard]] FVec3 GetCenter() const noexcept
	{
		return (Min + Max) * 0.5f;
	}

	[[nodiscard]] float GetRadius() const noexcept
	{
		return (Max - Min).Length() * 0.5f;
	}
};

/// @brief The WORLD-space cull bound of one programmable cluster.
///
/// The eight corners of the REST local box are transformed by `Model`; a WPO cluster's box is then padded
/// along every axis by `ComputeWpoMaxDisplacement * ComputeMaxBasisLength(Model)`, which bounds the
/// displacement AFTER the model transform (the field is evaluated in object space, so its world magnitude is
/// at most the model's maximum basis length times the object-space bound -- the same argument the
/// Cluster-LOD instance bound uses).
[[nodiscard]] inline FGPUDrivenRasterBounds ResolveProgrammableClusterBounds(const FMat4& Model,
	const FVec3& LocalMin, const FVec3& LocalExtent, EGPUDrivenRasterFlagsType Flags,
	const FGPUDrivenWpoParams& Wpo) noexcept
{
	FGPUDrivenRasterBounds Bounds{};
	const FVec3 LocalMax = LocalMin + LocalExtent;
	FVec3       Min{ 1.0e30f, 1.0e30f, 1.0e30f };
	FVec3       Max{ -1.0e30f, -1.0e30f, -1.0e30f };
	for (std::uint32_t Corner = 0; Corner < 8u; ++Corner)
	{
		const FVec3 Local{ ((Corner & 1u) != 0u) ? LocalMax.X : LocalMin.X,
			((Corner & 2u) != 0u) ? LocalMax.Y : LocalMin.Y,
			((Corner & 4u) != 0u) ? LocalMax.Z : LocalMin.Z };
		const FVec4 World = Model * FVec4{ Local.X, Local.Y, Local.Z, 1.0f };
		Min.X = (std::min)(Min.X, World.X);
		Min.Y = (std::min)(Min.Y, World.Y);
		Min.Z = (std::min)(Min.Z, World.Z);
		Max.X = (std::max)(Max.X, World.X);
		Max.Y = (std::max)(Max.Y, World.Y);
		Max.Z = (std::max)(Max.Z, World.Z);
	}

	Bounds.Min = Min;
	Bounds.Max = Max;
	if ((RasterFlagBits(Flags) & RasterFlagBits(EGPUDrivenRasterFlagsType::WorldPositionOffset)) != 0u)
	{
		const float Padding = ComputeWpoMaxDisplacement(Wpo) * ComputeMaxBasisLength(Model);
		if (Padding > 0.0f)
		{
			const FVec3 Extend{ Padding, Padding, Padding };
			Bounds.Min     = Min - Extend;
			Bounds.Max     = Max + Extend;
			Bounds.Padding = Padding;
			Bounds.bExpanded = true;
		}
	}
	return Bounds;
}

// ── Masked AlphaClip ────────────────────────────────────────────────────────────────────────────

/// @brief `true` when a masked pixel is DISCARDED (`alpha < threshold`, the UE `OpacityMaskClipValue` test).
///
/// `<`, not `<=`, on purpose: UE's `Clip` node discards strictly below the threshold, so a texture authored
/// with alpha exactly at the cutoff keeps the pixel. A threshold outside `[0, 1]` is clamped so a caller's
/// stray value cannot make the comparison vacuous in the other direction.
[[nodiscard]] inline bool ShouldAlphaClip(float Alpha, float Threshold) noexcept
{
	const float Clamped = (Threshold < 0.0f) ? 0.0f : ((Threshold > 1.0f) ? 1.0f : Threshold);
	return Alpha < Clamped;
}

/// @brief The CPU twin of `texelFetch(uAlphaMask, ivec2(uv * extent), 0).r` (nearest, clamped).
///
/// `uv` outside `[0, 1)` clamps to the border texel instead of wrapping: a wrapped fetch would make a masked
/// card's discard pattern tile, and the acceptance run could then not tell "the mask is sampled" from "the
/// mask is mirrored".
[[nodiscard]] inline std::uint8_t SampleProgrammableAlphaMask(std::span<const std::uint8_t> Mask,
	std::uint32_t MaskWidth, std::uint32_t MaskHeight, const FVec2& UV) noexcept
{
	if (Mask.empty() || MaskWidth == 0u || MaskHeight == 0u)
	{
		return 255u;
	}
	const float U = (UV.X < 0.0f) ? 0.0f : ((UV.X > 1.0f) ? 1.0f : UV.X);
	const float V = (UV.Y < 0.0f) ? 0.0f : ((UV.Y > 1.0f) ? 1.0f : UV.Y);
	std::uint32_t X = static_cast<std::uint32_t>(U * static_cast<float>(MaskWidth));
	std::uint32_t Y = static_cast<std::uint32_t>(V * static_cast<float>(MaskHeight));
	X = (std::min)(X, MaskWidth - 1u);
	Y = (std::min)(Y, MaskHeight - 1u);
	const std::size_t Index = (static_cast<std::size_t>(Y) * MaskWidth) + X;
	return (Index < Mask.size()) ? Mask[Index] : 255u;
}

/// @brief The alpha of one `UNORM8` mask texel (`value / 255`, which Vulkan's UNORM->float is).
[[nodiscard]] inline float DecodeMaskAlpha(std::uint8_t Value) noexcept
{
	return static_cast<float>(Value) * (1.0f / 255.0f);
}

// ── The CPU rasteriser ─────────────────────────────────────────────────────────────────────────

/// @brief What the programmable-raster pass really did (each field a counter, never a re-derivation).
struct FGPUDrivenProgrammableRasterStats
{
	/// @brief Jobs the kernel visited (== the caller's job count, empty jobs included).
	std::uint32_t Clusters = 0;

	/// @brief Triangles inside those jobs.
	std::uint32_t Triangles = 0;

	/// @brief Clusters that carried the `WorldPositionOffset` bit.
	std::uint32_t WpoClusters = 0;

	/// @brief Clusters that carried the `MaskedAlphaClip` bit.
	std::uint32_t MaskedClusters = 0;

	/// @brief Vertices the wind model displaced (`0` when no job carried the WPO bit).
	std::uint32_t WpoDisplacedVertices = 0;

	/// @brief Triangles dropped before setup (a vertex at or behind the eye plane).
	std::uint32_t CulledTriangles = 0;

	/// @brief Pixels a visibility record was written to (an `atomicMax` winner).
	std::uint32_t Pixels = 0;

	/// @brief Fragments that PASSED the mask and attempted the atomic (the kernel's own counter).
	///
	/// `Pixels` is the number of DISTINCT records (a pixel covered twice counts once); `Fragments` is the
	/// number of attempts. The two differ exactly by the overdraw, which is why both are reported: the kernel
	/// can only count attempts (an `atomicMax` has no "I won" channel), so the pixel count is derived from the
	/// buffer on both sides and the two numbers are compared independently.
	std::uint32_t Fragments = 0;

	/// @brief Pixels a masked material discarded before writing a record.
	std::uint32_t MaskedDiscardedPixels = 0;

	/// @brief The largest object-space displacement any vertex received this frame (`0` without WPO).
	float MaxDisplacement = 0.0f;
};

static_assert(std::is_trivially_copyable_v<FGPUDrivenProgrammableRasterStats>,
	"the programmable-raster counters cross the DLL boundary by value: they must stay a POD");

/// @brief The CPU twin of `GPUDriven.ProgrammableRaster`: WPO displacement + masked clip + VisBuffer64.
///
/// The kernel is ONE invocation per job with a sequential triangle loop, and so is this: the two therefore
/// write the same `atomicMax` winners in the same order, which is what makes a pixel-level diff meaningful
/// (a parallel per-triangle kernel would still agree on the RESULT, but not on the visit order a counter
/// such as `CulledTriangles` reports).
///
/// @param Jobs       The clusters (each naming its own window into `Indices` / `Vertices`).
/// @param Vertices   The quantized pool (positions are inside the JOB's own `Min` / `Extent`).
/// @param Indices    The shared 32-bit index pool.
/// @param AlphaMask  `MaskWidth * MaskHeight` `UNORM8` texels (`{}` = every pixel opaque).
/// @param ViewProj   View * Projection (Reverse-Z: `1` = near).
/// @param OutVisBuffer64 `Width * Height` records (`0` = no geometry).
/// @return `false` when a required span is empty or the vis buffer does not match the extent.
[[nodiscard]] inline bool RasterizeProgrammableClusters(
	std::span<const FGPUDrivenProgrammableRasterJob> Jobs,
	std::span<const FGPUDrivenProgrammableVertex> Vertices, std::span<const std::uint32_t> Indices,
	std::span<const std::uint8_t> AlphaMask, std::uint32_t MaskWidth, std::uint32_t MaskHeight,
	const FMat4& ViewProj, std::uint32_t Width, std::uint32_t Height,
	std::span<std::uint64_t> OutVisBuffer64, FGPUDrivenProgrammableRasterStats& OutStats) noexcept
{
	OutStats = FGPUDrivenProgrammableRasterStats{};
	if (Width == 0u || Height == 0u
		|| OutVisBuffer64.size() < static_cast<std::size_t>(Width) * Height)
	{
		return false;
	}
	for (std::uint64_t& Record : OutVisBuffer64)
	{
		Record = 0ull;
	}
	if (Indices.empty() || Vertices.empty())
	{
		return true; // an empty scene is legal: it just writes no record
	}

	const float HalfWidth  = static_cast<float>(Width) * 0.5f;
	const float HalfHeight = static_cast<float>(Height) * 0.5f;
	constexpr float Subpixel = static_cast<float>(KGPUDrivenSubpixelSamples);

	for (const FGPUDrivenProgrammableRasterJob& Job : Jobs)
	{
		++OutStats.Clusters;
		const std::uint32_t EncodedInstance = Job.EncodedInstance();
		if (EncodedInstance == 0u)
		{
			continue; // an empty job slot
		}
		const std::uint32_t InstanceId = EncodedInstance - 1u;
		if (InstanceId >= KGPUDrivenVisMaxInstances)
		{
			continue; // the 12-bit id would alias another instance
		}

		const bool bWpo    = Job.HasWorldPositionOffset();
		const bool bMasked = Job.HasMaskedAlphaClip();
		if (bWpo)
		{
			++OutStats.WpoClusters;
		}
		if (bMasked)
		{
			++OutStats.MaskedClusters;
		}

		const std::uint32_t FirstIndex  = static_cast<std::uint32_t>(Job.Range.X);
		const std::uint32_t IndexCount  = static_cast<std::uint32_t>(Job.Range.Y);
		const std::uint32_t VertexBase  = static_cast<std::uint32_t>(Job.Range.Z);
		const std::uint32_t TriIdBase   = static_cast<std::uint32_t>(Job.Flags.W);
		const FVec3         UnitMin{ Job.Min.X, Job.Min.Y, Job.Min.Z };
		const FVec3         UnitExtent{ Job.Extent.X, Job.Extent.Y, Job.Extent.Z };
		const float         TimeSeconds = Job.Flags.Z;
		const float         ClipThreshold = Job.Flags.Y;

		FGPUDrivenWpoParams Wpo{};
		Wpo.Wind          = Job.Wind;
		Wpo.WindDirection = Job.WindDirection;
		Wpo.Tuning        = FVec4{ Job.WindDirection.W, TimeSeconds, 0.0f, 0.0f };

		const std::uint32_t TriangleCount = IndexCount / 3u;
		for (std::uint32_t Triangle = 0; Triangle < TriangleCount; ++Triangle)
		{
			const std::uint32_t Base = FirstIndex + Triangle * 3u;
			if (static_cast<std::size_t>(Base) + 2u >= Indices.size())
			{
				break;
			}
			const std::uint32_t I0 = Indices[Base + 0u];
			const std::uint32_t I1 = Indices[Base + 1u];
			const std::uint32_t I2 = Indices[Base + 2u];
			if (static_cast<std::size_t>(VertexBase) + I0 >= Vertices.size()
				|| static_cast<std::size_t>(VertexBase) + I1 >= Vertices.size()
				|| static_cast<std::size_t>(VertexBase) + I2 >= Vertices.size())
			{
				continue;
			}
			++OutStats.Triangles;

			const FGPUDrivenProgrammableVertex& V0 = Vertices[VertexBase + I0];
			const FGPUDrivenProgrammableVertex& V1 = Vertices[VertexBase + I1];
			const FGPUDrivenProgrammableVertex& V2 = Vertices[VertexBase + I2];

			FVec3 Local0 = V0.DecodePosition(UnitMin, UnitExtent);
			FVec3 Local1 = V1.DecodePosition(UnitMin, UnitExtent);
			FVec3 Local2 = V2.DecodePosition(UnitMin, UnitExtent);
			FVec2 Uv0 = V0.DecodeUV();
			FVec2 Uv1 = V1.DecodeUV();
			FVec2 Uv2 = V2.DecodeUV();
			if (bWpo)
			{
				const FVec3 D0 = EvaluateWpoDisplacement(Wpo, Local0, TimeSeconds);
				const FVec3 D1 = EvaluateWpoDisplacement(Wpo, Local1, TimeSeconds);
				const FVec3 D2 = EvaluateWpoDisplacement(Wpo, Local2, TimeSeconds);
				Local0 = Local0 + D0;
				Local1 = Local1 + D1;
				Local2 = Local2 + D2;
				OutStats.WpoDisplacedVertices += 3u;
				OutStats.MaxDisplacement = (std::max)(OutStats.MaxDisplacement,
					(std::max)((std::max)(D0.Length(), D1.Length()), D2.Length()));
			}

			const FVec4 W0 = Job.Model * FVec4{ Local0.X, Local0.Y, Local0.Z, 1.0f };
			const FVec4 W1 = Job.Model * FVec4{ Local1.X, Local1.Y, Local1.Z, 1.0f };
			const FVec4 W2 = Job.Model * FVec4{ Local2.X, Local2.Y, Local2.Z, 1.0f };
			const FVec4 C0 = ViewProj * W0;
			const FVec4 C1 = ViewProj * W1;
			const FVec4 C2 = ViewProj * W2;
			if (!(C0.W > 1.0e-6f) || !(C1.W > 1.0e-6f) || !(C2.W > 1.0e-6f))
			{
				++OutStats.CulledTriangles;
				continue;
			}

			const FVec2 S0{ ((C0.X / C0.W) * HalfWidth) + HalfWidth, ((-C0.Y / C0.W) * HalfHeight) + HalfHeight };
			const FVec2 S1{ ((C1.X / C1.W) * HalfWidth) + HalfWidth, ((-C1.Y / C1.W) * HalfHeight) + HalfHeight };
			const FVec2 S2{ ((C2.X / C2.W) * HalfWidth) + HalfWidth, ((-C2.Y / C2.W) * HalfHeight) + HalfHeight };

			const FVec4 Raster0{ S0.X * Subpixel, S0.Y * Subpixel, C0.Z / C0.W, 1.0f };
			const FVec4 Raster1{ S1.X * Subpixel, S1.Y * Subpixel, C1.Z / C1.W, 1.0f };
			const FVec4 Raster2{ S2.X * Subpixel, S2.Y * Subpixel, C2.Z / C2.W, 1.0f };
			const FVec4 Corners[3] = { Raster0, Raster1, Raster2 };

			FRasterTriSetup Setup{};
			if (!SetupTriangleCpu(Corners, 0, 0, static_cast<std::int32_t>(Width),
					static_cast<std::int32_t>(Height), false, Setup))
			{
				continue;
			}

			const std::uint32_t VisId = PackVisId32(InstanceId, TriIdBase + Triangle);
			if (VisId == 0u)
			{
				continue;
			}

			RasterizeTriangleRect(Setup,
				[&](std::int32_t PixelX, std::int32_t PixelY, float EC0, float EC1, float EC2)
				{
					if (bMasked)
					{
						const FVec3 Bary = ComputeRasterBarycentrics(Setup, EC0, EC1, EC2);
						const FVec2 UV{ (Uv0.X * Bary.X) + (Uv1.X * Bary.Y) + (Uv2.X * Bary.Z),
							(Uv0.Y * Bary.X) + (Uv1.Y * Bary.Y) + (Uv2.Y * Bary.Z) };
						const std::uint8_t Texel = SampleProgrammableAlphaMask(AlphaMask, MaskWidth,
							MaskHeight, UV);
						if (ShouldAlphaClip(DecodeMaskAlpha(Texel), ClipThreshold))
						{
							++OutStats.MaskedDiscardedPixels;
							return;
						}
					}
					const float Depth = ComputeRasterDepth(Setup, EC1, EC2);
					const std::size_t Index = (static_cast<std::size_t>(PixelY) * Width)
						+ static_cast<std::size_t>(PixelX);
					if (Index >= OutVisBuffer64.size())
					{
						return;
					}
					++OutStats.Fragments;
					const std::uint64_t Packed = PackVisBuffer64(Depth, VisId);
					if (Packed > OutVisBuffer64[Index])
					{
						if (OutVisBuffer64[Index] == 0ull)
						{
							++OutStats.Pixels;
						}
						OutVisBuffer64[Index] = Packed;
					}
				});
		}
	}
	return true;
}

} // namespace Maho
