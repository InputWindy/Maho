#include "ProjectImporterInternal.h"

#include <array>
#include <limits>
#include <numeric>

namespace Maho::ProjectImportDetail
{
namespace
{
namespace Glb = MahoProjectImportGlb::Detail;
using FJson = MahoProjectImportJson::FJsonValue;

// The node basis, TRS and derivative construction are from the geometry and
// tangent corrections in ff149d4's GlbLoader. Keep authored and derived data
// distinct per primitive. World import retains its original merged slot policy.
/// @brief One basis per composed node. Signed cofactors equal |det| times the inverse transpose.
/// Normalizing in double before narrowing removes that positive factor even for tiny float scales.
struct FNodeBasis
{
	using FRows = std::array<double, 9>;
	FRows Linear{};
	FRows Normal{};
	float Handedness = 1.0f;

	[[nodiscard]] bool Initialize(const Maho::FMat4& Model) noexcept
	{
		for (const float Component : Model.M)
		{
			if (!std::isfinite(Component))
			{
				return false;
			}
		}
		for (int Row = 0; Row < 3; ++Row)
		{
			for (int Col = 0; Col < 3; ++Col)
			{
				Linear[static_cast<std::size_t>(3 * Row + Col)] = Model.At(Col, Row);
			}
		}
		const auto& [A, B, C, D, E, F, G, H, I] = Linear;
		Normal = { E * I - F * H, F * G - D * I, D * H - E * G,
			C * H - B * I, A * I - C * G, B * G - A * H,
			B * F - C * E, C * D - A * F, A * E - B * D };
		const double Determinant = A * Normal[0] + B * Normal[1] + C * Normal[2];
		if (Determinant == 0.0)
		{
			return false;
		}
		Handedness = Determinant < 0.0 ? -1.0f : 1.0f;
		for (double& Component : Normal)
		{
			Component *= Handedness;
		}
		return true;
	}

	[[nodiscard]] static Maho::FVec3 Unit(const FRows& Rows, const Maho::FVec3& V) noexcept
	{
		const double X = Rows[0] * V.X + Rows[1] * V.Y + Rows[2] * V.Z;
		const double Y = Rows[3] * V.X + Rows[4] * V.Y + Rows[5] * V.Z;
		const double Z = Rows[6] * V.X + Rows[7] * V.Y + Rows[8] * V.Z;
		const double Length = std::sqrt(X * X + Y * Y + Z * Z);
		if (Length == 0.0)
		{
			return {};
		}
		return { static_cast<float>(X / Length), static_cast<float>(Y / Length), static_cast<float>(Z / Length) };
	}

