/// Hoppe's appearance metric with a separate Schur complement per wedge.
/// References under UE 5.6 Engine/Source/Developer/ as documented in
/// docs/ue_distill/GeometryHierarchy.md. No global coordinate squared terms.
#pragma once

#include <GeometryBuilder/GeometryFormat.h>

namespace Maho::GeometryBuilder::Hierarchy::Reduction
{
using U32 = std::uint32_t;
using EInterpolation = EStaticMeshAuxSlotInterpolationType;
namespace Leaf = GeometryBuilder::Detail;
constexpr U32 None = UINT32_MAX;

struct FVec
{
	double X, Y, Z;
	FVec operator+(FVec V) const { return { X + V.X, Y + V.Y, Z + V.Z }; }
	FVec operator-(FVec V) const { return { X - V.X, Y - V.Y, Z - V.Z }; }
	FVec operator*(double S) const { return { X*S, Y*S, Z*S }; }
	double Dot(FVec V) const { return X*V.X + Y*V.Y + Z*V.Z; }
	FVec Cross(FVec V) const { return { Y*V.Z-Z*V.Y, Z*V.X-X*V.Z, X*V.Y-Y*V.X }; }
	double Size2() const { return Dot(*this); }
	FVec3 Store() const { return { static_cast<float>(X), static_cast<float>(Y), static_cast<float>(Z) }; }
};

inline FVec Load(FVec3 V) { return { V.X, V.Y, V.Z }; }

inline FVec Normal(FVec3 A, FVec3 B, FVec3 C)
{
	return { Leaf::ProjectedArea2(A.Y, A.Z, B.Y, B.Z, C.Y, C.Z),
		Leaf::ProjectedArea2(A.Z, A.X, B.Z, B.X, C.Z, C.X),
		Leaf::ProjectedArea2(A.X, A.Y, B.X, B.Y, C.X, C.Y) };
}

inline double UvArea2(FVec2 A, FVec2 B, FVec2 C)
{
	return Leaf::ProjectedArea2(A.X, A.Y, B.X, B.Y, C.X, C.Y);
}

// NaniteUtilities/Public/MatrixUtil.h:7-121. Doolittle LUP with partial
// pivoting and residual refinement, shared by gradient and position solves.
template<U32 N>
struct FSystem
{
	using FVector = std::array<double, N>;
	using FMatrix = std::array<FVector, N>;
	FMatrix Input, LU;
	std::array<U32, N> Pivot;

	bool Factor()
	{
		LU = Input;
		for (U32 I = 0; I < N; ++I) Pivot[I] = I;
		for (U32 I = 0; I < N; ++I)
		{
			U32 Best = I;
			for (U32 J = I + 1; J < N; ++J)
				if (std::abs(LU[J][I]) > std::abs(LU[Best][I])) Best = J;
			if (!(std::abs(LU[Best][I]) >= 1e-12)) return false;
			if (I != Best)
			{
				std::swap(Pivot[I], Pivot[Best]);
				std::swap(LU[I], LU[Best]);
			}
			for (U32 J = I + 1; J < N; ++J)
			{
				LU[J][I] /= LU[I][I];
				for (U32 K = I + 1; K < N; ++K) LU[J][K] -= LU[J][I] * LU[I][K];
			}
		}
		return true;
	}

	FVector Solve(const FVector& B) const
	{
		FVector X;
		for (U32 I = 0; I < N; ++I)
		{
			X[I] = B[Pivot[I]];
			for (U32 J = 0; J < I; ++J) X[I] -= LU[I][J] * X[J];
		}
		for (U32 I = N; I-- > 0; )
		{
			for (U32 J = I + 1; J < N; ++J) X[I] -= LU[I][J] * X[J];
			X[I] /= LU[I][I];
		}
		return X;
	}

