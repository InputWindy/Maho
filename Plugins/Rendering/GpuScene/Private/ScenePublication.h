/// Staged scene transaction. No borrowed ECS columns survive Record.
/// UE GPUScene.cpp:937-975,1875-1897,1943-1975,2265-2276.
#pragma once

#include <GpuScene/IGpuScene.h>
#include <Shader/IShaderProgramLibrary.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <format>
#include <map>
#include <set>

namespace Maho::GpuScene::Detail
{
// One identity per initialized resource set for history across graphs.
// A new initialization must never inherit the old instance's history.
struct FSceneIdentity {};

/// One old or new caster transform collected by the scene publication.
/// Vsm.Invalidate projects its GPAG root bounds through the transform and
/// marks the overlapped cached pages, matching UE's PreSceneUpdate old-box
/// and PostGPUSceneUpdate new-box invalidation order. Flags: bit0 static,
/// bit1 dynamic, so a static<->dynamic switch marks both.
struct FVsmInvalidation
{
	U32 Geometry{};
	U32 Flags{};
	std::array<float,12> Row{}; // 3x4 row-major world transform, same layout as Matrix()
};

// RDG handle generations alone cannot authenticate the display number
// used by the previous transform accessor. One lease per scene, valid only
// while building this particular graph. Its owner outlives submission.
struct FRecording
{
	IRDGBuilder* Graph{};
	std::size_t FrameSlot{};
	FRDGBufferHandle Table;
	U64 Session{}, Snapshot{};
	U32 HighWater{}, Visible{};
	bool Textured{};
	std::shared_ptr<const FSceneIdentity> Identity;
	U32 Casters{}; // validation of the independent GPU enumeration
	// Published content revision and the per-bounds shadow invalidations of
	// this publication. A consumer must also compare its own accepted
	// revision: a revision that advanced without these records means the
	// publication cannot be covered locally and needs a full invalidation.
	U64 ContentRevision{};
	bool ForceFullInvalidation{};
	std::vector<FVsmInvalidation> VsmInvalidations;
};

using FWords = std::vector<U32>;
constexpr U32 KMaxWords = (128u<<20)/4;
constexpr U32 KRow = 48, KChange = KRow+1;
constexpr U32 KHeader = 16, KResultRow = 64, KSection = 144;

constexpr U32 Lo(U64 X) { return static_cast<U32>(X); }
constexpr U32 Hi(U64 X) { return static_cast<U32>(X>>32); }
constexpr U64 Pair(U32 L,U32 H) { return (U64(H)<<32)|L; }
constexpr U32 Bits(float X) { return std::bit_cast<U32>(X); }
constexpr float Float(U32 X) { return std::bit_cast<float>(X); }
template<class T> U32 Num(const T& V) { return static_cast<U32>(V.size()); }

inline bool Fail(std::string& Error,std::string Message)
{
	Error = std::move(Message);
	return false;
}

struct FComputePrograms
{
	IRenderService& Render;
	IShaderProgramLibrary& Library;
	U32 PushBytes;
	std::string& Error;

