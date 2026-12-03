/// @file
/// @brief `PCGGeom.dll` core: the module lifecycle, the shared value helpers every builder uses, and the
///        attribute / weathering / batching half of `IPCGGeomService`.
///
/// Structure (why it is shaped this way):
///   - **No state at all.** The service is a pure function table: no cache, no table, no lock, so every
///     method is `const` and two threads may build meshes at the same time with zero contention.
///   - **One appending convention.** Every builder (primitives, extrusion, rig merge) goes through
///     `Detail::AppendVertex` / `AppendTriangle` / `AppendQuad` and ends with `Detail::FinalizeMesh`, so
///     "unit normals + orthogonal unit tangents + world-scale UV0 + zero-based indices" is enforced in
///     exactly one place instead of in eight.
///   - **Tangents are derived, never authored.** A primitive only has to produce positions, normals and
///     UVs; `ComputeTangentsFromUV` turns them into a Mikk-style frame (with a stable fallback for a
///     degenerate UV triangle), which is what the local vertex factory uploads.
///   - **Deterministic noise.** `HashLattice` is a fixed integer hash, so `SampleValueNoise3D` returns
///     bit-identical values on every run, in every module, on every machine.
#include "PCGGeomInternal.h"

#include <Log/ILog.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <utility>

namespace Maho::PCGGeom::Detail
{

namespace
{

/// @brief The quintic fade `6t^5 - 15t^4 + 10t^3` (a C2-continuous interpolation weight).
[[nodiscard]] float Fade(float T) noexcept
{
	return T * T * T * (T * ((T * 6.0f) - 15.0f) + 10.0f);
}

/// @brief One lattice corner mapped to `[-1, 1]` (24 bits of the hash, never a full 32-bit cast).
[[nodiscard]] float CornerValue(std::int32_t X, std::int32_t Y, std::int32_t Z,
	std::uint32_t Seed) noexcept
{
	const std::uint32_t Bits = HashLattice(X, Y, Z, Seed) & 0x00FFFFFFu;
	return (static_cast<float>(Bits) / 8388607.5f) - 1.0f;
}

/// @brief `V` clamped into `[0, 1]` (a NaN becomes `0`, never a propagating NaN).
[[nodiscard]] float Saturate(float V) noexcept
{
	if (!(V > 0.0f))
	{
		return 0.0f;
	}
	return (V < 1.0f) ? V : 1.0f;
}

/// @brief A scale component that is usable as a divisor (`0` becomes a tiny signed value).
[[nodiscard]] float SafeScaleComponent(float V) noexcept
{
	if (!std::isfinite(V))
	{
		return 1.0f;
	}
	if (V < 0.0f)
	{
		return (V > -1.0e-6f) ? -1.0e-6f : V;
	}
	return (V < 1.0e-6f) ? 1.0e-6f : V;
}

} // namespace

bool IsFinite3(const FVec3& Value) noexcept
{
	return std::isfinite(Value.X) && std::isfinite(Value.Y) && std::isfinite(Value.Z);
}

FVec3 SafeUnit(const FVec3& Value, const FVec3& Fallback) noexcept
{
	if (!IsFinite3(Value))
	{
		return Fallback;
	}
	const float LengthSq = Value.LengthSq();
	if (!(LengthSq > KMathEpsilonSq))
	{
		return Fallback;
	}
	const float Inverse = 1.0f / std::sqrt(LengthSq);
	return FVec3{ Value.X * Inverse, Value.Y * Inverse, Value.Z * Inverse };
}

void BuildBasis(const FVec3& Axis, FVec3& OutU, FVec3& OutV) noexcept
{
	const FVec3 Normal = SafeUnit(Axis);
	// Pick the world axis LEAST aligned with `Normal`, so the cross product is never near-zero.
	const FVec3 Helper = (std::fabs(Normal.X) > 0.9f) ? FVec3{ 0.0f, 1.0f, 0.0f } : FVec3{ 1.0f, 0.0f, 0.0f };
	OutU = SafeUnit(Helper.Cross(Normal), FVec3{ 0.0f, 0.0f, 1.0f });
	OutV = Normal.Cross(OutU); // (OutU, OutV, Normal) is right-handed: OutU x OutV == Normal
}

std::uint32_t AppendVertex(FPCGMeshData& Mesh, const FVec3& Position, const FVec3& Normal,
	const FVec2& UV)
{
	const auto Index = static_cast<std::uint32_t>(Mesh.Positions.size());
	Mesh.Positions.push_back(Position);
	Mesh.Normals.push_back(Normal);
	Mesh.UV0.push_back(UV);
	return Index;
}

void AppendTriangle(FPCGMeshData& Mesh, std::uint32_t A, std::uint32_t B, std::uint32_t C)
{
	if (A == B || B == C || A == C)
	{
		return; // a repeated index is a zero-area triangle, never a real face
	}
	Mesh.Indices.push_back(A);
	Mesh.Indices.push_back(B);
	Mesh.Indices.push_back(C);
}

void AppendQuad(FPCGMeshData& Mesh, std::uint32_t A, std::uint32_t B, std::uint32_t C,
	std::uint32_t D)
{
	AppendTriangle(Mesh, A, B, C);
	AppendTriangle(Mesh, A, C, D);
}

void RecomputeSmoothNormals(FPCGMeshData& Mesh)
{
	const std::size_t VertexCount = Mesh.Positions.size();
	Mesh.Normals.assign(VertexCount, FVec3{});

	for (std::size_t Triangle = 0; (Triangle + 2) < Mesh.Indices.size(); Triangle += 3)
	{
		const std::uint32_t I0 = Mesh.Indices[Triangle + 0];
		const std::uint32_t I1 = Mesh.Indices[Triangle + 1];
		const std::uint32_t I2 = Mesh.Indices[Triangle + 2];
		if (static_cast<std::size_t>(I0) >= VertexCount || static_cast<std::size_t>(I1) >= VertexCount
			|| static_cast<std::size_t>(I2) >= VertexCount)
		{
			continue;
		}
		const FVec3& P0 = Mesh.Positions[I0];
		const FVec3& P1 = Mesh.Positions[I1];
		const FVec3& P2 = Mesh.Positions[I2];
		// The UNNORMALIZED cross product is the area weight: a big face legitimately bends the normal.
		const FVec3 FaceNormal = (P1 - P0).Cross(P2 - P0);
		Mesh.Normals[I0] += FaceNormal;
		Mesh.Normals[I1] += FaceNormal;
		Mesh.Normals[I2] += FaceNormal;
	}

	for (std::size_t Vertex = 0; Vertex < VertexCount; ++Vertex)
	{
		Mesh.Normals[Vertex] = SafeUnit(Mesh.Normals[Vertex]);
	}
}

void ComputeTangentsFromUV(FPCGMeshData& Mesh)
{
	const std::size_t VertexCount = Mesh.Positions.size();
	if (VertexCount == 0)
	{
		Mesh.Tangents.clear();
		return;
	}

	if (Mesh.Normals.size() != VertexCount)
	{
		RecomputeSmoothNormals(Mesh);
	}
	if (Mesh.UV0.size() != VertexCount)
	{
		Mesh.UV0.assign(VertexCount, FVec2{});
	}

	std::vector<FVec3> TangentSum(VertexCount, FVec3{});
	std::vector<FVec3> BitangentSum(VertexCount, FVec3{});

	for (std::size_t Triangle = 0; (Triangle + 2) < Mesh.Indices.size(); Triangle += 3)
	{
		const std::uint32_t I0 = Mesh.Indices[Triangle + 0];
		const std::uint32_t I1 = Mesh.Indices[Triangle + 1];
		const std::uint32_t I2 = Mesh.Indices[Triangle + 2];
		if (static_cast<std::size_t>(I0) >= VertexCount || static_cast<std::size_t>(I1) >= VertexCount
			|| static_cast<std::size_t>(I2) >= VertexCount)
		{
			continue;
		}

		const FVec3& P0 = Mesh.Positions[I0];
		const FVec3& P1 = Mesh.Positions[I1];
		const FVec3& P2 = Mesh.Positions[I2];
		const FVec2& U0 = Mesh.UV0[I0];
		const FVec2& U1 = Mesh.UV0[I1];
		const FVec2& U2 = Mesh.UV0[I2];

		const FVec3 Edge1 = P1 - P0;
		const FVec3 Edge2 = P2 - P0;
		const float DeltaU1 = U1.X - U0.X;
		const float DeltaV1 = U1.Y - U0.Y;
		const float DeltaU2 = U2.X - U0.X;
		const float DeltaV2 = U2.Y - U0.Y;

		const float Determinant = (DeltaU1 * DeltaV2) - (DeltaU2 * DeltaV1);
		if (std::fabs(Determinant) <= 1.0e-12f)
		{
			continue; // degenerate in UV space: this triangle simply contributes no gradient
		}

		const float Inverse = 1.0f / Determinant;
		const FVec3 FaceTangent = (Edge1 * DeltaV2 - Edge2 * DeltaV1) * Inverse;
		const FVec3 FaceBitangent = (Edge2 * DeltaU1 - Edge1 * DeltaU2) * Inverse;

		TangentSum[I0] += FaceTangent;
		TangentSum[I1] += FaceTangent;
		TangentSum[I2] += FaceTangent;
		BitangentSum[I0] += FaceBitangent;
		BitangentSum[I1] += FaceBitangent;
		BitangentSum[I2] += FaceBitangent;
	}

	Mesh.Tangents.assign(VertexCount, FVec4{ 1.0f, 0.0f, 0.0f, 1.0f });

	for (std::size_t Vertex = 0; Vertex < VertexCount; ++Vertex)
	{
		const FVec3 Normal = SafeUnit(Mesh.Normals[Vertex]);

		// Gram-Schmidt against the normal, with a stable orthogonal fallback for a flat/degenerate UV.
		FVec3 Tangent = TangentSum[Vertex] - Normal * Normal.Dot(TangentSum[Vertex]);
		if (!(Tangent.LengthSq() > KMathEpsilonSq))
		{
			FVec3 BasisU{};
			FVec3 BasisV{};
			BuildBasis(Normal, BasisU, BasisV);
			Tangent = BasisU;
		}
		Tangent = SafeUnit(Tangent, FVec3{ 1.0f, 0.0f, 0.0f });

		const float Handedness = (Normal.Cross(Tangent).Dot(BitangentSum[Vertex]) < 0.0f) ? -1.0f : 1.0f;
		Mesh.Tangents[Vertex] = FVec4{ Tangent.X, Tangent.Y, Tangent.Z, Handedness };
	}
}

void FinalizeMesh(FPCGMeshData& Mesh)
{
	const std::size_t VertexCount = Mesh.Positions.size();
	if (VertexCount == 0)
	{
		Mesh = FPCGMeshData{};
		return;
	}
	if (Mesh.Normals.size() != VertexCount)
	{
		Mesh.Normals.assign(VertexCount, FVec3{ 0.0f, 1.0f, 0.0f });
	}
	if (Mesh.UV0.size() != VertexCount)
	{
		Mesh.UV0.assign(VertexCount, FVec2{});
	}
	for (FVec3& Normal : Mesh.Normals)
	{
		Normal = SafeUnit(Normal);
	}
	ComputeTangentsFromUV(Mesh);
}

std::uint32_t HashLattice(std::int32_t X, std::int32_t Y, std::int32_t Z, std::uint32_t Seed) noexcept
{
	std::uint32_t Hash = Seed + 0x9E3779B9u;
	Hash ^= static_cast<std::uint32_t>(X) * 0x85EBCA6Bu;
	Hash = (Hash << 13) | (Hash >> 19);
	Hash *= 0xC2B2AE35u;
	Hash ^= static_cast<std::uint32_t>(Y) * 0x27D4EB2Fu;
	Hash = (Hash << 17) | (Hash >> 15);
	Hash *= 0x165667B1u;
	Hash ^= static_cast<std::uint32_t>(Z) * 0x9E3779B1u;
	Hash = (Hash << 11) | (Hash >> 21);
	Hash *= 0x85EBCA77u;
	Hash ^= Hash >> 15;
	return Hash;
}

float ValueNoise(const FVec3& P, std::uint32_t Seed) noexcept
{
	// Clamped before the float -> int cast: a hostile coordinate must not become an integer overflow.
	const float ClampedX = std::clamp(IsFinite3(P) ? P.X : 0.0f, -1.0e6f, 1.0e6f);
	const float ClampedY = std::clamp(IsFinite3(P) ? P.Y : 0.0f, -1.0e6f, 1.0e6f);
	const float ClampedZ = std::clamp(IsFinite3(P) ? P.Z : 0.0f, -1.0e6f, 1.0e6f);

	const float FloorX = std::floor(ClampedX);
	const float FloorY = std::floor(ClampedY);
	const float FloorZ = std::floor(ClampedZ);

	const auto CellX = static_cast<std::int32_t>(FloorX);
	const auto CellY = static_cast<std::int32_t>(FloorY);
	const auto CellZ = static_cast<std::int32_t>(FloorZ);

	const float FadeX = Fade(ClampedX - FloorX);
	const float FadeY = Fade(ClampedY - FloorY);
	const float FadeZ = Fade(ClampedZ - FloorZ);

	const float V000 = CornerValue(CellX, CellY, CellZ, Seed);
	const float V100 = CornerValue(CellX + 1, CellY, CellZ, Seed);
	const float V010 = CornerValue(CellX, CellY + 1, CellZ, Seed);
	const float V110 = CornerValue(CellX + 1, CellY + 1, CellZ, Seed);
	const float V001 = CornerValue(CellX, CellY, CellZ + 1, Seed);
	const float V101 = CornerValue(CellX + 1, CellY, CellZ + 1, Seed);
	const float V011 = CornerValue(CellX, CellY + 1, CellZ + 1, Seed);
	const float V111 = CornerValue(CellX + 1, CellY + 1, CellZ + 1, Seed);

	const float LerpX00 = V000 + (V100 - V000) * FadeX;
	const float LerpX10 = V010 + (V110 - V010) * FadeX;
	const float LerpX01 = V001 + (V101 - V001) * FadeX;
	const float LerpX11 = V011 + (V111 - V011) * FadeX;

	const float LerpY0 = LerpX00 + (LerpX10 - LerpX00) * FadeY;
	const float LerpY1 = LerpX01 + (LerpX11 - LerpX01) * FadeY;

	return LerpY0 + (LerpY1 - LerpY0) * FadeZ;
}

float FractalNoise(const FVec3& P, std::uint32_t Seed, int Octaves) noexcept
{
	if (Octaves <= 0)
	{
		return 0.0f;
	}
	float Sum = 0.0f;
	float Amplitude = 1.0f;
	float Normalization = 0.0f;
	FVec3 Frequency = P;
	for (int Octave = 0; Octave < Octaves; ++Octave)
	{
		Sum += ValueNoise(Frequency, Seed + static_cast<std::uint32_t>(Octave) * 0x9E3779B9u) * Amplitude;
		Normalization += Amplitude;
		Amplitude *= 0.5f;
		Frequency = FVec3{ Frequency.X * 2.03f, Frequency.Y * 2.03f, Frequency.Z * 2.03f };
	}
	return (Normalization > 0.0f) ? (Sum / Normalization) : 0.0f;
}

FMat4 InverseAffine(const FMat4& Matrix) noexcept
{
	const float A00 = Matrix.At(0, 0);
	const float A01 = Matrix.At(1, 0);
	const float A02 = Matrix.At(2, 0);
	const float A10 = Matrix.At(0, 1);
	const float A11 = Matrix.At(1, 1);
	const float A12 = Matrix.At(2, 1);
	const float A20 = Matrix.At(0, 2);
	const float A21 = Matrix.At(1, 2);
	const float A22 = Matrix.At(2, 2);

	const float C00 = A11 * A22 - A12 * A21;
	const float C01 = -(A10 * A22 - A12 * A20);
	const float C02 = A10 * A21 - A11 * A20;
	const float C10 = -(A01 * A22 - A02 * A21);
	const float C11 = A00 * A22 - A02 * A20;
	const float C12 = -(A00 * A21 - A01 * A20);
	const float C20 = A01 * A12 - A02 * A11;
	const float C21 = -(A00 * A12 - A02 * A10);
	const float C22 = A00 * A11 - A01 * A10;

	const float Determinant = A00 * C00 + A01 * C01 + A02 * C02;
	if (!std::isfinite(Determinant) || std::fabs(Determinant) <= 1.0e-12f)
	{
		return FMat4::Identity();
	}
	const float InverseDeterminant = 1.0f / Determinant;

	FMat4 Result{};
	Result.At(0, 0) = C00 * InverseDeterminant;
	Result.At(0, 1) = C01 * InverseDeterminant;
	Result.At(0, 2) = C02 * InverseDeterminant;
	Result.At(1, 0) = C10 * InverseDeterminant;
	Result.At(1, 1) = C11 * InverseDeterminant;
	Result.At(1, 2) = C12 * InverseDeterminant;
	Result.At(2, 0) = C20 * InverseDeterminant;
	Result.At(2, 1) = C21 * InverseDeterminant;
	Result.At(2, 2) = C22 * InverseDeterminant;

	const FVec3 Translation{ Matrix.At(3, 0), Matrix.At(3, 1), Matrix.At(3, 2) };
	Result.At(3, 0) = -(Result.At(0, 0) * Translation.X + Result.At(1, 0) * Translation.Y
		+ Result.At(2, 0) * Translation.Z);
	Result.At(3, 1) = -(Result.At(0, 1) * Translation.X + Result.At(1, 1) * Translation.Y
		+ Result.At(2, 1) * Translation.Z);
	Result.At(3, 2) = -(Result.At(0, 2) * Translation.X + Result.At(1, 2) * Translation.Y
		+ Result.At(2, 2) * Translation.Z);
	return Result;
}

} // namespace Maho::PCGGeom::Detail