	double Refine(const FVector& B, FVector& X) const
	{
		FVector R = B;
		for (U32 I = 0; I < N; ++I)
			for (U32 J = 0; J < N; ++J) R[I] -= Input[I][J] * X[J];
		const auto E = Solve(R);
		double Norm = 0;
		for (U32 I = 0; I < N; ++I)
		{
			X[I] += E[I];
			Norm += E[I]*E[I];
		}
		return Norm;
	}
};

struct FQuadric
{
	double XX{}, YY{}, ZZ{}, XY{}, XZ{}, YZ{};
	FVec Right{};
	FVec Volume{};
	double VolumeRight{};

	// Add W * (G.x + D)^2. The stored right hand side is -W * D * G.
	void Add(FVec G, double D, double W)
	{
		const FVec WG = G * W;
		XX += WG.X*G.X;
		YY += WG.Y*G.Y;
		ZZ += WG.Z*G.Z;
		XY += WG.X*G.Y;
		XZ += WG.X*G.Z;
		YZ += WG.Y*G.Z;
		Right = Right - WG * D;
	}

	// MeshSimplifier/Private/Quadric.cpp:13-39. The constraint line
	// passes through endpoint P, its direction U has unit length.
	void AddLine(FVec U, FVec P, double Weight)
	{
		XX += Weight;
		YY += Weight;
		ZZ += Weight;
		Right = Right + P * Weight;
		Add(U, -U.Dot(P), -Weight);
	}

	// MeshSimplifier/Private/Quadric.cpp:694-837,895-915. N=4
	// introduces the oriented volume constraint as a Lagrange multiplier.
	template<U32 N>
	bool Optimize(FVec& Out) const
	{
		FSystem<N> System;
		typename FSystem<N>::FVector B;
		if constexpr (N == 4)
		{
			if (!(Volume.Size2() > 1e-12)) return false;
			System.Input = {{ { XX, XY, XZ, Volume.X }, { XY, YY, YZ, Volume.Y },
				{ XZ, YZ, ZZ, Volume.Z }, { Volume.X, Volume.Y, Volume.Z, 0 } }};
			B = { Right.X, Right.Y, Right.Z, VolumeRight };
		}
		else
		{
			System.Input = {{ { XX, XY, XZ }, { XY, YY, YZ }, { XZ, YZ, ZZ } }};
			B = { Right.X, Right.Y, Right.Z };
		}
		if (!System.Factor()) return false;
		auto X = System.Solve(B);
		for (U32 I = 0; I < 4; ++I)
		{
			if (System.Refine(B, X) < 1e-4)
			{
				Out = { X[0], X[1], X[2] };
				return true;
			}
		}
		return false;
	}

	// MeshSimplifier/Private/Quadric.cpp:917-1005,1038-1079.
	// Least residual on [0, End] in the local coordinate system.
	bool Linear(FVec End, FVec& Out) const
	{
		const FVec V{ XX*End.X + XY*End.Y + XZ*End.Z,
			XY*End.X + YY*End.Y + YZ*End.Z, XZ*End.X + YZ*End.Y + ZZ*End.Z };
		if (!(V.Size2() >= 1e-16)) return false;
		double T = V.Dot(Right) / V.Size2();
		if (Volume.Size2() > 1e-12)
		{
			const double NV = Volume.Dot(End);
			const double XYTerm = V.Dot(Volume);
			const double Det = (V.Size2() + NV*NV) * Volume.Size2() - XYTerm*XYTerm;
			if (std::abs(Det) > 1e-16)
				T = (Volume.Size2() * (V.Dot(Right) + VolumeRight * NV)
					- XYTerm * Volume.Dot(Right)) / Det;
		}
		if (!std::isfinite(T)) return false;
		Out = End * std::clamp(T, 0.0, 1.0);
		return true;
	}
};

// The scalar layout is local to the optimizer. Zero-weight channels retain
// the dominant corner verbatim. Aux slots carry interpolation, not semantics.
constexpr U32 Channels = 9 + 4 * KStaticMeshMaxAuxSlots;
using FChannels = std::array<float, Channels>;

inline FChannels Unpack(const FVertex& V)
{
	FChannels Values{ V.Normal.X, V.Normal.Y, V.Normal.Z, V.Tangent.X, V.Tangent.Y,
		V.Tangent.Z, V.Tangent.W, V.Uv0.X, V.Uv0.Y };
	std::memcpy(Values.data() + 9, V.Aux.data(), sizeof(V.Aux));
	return Values;
}

inline bool Unit(FVec V, FVec3& Out)
{
	const double S = V.Size2();
	if (!(S > 0 && std::isfinite(S))) return false;
	Out = (V * (1.0 / std::sqrt(S))).Store();
	return true;
}

constexpr U32 Bands = 2 + KStaticMeshMaxAuxSlots;

struct FWeights
{
	struct FChannel { U32 Index; double Weight; };
	std::array<FChannel, Channels> Scalars{};
	U32 Count{}, UvFirst = None;
	struct FBand { U32 Index, Begin, End; };
	std::array<FBand, Bands> Fields{};
	U32 ActiveFields{};