	bool operator()(std::string_view Name,U32 Buffers,bool Sample,FRHIComputePipelineHandle& Out) const
	{
		FProgramKey Key;
		FWords Spirv;
		if (!Library.AcquireProgramForDevice(FProgramId::FromName(Name),EShaderStageType::Compute,
			{},Spirv,&Key,&Error) || Spirv.empty() || !Key.IsValid())
			return Fail(Error,std::format("Could not acquire {}: {}",Name,Error));
		FRHIComputePipelineDesc Desc;
		Desc.ComputeSpirv = Spirv;
		Desc.DebugName = Name;
		Desc.StorageBufferBindingCount = Buffers;
		Desc.SampledTextureBindingCount = Sample?1u:0u;
		Desc.PushConstantBytes = PushBytes;
		Out = Render.GetOrCreateComputePipeline(Desc);
		return Out.IsValid() || Fail(Error,std::format("Could not create {}",Name));
	}
};

inline void AppendGuid(FWords& W,FGuid G)
{
	W.insert(W.end(),{Lo(G.High),Hi(G.High),Lo(G.Low),Hi(G.Low)});
}

inline FGuid Guid(const U32* W)
{
	return {Pair(W[0],W[1]),Pair(W[2],W[3])};
}

inline void WriteRaster(FWords& W,const FMaterial& M)
{
	const U32 Flags = (M.TwoSided?1u:0u)|(M.Modulate?2u:0u)|(M.TangentSlotAuthored?4u:0u);
	W.insert(W.end(),{M.BlendModeType,Flags,Bits(M.AlphaCutoff),Bits(M.OpacityLevel),
		Bits(M.BaseColor.X),Bits(M.BaseColor.Y),Bits(M.BaseColor.Z),Bits(M.BaseColor.W),
		Bits(M.UvTiling.X),Bits(M.UvTiling.Y),M.VertexTintSlot,M.TangentSlot,
		Bits(M.UvSubRect.X),Bits(M.UvSubRect.Y),Bits(M.UvSubRect.Z),Bits(M.UvSubRect.W),
		M.OutlineNormalSlot,0,0,0});
}

inline FMaterial ReadRaster(const U32* W)
{
	FMaterial M;
	M.BlendModeType = W[0];
	M.TwoSided = (W[1]&1)!=0;
	M.Modulate = (W[1]&2)!=0;
	M.TangentSlotAuthored = (W[1]&4)!=0;
	M.AlphaCutoff = Float(W[2]);
	M.OpacityLevel = Float(W[3]);
	M.BaseColor = {Float(W[4]),Float(W[5]),Float(W[6]),Float(W[7])};
	M.UvTiling = {Float(W[8]),Float(W[9])};
	M.VertexTintSlot = W[10];
	M.TangentSlot = W[11];
	M.UvSubRect = {Float(W[12]),Float(W[13]),Float(W[14]),Float(W[15])};
	M.OutlineNormalSlot = W[16];
	return M;
}

struct FSet
{
	U32 Geometry{}, Sections{};
};

/// Header: version, capacity, row base, then (count,offset) for GUIDs,
/// geometries, materials and binding sets. All offsets are in uints.
/// Section -> binding indirection is computed once, never per display.
struct FLayout
{
	FWords Initial;
	std::vector<FSet> Sets;
	U32 TableWords{};
	bool Textured{};