namespace Maho::PCGGeom
{

using namespace Maho::PCGGeom::Detail;

// ── IModule ─────────────────────────────────────────────────────────────────────────────────────

bool FPCGGeomService::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetPCGGeomService() != nullptr)
	{
		MAHO_LOG_ERROR("PCGGeom", "an IPCGGeomService is already registered; refusing a second instance");
		return false;
	}
	if (!Context.Services.Register<Maho::IPCGGeomService>(this))
	{
		MAHO_LOG_ERROR("PCGGeom", "the IPCGGeomService slot was rejected by the service registry");
		return false;
	}
	MAHO_LOG_INFO("PCGGeom", "procedural geometry service installed (primitives + extrusion + rig + IK)");
	return true;
}

void FPCGGeomService::Shutdown(Maho::FModuleContext& Context)
{
	(void)Context.Services.Unregister<Maho::IPCGGeomService>(this);
	MAHO_LOG_INFO("PCGGeom", "procedural geometry service shut down (it owns no state to release)");
}

// ── transforms ──────────────────────────────────────────────────────────────────────────────────

void FPCGGeomService::TransformMesh(FPCGMeshData& Mesh, const FPCGTransform& Transform) const
{
	if (Mesh.Positions.empty())
	{
		return;
	}

	const FVec3 Position = IsFinite3(Transform.Position) ? Transform.Position : FVec3{};
	const FVec3 Rotation = IsFinite3(Transform.RotationEuler) ? Transform.RotationEuler : FVec3{};
	const FVec3 Scale{
		SafeScaleComponent(Transform.Scale.X),
		SafeScaleComponent(Transform.Scale.Y),
		SafeScaleComponent(Transform.Scale.Z) };

	const FMat4 Matrix = FMat4::MakeTRS(Position, Rotation, Scale);
	// `M = R * S` with `S` diagonal, so `inverseTranspose(M) == R * inverse(S)` exactly.
	const FMat4 RotationOnly = FMat4::MakeTRS(FVec3{}, Rotation, FVec3{ 1.0f, 1.0f, 1.0f });
	const FVec3 InverseScale{ 1.0f / Scale.X, 1.0f / Scale.Y, 1.0f / Scale.Z };

	for (FVec3& Vertex : Mesh.Positions)
	{
		const FVec4 World = Matrix * FVec4{ Vertex, 1.0f };
		Vertex = FVec3{ World.X, World.Y, World.Z };
	}

	// Inverse-transpose for the normals: `N' = normalize(R * (N / S))`.
	if (Mesh.Normals.size() == Mesh.Positions.size())
	{
		for (FVec3& Normal : Mesh.Normals)
		{
			const FVec3 Scaled{ Normal.X * InverseScale.X, Normal.Y * InverseScale.Y,
				Normal.Z * InverseScale.Z };
			const FVec4 Rotated = RotationOnly * FVec4{ Scaled, 0.0f };
			Normal = SafeUnit(FVec3{ Rotated.X, Rotated.Y, Rotated.Z });
		}
	}

	// A mirrored transform flips the handedness of every triangle: rewind it and flip tangent `w`.
	const float Determinant = Scale.X * Scale.Y * Scale.Z;
	const bool bMirrored = Determinant < 0.0f;

	if (Mesh.Tangents.size() == Mesh.Positions.size())
	{
		for (FVec4& Tangent : Mesh.Tangents)
		{
			const FVec3 Scaled{ Tangent.X * Scale.X, Tangent.Y * Scale.Y, Tangent.Z * Scale.Z };
			const FVec4 Rotated = RotationOnly * FVec4{ Scaled, 0.0f };
			FVec3 Direction = SafeUnit(FVec3{ Rotated.X, Rotated.Y, Rotated.Z }, FVec3{ 1.0f, 0.0f, 0.0f });
			Tangent = FVec4{ Direction.X, Direction.Y, Direction.Z,
				bMirrored ? -Tangent.W : Tangent.W };
		}
	}

	if (bMirrored)
	{
		for (std::size_t Triangle = 0; (Triangle + 2) < Mesh.Indices.size(); Triangle += 3)
		{
			std::swap(Mesh.Indices[Triangle + 1], Mesh.Indices[Triangle + 2]);
		}
	}
}