	[[nodiscard]] Maho::FVec4 Tangent(const Maho::FVec4& Value) const noexcept
	{
		return { Unit(Linear, { Value.X, Value.Y, Value.Z }), Value.W * Handedness };
	}
};

/// @brief glTF 2.0 node.schema.json defines matrix in column order, exactly FMat4::M.
/// A missing TRS member gets its schema default. Never turn an invalid member into an identity.
[[nodiscard]] inline bool NodeLocalMatrix(const MahoProjectImportJson::FJsonValue& Node, Maho::FMat4& Out)
{
	const auto Read = [](const MahoProjectImportJson::FJsonValue& Array, std::span<float> Values)
	{
		if (!Array.IsArray() || Array.Items.size() != Values.size())
		{
			return false;
		}
		for (std::size_t Index = 0; Index < Values.size(); ++Index)
		{
			const auto& Item = Array.Items[Index];
			if (!Item.IsNumber() || !std::isfinite(Item.Number)
				|| std::fabs(Item.Number) > (std::numeric_limits<float>::max)())
			{
				return false;
			}
			Values[Index] = static_cast<float>(Item.Number);
		}
		return true;
	};

	const auto* Translation = Node.Find("translation");
	const auto* Rotation = Node.Find("rotation");
	const auto* Scale = Node.Find("scale");
	if (const auto* Matrix = Node.Find("matrix"))
	{
		return !Translation && !Rotation && !Scale && Read(*Matrix, Out.M)
			&& Out.At(0, 3) == 0.0f && Out.At(1, 3) == 0.0f && Out.At(2, 3) == 0.0f && Out.At(3, 3) == 1.0f;
	}

	float T[3]{};
	float R[4]{ 0.0f, 0.0f, 0.0f, 1.0f };
	float S[3]{ 1.0f, 1.0f, 1.0f };
	if ((Translation && !Read(*Translation, T)) || (Rotation && !Read(*Rotation, R))
		|| (Scale && !Read(*Scale, S)))
	{
		return false;
	}
	const Maho::FQuat Quat{ R[0], R[1], R[2], R[3] };
	const float LengthSq = Quat.X * Quat.X + Quat.Y * Quat.Y + Quat.Z * Quat.Z + Quat.W * Quat.W;
	if (!std::isfinite(LengthSq) || LengthSq <= Maho::KMathEpsilonSq)
	{
		return false;
	}
	Out = Maho::FMat4::MakeTRS({ T[0], T[1], T[2] }, Quat.Normalized(), { S[0], S[1], S[2] });
	return true;
}

// Widen *before* subtracting. Products of float edges and UVs can overflow
// or underflow in float even when the resulting unit direction is ordinary.
struct FFrameVector
{
	double X{}, Y{}, Z{};

	[[nodiscard]] static FFrameVector From(Maho::FVec3 V) { return { V.X, V.Y, V.Z }; }
	[[nodiscard]] FFrameVector operator-(FFrameVector V) const { return { X - V.X, Y - V.Y, Z - V.Z }; }
	[[nodiscard]] FFrameVector operator*(double K) const { return { X * K, Y * K, Z * K }; }
	void Add(FFrameVector V) { X += V.X; Y += V.Y; Z += V.Z; }
	[[nodiscard]] double Dot(FFrameVector V) const { return X * V.X + Y * V.Y + Z * V.Z; }
	[[nodiscard]] FFrameVector Cross(FFrameVector V) const
	{
		return { Y * V.Z - Z * V.Y, Z * V.X - X * V.Z, X * V.Y - Y * V.X };
	}