	bool Build(const FCatalog& C,U32 Capacity)
	{
		static_assert(KTextureRoles==8);
		if (!Capacity || Capacity>KMaxWords/KChange ||
			C.Instances.size()>KMaxWords/4 || C.Geometries.size()>KMaxWords/4 ||
			C.Materials.size()>KMaxWords/68 || C.BindingSets.size()>KMaxWords/4) return false;
		const U32 RowWords = ((Capacity+63)/64)*64*KRow;
		const U32 Limit = KMaxWords-RowWords;
		if (16+4*(C.Instances.size()+C.Geometries.size()+C.BindingSets.size())+
			68*C.Materials.size()>Limit) return false;

		auto& W = Initial;
		W = {KSceneVersion,Capacity,0,Num(C.Instances),16,Num(C.Geometries),0,Num(C.Materials),0,
			Num(C.BindingSets),0,0,0,0,0,0};
		std::set<std::pair<U64,U64>> Identities;
		for (const auto G : C.Instances)
		{
			if (!(G.High|G.Low) || !Identities.emplace(G.High,G.Low).second) return false;
			AppendGuid(W,G);
		}

		W[6] = Num(W);
		W.resize(W.size()+4*C.Geometries.size());
		for (U32 I=0; I<C.Geometries.size(); ++I)
		{
			const auto& G = C.Geometries[I];
			if (!G.Generation || G.SectionSlots.empty() || G.SectionSlots.size()>Limit-W.size()) return false;
			auto* D = W.data()+W[6]+4*I;
			D[0] = Lo(G.Generation);
			D[1] = Hi(G.Generation);
			D[2] = Num(G.SectionSlots);
			D[3] = Num(W);
			W.insert(W.end(),G.SectionSlots.begin(),G.SectionSlots.end());
		}
		if (52*C.Materials.size()+4*C.BindingSets.size()>Limit-W.size()) return false;
		W[8] = Num(W);
		std::map<U32,U64> TextureGenerations;
		for (const auto& M : C.Materials)
		{
			for (float V : {M.AlphaCutoff,M.OpacityLevel,M.BaseColor.X,M.BaseColor.Y,M.BaseColor.Z,
				M.BaseColor.W,M.UvTiling.X,M.UvTiling.Y,M.UvSubRect.X,M.UvSubRect.Y,M.UvSubRect.Z,M.UvSubRect.W,
				M.Roughness,M.Metallic,M.Specular,M.Emissive.X,M.Emissive.Y,M.Emissive.Z,M.EmissiveIntensity,
				M.ClearCoat,M.ClearCoatRoughness,M.SubsurfaceColor.X,M.SubsurfaceColor.Y,M.SubsurfaceColor.Z,
				M.SubsurfaceOpacity})
				if (!std::isfinite(V)) return false;
			WriteRaster(W,M);
			for (const auto T : M.Textures)
			{
				if (T.Resource==KInvalid)
				{
					if (T.Generation || T.Layer) return false;
				}
				else
				{
					if (!T.Generation || TextureGenerations.emplace(T.Resource,T.Generation).first->second!=T.Generation)
						return false;
					Textured = true;
				}
				W.insert(W.end(),{T.Resource,T.Layer,Lo(T.Generation),Hi(T.Generation)});
			}
		}
		W[10] = Num(W);
		W.resize(W.size()+4*C.BindingSets.size());
		for (U32 I=0; I<C.BindingSets.size(); ++I)
		{
			const auto& Set = C.BindingSets[I];
			if (Set.Geometry>=C.Geometries.size() || Set.Bindings.empty()) return false;
			const auto& Slots = C.Geometries[Set.Geometry].SectionSlots;
			if (Set.Bindings.size()>Slots.size() || 6*Set.Bindings.size()+Slots.size()>Limit-W.size()) return false;
			Sets.push_back({Set.Geometry,Num(Slots)});
			const U32 Base = Num(W);
			const U32 Entry = W[10]+4*I;
			W[Entry] = Set.Geometry;
			W[Entry+1] = Base+6*Num(Set.Bindings);
			W[Entry+2] = Num(Set.Bindings);
			W[Entry+3] = Base;
			std::set<std::pair<U64,U64>> Guids;
			for (U32 J=0; J<Set.Bindings.size(); ++J)
			{
				const auto& B = Set.Bindings[J];
				if (B.Material>=C.Materials.size() || !(B.SlotGuid.High|B.SlotGuid.Low) ||
					!Guids.emplace(B.SlotGuid.High,B.SlotGuid.Low).second ||
					(J && Set.Bindings[J-1].MaterialSlotIndex>=B.MaterialSlotIndex)) return false;
				W.insert(W.end(),{B.MaterialSlotIndex,B.Material});
				AppendGuid(W,B.SlotGuid);
			}
			std::vector<bool> Used(Set.Bindings.size());
			for (const U32 Slot : Slots)
			{
				auto It = std::lower_bound(Set.Bindings.begin(),Set.Bindings.end(),Slot,
					[](const FBinding& B,U32 Index){return B.MaterialSlotIndex<Index;});
				if (It==Set.Bindings.end() || It->MaterialSlotIndex!=Slot) return false;
				const U32 Index = static_cast<U32>(It-Set.Bindings.begin());
				Used[Index] = true;
				W.push_back(Base+6*Index);
			}
			if (std::find(Used.begin(),Used.end(),false)!=Used.end()) return false;
		}
		// The legacy 52-word material rows are unchanged. The appended 16-word
		// PBR row is reached through header word 11 and shares the same limit.
		if (W.size()>Limit || 16*C.Materials.size()>Limit-W.size()) return false;
		W[11] = Num(W);
		for (const auto& M : C.Materials)
		{
			W.insert(W.end(),{Bits(M.Roughness),Bits(M.Metallic),Bits(M.Specular),M.ShadingModelType,
				Bits(M.Emissive.X),Bits(M.Emissive.Y),Bits(M.Emissive.Z),Bits(M.EmissiveIntensity),
				Bits(M.ClearCoat),Bits(M.ClearCoatRoughness),
				Bits(M.SubsurfaceColor.X),Bits(M.SubsurfaceColor.Y),Bits(M.SubsurfaceColor.Z),
				Bits(M.SubsurfaceOpacity),0,0});
		}
		W[2] = Num(W);
		TableWords = Num(W)+RowWords;
		return true;
	}
};

inline bool Equal(FVec3 A,FVec3 B) { return A.X==B.X && A.Y==B.Y && A.Z==B.Z; }

inline bool Same(const FChange& A,const FChange& B)
{
	return A.Instance==B.Instance && A.BindingSet==B.BindingSet &&
		A.Visible==B.Visible && A.CastShadow==B.CastShadow && A.Dynamic==B.Dynamic &&
		Equal(A.Position,B.Position) && Equal(A.RotationEuler,B.RotationEuler) && Equal(A.Scale,B.Scale);
}

inline bool Matrix(FWords& W,const FChange& C,bool Normal=false)
{
	// SceneData.ush:993-1010,1094-1122. Input is strictly orthogonal
	// TRS. R * reciprocal(S) is the inverse-transpose without squaring
	// scales, losing reflection parity or multiplying scale components.
	FVec3 S = C.Scale;
	if (Normal)
	{
		if (!S.X || !S.Y || !S.Z) return false;
		S = {1.f/S.X,1.f/S.Y,1.f/S.Z};
	}
	const auto M = FMat4::MakeTRS(Normal?FVec3{}:C.Position,C.RotationEuler,S);
	for (int Row=0; Row<3; ++Row)
		for (int Col=0; Col<4; ++Col)
		{
			float Value = M.At(Col,Row);
			if (!std::isfinite(Value)) return false;
			W.push_back(Bits(Value));
		}
	return true;
}

struct FOwner
{
	FChange Row;
	U64 Generation{}, Retirement{};
};

/// Only touched slots and identities are staged. New map nodes are moved
/// into the live map after submission, without allocating in the callback.
struct FDraft
{
	U64 Session{}, Sections{}, ContentRevision{};
	U32 HighWater{}, Reclaimed{}, Visible{}, Casters{};
	bool ForceFullInvalidation{};
	std::vector<FVsmInvalidation> VsmInvalidations;
	std::map<U32,U32> Added;
	std::vector<std::pair<U32,FOwner>> Updates;
};

struct FPublication
{
	FLayout Layout;
	// Advances only when a publication actually writes, creates, removes
	// or resets instance rows. Snapshot is the per-frame display number.
	U64 Session{}, Snapshot{}, ContentRevision{}, Sections{};
	U32 HighWater{}, Visible{}, Casters{};
	std::vector<FOwner> Owners;
	std::map<U32,U32> ByEntity;
	FWords ByInstance, Free, Retiring;
	U32 First{}, Waiting{};

