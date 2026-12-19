/// @file
/// @brief Shared terrain surface math: height decode, binary64 global grid -> float world position,
///        the extended height grid, per-vertex accumulated normals and orthonormal tangents.
///
/// These helpers are used by BOTH the visual Nanite mesh builder and the heightfield sampler, which
/// is what makes the two 100 % co-sourced. Every formula is a direct port of the UE 5.6 origin named
/// next to it; nothing here is an approximation.
#pragma once

#include <Terrain/TerrainTypes.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace Maho
{
namespace TerrainDetail
{

/// @brief A binary64 three-vector used while accumulating face normals.
struct FTerrainDouble3
{
	double X = 0.0;
	double Y = 0.0;
	double Z = 0.0;
};

/// @brief Global integer grid coordinate along X for a tile-local integer grid sample.
[[nodiscard]] inline std::int64_t TerrainGlobalGridX(const FTerrainTileSource& Source,
	std::int64_t LocalX) noexcept
{
	return static_cast<std::int64_t>(Source.TileCoordX) * static_cast<std::int64_t>(Source.TileQuads)
		+ LocalX;
}

/// @brief Global integer grid coordinate along Z for a tile-local integer grid sample.
[[nodiscard]] inline std::int64_t TerrainGlobalGridZ(const FTerrainTileSource& Source,
	std::int64_t LocalZ) noexcept
{
	return static_cast<std::int64_t>(Source.TileCoordZ) * static_cast<std::int64_t>(Source.TileQuads)
		+ LocalZ;
}

/// @brief World X of a global integer grid column, evaluated in binary64 before the float rounding.
[[nodiscard]] inline double TerrainWorldXDouble(const FTerrainTileSource& Source,
	std::int64_t GlobalGridX) noexcept
{
	return static_cast<double>(Source.WorldOrigin.X)
		+ static_cast<double>(GlobalGridX) * static_cast<double>(Source.QuadSizeMeters);
}

/// @brief World Z of a global integer grid row, evaluated in binary64 before the float rounding.
[[nodiscard]] inline double TerrainWorldZDouble(const FTerrainTileSource& Source,
	std::int64_t GlobalGridZ) noexcept
{
	return static_cast<double>(Source.WorldOrigin.Z)
		+ static_cast<double>(GlobalGridZ) * static_cast<double>(Source.QuadSizeMeters);
}

/// @brief Decodes one 16-bit height sample to world Y (UE 5.6 `LandscapeDataAccess.h:13-14,26-36`).
[[nodiscard]] inline float TerrainHeightMeters(const FTerrainTileSource& Source,
	std::uint16_t EncodedHeight) noexcept
{
	return Source.BaseHeightMeters
		+ (static_cast<float>(EncodedHeight) - 32768.0f) * (Source.HeightScaleMeters * KTerrainHeightZScale);
}

/// @brief World position of one tile-local integer grid sample.
///
/// The shared-edge zero-crack action: both tiles compute the SAME global integer grid coordinate and
/// the same binary64 expression, so the float result is bitwise identical.
[[nodiscard]] inline FVec3 TerrainVertexPosition(const FTerrainTileSource& Source,
	std::int64_t LocalX, std::int64_t LocalZ, std::uint16_t EncodedHeight) noexcept
{
	const double X = TerrainWorldXDouble(Source, TerrainGlobalGridX(Source, LocalX));
	const double Z = TerrainWorldZDouble(Source, TerrainGlobalGridZ(Source, LocalZ));
	FVec3 Position;
	Position.X = static_cast<float>(X);
	Position.Y = TerrainHeightMeters(Source, EncodedHeight);
	Position.Z = static_cast<float>(Z);
	return Position;
}

/// @brief Normalized geometric normal of triangle `(A, B, C)` in binary64.
///
/// The caller passes the corners in the exact winding used by the mesh:
///   tri 0 `(V00, V01, V11)` and tri 1 `(V00, V11, V10)` both have a `+Y` face normal for a
///   heightfield (two triangles share the `(0,0)-(1,1)` diagonal, UE `LandscapeEdit.cpp:4624-4630`,
///   Chaos `HeightField.cpp:937-969`).
/// @return false for a zero-area triangle (the face then contributes no normal).
[[nodiscard]] inline bool TerrainTriangleNormal(const FVec3& A, const FVec3& B, const FVec3& C,
	FTerrainDouble3& Out) noexcept
{
	const double ABx = static_cast<double>(B.X) - static_cast<double>(A.X);
	const double ABy = static_cast<double>(B.Y) - static_cast<double>(A.Y);
	const double ABz = static_cast<double>(B.Z) - static_cast<double>(A.Z);
	const double ACx = static_cast<double>(C.X) - static_cast<double>(A.X);
	const double ACy = static_cast<double>(C.Y) - static_cast<double>(A.Y);
	const double ACz = static_cast<double>(C.Z) - static_cast<double>(A.Z);
	const double Nx = ABy * ACz - ABz * ACy;
	const double Ny = ABz * ACx - ABx * ACz;
	const double Nz = ABx * ACy - ABy * ACx;
	const double LengthSq = Nx * Nx + Ny * Ny + Nz * Nz;
	if (!(LengthSq > 0.0))
	{
		Out = FTerrainDouble3{};
		return false;
	}
	const double Inverse = 1.0 / std::sqrt(LengthSq);
	Out.X = Nx * Inverse;
	Out.Y = Ny * Inverse;
	Out.Z = Nz * Inverse;
	return true;
}

/// @brief Same as `TerrainTriangleNormal`, rounded once to float for heightfield face queries.
[[nodiscard]] inline FVec3 TerrainTriangleFaceNormal(const FVec3& A, const FVec3& B, const FVec3& C) noexcept
{
	FTerrainDouble3 Normal;
	if (!TerrainTriangleNormal(A, B, C, Normal))
	{
		return FVec3{ 0.0f, 1.0f, 0.0f };
	}
	return FVec3{ static_cast<float>(Normal.X), static_cast<float>(Normal.Y),
		static_cast<float>(Normal.Z) };
}

/// @brief Orthonormal unit tangent for `Normal`: `T = normalize(AxisX - dot(AxisX, N) * N)`.
///
/// Evaluated in binary64 from the float normal, then rounded once. The stored float normal is first
/// re-normalised in binary64: `FFrameAudit` compares the dot product against a `2 * float_epsilon`
/// tolerance, and an un-normalised stored normal amplifies the dot error by `1 / |projection|`
/// whenever the surface is steep (UE landscapes routinely reach nearly horizontal normals).
/// `AxisZ` is the fallback when the X projection degenerates. The result satisfies the strict
/// `GeometryHierarchyValidation.h:377-393` (`FFrameAudit`) audit.
[[nodiscard]] inline FVec4 TerrainTangentForNormal(const FVec3& Normal) noexcept
{
	const double Nx = static_cast<double>(Normal.X);
	const double Ny = static_cast<double>(Normal.Y);
	const double Nz = static_cast<double>(Normal.Z);
	const double NormalLengthSq = Nx * Nx + Ny * Ny + Nz * Nz;
	if (!(NormalLengthSq > 0.0))
	{
		return FVec4{ 1.0f, 0.0f, 0.0f, 1.0f };
	}
	const double NormalInverse = 1.0 / std::sqrt(NormalLengthSq);
	const double Ux = Nx * NormalInverse;
	const double Uy = Ny * NormalInverse;
	const double Uz = Nz * NormalInverse;
	double Tx = 1.0 - Ux * Ux;
	double Ty = -Ux * Uy;
	double Tz = -Ux * Uz;
	double LengthSq = Tx * Tx + Ty * Ty + Tz * Tz;
	if (!(LengthSq > 1.0e-12))
	{
		Tx = -Uz * Ux;
		Ty = -Uz * Uy;
		Tz = 1.0 - Uz * Uz;
		LengthSq = Tx * Tx + Ty * Ty + Tz * Tz;
	}
	if (!(LengthSq > 0.0))
	{
		return FVec4{ 1.0f, 0.0f, 0.0f, 1.0f };
	}
	const double Inverse = 1.0 / std::sqrt(LengthSq);
	return FVec4{ static_cast<float>(Tx * Inverse), static_cast<float>(Ty * Inverse),
		static_cast<float>(Tz * Inverse), 1.0f };
}

/// @brief The tile height array extended by the optional one-ring (`-1 .. TileQuads + 1`).
struct FTerrainHeightGrid
{
	std::int64_t TileQuads = 0;
	std::int64_t TileVerts = 0;
	std::int64_t Dimension = 0;
	std::vector<std::uint16_t> Heights;
	std::vector<std::uint8_t> Valid;

	[[nodiscard]] bool Contains(std::int64_t X, std::int64_t Z) const noexcept
	{
		return X >= -1 && Z >= -1 && X <= TileQuads + 1 && Z <= TileQuads + 1;
	}

	[[nodiscard]] std::size_t Index(std::int64_t X, std::int64_t Z) const noexcept
	{
		return static_cast<std::size_t>((Z + 1) * Dimension + (X + 1));
	}

	[[nodiscard]] bool Get(std::int64_t X, std::int64_t Z, std::uint16_t& OutHeight) const noexcept
	{
		if (!Contains(X, Z)) return false;
		const std::size_t At = Index(X, Z);
		if (!Valid[At]) return false;
		OutHeight = Heights[At];
		return true;
	}

	void Set(std::int64_t X, std::int64_t Z, std::uint16_t InHeight) noexcept
	{
		const std::size_t At = Index(X, Z);
		Heights[At] = InHeight;
		Valid[At] = 1u;
	}
};

/// @brief Builds the extended height grid from the tile source and its optional one-ring.
[[nodiscard]] inline bool BuildTerrainHeightGrid(const FTerrainTileSource& Source,
	FTerrainHeightGrid& Out)
{
	if (!Source.IsValid()) return false;
	const std::int64_t Quads = static_cast<std::int64_t>(Source.TileQuads);
	const std::int64_t Verts = Quads + 1;
	const std::int64_t Dimension = Verts + 2;
	Out.TileQuads = Quads;
	Out.TileVerts = Verts;
	Out.Dimension = Dimension;
	Out.Heights.assign(static_cast<std::size_t>(Dimension * Dimension), 0u);
	Out.Valid.assign(static_cast<std::size_t>(Dimension * Dimension), 0u);

	for (std::int64_t Z = 0; Z < Verts; ++Z)
	{
		for (std::int64_t X = 0; X < Verts; ++X)
		{
			const std::size_t At = static_cast<std::size_t>(Z) * static_cast<std::size_t>(Verts)
				+ static_cast<std::size_t>(X);
			Out.Set(X, Z, Source.Heights[At]);
		}
	}
	const FTerrainBorderRing& Ring = Source.BorderRing;
	if (Ring.bHasNegX)
	{
		for (std::int64_t Z = 0; Z < Verts; ++Z)
			Out.Set(-1, Z, Ring.NegX[static_cast<std::size_t>(Z)]);
	}
	if (Ring.bHasPosX)
	{
		for (std::int64_t Z = 0; Z < Verts; ++Z)
			Out.Set(Quads + 1, Z, Ring.PosX[static_cast<std::size_t>(Z)]);
	}
	if (Ring.bHasNegZ)
	{
		for (std::int64_t X = 0; X < Verts; ++X)
			Out.Set(X, -1, Ring.NegZ[static_cast<std::size_t>(X)]);
	}
	if (Ring.bHasPosZ)
	{
		for (std::int64_t X = 0; X < Verts; ++X)
			Out.Set(X, Quads + 1, Ring.PosZ[static_cast<std::size_t>(X)]);
	}
	if (Ring.bHasCornerNN) Out.Set(-1, -1, Ring.CornerNN);
	if (Ring.bHasCornerPN) Out.Set(Quads + 1, -1, Ring.CornerPN);
	if (Ring.bHasCornerNP) Out.Set(-1, Quads + 1, Ring.CornerNP);
	if (Ring.bHasCornerPP) Out.Set(Quads + 1, Quads + 1, Ring.CornerPP);
	return true;
}

/// @brief Computes every tile vertex normal by accumulating the normalized incident face normals.
///
/// This is the direct port of UE 5.6 `LandscapeEditInterface.cpp:304-321` (per-triangle normal
/// accumulation matching the triangulation) extended with the optional one-ring so a shared border
/// vertex sees the same six incident triangles as its neighbour. Iteration order is the global quad
/// order, identical for both tiles, so the accumulation is bitwise identical across the seam.
///
/// @param OutNormals Length must be `TileVerts * TileVerts` (row-major `z * TileVerts + x`).
[[nodiscard]] inline bool ComputeTerrainTileNormals(const FTerrainTileSource& Source,
	std::span<FVec3> OutNormals)
{
	const std::int64_t Quads = static_cast<std::int64_t>(Source.TileQuads);
	const std::int64_t Verts = Quads + 1;
	if (static_cast<std::int64_t>(OutNormals.size()) != Verts * Verts)
		return false;
	FTerrainHeightGrid Grid;
	if (!BuildTerrainHeightGrid(Source, Grid)) return false;

	std::vector<FTerrainDouble3> Accumulator(OutNormals.size());
	const auto Add = [&](std::int64_t X, std::int64_t Z, const FTerrainDouble3& Normal)
	{
		if (X < 0 || Z < 0 || X >= Verts || Z >= Verts) return;
		FTerrainDouble3& Sum = Accumulator[static_cast<std::size_t>(Z) * static_cast<std::size_t>(Verts)
			+ static_cast<std::size_t>(X)];
		Sum.X += Normal.X;
		Sum.Y += Normal.Y;
		Sum.Z += Normal.Z;
	};

	for (std::int64_t QZ = -1; QZ <= Quads; ++QZ)
	{
		for (std::int64_t QX = -1; QX <= Quads; ++QX)
		{
			std::uint16_t H00 = 0;
			std::uint16_t H10 = 0;
			std::uint16_t H01 = 0;
			std::uint16_t H11 = 0;
			if (!Grid.Get(QX, QZ, H00) || !Grid.Get(QX + 1, QZ, H10)
				|| !Grid.Get(QX, QZ + 1, H01) || !Grid.Get(QX + 1, QZ + 1, H11))
			{
				continue;
			}
			const FVec3 V00 = TerrainVertexPosition(Source, QX, QZ, H00);
			const FVec3 V10 = TerrainVertexPosition(Source, QX + 1, QZ, H10);
			const FVec3 V01 = TerrainVertexPosition(Source, QX, QZ + 1, H01);
			const FVec3 V11 = TerrainVertexPosition(Source, QX + 1, QZ + 1, H11);

			FTerrainDouble3 FaceNormal;
			if (TerrainTriangleNormal(V00, V01, V11, FaceNormal))
			{
				Add(QX, QZ, FaceNormal);
				Add(QX, QZ + 1, FaceNormal);
				Add(QX + 1, QZ + 1, FaceNormal);
			}
			if (TerrainTriangleNormal(V00, V11, V10, FaceNormal))
			{
				Add(QX, QZ, FaceNormal);
				Add(QX + 1, QZ + 1, FaceNormal);
				Add(QX + 1, QZ, FaceNormal);
			}
		}
	}

	for (std::size_t At = 0; At < OutNormals.size(); ++At)
	{
		const FTerrainDouble3& Sum = Accumulator[At];
		const double LengthSq = Sum.X * Sum.X + Sum.Y * Sum.Y + Sum.Z * Sum.Z;
		if (!(LengthSq > 0.0))
		{
			OutNormals[At] = FVec3{ 0.0f, 1.0f, 0.0f };
			continue;
		}
		const double Inverse = 1.0 / std::sqrt(LengthSq);
		OutNormals[At] = FVec3{ static_cast<float>(Sum.X * Inverse),
			static_cast<float>(Sum.Y * Inverse), static_cast<float>(Sum.Z * Inverse) };
	}
	return true;
}

} // namespace TerrainDetail
} // namespace Maho