	[[nodiscard]] Maho::FVec3 Unit() const
	{
		const double Length = std::hypot(X, Y, Z);
		if (!(Length > 0.0) || !std::isfinite(Length)) { return {}; }
		return { static_cast<float>(X / Length), static_cast<float>(Y / Length), static_cast<float>(Z / Length) };
	}
};

/// @brief The smooth (area-weighted) normals the four-stream contract needs when `NORMAL` is absent.
inline void GenerateNormals(const std::vector<Maho::FVec3>& Positions,
	const std::vector<std::uint32_t>& Indices, std::vector<Maho::FVec3>& Out)
{
	std::vector<FFrameVector> Areas(Positions.size());
	for (std::size_t Index = 0; Index + 2 < Indices.size(); Index += 3)
	{
		const auto A = Indices[Index], B = Indices[Index + 1], C = Indices[Index + 2];
		if (A >= Positions.size() || B >= Positions.size() || C >= Positions.size()) { continue; }
		const auto Origin = FFrameVector::From(Positions[A]);
		const auto Edge1 = FFrameVector::From(Positions[B]) - Origin;
		const auto Edge2 = FFrameVector::From(Positions[C]) - Origin;
		const auto Face = Edge1.Cross(Edge2);
		for (const auto I : { A, B, C }) { Areas[I].Add(Face); }
	}
	Out.resize(Positions.size());
	for (std::size_t I = 0; I < Areas.size(); ++I)
	{
		const auto Normal = Areas[I].Unit();
		Out[I] = Normal;
	}
}

/// @brief Accumulate both position derivatives (Lengyel tangent-space construction).
/// One vertex cannot represent opposite UV orientations. Leave such corners and
/// singular charts unmapped, with w = 0.
inline void GenerateTangents(const std::vector<Maho::FVec3>& Positions,
	const std::vector<Maho::FVec3>& Normals, const std::vector<Maho::FVec2>& Uvs,
	const std::vector<std::uint32_t>& Indices, std::vector<Maho::FVec4>& Out)
{
	Out.assign(Positions.size(), Maho::FVec4{ 0, 0, 0, 0 });
	if (Uvs.size() != Positions.size() || Normals.size() != Positions.size()) { return; }

	struct FCornerFrame
	{
		FFrameVector U, V;
		float Sign{};
		bool bInvalid{};
	};
	std::vector<FCornerFrame> Frames(Positions.size());
	for (std::size_t Index = 0; Index + 2 < Indices.size(); Index += 3)
	{
		const auto A = Indices[Index], B = Indices[Index + 1], C = Indices[Index + 2];
		if (A >= Positions.size() || B >= Positions.size() || C >= Positions.size()) { continue; }
		const auto Origin = FFrameVector::From(Positions[A]);
		const auto Edge1 = FFrameVector::From(Positions[B]) - Origin;
		const auto Edge2 = FFrameVector::From(Positions[C]) - Origin;
		const double U1 = double{Uvs[B].X} - Uvs[A].X, V1 = double{Uvs[B].Y} - Uvs[A].Y;
		const double U2 = double{Uvs[C].X} - Uvs[A].X, V2 = double{Uvs[C].Y} - Uvs[A].Y;
		const double Det = U1 * V2 - U2 * V1;
		if (Det == 0.0 || !std::isfinite(Det))
		{
			for (const auto I : { A, B, C }) { Frames[I].bInvalid = true; }
			continue;
		}
		const auto U = (Edge1 * V2 - Edge2 * V1) * (1.0 / Det);
		const auto V = (Edge2 * U1 - Edge1 * U2) * (1.0 / Det);
		// cross(U,V) = cross(Edge1,Edge2) / Det. Only the sign is needed here.
		const auto Area = Edge1.Cross(Edge2) * (Det < 0.0 ? -1.0 : 1.0);
		for (const auto I : { A, B, C })
		{
			auto& Frame = Frames[I];
			const double Orientation = Area.Dot(FFrameVector::From(Normals[I]));
			const float Sign = Orientation < 0.0 ? -1.0f : 1.0f;
			Frame.bInvalid = Frame.bInvalid || !std::isfinite(Orientation) || Orientation == 0.0
				|| (Frame.Sign != 0 && Frame.Sign != Sign);
			Frame.Sign = Sign;
			Frame.U.Add(U);
			Frame.V.Add(V);
		}
	}

	for (std::size_t I = 0; I < Frames.size(); ++I)
	{
		const auto& Frame = Frames[I];
		if (Frame.bInvalid || Frame.Sign == 0.0f) { continue; }
		const auto N = FFrameVector::From(Normals[I]);
		const auto T = N.Cross(Frame.U).Cross(N).Unit();
		// UE NaniteAttributeDecode.ush:808-814. Cancellation or a sign
		// reversal after averaging cannot supply a consistent chart.
		const double Hand = N.Cross(FFrameVector::From(T)).Dot(Frame.V);
		if (Hand * Frame.Sign > 0 && std::isfinite(Hand)) { Out[I] = { T, Frame.Sign }; }
	}
}

bool IsUnsigned(const FJson& Value)
{
	return Value.IsNumber() && Value.Number >= 0.0 && Value.Number <= UINT32_MAX
		&& std::floor(Value.Number) == Value.Number;
}

bool IndexField(const FJson& Object, std::string_view Field, std::size_t& Index)
{
	const auto* Value = Object.Find(Field);
	if (!Value || !IsUnsigned(*Value)) return false;
	Index = static_cast<std::size_t>(Value->Number);
	return true;
}

bool ValidLayout(const FJson& Root, std::size_t Size)
{
	const auto* Asset = Root.Find("asset");
	const auto* Buffers = Root.Find("buffers");
	const auto* Views = Root.Find("bufferViews");
	const auto* Accessors = Root.Find("accessors");
	const auto* Nodes = Root.Find("nodes");
	const auto* Meshes = Root.Find("meshes");
	std::string Version;
	std::size_t Length{};
	if (!Asset || !Asset->GetString("version", Version) || Version != "2.0"
		|| !Buffers || !Buffers->IsArray() || Buffers->Items.size() != 1
		|| Buffers->Items[0].Find("uri") || !IndexField(Buffers->Items[0], "byteLength", Length)
		|| !Length || Length > Size || Size - Length > 3
		|| !Views || !Views->IsArray() || !Accessors || !Accessors->IsArray()
		|| !Nodes || !Nodes->IsArray() || !Meshes || !Meshes->IsArray()) return false;
	for (const auto& View : Views->Items)
	{
		std::size_t Buffer{}, Offset{}, Bytes{}, Stride{};
		if (!IndexField(View, "buffer", Buffer) || Buffer || !IndexField(View, "byteLength", Bytes) || !Bytes
			|| (View.Find("byteOffset") && !IndexField(View, "byteOffset", Offset))
			|| (View.Find("byteStride") && (!IndexField(View, "byteStride", Stride)
				|| Stride < 4 || Stride > 252 || Stride % 4))
			|| Offset > Length || Bytes > Length - Offset) return false;
	}
	for (const auto& Accessor : Accessors->Items)
	{
		std::size_t Field{};
		if (!IndexField(Accessor, "count", Field) || !Field || !IndexField(Accessor, "componentType", Field)
			|| !IndexField(Accessor, "bufferView", Field) || Field >= Views->Items.size()
			|| (Accessor.Find("byteOffset") && !IndexField(Accessor, "byteOffset", Field))
			|| (Accessor.Find("normalized") && !Accessor.Find("normalized")->IsBool())
			|| Accessor.Find("sparse")) return false;
	}
	const auto ValidNodes = [Nodes](const FJson& Array)
	{
		return Array.IsArray() && std::all_of(Array.Items.begin(), Array.Items.end(),
			[Nodes](const auto& V){ return IsUnsigned(V) && V.Number < static_cast<double>(Nodes->Items.size()); });
	};
	for (const auto& Node : Nodes->Items)
	{
		if (!Node.IsObject() || (Node.Find("children") && !ValidNodes(*Node.Find("children")))) return false;
	}
	if (const auto* Materials = Root.Find("materials"); Materials && !Materials->IsArray()) return false;
	const auto* Scenes = Root.Find("scenes");
	if (!Scenes) return !Root.Find("scene");
	std::size_t Scene{};
	if ((Root.Find("scene") && !IndexField(Root, "scene", Scene))
		|| !Scenes->IsArray() || Scene >= Scenes->Items.size()) return false;
	const auto* Roots = Scenes->Items[Scene].Find("nodes");
	return Roots && ValidNodes(*Roots) && !Roots->Items.empty();
}

// Validate the last element against the declared view before allocating even
// the first element. A range check against the whole BIN chunk is insufficient.
bool ValidAccessor(const Glb::FDocument& Doc, const Glb::FAccessor& Acc)
{
	if (!Acc.Count || !Acc.Components || !Acc.bHasBufferView || Acc.BufferView >= Doc.BufferViews.size()) return false;
	const auto& View = Doc.BufferViews[Acc.BufferView];
	const auto Width = Glb::ComponentSize(Acc.ComponentType);
	const auto Size = Width * Acc.Components;
	const auto Stride = View.ByteStride ? View.ByteStride : Size;
	return Width && Stride >= Size && (View.ByteOffset + Acc.ByteOffset) % Width == 0
		&& Acc.ByteOffset <= View.ByteLength && Size <= View.ByteLength - Acc.ByteOffset
		&& Acc.Count - 1 <= (View.ByteLength - Acc.ByteOffset - Size) / Stride;
}

bool Finite(FVec2 V) { return std::isfinite(V.X) && std::isfinite(V.Y); }
bool Finite(FVec3 V) { return std::isfinite(V.X) && std::isfinite(V.Y) && std::isfinite(V.Z); }
bool Finite(FVec4 V) { return Finite(FVec3{ V.X, V.Y, V.Z }) && std::isfinite(V.W); }

struct FSectionReader
{
	const Glb::FDocument& Doc;
	FRenderAssetMesh& Mesh;
	std::string& Error;
	std::array<std::string_view, KStaticMeshMaxAuxSlots> Plan{};
	std::array<const FProjectVertexSlotBinding*, KStaticMeshMaxAuxSlots> Declared{};
	std::vector<bool> Seen{};

