/// @file
/// @brief Deterministic read-only queries over direct shapes and instanced triangle meshes.
/// Publish at an exclusive world boundary. Query coordinates use one common relative frame.
#pragma once

#include <GameWorld/SimulationSpatialTree.h>
#include <GameWorld/SimulationDynamicTree.h>

namespace Maho::Simulation
{

class FSpatialIndex
{
	using V = FVec3d;
	using Box = FBox3d;
	using FSegment = SpatialDetail::FSegment;
	static constexpr std::size_t KNone = static_cast<std::size_t>(-1);

	struct FMesh
	{
		FSpatialMeshKey Key;
		std::vector<FSpatialTriangle> Faces;
		SpatialDetail::FSpatialTree Tree;

		bool Cook(const FSpatialMesh& Source)
		{
			if (!Source.Key.Id.IsValid() || Source.Key.ContentRevision == 0 || Source.Key.AlgorithmVersion == 0
				|| Source.Faces.empty() || Source.Faces.size() > (std::numeric_limits<std::uint32_t>::max)())
			{
				return false;
			}
			for (const auto& T : Source.Faces)
			{
				if (!SpatialDetail::Usable(FSpatialShape::Triangle(Source.Key.Id, T.A, T.B, T.C)))
				{
					return false;
				}
			}
			Key = Source.Key;
			Faces.assign(Source.Faces.begin(), Source.Faces.end());
			Tree.Build(Faces.size(), [&](std::size_t I)
			{
				const auto& T = Faces[I];
				return SpatialDetail::Bounds(FSpatialShape::Triangle(Key.Id, T.A, T.B, T.C));
			}, false);
			return true;
		}
	};

	struct FBinding
	{
		FSpatialInstance Value;
		std::size_t Resource;
		Box Bounds;
	};

	// Same operation order for transformed vertices and box endpoints. The
	// interval construction follows UE 5.6 Chaos/Private/Chaos/AABB.cpp:370-404.
	struct FAffine
	{
		const FMat4& M;

		[[nodiscard]] V Point(V P) const noexcept
		{
			const auto Row = [&](int I)
			{
				return M.At(0,I)*P.X + M.At(1,I)*P.Y + M.At(2,I)*P.Z + M.At(3,I);
			};
			return { Row(0), Row(1), Row(2) };
		}

		[[nodiscard]] Box Transform(const Box& B) const noexcept
		{
			const auto Endpoint = [&](int I, bool Upper)
			{
				const auto Term = [&](int Axis)
				{
					const double Scale = M.At(Axis, I);
					return Scale * SpatialDetail::Axis(Upper == (Scale >= 0) ? B.Max : B.Min, Axis);
				};
				return Term(0) + Term(1) + Term(2) + M.At(3,I);
			};
			return { { Endpoint(0,false), Endpoint(1,false), Endpoint(2,false) },
				{ Endpoint(0,true), Endpoint(1,true), Endpoint(2,true) } };
		}

		[[nodiscard]] bool Usable(const Box& Local) const noexcept
		{
			if (M.At(0,3) != 0 || M.At(1,3) != 0 || M.At(2,3) != 0 || M.At(3,3) != 1)
			{
				return false;
			}
			const auto Column = [&](int I) { return V{ M.At(I,0), M.At(I,1), M.At(I,2) }; };
			const double Det = SpatialDetail::Cross(Column(0), Column(1)).Dot(Column(2));
			const Box B = Transform(Local);
			const V Size = Local.Extent();
			for (int I = 0; I < 3; ++I)
			{
				const double Width = std::abs(M.At(0,I))*Size.X + std::abs(M.At(1,I))*Size.Y + std::abs(M.At(2,I))*Size.Z;
				if (Width > 0 && SpatialDetail::Axis(B.Min, I) == SpatialDetail::Axis(B.Max, I))
				{
					return false;
				}
			}
			constexpr double Limit = (std::numeric_limits<float>::max)();
			return std::isfinite(Det) && Det != 0 && B.IsValid() &&
				B.Min.X >= -Limit && B.Min.Y >= -Limit && B.Min.Z >= -Limit &&
				B.Max.X <= Limit && B.Max.Y <= Limit && B.Max.Z <= Limit;
		}
	};