	// NaniteBuilder/Private/Cluster.cpp:439-537.
	void Set(const FSection& S, double MeanUvArea)
	{
		auto Assign = [&](U32 I, U32 N, double W)
		{
			for (U32 J = 0; J < N; ++J) Scalars[Count++] = { I + J, W };
		};
		const auto Close = [&](U32 Index, U32 Begin)
		{
			Fields[ActiveFields++] = { Index, Begin, Count };
		};
		if (S.StreamMask & 1)
		{
			Assign(0, 3, 1);
			Close(0, 0);
		}
		if (S.StreamMask & 2)
		{
			const U32 Begin = Count;
			Assign(3, 3, 1.0/16);
			Assign(6, 1, 0.5);
			Close(1, Begin);
		}
		for (U32 I = 0; I < KStaticMeshMaxAuxSlots; ++I)
		{
			const auto& Slot = S.AuxSlots[I];
			if (!Slot.ComponentCount) continue;
			const auto Begin = Count;
			const U32 N = Slot.InterpolationType == EInterpolation::TangentVec4 ? 3u : Slot.ComponentCount;
			if (Slot.InterpolationType != EInterpolation::Discrete)
				Assign(9 + I*4, N, Slot.InterpolationType == EInterpolation::NormalizedDirection ? 1.0 : 1.0/16);
			Close(I+2, Begin);
		}
		// The UV chart has its own continuity relation across shading wedges.
		if (S.StreamMask & 4)
		{
			UvFirst = Count;
			Assign(7, 2, 1.0 / (128 * (std::max)(std::sqrt(MeanUvArea), 1.0/1024)));
		}
	}
};

// Orthogonal projection via the vector triple product. With binary32
// inputs the initial cross products have exact binary64 multiplicands.
// A parallel frame has no tangent direction and rejects this trial.
inline bool Orthogonalize(FVec4& Tangent, FVec3 Normal)
{
	if (Tangent.W == 0) return true;
	const FVec N = Load(Normal);
	const FVec T{ Tangent.X,Tangent.Y,Tangent.Z };
	FVec3 U{};
	if (!Unit(N.Cross(T).Cross(N), U)) return false;
	Tangent = { U.X, U.Y, U.Z, Tangent.W };
	return true;
}

// NaniteBuilder/Private/Cluster.cpp:14-42 extended to StandardAssets
// auxiliary directions. Reject undefined frames, keep absent tangent W=0.
inline bool Correct(const FSection& S, const FChannels& Values, FVertex& Out)
{
	if ((S.StreamMask & 1) && !Unit({ Values[0], Values[1], Values[2] }, Out.Normal)) return false;
	if (S.StreamMask & 2 && Out.Tangent.W != 0)
	{
		if (S.StreamMask & 1)
		{
			Out.Tangent = { Values[3], Values[4], Values[5], Out.Tangent.W };
			if (!Orthogonalize(Out.Tangent, Out.Normal)) return false;
		}
		else
		{
			FVec3 UnitT{};
			if (!Unit({ Values[3], Values[4], Values[5] }, UnitT)) return false;
			Out.Tangent = { UnitT.X, UnitT.Y, UnitT.Z, Out.Tangent.W };
		}
	}
	Out.Uv0 = { Values[7], Values[8] };
	for (U32 I = 0; I < KStaticMeshMaxAuxSlots; ++I)
	{
		const auto Interpolation = S.AuxSlots[I].InterpolationType;
		if (!S.AuxSlots[I].ComponentCount || Interpolation == EInterpolation::Discrete) continue;
		const auto* A = Values.data() + 9 + I*4;
		FVec4& Slot = Out.Aux[I];
		if (Interpolation == EInterpolation::Linear) Slot = { A[0], A[1], A[2], A[3] };
		else
		{
			FVec3 U{};
			if (!Unit({ A[0], A[1], A[2] }, U)) return false;
			Slot = { U.X, U.Y, U.Z, Interpolation == EInterpolation::TangentVec4 ? Slot.W : A[3] };
		}
	}
	return true;
}

struct FFunction
{
	FVec Gradient;
	double D;
	double Eval(FVec P) const { return Gradient.Dot(P) + D; }
};

struct FMetric
{
	double Area{};
	FVec UnitNormal{};
	FFunction Functions[Channels];