	bool Fail(std::string Message)
	{
		Error = std::move(Message);
		return false;
	}

	bool ReadPrimitive(const FJson& Primitive, const FNodeBasis& Basis, FRenderAssetSection& Section)
	{
		std::size_t Value{};
		if (!Primitive.IsObject() || (Primitive.Find("mode") && (!IndexField(Primitive, "mode", Value) || Value != 4)))
			return Fail("only triangle primitives are supported");
		Section.bExplicitSlot = Primitive.Find("material") != nullptr;
		if (Section.bExplicitSlot)
		{
			if (!IndexField(Primitive, "material", Value) || Value >= Doc.MaterialCount)
				return Fail("material slot exceeds GLB materials");
		}
		else
		{
			if (Doc.MaterialCount > 1) return Fail("ambiguous primitive without material");
			Value = 0;
		}
		if (Value >= MahoProjectImportGlb::KMaxGlbSubMeshes) return Fail("material slot exceeds importer capacity");
		Section.MaterialSlotIndex = static_cast<std::uint32_t>(Value);
		const auto* Attributes = Primitive.Find("attributes");
		if (!Attributes || !Attributes->IsObject()) return Fail("missing attributes");
		auto& Geo = Section.Geometry;
		const auto Get = [this](const FJson& Obj, std::string_view Key) -> const Glb::FAccessor*
		{
			std::size_t Index{};
			if (!IndexField(Obj, Key, Index) || Index >= Doc.Accessors.size()) return nullptr;
			return &Doc.Accessors[Index];
		};
		const auto* Positions = Get(*Attributes, "POSITION");
		if (!Positions || !Glb::ReadVec3(Doc, *Positions, Geo.Positions)) return Fail("invalid POSITION");
		const auto Count = Geo.Positions.size();
		const auto Read = [&](const char* Name, auto Reader, auto& Values, bool& Present)
		{
			Present = Attributes->Find(Name) != nullptr;
			if (!Present) return true;
			const auto* Acc = Get(*Attributes, Name);
			return Acc && Acc->Count == Count && Reader(Doc, *Acc, Values);
		};
		if (!Read("NORMAL", Glb::ReadVec3, Geo.Normals, Section.bHasNormals)) return Fail("invalid NORMAL");
		if (!Read("TANGENT", Glb::ReadVec4, Geo.Tangents, Section.bHasTangents)) return Fail("invalid TANGENT");
		if (!Read("TEXCOORD_0", Glb::ReadVec2, Geo.UV0, Section.bHasUv0)) return Fail("invalid TEXCOORD_0");
		Section.bHasIndices = Primitive.Find("indices") != nullptr;
		if (Section.bHasIndices)
		{
			const auto* Acc = Get(Primitive, "indices");
			if (!Acc || Acc->bNormalized || !Glb::ReadIndices(Doc, *Acc, Geo.Indices)) return Fail("invalid indices");
		}
		else
		{
			Geo.Indices.resize(Count);
			std::iota(Geo.Indices.begin(), Geo.Indices.end(), 0u);
		}
		if (Geo.Indices.size() % 3 != 0 || std::any_of(Geo.Indices.begin(), Geo.Indices.end(),
			[Count](auto Index){ return Index >= Count; })) return Fail("incomplete triangle or index out of range");
		for (std::size_t I = 0; I < Count; ++I)
		{
			if (!Finite(Geo.Positions[I]) || (Section.bHasNormals && !Finite(Geo.Normals[I]))
				|| (Section.bHasUv0 && !Finite(Geo.UV0[I]))
				|| (Section.bHasTangents && (!Finite(Geo.Tangents[I]) || std::abs(Geo.Tangents[I].W) != 1.0f)))
				return Fail("non-finite vertex or invalid tangent sign");
		}
		if (!Section.bHasNormals) GenerateNormals(Geo.Positions, Geo.Indices, Geo.Normals);
		if (!Section.bHasTangents) GenerateTangents(Geo.Positions, Geo.Normals, Geo.UV0, Geo.Indices, Geo.Tangents);
		if (!Section.bHasUv0) Geo.UV0.resize(Count, FVec2{ 0, 0 });
		Section.bMirrored = Basis.Handedness < 0;
		if (Section.bMirrored)
		{
			for (std::size_t I = 0; I < Geo.Indices.size(); I += 3) std::swap(Geo.Indices[I + 1], Geo.Indices[I + 2]);
		}
		for (std::size_t I = 0; I < Count; ++I)
		{
			Geo.Positions[I] = Glb::TransformPoint(Section.NodeToMesh, Geo.Positions[I]);
			Geo.Normals[I] = FNodeBasis::Unit(Basis.Normal, Geo.Normals[I]);
			Geo.Tangents[I] = Basis.Tangent(Geo.Tangents[I]);
			if (!Finite(Geo.Positions[I]) || !Finite(Geo.Normals[I]) || !Finite(Geo.Tangents[I]))
				return Fail("non-finite transformed vertex");
		}
		for (std::size_t Slot = 0; Slot < Plan.size(); ++Slot)
		{
			const auto Name = Plan[Slot];
			const auto* Binding = Declared[Slot];
			if (Name.empty() || (!Binding && !Attributes->Find(Name))) continue;
			const auto* Acc = Get(*Attributes, Name);
			auto& Target = Geo.AuxSlots[Slot];
			const bool bColor = Name.starts_with("COLOR_");
			if (!Acc || Acc->Count != Count || (bColor && (Acc->Components < 3 || Acc->Components > 4))
				|| (Name.starts_with("TEXCOORD_") && Acc->Components != 2)
				|| !Glb::ReadAttributeVec4(Doc, *Acc, Target.Values, bColor ? 1.0f : 0.0f))
				return Fail("missing or invalid aux stream " + std::string(Name));
			auto Meta = Glb::DefaultAuxSlotMetadata(Name, Acc->Components);
			if (Binding && ((!Binding->InterpolationType.empty() && !Glb::TryApplyDeclaredInterpolation(
					Binding->InterpolationType, Meta.ComponentCount, Meta.InterpolationType))
				|| (!Binding->TransformType.empty() && !Glb::TryApplyDeclaredTransform(
					Binding->TransformType, Meta.TransformType)))) return Fail("invalid aux metadata for " + std::string(Name));
			using ETransform = EStaticMeshAuxSlotTransformType;
			if ((Meta.TransformType == ETransform::Tangent4 && Acc->Components != 4)
				|| (Meta.TransformType == ETransform::Direction && Acc->Components < 3))
				return Fail("aux transform disagrees with component count");
			Target.ComponentCount = Meta.ComponentCount;
			Target.InterpolationType = Meta.InterpolationType;
			Target.TransformType = Meta.TransformType;
			for (auto& V : Target.Values)
			{
				if (!Finite(V)) return Fail("non-finite aux stream " + std::string(Name));
				if (Meta.TransformType == ETransform::Direction)
					V = { FNodeBasis::Unit(Basis.Normal, { V.X, V.Y, V.Z }), V.W };
				else if (Meta.TransformType == ETransform::Tangent4) V = Basis.Tangent(V);
			}
		}
		UpdateMeshBounds(Geo);
		return Geo.IsValid() || Fail("invalid section geometry");
	}