void FPCGGeomService::ComputeNormalsAndTangents(FPCGMeshData& Mesh, bool bRecomputeNormals) const
{
	if (Mesh.Positions.empty())
	{
		return;
	}
	if (bRecomputeNormals || Mesh.Normals.size() != Mesh.Positions.size())
	{
		RecomputeSmoothNormals(Mesh);
	}
	for (FVec3& Normal : Mesh.Normals)
	{
		Normal = SafeUnit(Normal);
	}
	ComputeTangentsFromUV(Mesh);
}

// ── vertex-colour weathering ───────────────────────────────────────────────────────────────────

void FPCGGeomService::ApplyVertexWeathering(FPCGMeshData& Mesh, const FPCGWeatheringDesc& Desc) const
{
	const std::size_t VertexCount = Mesh.Positions.size();
	if (VertexCount == 0)
	{
		return;
	}
	if (Mesh.Colors.size() != VertexCount)
	{
		Mesh.Colors.assign(VertexCount, FVec4{ 1.0f, 1.0f, 1.0f, 1.0f });
	}

	const float WeatheringStrength = std::clamp(std::isfinite(Desc.WeatheringStrength)
			? Desc.WeatheringStrength : 0.0f, 0.0f, 4.0f);
	const float EdgeWearStrength = std::clamp(std::isfinite(Desc.EdgeWearStrength)
			? Desc.EdgeWearStrength : 0.0f, 0.0f, 4.0f);
	const float HeightAOStrength = std::clamp(std::isfinite(Desc.HeightAOStrength)
			? Desc.HeightAOStrength : 0.0f, 0.0f, 4.0f);

	float MinimumY = std::numeric_limits<float>::max();
	float MaximumY = std::numeric_limits<float>::lowest();
	for (const FVec3& Vertex : Mesh.Positions)
	{
		if (!IsFinite3(Vertex))
		{
			continue;
		}
		MinimumY = std::min(MinimumY, Vertex.Y);
		MaximumY = std::max(MaximumY, Vertex.Y);
	}
	if (!(MaximumY > MinimumY))
	{
		MinimumY = 0.0f;
		MaximumY = 1.0f;
	}
	const float HeightSpan = std::max(MaximumY - MinimumY, 1.0e-4f);

	// A seed-only lattice offset, so two props with different seeds never share a mottling phase.
	const float SeedUnit = static_cast<float>(Desc.Seed & 0xFFu) * (1.0f / 256.0f);
	const FVec3 SeedOffset{ SeedUnit * 37.0f, SeedUnit * 61.0f, SeedUnit * 89.0f };

	for (std::size_t Vertex = 0; Vertex < VertexCount; ++Vertex)
	{
		const FVec3& Position = Mesh.Positions[Vertex];
		const FVec3 Normal = SafeUnit((Mesh.Normals.size() == VertexCount) ? Mesh.Normals[Vertex]
			: FVec3{ 0.0f, 1.0f, 0.0f });
		const FVec3 Sample{ Position.X + SeedOffset.X, Position.Y + SeedOffset.Y,
			Position.Z + SeedOffset.Z };

		// 1) Low-frequency mottling + a high-frequency warm rust bias (the `hv` look of the reference).
		float LowFrequency = 0.0f;
		float Rust = 0.0f;
		if (WeatheringStrength > 0.0f)
		{
			LowFrequency = FractalNoise(Sample * 2.7f, Desc.Seed, 3);
			const float HighFrequency = ValueNoise(Sample * 19.0f, Desc.Seed ^ 0x5F3759DFu);
			Rust = std::max(HighFrequency, 0.0f) * WeatheringStrength;
		}
		const float Shade = 1.0f + 0.20f * LowFrequency * WeatheringStrength;
		const float RustRed = 1.0f + 0.22f * Rust;
		const float RustGreen = 1.0f + 0.06f * Rust;
		const float RustBlue = 1.0f - 0.18f * Rust;

		// 2) Edge wear: a face whose normal points sideways is an exposed rim, not a flat panel.
		float EdgeGain = 1.0f;
		if (EdgeWearStrength > 0.0f)
		{
			const float Slope = 1.0f - std::fabs(Normal.Y);
			EdgeGain = 1.0f + 0.35f * EdgeWearStrength * Slope * Slope;
		}

		// 3) Height AO: the bottom of the mesh is occluded, the top of it is not.
		float HeightAO = 1.0f;
		if (HeightAOStrength > 0.0f)
		{
			const float NormalizedHeight = Saturate((Position.Y - MinimumY) / HeightSpan);
			HeightAO = 1.0f - 0.45f * HeightAOStrength * (1.0f - NormalizedHeight);
		}

		const FVec4 Existing = Mesh.Colors[Vertex];
		const float Common = Shade * EdgeGain * HeightAO;
		FVec4 Result;
		Result.X = Desc.BaseTint.X * RustRed * Common * Existing.X;
		Result.Y = Desc.BaseTint.Y * RustGreen * Common * Existing.Y;
		Result.Z = Desc.BaseTint.Z * RustBlue * Common * Existing.Z;
		Result.W = Desc.BaseTint.W * Existing.W;

		// Clamped to a sane linear range: a multiplicative chain can never leave a renderable colour.
		Result.X = std::clamp(std::isfinite(Result.X) ? Result.X : 0.0f, 0.0f, 2.0f);
		Result.Y = std::clamp(std::isfinite(Result.Y) ? Result.Y : 0.0f, 0.0f, 2.0f);
		Result.Z = std::clamp(std::isfinite(Result.Z) ? Result.Z : 0.0f, 0.0f, 2.0f);
		Result.W = std::clamp(std::isfinite(Result.W) ? Result.W : 1.0f, 0.0f, 1.0f);
		Mesh.Colors[Vertex] = Result;
	}
}