	template<class T>
	static FSpatialKey KeyOf(const T& Item) noexcept { return { Item.Id, Item.Part }; }

	[[nodiscard]] std::size_t Lookup(FSpatialKey Key) const noexcept
	{
		const auto S = std::lower_bound(Items.begin(), Items.end(), Key,
			[](const auto& Item, FSpatialKey K) { return KeyOf(Item) < K; });
		if (S != Items.end() && KeyOf(*S) == Key)
		{
			return static_cast<std::size_t>(S - Items.begin());
		}
		const auto I = std::lower_bound(Instances.begin(), Instances.end(), Key,
			[](const auto& Item, FSpatialKey K) { return KeyOf(Item.Value) < K; });
		return I != Instances.end() && KeyOf(I->Value) == Key ?
			Items.size() + static_cast<std::size_t>(I - Instances.begin()) : KNone;
	}

	[[nodiscard]] std::size_t FindMesh(FEntityGuid Id) const noexcept
	{
		const auto I = std::lower_bound(Meshes.begin(), Meshes.end(), Id,
			[](const FMesh& M, FEntityGuid K) { return M.Key.Id < K; });
		return I != Meshes.end() && I->Key.Id == Id ? static_cast<std::size_t>(I - Meshes.begin()) : KNone;
	}

	[[nodiscard]] Box Bounds(std::size_t Ref) const noexcept
	{
		if (!Loaded.empty() && !Loaded[Ref])
		{
			return { {1,0,0}, {} };
		}
		return Ref < Items.size() ? SpatialDetail::Bounds(Items[Ref]) : Instances[Ref - Items.size()].Bounds;
	}

	std::size_t& CountOf(std::size_t Ref) noexcept
	{
		return Ref >= Items.size() ? NumMeshes :
			(Items[Ref].Type == ESpatialShapeType::Box ? NumBoxes : NumTriangles);
	}

	void Refit(std::size_t Ref) noexcept
	{
		Tree.Refit(Ref, [&](std::size_t I) { return Bounds(I); });
	}

	bool Prepare(std::span<const FSpatialShape> Shapes, std::span<const FSpatialMesh> Resources,
		std::span<const FSpatialInstance> Bindings)
	{
		if (!std::all_of(Shapes.begin(), Shapes.end(), SpatialDetail::Usable))
		{
			return false;
		}
		Items.assign(Shapes.begin(), Shapes.end());
		std::sort(Items.begin(), Items.end(), [](const auto& A, const auto& B) { return KeyOf(A) < KeyOf(B); });
		for (std::size_t I = 1; I < Items.size(); ++I)
		{
			if (KeyOf(Items[I - 1]) == KeyOf(Items[I]))
			{
				return false;
			}
		}
		Meshes.reserve(Resources.size());
		for (const auto& Source : Resources)
		{
			if (!Meshes.emplace_back().Cook(Source))
			{
				return false;
			}
		}
		std::sort(Meshes.begin(), Meshes.end(), [](const auto& A, const auto& B) { return A.Key.Id < B.Key.Id; });
		for (std::size_t I = 1; I < Meshes.size(); ++I)
		{
			if (Meshes[I - 1].Key.Id == Meshes[I].Key.Id)
			{
				return false;
			}
		}
		Instances.reserve(Bindings.size());
		for (const auto& B : Bindings)
		{
			const auto R = FindMesh(B.Mesh.Id);
			if (!B.Id.IsValid() || R == KNone || B.Mesh != Meshes[R].Key
				|| !FAffine{ B.Transform }.Usable(Meshes[R].Tree.Root()))
			{
				return false;
			}
			Instances.push_back({ B, R, FAffine{ B.Transform }.Transform(Meshes[R].Tree.Root()) });
		}
		std::sort(Instances.begin(), Instances.end(), [](const auto& A, const auto& B)
			{ return KeyOf(A.Value) < KeyOf(B.Value); });
		for (std::size_t I = 0; I < Instances.size(); ++I)
		{
			if (Lookup(KeyOf(Instances[I].Value)) != Items.size() + I)
			{
				return false;
			}
		}
		if (WorldId.IsValid())
		{
			Loaded.assign(Items.size() + Instances.size(), true);
		}
		NumBoxes = static_cast<std::size_t>(std::count_if(Items.begin(), Items.end(),
			[](const auto& S) { return S.Type == ESpatialShapeType::Box; }));
		NumTriangles = Items.size() - NumBoxes;
		NumMeshes = Instances.size();
		Tree.Build(Items.size() + Instances.size(), [&](std::size_t I) { return Bounds(I); }, true);
		return true;
	}

public:
	/// The original static entry point has no external world binding.
	[[nodiscard]] bool Build(std::span<const FSpatialShape> Shapes, std::uint64_t Revision = 1)
	{
		return BuildScene({}, Shapes, {}, {}, Revision);
	}

