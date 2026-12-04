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

} // namespace Maho::GPUDriven::Hzb