	bool Initialize(const FCatalog& Catalog,U32 Capacity)
	{
		if (!Layout.Build(Catalog,Capacity)) return false;
		Owners.resize(Capacity);
		ByInstance.resize(Catalog.Instances.size(),KInvalid);
		Free.reserve(Capacity);
		Retiring.resize(Capacity);
		return true;
	}

	// Completion is monotone, even when recording the next frame fails.
	void Recycle(U64 Completed)
	{
		while (Waiting && Owners[Retiring[First]].Retirement<=Completed)
		{
			Free.push_back(Retiring[First]);
			First = (First+1)%Num(Owners);
			--Waiting;
		}
	}

	bool Prepare(const FBatch& Batch,U64 Completed,FDraft& D,FWords& W,FSceneFrame& Out,std::string& Error)
	{
		if (!Batch.Session || Snapshot==UINT64_MAX || (Batch.Session!=Session && !Batch.Rebuild))
			return Fail(Error,"Scene session changed without a complete publication or snapshot exhausted");
		Recycle(Completed);
		D.Session = Out.Session = Batch.Session;
		D.HighWater = HighWater;
		D.Visible = Visible;
		D.Casters = Casters;
		D.Sections = Sections;
		Out.Snapshot = Snapshot+1;
		Out.Capacity = Num(Owners);
		const bool SameWorld = Session==Batch.Session;
		// Content revision counts real row-content changes only. A full
		// rebuild that rewrites identical rows keeps it strictly stable.
		bool ContentChanged = Snapshot==0 || !SameWorld;
		// UE PreSceneUpdate/PostGPUSceneUpdate: old caster bounds are
		// collected while they are still readable, then new bounds after the
		// row commit. Vsm.Invalidate consumes the list only when the consumer
		// can prove this publication is the accepted revision plus one.
		const auto IsShadowCaster = [](const FChange& C)
		{
			return !C.Removed && C.Visible && C.CastShadow;
		};
		D.ForceFullInvalidation = Snapshot==0 || !SameWorld;
		D.VsmInvalidations.clear();
		const auto PushInvalidation = [&](const FChange& C,U32 InvFlags)
		{
			if (!IsShadowCaster(C) || D.ForceFullInvalidation) return;
			FWords Tmp;
			if (!Matrix(Tmp,C))
			{
				// Without a finite transform the exact footprint is unknown:
				// fall back to the complete-pool invalidation.
				D.ForceFullInvalidation = true;
				D.VsmInvalidations.clear();
				return;
			}
			FVsmInvalidation Entry;
			Entry.Geometry = Layout.Sets[C.BindingSet].Geometry;
			Entry.Flags = InvFlags;
			for (U32 I=0; I<12; ++I) Entry.Row[I] = Float(Tmp[I]);
			D.VsmInvalidations.push_back(Entry);
		};
		// The window is already coalesced. A destroy of an entity not in the
		// scene is harmless. Never apply it to a more recent generation.
		std::set<U64> Seen;
		std::map<U32,const FChange*> Live;
		std::set<U32> Removed, Instances;
		for (const auto& C : Batch.Changes)
		{
			if (!C.EntityGeneration || !Seen.insert(Pair(C.EntityIndex,C.EntityGeneration)).second)
				return Fail(Error,"Missing or duplicated scene entity identity");
			if (C.Removed)
			{
				if (Batch.Rebuild) return Fail(Error,"Removed row in complete scene publication");
				const auto It = ByEntity.find(C.EntityIndex);
				if (It!=ByEntity.end() && Owners[It->second].Row.EntityGeneration==C.EntityGeneration)
					Removed.insert(It->second);
			}
			else if (C.Instance>=ByInstance.size() || C.BindingSet>=Layout.Sets.size() ||
				!Live.emplace(C.EntityIndex,&C).second || !Instances.insert(C.Instance).second)
				return Fail(Error,"Invalid or duplicated scene instance, binding set or entity");
		}
		if (Batch.Rebuild)
		{
			for (const auto& [Index,Slot] : ByEntity)
			{
				const auto It = Live.find(Index);
				if (!SameWorld || It==Live.end() || It->second->EntityGeneration!=Owners[Slot].Row.EntityGeneration)
					Removed.insert(Slot);
			}
		}
		for (const auto Slot : Removed)
		{
			const auto& Old = Owners[Slot];
			ContentChanged = true;
			if (IsShadowCaster(Old.Row)) PushInvalidation(Old.Row,Old.Row.Dynamic?2u:1u);
			D.Sections -= Layout.Sets[Old.Row.BindingSet].Sections;
			D.Visible -= Old.Row.Visible?1u:0u;
			if (Old.Row.Visible && Old.Row.CastShadow) --D.Casters;
			Out.Writes.push_back({Slot,Old.Generation,0,0,true});
			FOwner Tombstone{};
			Tombstone.Row.Removed = true;
			Tombstone.Generation = Old.Generation;
			D.Updates.emplace_back(Slot,Tombstone);
			W.push_back(Slot);
			W.resize(W.size()+KRow);
		}
		for (const auto& [Index,Source] : Live)
		{
			const auto& C = *Source;
			const auto It = ByEntity.find(Index);
			const bool New = It==ByEntity.end() || Removed.contains(It->second);
			U32 Slot{};
			if (New)
			{
				if (D.Reclaimed<Free.size()) Slot = Free[Num(Free)-1-D.Reclaimed++];
				else if (D.HighWater<Owners.size()) Slot = D.HighWater++;
				else return Fail(Error,std::format("Scene slot capacity {} exhausted, {} retiring including this frame",
					Owners.size(),Waiting+Removed.size()));
				D.Added.emplace(Index,Slot);
			}
			else Slot = It->second;
			const auto& Old = Owners[Slot];
			const auto& Prev = Old.Row;
			const auto Other = ByInstance[C.Instance];
			if (New && Other!=KInvalid && !Removed.contains(Other))
				return Fail(Error,"Scene instance belongs to another live entity");
			if (!New && (Prev.EntityGeneration!=C.EntityGeneration || Prev.Instance!=C.Instance))
				return Fail(Error,"Scene identity replacement requires removing the previous entity");
			if (New) ContentChanged = true;
			else if (!Same(Prev,C)) ContentChanged = true;
			if (!New && !C.ResetHistory && !Batch.Rebuild && Same(Prev,C)) continue;
			if (New && Old.Generation==UINT64_MAX) return Fail(Error,"Scene slot generation exhausted");

			// Rows rewritten with identical content by a rebuild or history
			// reset must not emit invalidations. Real changes push the old
			// and the new caster footprint; a static<->dynamic switch marks
			// both layers on both footprints so neither layer keeps a ghost.
			if (New)
			{
				if (IsShadowCaster(C)) PushInvalidation(C,C.Dynamic?2u:1u);
			}
			else if (!Same(Prev,C))
			{
				const bool OldCast = IsShadowCaster(Prev);
				const bool NewCast = IsShadowCaster(C);
				const bool Toggle = Prev.Dynamic!=C.Dynamic;
				if (OldCast) PushInvalidation(Prev,(Toggle&&NewCast)?3u:(Prev.Dynamic?2u:1u));
				if (NewCast) PushInvalidation(C,(Toggle&&OldCast)?3u:(C.Dynamic?2u:1u));
			}

			const U64 Generation = Old.Generation+(New?1:0);
			const auto& Set = Layout.Sets[C.BindingSet];
			const bool History = !New && !Batch.Rebuild && !C.ResetHistory && Prev.Visible && C.Visible &&
				Set.Geometry==Layout.Sets[Prev.BindingSet].Geometry;
			const bool Mirror = ((C.Scale.X<0)!=(C.Scale.Y<0))!=(C.Scale.Z<0);
			const U32 Flags = 1u|(C.Visible?2u:0u)|(C.CastShadow?4u:0u)|(Mirror?8u:0u)|
				(History?16u:0u)|(C.Dynamic?32u:0u);
			W.insert(W.end(),{Slot,Lo(Generation),Hi(Generation),Flags,C.Instance,
				Lo(D.Session),Hi(D.Session),Index,C.EntityGeneration,C.BindingSet,0,Lo(Out.Snapshot),Hi(Out.Snapshot)});
			if (!Matrix(W,C) || !Matrix(W,History?Prev:C) || !Matrix(W,C,true))
				return Fail(Error,"Non-finite or singular GPU scene transform");

			const bool Reused = New && Old.Generation!=0;
			if (Reused) ++Out.Reused;
			Out.Writes.push_back({Slot,Generation,Reused?Old.Retirement:0,Reused?Completed:0,false});
			D.Updates.emplace_back(Slot,FOwner{C,Generation});
			if (!New)
			{
				D.Sections -= Layout.Sets[Prev.BindingSet].Sections;
				D.Visible -= Prev.Visible?1u:0u;
				if (Prev.Visible && Prev.CastShadow) --D.Casters;
			}
			D.Sections += Set.Sections;
			D.Visible += C.Visible?1u:0u;
			if (C.Visible && C.CastShadow) ++D.Casters;
		}
		Out.Live = Num(ByEntity)-Num(Removed)+Num(D.Added);
		Out.Visible = D.Visible;
		Out.HighWater = D.HighWater;
		Out.Retiring = Waiting+Num(Removed);
		// Only a real row write, initial publication or session reset
		// changes content. A no-op batch keeps the revision strictly stable.
		const bool Changed = ContentChanged;
		D.ContentRevision = ContentRevision+U64(Changed);
		Out.ContentRevision = D.ContentRevision;
		Out.InstanceBytes = W.size()*sizeof(U32);
		Out.UploadedBytes = Out.InstanceBytes+(Snapshot?0:Layout.Initial.size()*sizeof(U32));
		return true;
	}

	void Publish(FDraft& D,U64 Epoch)
	{
		if (!Epoch) return;
		if (!Snapshot) FWords{}.swap(Layout.Initial);
		Session = D.Session;
		++Snapshot;
		ContentRevision = D.ContentRevision;
		Sections = D.Sections;
		Visible = D.Visible;
		Casters = D.Casters;
		HighWater = D.HighWater;
		Free.resize(Free.size()-D.Reclaimed);
		// Removes precede additions, including entity index reuse in one window.
		for (const auto& [Slot,Next] : D.Updates)
		{
			auto& Old = Owners[Slot];
			if (Next.Row.Removed)
			{
				ByEntity.erase(Old.Row.EntityIndex);
				ByInstance[Old.Row.Instance] = KInvalid;
				Retiring[(First+Waiting)%Num(Owners)] = Slot;
				++Waiting;
			}
			else ByInstance[Next.Row.Instance] = Slot;
			Old = Next;
			if (Next.Row.Removed) Old.Retirement = Epoch;
		}
		ByEntity.merge(D.Added);
	}
};
} // namespace Maho::GpuScene::Detail