	/// Bulk replacement compacts unloaded slots. Revisions are monotonic and
	/// a bound index cannot switch worlds. Use a fresh index for another world.
	[[nodiscard]] bool BuildScene(FEntityGuid World, std::span<const FSpatialShape> Shapes,
		std::span<const FSpatialMesh> Resources, std::span<const FSpatialInstance> Bindings,
		std::uint64_t Revision = 1)
	{
		if (Revision <= Version || (WorldId.IsValid() && World != WorldId)
			|| (!World.IsValid() && (!Resources.empty() || !Bindings.empty())))
		{
			return false;
		}
		FSpatialIndex Next;
		Next.WorldId = World;
		if (!Next.Prepare(Shapes, Resources, Bindings))
		{
			return false;
		}
		Next.Version = Revision;
		*this = std::move(Next);
		return true;
	}

	[[nodiscard]] FEntityGuid World() const noexcept { return WorldId; }
	[[nodiscard]] std::uint64_t Revision() const noexcept { return Version; }

	/// Copy the complete loaded direct set for a reader crossing a barrier.
	/// Reject a mixed owner or a partial span. Output is valid only on success.
	[[nodiscard]] bool ReadShapes(FEntityGuid Owner, std::span<FSpatialShape> Out) const noexcept
	{
		const auto Binding = std::lower_bound(Instances.begin(), Instances.end(), Owner,
			[](const auto& B, FEntityGuid Id) { return B.Value.Id < Id; });
		for (auto It = Binding; It != Instances.end() && It->Value.Id == Owner; ++It)
		{
			if (Loaded[Items.size() + static_cast<std::size_t>(It - Instances.begin())]) { return false; }
		}
		const auto First = std::lower_bound(Items.begin(), Items.end(), Owner,
			[](const auto& Shape, FEntityGuid Id) { return Shape.Id < Id; });
		std::size_t Count{};
		for (auto It = First; It != Items.end() && It->Id == Owner; ++It)
		{
			if (Loaded.empty() || Loaded[static_cast<std::size_t>(It - Items.begin())])
			{
				if (Count == Out.size()) { return false; }
				Out[Count++] = *It;
			}
		}
		return Count == Out.size();
	}

	[[nodiscard]] std::uint8_t GeometryMask() const noexcept
	{
		return static_cast<std::uint8_t>((NumBoxes ? static_cast<int>(ESpatialGeometryType::Box) : 0)
			| (NumTriangles ? static_cast<int>(ESpatialGeometryType::Triangle) : 0)
			| (NumMeshes ? static_cast<int>(ESpatialGeometryType::Mesh) : 0));
	}

	/// Read-only enumeration for backend construction, only at a stable revision.
	template<class FDirect, class FInstanced>
	void ForEachLoaded(const FDirect& Direct, const FInstanced& Instanced) const
	{
		for (std::size_t I = 0; I < Items.size(); ++I)
		{
			if (Loaded.empty() || Loaded[I])
			{
				Direct(Items[I]);
			}
		}
		for (std::size_t I = 0; I < Instances.size(); ++I)
		{
			if (Loaded[Items.size() + I])
			{
				const auto& B = Instances[I];
				const auto& M = Meshes[B.Resource];
				Instanced(B.Value, FSpatialMesh{ M.Key, M.Faces });
			}
		}
	}

