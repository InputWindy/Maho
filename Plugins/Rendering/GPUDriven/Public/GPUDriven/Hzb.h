/// @file
/// @brief The hierarchical-Z (HZB) reference implementation and its conservative contract.
///
/// Why a CPU reference lives in the plugin: the GPU kernel is a GLSL string, so nothing in the compiler
/// checks that it builds the pyramid the cull pass assumes. This file states the contract ONCE — level
/// sizing, the conservative MIN reduction, the odd-extent edge rule — and the unit test pins it. The
/// compute shader is then verified against these numbers rather than against intuition.
///
/// Contract (each clause is load-bearing for "occlusion culling never drops a visible instance"):
///   - **Reverse-Z** (`1` = near, `0` = far): a parent texel is the MIN of the children it covers, i.e.
///     the FARTHEST occluder in that block. Comparing `objectNearZ < parentZ` answers "is the whole box
///     behind everything in this region?" — under Reverse-Z a smaller value is farther, so MIN is the
///     conservative reduction (MAX would be the standard-depth rule and is NOT interchangeable).
///   - **Quantization direction (NM-14)**: the GPU transports depth through an `R8G8B8A8_UNorm` pair as a
///     16-bit fixed-point value in `R` (high byte) / `G` (low byte). A depth that is not exactly
///     representable must pick a side, and the ONLY safe side is "farther": `EncodeDepth16` therefore
///     FLOORS an OCCLUDER (`1e-3` becomes `65` instead of `66`), because under Reverse-Z a smaller value
///     is farther — the encoded occluder can only move AWAY from the camera, which makes
///     `objectNear < occluder` strictly harder to satisfy, never easier. The mirrored rule for the
///     OBJECT's near depth is the other way round (`EncodeObjectNearDepth16` CEILS): an object must never
///     be reported farther than it is, or a bound that merely touches an occluder gets culled.
///     Rounding either value to NEAREST (the previous `+ 0.5`) pushed half of every quantization step
///     toward the camera — that is exactly how a touching bound became a false cull.
///   - **Odd extents**: a parent at the right/bottom edge covers a 2x2 block that is partially outside the
///     level. The missing children are IGNORED (clamp-to-edge), which under MIN can only make the parent
///     LARGER (= nearer / more occluding) and therefore the occlusion test STRICTER -- the safe direction.
///     Filling them with `0.0` would instead saturate every odd level to `0.0` (all-far) and silently
///     disable culling there.
///   - **Level count**: `floor(log2(max(W, H))) + 1`, so the top level is a single texel.
///   - **Conservative test**: an instance is rejected only when its nearest depth is strictly SMALLER
///     than the farthest occluder in every texel of its rectangle (`MaxZ < parentZ`, where `MaxZ` is the
///     Reverse-Z near end and `parentZ` the MIN-reduced far occluder). Anything ambiguous stays.
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace Maho::GPUDriven::Hzb
{

/// @brief One level of the pyramid (row-major, `Width * Height` floats).
struct FHzbLevel
{
	std::uint32_t      Width  = 0;
	std::uint32_t      Height = 0;
	std::vector<float> Depth;
};

/// @brief The full pyramid, level 0 = the source depth (copied, not referenced).
struct FHzbPyramid
{
	std::vector<FHzbLevel> Levels;

	[[nodiscard]] bool IsValid() const noexcept
	{
		return !Levels.empty() && Levels[0].Width > 0 && Levels[0].Height > 0;
	}

	[[nodiscard]] std::uint32_t GetLevelCount() const noexcept
	{
		return static_cast<std::uint32_t>(Levels.size());
	}
};

// ── 16-bit fixed-point depth (the transport the GPU kernels and the cull agree on) ────────────────

/// @brief The 16-bit fixed-point quantum of the RGBA8 HZB transport (`65535`).
inline constexpr std::uint32_t KHzbDepthQuantMax = 65535u;

/// @brief Reverse-Z depth -> the 16-bit OCCLUDER encoding, rounded AWAY from the near plane (`floor`).
///
/// The one rule NM-14 exists for: under Reverse-Z a SMALLER value is FARTHER, so flooring can only move an
/// occluder AWAY from the camera. The encoded occluder is therefore never nearer than the real one and the
/// occlusion test can only keep MORE instances — strictly conservative, never a false cull.
///
/// A NaN / non-finite input encodes to `0` (the far plane), i.e. "this texel occludes nothing", which is
/// also the safe direction.
[[nodiscard]] inline std::uint16_t EncodeDepth16(float ReverseZDepth) noexcept
{
	const float Clamped = (ReverseZDepth > 0.0f)
		? ((ReverseZDepth < 1.0f) ? ReverseZDepth : 1.0f)
		: 0.0f;
	return static_cast<std::uint16_t>(std::floor(Clamped * static_cast<float>(KHzbDepthQuantMax)));
}

/// @brief Reverse-Z depth -> the 16-bit OBJECT NEAR-DEPTH encoding, rounded TOWARD the far plane (`ceil`).
///
/// The mirror image of `EncodeDepth16`: the object's near depth is the value that must stay LARGE under
/// Reverse-Z (near == 1), so truncating it (a plain `uint(x)` cast) would report an object as farther than
/// it is and cull a bound that merely touches its occluder. Ceiling costs at most one quantum of culling
/// and can never remove a visible instance.
[[nodiscard]] inline std::uint16_t EncodeObjectNearDepth16(float ReverseZDepth) noexcept
{
	const float Clamped = (ReverseZDepth > 0.0f)
		? ((ReverseZDepth < 1.0f) ? ReverseZDepth : 1.0f)
		: 0.0f;
	return static_cast<std::uint16_t>(std::ceil(Clamped * static_cast<float>(KHzbDepthQuantMax)));
}

/// @brief Inverse of `EncodeDepth16` (`V / 65535`, the exact inverse the shader decodes with).
[[nodiscard]] inline float DecodeDepth16(std::uint16_t Value) noexcept
{
	return static_cast<float>(Value) / static_cast<float>(KHzbDepthQuantMax);
}

/// @brief The RGBA8 transport encoding: `R` = high byte, `G` = low byte, `B` = 0, `A` = 255.
///
/// A raw pointer (not a reference-to-array) so a test can walk a `std::vector<std::byte>` readback with a
/// `reinterpret_cast` instead of copying it into a typed array first.
inline void PackDepth16Rgba8(std::uint16_t Value, std::uint8_t* OutRgba8) noexcept
{
	if (OutRgba8 == nullptr)
	{
		return;
	}
	OutRgba8[0] = static_cast<std::uint8_t>(Value >> 8u);
	OutRgba8[1] = static_cast<std::uint8_t>(Value & 0xFFu);
	OutRgba8[2] = 0u;
	OutRgba8[3] = 255u;
}

/// @brief Inverse of `PackDepth16Rgba8` (the expression both cull kernels decode with).
[[nodiscard]] inline std::uint16_t UnpackDepth16Rgba8(const std::uint8_t* InRgba8) noexcept
{
	if (InRgba8 == nullptr)
	{
		return 0u;
	}
	return static_cast<std::uint16_t>((static_cast<std::uint32_t>(InRgba8[0]) << 8u)
		| static_cast<std::uint32_t>(InRgba8[1]));
}

/// @brief `floor(log2(max(W, H))) + 1` — the number of levels until a 1x1 top.
[[nodiscard]] inline std::uint32_t ComputeLevelCount(std::uint32_t Width, std::uint32_t Height) noexcept
{
	std::uint32_t Longest = (Width > Height) ? Width : Height;
	std::uint32_t Levels  = 1;
	while (Longest > 1u)
	{
		Longest >>= 1u;
		++Levels;
	}
	return Levels;
}

/// @brief Builds the pyramid: level 0 is `Source`, every parent is the MIN of its 2x2 children.
///
/// @param Source        `Width * Height` Reverse-Z depth values (`1` near .. `0` far).
/// @param Width/Height  Source extents (both `>= 1`).
/// @return A pyramid whose levels are always non-empty; an empty `Source` yields an invalid pyramid.
[[nodiscard]] inline FHzbPyramid BuildPyramid(const float* Source, std::uint32_t Width,
	std::uint32_t Height)
{
	FHzbPyramid Pyramid;
	if (Source == nullptr || Width == 0u || Height == 0u)
	{
		return Pyramid;
	}

	FHzbLevel Base;
	Base.Width  = Width;
	Base.Height = Height;
	Base.Depth.assign(Source, Source + static_cast<std::size_t>(Width) * Height);
	Pyramid.Levels.push_back(std::move(Base));

	const std::uint32_t LevelCount = ComputeLevelCount(Width, Height);
	for (std::uint32_t Level = 1; Level < LevelCount; ++Level)
	{
		const FHzbLevel& Child = Pyramid.Levels[Level - 1u];
		FHzbLevel        Parent;
		Parent.Width  = (Child.Width > 1u) ? (Child.Width / 2u) : 1u;
		Parent.Height = (Child.Height > 1u) ? (Child.Height / 2u) : 1u;
		Parent.Depth.assign(static_cast<std::size_t>(Parent.Width) * Parent.Height, 1.0f);

		for (std::uint32_t Y = 0; Y < Parent.Height; ++Y)
		{
			for (std::uint32_t X = 0; X < Parent.Width; ++X)
			{
				// `1.0` is the near end: as the identity of the MIN reduction it lets the first real
				// child take over, so an incomplete block still reduces to the MIN of the children it has.
				float Minimum = 1.0f;
				for (std::uint32_t OffsetY = 0; OffsetY < 2u; ++OffsetY)
				{
					for (std::uint32_t OffsetX = 0; OffsetX < 2u; ++OffsetX)
					{
						const std::uint32_t ChildX = X * 2u + OffsetX;
						const std::uint32_t ChildY = Y * 2u + OffsetY;
						if (ChildX >= Child.Width || ChildY >= Child.Height)
						{
							// An odd extent leaves the last block incomplete. Those children are IGNORED
							// (clamp-to-edge semantics) rather than treated as `0.0`: substituting the
							// farthest value would saturate every odd level to 0.0 (all-far) and make
							// those levels useless, while ignoring them can only make the parent LARGER
							// (= nearer) -- i.e. the occlusion test STRICTER, which still never drops a
							// visible instance.
							continue;
						}
						const float Value =
							Child.Depth[static_cast<std::size_t>(ChildY) * Child.Width + ChildX];
						Minimum = (Value < Minimum) ? Value : Minimum;
					}
				}
				Parent.Depth[static_cast<std::size_t>(Y) * Parent.Width + X] = Minimum;
			}
		}
		Pyramid.Levels.push_back(std::move(Parent));
	}
	return Pyramid;
}

/// @brief The conservative occlusion test for one axis-aligned depth interval over a screen rectangle.
///
/// @param Pyramid           A pyramid built by `BuildPyramid`.
/// @param MinZ / MaxZ       The instance's depth interval in Reverse-Z (near = 1, far = 0), i.e.
///                           `MinZ` is the FAR end and `MaxZ` the NEAR end (`MinZ <= MaxZ`).
/// @param MinX/MaxX/MinY/MaxY The screen-space rectangle in NORMALIZED `[0, 1]` coordinates.
/// @return `true` when the interval is FULLY behind the occluders in every texel of that rectangle
///         (i.e. it may be culled). `false` means "keep it" — the safe answer, always.
/// @note The test walks level 0 only: a production cull picks the level whose texel size matches the
///       rectangle, which `SelectLevel` does. Both must agree, which is why the unit test exercises both.
[[nodiscard]] inline bool IsOccluded(const FHzbPyramid& Pyramid, float MinZ, float MaxZ, float MinX,
	float MaxX, float MinY, float MaxY) noexcept
{
	if (!Pyramid.IsValid() || !(MinZ <= MaxZ))
	{
		return false;
	}
	const FHzbLevel& Level = Pyramid.Levels[0];
	if (!(MaxX > MinX) || !(MaxY > MinY))
	{
		return false;
	}

	const auto ToTexelX = [&Level](float Unit)
	{
		const float Scaled = Unit * static_cast<float>(Level.Width);
		const auto  Value  = static_cast<std::int32_t>(Scaled);
		return (Value < 0) ? 0 : ((Value >= static_cast<std::int32_t>(Level.Width))
			? static_cast<std::int32_t>(Level.Width) - 1 : Value);
	};
	const auto ToTexelY = [&Level](float Unit)
	{
		const float Scaled = Unit * static_cast<float>(Level.Height);
		const auto  Value  = static_cast<std::int32_t>(Scaled);
		return (Value < 0) ? 0 : ((Value >= static_cast<std::int32_t>(Level.Height))
			? static_cast<std::int32_t>(Level.Height) - 1 : Value);
	};

	const std::int32_t FirstX = ToTexelX(MinX);
	const std::int32_t LastX  = ToTexelX(MaxX - 1.0e-6f);
	const std::int32_t FirstY = ToTexelY(MinY);
	const std::int32_t LastY  = ToTexelY(MaxY - 1.0e-6f);

	for (std::int32_t Y = FirstY; Y <= LastY; ++Y)
	{
		for (std::int32_t X = FirstX; X <= LastX; ++X)
		{
			const float Occluder = Level.Depth[static_cast<std::size_t>(Y) * Level.Width + X];
			// Reverse-Z: a SMALLER value is FARTHER. Reject only when the NEAREST point of the box
			// (`MaxZ`, the largest depth it can produce) is still strictly smaller than the farthest
			// occluder in this texel. `<` (not `<=`) keeps a touching box: a tie means "ambiguous", and
			// ambiguity keeps.
			if (!(MaxZ < Occluder))
			{
				return false;
			}
		}
	}
	return true;
}

/// @brief The pyramid level whose texel is closest to (but not smaller than) a screen rectangle.
///
/// Choosing the matching level is what makes HZB cheap: one texel fetch covers a large rectangle instead
/// of walking every level-0 texel. `Area` is the rectangle's area in normalized units.
[[nodiscard]] inline std::uint32_t SelectLevel(const FHzbPyramid& Pyramid, float Area) noexcept
{
	if (!Pyramid.IsValid() || !(Area > 0.0f))
	{
		return 0;
	}
	const float SourceArea = 1.0f / static_cast<float>(Pyramid.Levels[0].Width)
		/ static_cast<float>(Pyramid.Levels[0].Height);
	if (!(Area > SourceArea))
	{
		return 0;
	}
	// A level-L texel covers 4^L source texels, so the largest level whose texel still FITS inside the
	// rectangle is floor(0.5 * log2(Area / SourceArea)). Overshooting would hide holes behind a texel that
	// spans more than the box itself.
	const float Ratio = Area / SourceArea;
	const auto  Level = static_cast<std::uint32_t>(
		(0.5f * static_cast<float>(std::log2(static_cast<double>(Ratio)))));
	const std::uint32_t LastLevel = Pyramid.GetLevelCount() - 1u;
	return (Level < LastLevel) ? Level : LastLevel;
}

// ── The QUANTIZED pyramid: the byte-exact mirror of the two GPU kernels (NM-14) ──────────────────

/// @brief One level of the 16-bit pyramid (`Width * Height` quantized depths, row-major).
struct FHzbLevel16
{
	std::uint32_t              Width  = 0;
	std::uint32_t              Height = 0;
	std::vector<std::uint16_t> Depth;
};

/// @brief The 16-bit pyramid whose values are EXACTLY the ones `KHzbShader` writes / the cull decodes.
struct FHzbPyramid16
{
	std::vector<FHzbLevel16> Levels;

	[[nodiscard]] bool IsValid() const noexcept
	{
		return !Levels.empty() && Levels[0].Width > 0u && Levels[0].Height > 0u;
	}

	[[nodiscard]] std::uint32_t GetLevelCount() const noexcept
	{
		return static_cast<std::uint32_t>(Levels.size());
	}
};

/// @brief `BuildPyramid` in the 16-bit domain: the CPU twin of `KHzbShader`, byte for byte.
///
/// Why a second implementation instead of a float reference: the GPU can only hand back an RGBA8 image, so
/// a regression that compares "the kernel" against "the reference" must compare QUANTIZED integers. Running
/// this over `EncodeDepth16`-encoded input and asserting equality against the readback is the only
/// formulation in which a one-LSB change (e.g. reverting the `floor` above to `round`) cannot slip through.
///
/// The reduction is the documented one: `65535` is the MIN identity (a block whose children are all missing
/// stays "near / never an occluder"), and a child outside an odd extent is IGNORED — never substituted
/// with `0` (which would saturate every odd level to all-far and silently disable culling there).
[[nodiscard]] inline FHzbPyramid16 BuildPyramidQuantized(const std::uint16_t* Source16,
	std::uint32_t Width, std::uint32_t Height)
{
	FHzbPyramid16 Pyramid;
	if (Source16 == nullptr || Width == 0u || Height == 0u)
	{
		return Pyramid;
	}

	FHzbLevel16 Base;
	Base.Width  = Width;
	Base.Height = Height;
	Base.Depth.assign(Source16, Source16 + static_cast<std::size_t>(Width) * Height);
	Pyramid.Levels.push_back(std::move(Base));

	const std::uint32_t LevelCount = ComputeLevelCount(Width, Height);
	for (std::uint32_t Level = 1; Level < LevelCount; ++Level)
	{
		const FHzbLevel16& Child = Pyramid.Levels[Level - 1u];
		FHzbLevel16        Parent;
		Parent.Width  = (Child.Width > 1u) ? (Child.Width / 2u) : 1u;
		Parent.Height = (Child.Height > 1u) ? (Child.Height / 2u) : 1u;
		Parent.Depth.assign(static_cast<std::size_t>(Parent.Width) * Parent.Height,
			static_cast<std::uint16_t>(KHzbDepthQuantMax));

		for (std::uint32_t Y = 0; Y < Parent.Height; ++Y)
		{
			for (std::uint32_t X = 0; X < Parent.Width; ++X)
			{
				std::uint32_t Minimum = KHzbDepthQuantMax;
				for (std::uint32_t OffsetY = 0; OffsetY < 2u; ++OffsetY)
				{
					for (std::uint32_t OffsetX = 0; OffsetX < 2u; ++OffsetX)
					{
						const std::uint32_t ChildX = X * 2u + OffsetX;
						const std::uint32_t ChildY = Y * 2u + OffsetY;
						if (ChildX >= Child.Width || ChildY >= Child.Height)
						{
							continue; // clamp-to-edge: a missing child can only make the parent NEARER
						}
						const std::uint32_t Value =
							Child.Depth[static_cast<std::size_t>(ChildY) * Child.Width + ChildX];
						Minimum = (Value < Minimum) ? Value : Minimum;
					}
				}
				Parent.Depth[static_cast<std::size_t>(Y) * Parent.Width + X] =
					static_cast<std::uint16_t>(Minimum);
			}
		}
		Pyramid.Levels.push_back(std::move(Parent));
	}
	return Pyramid;
}

/// @brief `IsOccluded` in the 16-bit domain, on level 0 (the same `Near16 < MinOccluder` compare).
///
/// This is the predicate BOTH cull kernels evaluate (`OccludedByPyramid`) minus the adaptive level choice
/// and the five-sample footprint, so a unit test can pin the QUANTIZED comparison itself: the quantized
/// pyramid must never report "occluded" where the float-reference `IsOccluded` says "keep".
[[nodiscard]] inline bool IsOccludedQuantized(const FHzbPyramid16& Pyramid, std::uint16_t ObjectNear16,
	float MinX, float MaxX, float MinY, float MaxY) noexcept
{
	if (!Pyramid.IsValid() || !(MaxX > MinX) || !(MaxY > MinY))
	{
		return false;
	}
	const FHzbLevel16& Level = Pyramid.Levels[0];

	const auto ToTexel = [](float Unit, std::uint32_t Extent)
	{
		const float        Scaled = Unit * static_cast<float>(Extent);
		const std::int32_t Value  = static_cast<std::int32_t>(Scaled);
		return (Value < 0) ? 0 : ((Value >= static_cast<std::int32_t>(Extent))
			? static_cast<std::int32_t>(Extent) - 1 : Value);
	};

	const std::int32_t FirstX = ToTexel(MinX, Level.Width);
	const std::int32_t LastX  = ToTexel(MaxX - 1.0e-6f, Level.Width);
	const std::int32_t FirstY = ToTexel(MinY, Level.Height);
	const std::int32_t LastY  = ToTexel(MaxY - 1.0e-6f, Level.Height);

	for (std::int32_t Y = FirstY; Y <= LastY; ++Y)
	{
		for (std::int32_t X = FirstX; X <= LastX; ++X)
		{
			const std::uint32_t Occluder = static_cast<std::uint32_t>(
				Level.Depth[static_cast<std::size_t>(Y) * Level.Width + X]);
			// Reverse-Z: reject only when the object's NEAREST depth is still strictly FARTHER than the
			// farthest occluder in this texel. `<` keeps a touching box (ambiguity keeps).
			if (!(static_cast<std::uint32_t>(ObjectNear16) < Occluder))
			{
				return false;
			}
		}
	}
	return true;
}

} // namespace Maho::GPUDriven::Hzb