	bool Visit(std::size_t Index, const FMat4& Parent, int Depth)
	{
		if (Depth > 64 || Index >= Seen.size() || Seen[Index]) return Fail("invalid or repeated scene node");
		Seen[Index] = true;
		const auto& Node = Doc.Nodes->Items[Index];
		FMat4 Local{};
		if (!NodeLocalMatrix(Node, Local)) return Fail("invalid node transform");
		const FMat4 Model = Parent * Local;
		FNodeBasis Basis;
		if (!Basis.Initialize(Model)) return Fail("singular or non-finite node transform");
		if (Node.Find("mesh"))
		{
			std::size_t MeshIndex{};
			if (!IndexField(Node, "mesh", MeshIndex) || MeshIndex >= Doc.Meshes->Items.size())
				return Fail("invalid node mesh index");
			const auto* Primitives = Doc.Meshes->Items[MeshIndex].Find("primitives");
			if (!Primitives || !Primitives->IsArray() || Primitives->Items.empty()) return Fail("missing primitives");
			for (std::size_t Ordinal = 0; Ordinal < Primitives->Items.size(); ++Ordinal)
			{
				auto& Section = Mesh.Sections.emplace_back();
				Section.NodeIndex = static_cast<std::uint32_t>(Index);
				Section.PrimitiveIndex = static_cast<std::uint32_t>(Ordinal);
				Section.NodeToMesh = Model;
				if (!ReadPrimitive(Primitives->Items[Ordinal], Basis, Section))
					return Fail("node " + std::to_string(Index) + " primitive " + std::to_string(Ordinal) + ": " + Error);
			}
		}
		if (const auto* Children = Node.Find("children"))
		{
			for (const auto& Child : Children->Items)
			{
				if (!Visit(static_cast<std::size_t>(Child.Number), Model, Depth + 1)) return false;
			}
		}
		return true;
	}
};
} // namespace

bool DecodeRenderSections(std::span<const std::byte> Bytes, FRenderAssetMesh& Mesh, std::string& Error)
{
	FJson Root;
	Glb::FDocument Doc;
	std::vector<std::size_t> Roots;
	if (!Glb::ParseGlbDocument(Bytes, Root, Doc, Roots, &Error, ValidLayout)) return false;
	FSectionReader Reader{ Doc, Mesh, Error };
	for (const auto& Acc : Doc.Accessors)
	{
		if (!ValidAccessor(Doc, Acc)) return Reader.Fail("accessor exceeds buffer view");
	}
	std::vector<MahoProjectImportGlb::FGlbAuxSlotBinding> Bindings;
	for (const auto& Binding : Mesh.Desc.VertexSlotBindings)
	{
		Bindings.push_back({ Binding.SlotIndex, Binding.GltfAttribute, Binding.InterpolationType, Binding.TransformType });
		Reader.Declared[Binding.SlotIndex] = &Binding;
	}
	Reader.Plan = Glb::ResolveAuxSlotPlan(Bindings);
	Reader.Seen.resize(Doc.Nodes->Items.size());
	for (const auto Index : Roots)
	{
		if (!Reader.Visit(Index, FMat4::Identity(), 0)) return false;
	}
	return !Mesh.Sections.empty() || Reader.Fail("empty scene");
}

} // namespace Maho::ProjectImportDetail