	[[nodiscard]] bool Update(const FSpatialShape& Shape)
	{
		if (WorldId.IsValid() || !SpatialDetail::Usable(Shape) || Version == (std::numeric_limits<std::uint64_t>::max)())
		{
			return false;
		}
		const auto I = Lookup(KeyOf(Shape));
		if (I >= Items.size())
		{
			return false;
		}
		--CountOf(I);
		Items[I] = Shape;
		++CountOf(I);
		Refit(I);
		++Version;
		return true;
	}


	/// A batch replaces existing keys (including reactivation) or unloads them.
	/// All validation precedes publication. No input span may alias index storage.
	[[nodiscard]] bool Publish(FEntityGuid World, std::uint64_t ExpectedRevision, std::uint64_t NextRevision,
		std::span<const FSpatialShape> Shapes, std::span<const FSpatialInstance> Bindings,
		std::span<const FSpatialKey> Unload)
	{
		if (!ValidateBatch(World, ExpectedRevision, NextRevision, Shapes, Bindings, Unload))
		{
			return false;
		}
		ApplyBatch(NextRevision, Shapes, Bindings, Unload);
		return true;
	}

private:
	// Only a catalog can bind this private view. Its tree and leaf storage
	// remain at stable addresses throughout a read phase. Direct carries
	// the filter and hit identity for both direct and instanced geometry.
	friend class FSceneCatalog;
	struct FDynamicLeaf
	{
		FSpatialShape Direct;
		const FMesh* Mesh{};
		const FMat4* Transform{};
	};

	std::size_t& CountOf(ESpatialShapeType Type, const FMesh* Mesh) noexcept
	{
		return Mesh ? NumMeshes : Type == ESpatialShapeType::Box ? NumBoxes : NumTriangles;
	}

	[[nodiscard]] bool ValidateBatch(FEntityGuid World, std::uint64_t ExpectedRevision, std::uint64_t NextRevision,
		std::span<const FSpatialShape> Shapes, std::span<const FSpatialInstance> Bindings,
		std::span<const FSpatialKey> Unload)
	{
		if (!World.IsValid() || World != WorldId || Version != ExpectedRevision || NextRevision <= Version)
		{
			return false;
		}
		Touched.clear();
		Touched.reserve(Shapes.size() + Bindings.size() + Unload.size());
		for (const auto& S : Shapes)
		{
			const auto I = Lookup(KeyOf(S));
			if (I >= Items.size() || !SpatialDetail::Usable(S))
			{
				return false;
			}
			Touched.push_back(I);
		}
		for (const auto& B : Bindings)
		{
			const auto I = Lookup(KeyOf(B));
			if (I == KNone || I < Items.size())
			{
				return false;
			}
			const auto& M = Meshes[Instances[I - Items.size()].Resource];
			if (M.Key != B.Mesh || !FAffine{ B.Transform }.Usable(M.Tree.Root()))
			{
				return false;
			}
			Touched.push_back(I);
		}
		for (const FSpatialKey K : Unload)
		{
			const auto I = Lookup(K);
			if (I == KNone || !Loaded[I])
			{
				return false;
			}
			Touched.push_back(I);
		}
		std::sort(Touched.begin(), Touched.end());
		if (std::adjacent_find(Touched.begin(), Touched.end()) != Touched.end())
		{
			return false;
		}
		return true;
	}