// ── batching ───────────────────────────────────────────────────────────────────────────────────

FPCGMeshData FPCGGeomService::MergeMeshes(std::span<const FPCGMeshData> Meshes) const
{
	FPCGMeshData Merged;

	std::size_t TotalVertices = 0;
	std::size_t TotalIndices = 0;
	bool bAnyColors = false;
	bool bAnyTangents = false;
	bool bAnySkinning = false;

	for (const FPCGMeshData& Mesh : Meshes)
	{
		TotalVertices += Mesh.Positions.size();
		TotalIndices += Mesh.Indices.size();
		bAnyColors = bAnyColors || Mesh.HasColors();
		bAnyTangents = bAnyTangents || (Mesh.Tangents.size() == Mesh.Positions.size() && !Mesh.Tangents.empty());
		bAnySkinning = bAnySkinning || Mesh.HasSkinning();
	}

	Merged.Positions.reserve(TotalVertices);
	Merged.Normals.reserve(TotalVertices);
	Merged.UV0.reserve(TotalVertices);
	Merged.Indices.reserve(TotalIndices);
	if (bAnyTangents)
	{
		Merged.Tangents.reserve(TotalVertices);
	}
	if (bAnyColors)
	{
		Merged.Colors.reserve(TotalVertices);
	}
	if (bAnySkinning)
	{
		Merged.BoneIndices.reserve(TotalVertices);
		Merged.BoneWeights.reserve(TotalVertices);
	}

	const FVec4 White{ 1.0f, 1.0f, 1.0f, 1.0f };
	const FVec4 SingleBoneWeight{ 1.0f, 0.0f, 0.0f, 0.0f };

	for (const FPCGMeshData& Mesh : Meshes)
	{
		if (Mesh.Positions.empty())
		{
			continue;
		}
		const auto Base = static_cast<std::uint32_t>(Merged.Positions.size());
		const std::size_t VertexCount = Mesh.Positions.size();

		for (std::size_t Vertex = 0; Vertex < VertexCount; ++Vertex)
		{
			Merged.Positions.push_back(Mesh.Positions[Vertex]);
			Merged.Normals.push_back((Vertex < Mesh.Normals.size()) ? Mesh.Normals[Vertex]
				: FVec3{ 0.0f, 1.0f, 0.0f });
			Merged.UV0.push_back((Vertex < Mesh.UV0.size()) ? Mesh.UV0[Vertex] : FVec2{});

			if (bAnyTangents)
			{
				Merged.Tangents.push_back((Vertex < Mesh.Tangents.size()) ? Mesh.Tangents[Vertex]
					: FVec4{ 1.0f, 0.0f, 0.0f, 1.0f });
			}
			if (bAnyColors)
			{
				Merged.Colors.push_back((Vertex < Mesh.Colors.size()) ? Mesh.Colors[Vertex] : White);
			}
			if (bAnySkinning)
			{
				Merged.BoneIndices.push_back((Vertex < Mesh.BoneIndices.size())
					? Mesh.BoneIndices[Vertex] : 0u);
				Merged.BoneWeights.push_back((Vertex < Mesh.BoneWeights.size())
					? Mesh.BoneWeights[Vertex] : SingleBoneWeight);
			}
		}

		for (const std::uint32_t Index : Mesh.Indices)
		{
			if (static_cast<std::size_t>(Index) >= VertexCount)
			{
				continue; // a hostile index is dropped instead of silently remapped onto another mesh
			}
			Merged.Indices.push_back(Index + Base);
		}
	}

	return Merged;
}

float FPCGGeomService::SampleValueNoise3D(const FVec3& P) const noexcept
{
	return ValueNoise(P, 0u);
}

} // namespace Maho::PCGGeom

// No runtime dependency: the service is pure value plumbing, so it installs FIRST in any batch and works
// in a process that never installed Log (the log macros are null-service safe).
static constexpr const char* KPCGGeomDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(Maho::PCGGeom::FPCGGeomService, "PCGGeom", KPCGGeomDependencies)