	// MeshSimplifier/Private/Quadric.cpp:185-342,344-445.
	// Constant terms are based at the first corner. Rebase each plane to
	// the candidate origin before reducing the wedge.
	bool Build(const FVertex* V, FVec TwiceArea, double Scale, const FWeights& Weights)
	{
		const double Length = std::sqrt(TwiceArea.Size2());
		Area = 0.5 * Length * Scale * Scale;
		if (!(Area >= 1e-12)) return false;
		UnitNormal = TwiceArea * (1.0 / Length);
		if (!Weights.Count) return true;
		const FVec E1 = (Load(V[1].Position) - Load(V[0].Position)) * Scale;
		const FVec E2 = (Load(V[2].Position) - Load(V[0].Position)) * Scale;
		FSystem<3> System;
		System.Input = {{ { E1.X, E1.Y, E1.Z }, { E2.X, E2.Y, E2.Z },
			{ UnitNormal.X, UnitNormal.Y, UnitNormal.Z } }};
		if (!System.Factor()) return false;
		const auto A = Unpack(V[0]), B = Unpack(V[1]), C = Unpack(V[2]);
		for (U32 I = 0; I < Weights.Count; ++I)
		{
			const auto [J, W] = Weights.Scalars[I];
			const FSystem<3>::FVector R{ (double(B[J])-A[J])*W, (double(C[J])-A[J])*W, 0 };
			auto G = System.Solve(R);
			if (!std::isfinite(System.Refine(R, G))) return false;
			Functions[I] = { { G[0], G[1], G[2] }, A[J]*W };
		}
		return true;
	}
};

struct FWedge
{
	double Area{};
	FFunction Means[Channels];
	U32 First[2]{};
	U32 Class[Bands]{};
	FVertex Vertex{};

	// MeshSimplifier/Private/Quadric.h:521-574 and Quadric.cpp:694-745.
	// The Schur complement per scalar is the weighted covariance of its
	// affine coefficients. Update in centered form (weighted Welford) to
	// avoid subtracting two large outer products for constant gradients.
	void Add(FQuadric& Q, const FMetric& Face, U32 Begin, U32 Count, FVec Offset)
	{
		const double Next = Area + Face.Area;
		const double Fraction = Face.Area / Next;
		for (U32 I = Begin; I < Count; ++I)
		{
			const auto& F = Face.Functions[I];
			const double D = F.D - F.Gradient.Dot(Offset);
			auto& Mean = Means[I];
			if (!Area) Mean = { F.Gradient, D };
			else
			{
				const FVec DG = F.Gradient - Mean.Gradient;
				const double DD = D - Mean.D;
				Q.Add(DG, DD, Area * Fraction);
				Mean.Gradient = Mean.Gradient + DG * Fraction;
				Mean.D += DD * Fraction;
			}
		}
		Area = Next;
	}
};

} // namespace Maho::GeometryBuilder::Hierarchy::Reduction