	void ApplyBatch(std::uint64_t NextRevision, std::span<const FSpatialShape> Shapes,
		std::span<const FSpatialInstance> Bindings, std::span<const FSpatialKey> Unload) noexcept
	{
		for (const auto& S : Shapes)
		{
			const auto I = Lookup(KeyOf(S));
			CountOf(I) -= Loaded[I];
			Items[I] = S;
			++CountOf(I);
			Loaded[I] = true;
		}
		for (const auto& B : Bindings)
		{
			const auto I = Lookup(KeyOf(B));
			NumMeshes += !Loaded[I];
			auto& Slot = Instances[I - Items.size()];
			Slot.Value = B;
			Slot.Bounds = FAffine{ B.Transform }.Transform(Meshes[Slot.Resource].Tree.Root());
			Loaded[I] = true;
		}
		for (const auto K : Unload)
		{
			const auto I = Lookup(K);
			--CountOf(I);
			Loaded[I] = false;
		}
		for (const auto I : Touched)
		{
			Refit(I);
		}
		Version = NextRevision;
	}

public:
	/// Cold replacement visits the binding table, including unloaded entries.
	[[nodiscard]] bool ReplaceMesh(FEntityGuid World, std::uint64_t ExpectedRevision,
		std::uint64_t NextRevision, const FSpatialMesh& Source)
	{
		const auto R = FindMesh(Source.Key.Id);
		if (!World.IsValid() || World != WorldId || ExpectedRevision != Version || NextRevision <= Version
			|| R == KNone || Source.Key.ContentRevision <= Meshes[R].Key.ContentRevision)
		{
			return false;
		}
		FMesh Next;
		if (!Next.Cook(Source))
		{
			return false;
		}
		for (const auto& B : Instances)
		{
			if (B.Resource == R && !FAffine{ B.Value.Transform }.Usable(Next.Tree.Root()))
			{
				return false;
			}
		}
		Meshes[R] = std::move(Next);
		for (std::size_t I = 0; I < Instances.size(); ++I)
		{
			auto& B = Instances[I];
			if (B.Resource == R)
			{
				B.Value.Mesh = Source.Key;
				B.Bounds = FAffine{ B.Value.Transform }.Transform(Meshes[R].Tree.Root());
				if (Loaded[Items.size() + I])
				{
					Refit(Items.size() + I);
				}
			}
		}
		Version = NextRevision;
		return true;
	}

	/// Radius and half-segment both zero cast a finite ray. Start == End tests overlap.
	[[nodiscard]] FSpatialHit Sweep(const FSpatialQuery& Query) const noexcept
	{
		return CastQuery(Query, nullptr, false);
	}

	/// First accepted blocker only. Only the boolean answer is independent of tree order.
	[[nodiscard]] FSpatialHit Any(const FSpatialQuery& Query) const noexcept
	{
		return CastQuery(Query, nullptr, true);
	}

	/// Complete sorted intersection list. Never clipped to the first blocker.
	[[nodiscard]] bool All(const FSpatialQuery& Query, std::vector<FSpatialHit>& Out) const
	{
		const auto Result = Collect(Query, Out);
		return Result.bValid;
	}

	/// Rectangle is specified by its centre and two half-edge vectors.
	[[nodiscard]] FSpatialHit Rectangle(FVec3 Center, FVec3 HalfAxisU, FVec3 HalfAxisV,
		const FSpatialQuery& Filter) const noexcept
	{
		const V C = V::FromFloat(Center), U = V::FromFloat(HalfAxisU), W = V::FromFloat(HalfAxisV);
		const V E{ std::abs(U.X) + std::abs(W.X), std::abs(U.Y) + std::abs(W.Y),
			std::abs(U.Z) + std::abs(W.Z) };
		return Search(Filter, { C, {}, E }, U.IsFinite() && W.IsFinite()
			&& SpatialDetail::Cross(U, W).LengthSq() > 0.0, nullptr, false,
			[&](ESpatialShapeType Type, V A, V B, V D, double, int)
			{
				return SpatialDetail::NearPlane(Type, A, B, D, C, U, W);
			});
	}

	[[nodiscard]] FSpatialHit Collect(const FSpatialQuery& Query, std::vector<FSpatialHit>& Out) const
	{
		Out.clear();
		const auto Result = CastQuery(Query, &Out, false);
		std::sort(Out.begin(), Out.end(), Earlier);
		return Result;
	}

private:
	[[nodiscard]] static bool Earlier(const FSpatialHit& A, const FSpatialHit& B) noexcept
	{
		if (A.ExactFraction != B.ExactFraction)
		{
			return A.ExactFraction < B.ExactFraction;
		}
		return KeyOf(A) != KeyOf(B) ? KeyOf(A) < KeyOf(B) : A.Face < B.Face;
	}

	[[nodiscard]] FSpatialHit CastQuery(const FSpatialQuery& Q, std::vector<FSpatialHit>* Out,
		bool bAny) const
	{
		const V Start = V::FromFloat(Q.Start);
		const double R = Q.Radius, H = Q.HalfSegment;
		const FSegment Path{ Start, V::FromFloat(Q.End) - Start, { R, R + H, R } };
		return Search(Q, Path, R >= 0 && H >= 0 && (R > 0 || H == 0), Out, bAny,
			[&](ESpatialShapeType Type, V A, V B, V C, double Entry, int Axis)
			{
				return SpatialDetail::Cast(Path, Type, A, B, C, R, H, Entry, Axis);
			});
	}

	/// Near-first traversal and progressively clipped length follow UE 5.6 Chaos/
	/// AABBTree.h:3097-3123 and PhysicsCore/Public/SQVisitor.h:378-409.
	template<class FTest>
	[[nodiscard]] FSpatialHit Search(const FSpatialQuery& Q, const FSegment& Path, bool bValidShape,
		std::vector<FSpatialHit>* Out, bool bAny, FTest Test) const
	{
		FSpatialHit Best;
		Best.Revision = Version;
		if (!bValidShape || Q.Channel == 0 || !Path.Start.IsFinite() || !Path.Delta.IsFinite()
			|| !Path.Extent.IsFinite())
		{
			Best.StatusType = ESpatialStatusType::InvalidRequest;
			return Best;
		}
		if (Version == 0)
		{
			return Best;
		}
		if (Q.RequiredRevision != 0 && Q.RequiredRevision != Version)
		{
			Best.StatusType = ESpatialStatusType::Expired;
			return Best;
		}
		Best.StatusType = ESpatialStatusType::Valid;
		Best.bValid = true;

		bool bDegenerate = false;
		double Limit = 1.0;
		const auto Allowed = [&](const auto& S)
		{
			return (S.Channels & Q.Channel) != 0 && (!S.bTrigger || Q.bIncludeTriggers) && S.Id != Q.Ignore;
		};
		const auto Accept = [&](const auto& S, std::uint32_t Face, const SpatialDetail::FContact& Result)
		{
			if (!(Result.Time <= Limit) || (Q.bPenetratingOnly && Result.Depth <= 0.0))
			{
				return false;
			}
			FSpatialHit Hit;
			Hit.bValid = Hit.bHit = true;
			Hit.StatusType = ESpatialStatusType::Valid;
			Hit.Revision = Version;
			Hit.bStartPenetrating = Result.Depth > 0.0;
			Hit.Depth = static_cast<float>(Result.Depth);
			Hit.Fraction = static_cast<float>(Result.Time);
			Hit.ExactFraction = Result.Time;
			Hit.Normal = Result.Normal.ToFloat();
			Hit.Point = Result.Point.ToFloat();
			Hit.Id = S.Id;
			Hit.Part = S.Part;
			Hit.Face = Face;
			Hit.bTrigger = S.bTrigger;
			if (Out != nullptr)
			{
				Out->push_back(Hit);
			}
			if (!Best.bHit || Earlier(Hit, Best))
			{
				Best = Hit;
				if (Out == nullptr)
				{
					Limit = Result.Time;
				}
			}
			return bAny;
		};
		const auto Direct = [&](const FSpatialShape& S)
		{
			if (!Allowed(S))
			{
				return false;
			}
			int Axis = -1;
			const double Entry = Path.Entry(SpatialDetail::Bounds(S), &Axis);
			if (Entry > Limit)
			{
				return false;
			}
			if (Q.Counters)
			{
				++Q.Counters->ExactTests;
			}
			return Accept(S, 0, Test(S.Type, V::FromFloat(S.A), V::FromFloat(S.B), V::FromFloat(S.C), Entry, Axis));
		};
		const auto EntryOf = [&](const Box& B) { return Path.Entry(B); };
		// A scene built from the static API has no instance or residency
		// records. Keep this specialization free of both per-candidate tests.
		if (!Dynamic && Loaded.empty())
		{
			Tree.Visit<false, false>(Limit, Q.Counters, EntryOf, [&](std::size_t I)
			{
				if (Q.Counters)
				{
					++Q.Counters->Candidates;
				}
				return Direct(Items[I]);
			});
			return Best;
		}
		const auto Mesh = [&](const auto& S, const FMat4& Matrix, const FMesh& M)
		{
			if (Q.Counters)
			{
				++Q.Counters->MeshVisits;
			}
			const FAffine Transform{ Matrix };
			return M.Tree.Visit<true, false>(Limit, Q.Counters,
				[&](const Box& B) { return Path.Entry(Transform.Transform(B)); }, [&](std::size_t I)
			{
				if (Q.Counters)
				{
					++Q.Counters->Candidates;
				}
				const auto& T = M.Faces[I];
				const V A = Transform.Point(V::FromFloat(T.A));
				const V B = Transform.Point(V::FromFloat(T.B));
				const V C = Transform.Point(V::FromFloat(T.C));
				if (!(SpatialDetail::Cross(B - A, C - A).LengthSq() > 0.0))
				{
					bDegenerate = true;
					return true;
				}
				Box BoundsOfFace{ A, A };
				BoundsOfFace.Encapsulate({ B, B });
				BoundsOfFace.Encapsulate({ C, C });
				const double Entry = Path.Entry(BoundsOfFace);
				if (Entry > Limit)
				{
					return false;
				}
				if (Q.Counters)
				{
					++Q.Counters->ExactTests;
				}
				return Accept(S, static_cast<std::uint32_t>(I), Test(ESpatialShapeType::Triangle, A, B, C, Entry, -1));
			});
		};
		if (Dynamic)
		{
			Dynamic->Visit(Limit, Q.Counters, EntryOf, [&](std::size_t Ref)
			{
				if (Q.Counters) { ++Q.Counters->Candidates; }
				const auto L = ReadLeaf(Ref);
				// Each dynamic leaf has already passed its exact world AABB.
				return L.Mesh ? Allowed(L.Direct) && Mesh(L.Direct, *L.Transform, *L.Mesh) : Direct(L.Direct);
			});
		}
		else
		{
			Tree.Visit<false, true>(Limit, Q.Counters, EntryOf, [&](std::size_t I)
			{
				if (!Loaded[I]) { return false; }
				if (Q.Counters) { ++Q.Counters->Candidates; }
				if (I < Items.size()) { return Direct(Items[I]); }
				const auto& Slot = Instances[I - Items.size()];
				if (!Allowed(Slot.Value) || Path.Entry(Slot.Bounds) > Limit) { return false; }
				return Mesh(Slot.Value, Slot.Value.Transform, Meshes[Slot.Resource]);
			});
		}
		if (bDegenerate)
		{
			if (Out)
			{
				Out->clear();
			}
			Best = {};
			Best.Revision = Version;
			Best.StatusType = ESpatialStatusType::InvalidRequest;
		}
		return Best;
	}

	const SpatialDetail::FDynamicSpatialTree* Dynamic{};
	FDynamicLeaf (*ReadLeaf)(std::size_t) noexcept = nullptr;
	std::size_t NumBoxes = 0;
	std::size_t NumTriangles = 0;
	std::size_t NumMeshes = 0;
	FEntityGuid WorldId{};
	std::uint64_t Version = 0;
	std::vector<FSpatialShape> Items;
	std::vector<FMesh> Meshes;
	std::vector<FBinding> Instances;
	std::vector<std::uint8_t> Loaded;
	std::vector<std::size_t> Touched;
	SpatialDetail::FSpatialTree Tree;
};

} // namespace Maho::Simulation
