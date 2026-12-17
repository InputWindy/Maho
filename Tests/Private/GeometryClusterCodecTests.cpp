#include "TestFramework.h"
#include <GeometryBuilder/GeometryClusterCodec.h>

namespace
{
using namespace Maho::GeometryBuilder;
using Maho::Test::FCaseContext;
using U32 = std::uint32_t;
using FBytes = std::vector<std::byte>;

FDirectory TriangleLayout()
{
	FDirectory Layout;
	Layout.PositionCount = 3;
	Layout.VertexCount = 3;
	Layout.TriangleCount = 1;
	Layout.ClusterCount = 1;
	auto& S = Layout.Sections.emplace_back();
	S.VertexCount = 3;
	S.TriangleCount = 1;
	S.StreamMask = 7;
	S.MaterialSlotIndex = 8193;
	S.AuxSlots[3].ComponentCount = 2;
	S.AuxSlots[3].InterpolationType = Maho::EStaticMeshAuxSlotInterpolationType::Discrete;
	return Layout;
}

FCluster Triangle()
{
	FCluster C;
	C.Triangles.push_back({ 0, 0, { 0, 1, 2 } });
	for (U32 I = 0; I < 3; ++I)
	{
		auto& V = C.Vertices.emplace_back();
		V.SourceVertex = V.PositionId = I;
		V.Position = { I == 1 ? -0.f : 0.f, I == 1 ? 1.f : 0.f, I == 2 ? 1.f : 0.f };
		V.Normal = { 1, 0, 0 };
		V.Tangent = { 0, 1, 0, static_cast<float>(I) - 1.f };
	}
	return C;
}

// Independent view of shader loads. Read a pair of aligned words including
// the guard, even when a shorter access would suffice for the last sample.
U32 Word(const FBytes& Bytes, std::size_t I)
{
	U32 Value{};
	std::memcpy(&Value, &Bytes.at(4 * I), 4);
	return Value;
}

U32 Key(const FBytes& Bytes, U32 Column, U32 Row)
{
	const auto Base = Word(Bytes, 4 + 2 * Column);
	const U32 Packed = Word(Bytes, 5 + 2 * Column);
	const U32 Width = Packed >> 24;
	if (!Width) return Base;
	const U32 Bit = (Packed & 0xffffffu) + Row * Width;
	const std::uint64_t Lo = Word(Bytes, Bit / 32);
	const std::uint64_t Hi = Word(Bytes, Bit / 32 + 1);
	const auto Window = (Lo | (Hi << 32)) >> (Bit % 32);
	return Base + static_cast<U32>(Window & ((1ull << Width) - 1));
}

void Exact(FCaseContext& Context)
{
	auto C = Triangle();
	auto Layout = TriangleLayout();
	constexpr float Large = (std::numeric_limits<float>::max)();
	constexpr float Tiny = std::numeric_limits<float>::denorm_min();
	C.Vertices[0].Uv0 = { -Large, Tiny };
	C.Vertices[1].Uv0 = { Large, -Tiny };
	C.Vertices[2].Uv0 = { -0.f, 0.f };
	C.Vertices[1].Aux[3] = { 65537, 1.25f, -8.f, -0.f };
	FBytes Bytes;
	MAHO_TEST_REQUIRE(Context, ClusterCodec::Encode(C, Bytes));
	MAHO_TEST_CHECK(Context, Bytes.size() % 16 == 0 && Word(Bytes, 0) == 0x31434c47
		&& Word(Bytes, 1) == 3 && Word(Bytes, 2) == 1);
	MAHO_TEST_CHECK(Context, Key(Bytes, 3, 0) == 0x80000000u && Key(Bytes, 3, 1) == 0x7fffffffu);
	MAHO_TEST_CHECK(Context, (Word(Bytes, 5 + 2 * 13) >> 24) == 32 && Key(Bytes, 13, 0) == 0x00800000u
		&& Key(Bytes, 13, 1) == 0xff7fffffu && Key(Bytes, 13, 2) == 0x7fffffffu);
	MAHO_TEST_CHECK(Context, Key(Bytes, 14, 0) == 0x80000001u && Key(Bytes, 14, 1) == 0x7ffffffeu);
	MAHO_TEST_CHECK(Context, Key(Bytes, 30, 1) == 0x7fffffffu && Key(Bytes, 30, 2) == 0xbf800000u);
	for (U32 K = 0; K < 3; ++K) MAHO_TEST_CHECK(Context, Key(Bytes, 33 + K, 0) == K);
	FCluster Decoded;
	MAHO_TEST_REQUIRE(Context, ClusterCodec::Decode(Bytes, Layout, true, Decoded));
	MAHO_TEST_CHECK(Context, ClusterCodec::Matches(C, Decoded));
	FBytes Again;
	MAHO_TEST_CHECK(Context, ClusterCodec::Encode(Decoded, Again) && Bytes == Again);
	Decoded.Vertices[1].Position.X = 0.f;
	MAHO_TEST_CHECK(Context, !ClusterCodec::Matches(C, Decoded));
	C.Vertices[0].Aux[3].Z = std::numeric_limits<float>::infinity();
	MAHO_TEST_CHECK(Context, !ClusterCodec::Encode(C, Again) && Bytes == Again);
}

void Canonical(FCaseContext& Context)
{
	const auto Layout = TriangleLayout();
	auto C = Triangle();
	FBytes Bytes;
	MAHO_TEST_REQUIRE(Context, ClusterCodec::Encode(C, Bytes));
	FCluster Out;
	const auto Reject = [&](const FBytes& Trial) { return !ClusterCodec::Decode(Trial, Layout, true, Out); };
	for (std::size_t I = 0; I < Bytes.size(); ++I)
		MAHO_TEST_REQUIRE(Context, !ClusterCodec::Decode(std::span(Bytes).first(I), Layout, true, Out));
	const auto RejectWord = [&](U32 Index, U32 Value)
	{
		auto Trial = Bytes;
		std::memcpy(Trial.data() + Index * 4, &Value, 4);
		return Reject(Trial);
	};
	MAHO_TEST_CHECK(Context, RejectWord(0, 0) && RejectWord(1, 257) && RejectWord(2, 0)
		&& RejectWord(3, UINT32_MAX) && RejectWord(5, 0) && RejectWord(5, (33u << 24) | 2496u));
	MAHO_TEST_CHECK(Context, RejectWord(6, UINT32_MAX) && RejectWord(4 + 6 * 2, 0xff800000u)
		&& RejectWord(4 + 33 * 2, 1) && RejectWord(4 + 36 * 2, 1));
	// Source vertex ids are the first varying column, width 2, deltas 0/1/2.
	auto Trial = Bytes;
	Trial.at(312) |= std::byte{1}; // No zero delta.
	MAHO_TEST_CHECK(Context, Reject(Trial));
	Trial = Bytes;
	Trial.at(312) &= std::byte{0xcf}; // Declared width no longer minimal.
	MAHO_TEST_CHECK(Context, Reject(Trial));
	Trial = Bytes;
	Trial.back() = std::byte{1};
	MAHO_TEST_CHECK(Context, Reject(Trial));
	Trial = Bytes;
	Trial.resize(Bytes.size() + 16);
	MAHO_TEST_CHECK(Context, Reject(Trial) && Out.Vertices.empty() && Out.Triangles.empty());
	C.Vertices.resize(1);
	C.Triangles[0].Indices = { 0, 0, 0 };
	C.Triangles[0].bDegenerate = true;
	MAHO_TEST_REQUIRE(Context, ClusterCodec::Encode(C, Bytes));
	MAHO_TEST_CHECK(Context, Bytes.size() == 320 && Word(Bytes, 3) == 0 && RejectWord(78, 1));
	MAHO_TEST_CHECK(Context, ClusterCodec::Decode(Bytes, Layout, true, Out) && ClusterCodec::Matches(C, Out));
}

void LayoutChecks(FCaseContext& Context)
{
	auto Layout = TriangleLayout();
	Layout.Sections.push_back(Layout.Sections[0]);
	Layout.Sections[1].MaterialSlotIndex = 1;
	Layout.VertexCount *= 2;
	Layout.TriangleCount *= 2;
	auto C = Triangle();
	for (auto V : Triangle().Vertices)
	{
		V.SectionIndex = 1;
		V.Normal.X = -1;
		V.Uv0.X = -8;
		C.Vertices.push_back(V);
	}
	C.Triangles.push_back({ 1, 0, { 3, 4, 5 } });
	FBytes Bytes;
	FCluster Out;
	MAHO_TEST_REQUIRE(Context, ClusterCodec::Encode(C, Bytes));
	MAHO_TEST_CHECK(Context, ClusterCodec::Decode(Bytes, Layout, true, Out) && ClusterCodec::Matches(C, Out));
	MAHO_TEST_CHECK(Context, !ClusterCodec::Decode(Bytes, Layout, false, Out));
	Layout.Settings.MaxMaterials = 1;
	MAHO_TEST_CHECK(Context, !ClusterCodec::Decode(Bytes, Layout, true, Out));
	Layout.Sections[1].MaterialSlotIndex = Layout.Sections[0].MaterialSlotIndex;
	MAHO_TEST_CHECK(Context, ClusterCodec::Decode(Bytes, Layout, true, Out));
	Layout.Sections[1].StreamMask = 3;
	MAHO_TEST_CHECK(Context, !ClusterCodec::Decode(Bytes, Layout, true, Out));
	Layout.Sections[1].StreamMask = 7;
	Layout.Sections[1].AuxSlots[3].ComponentCount = 5;
	MAHO_TEST_CHECK(Context, !ClusterCodec::Decode(Bytes, Layout, true, Out));
	Layout.Sections[1] = Layout.Sections[0];
	C.Vertices[5].PositionId = 0;
	MAHO_TEST_REQUIRE(Context, ClusterCodec::Encode(C, Bytes));
	MAHO_TEST_CHECK(Context, !ClusterCodec::Decode(Bytes, Layout, true, Out) && Out.Vertices[5].PositionId == 2);
	C.Triangles[1].Indices[0] = 0;
	MAHO_TEST_CHECK(Context, !ClusterCodec::Encode(C, Bytes));
}

void Capacity(FCaseContext& Context)
{
	FCluster C;
	for (U32 I = 0; I < 256; ++I)
	{
		auto& V = C.Vertices.emplace_back();
		V.SourceVertex = I;
		V.PositionId = I + 3;
		V.Position.X = static_cast<float>(I);
	}
	for (U32 I = 0; I < 128; ++I)
		C.Triangles.push_back({ 0, I, { 0, 2 * I + 1, I == 127 ? 255u : 2 * I + 2 }, true });
	FBytes Bytes;
	FCluster Out;
	auto Layout = TriangleLayout();
	MAHO_TEST_REQUIRE(Context, ClusterCodec::Encode(C, Bytes));
	MAHO_TEST_CHECK(Context, Key(Bytes, 33, 127) == 0 && Key(Bytes, 34, 127) == 255 && Key(Bytes, 35, 127) == 255);
	MAHO_TEST_CHECK(Context, !ClusterCodec::Decode(Bytes, Layout, true, Out));
	MAHO_TEST_CHECK(Context, ClusterCodec::Decode(Bytes, Layout, false, Out) && ClusterCodec::Matches(C, Out));
	Layout.Settings.MaxVertices = 255;
	MAHO_TEST_CHECK(Context, !ClusterCodec::Decode(Bytes, Layout, false, Out));
	C.Vertices.emplace_back();
	MAHO_TEST_CHECK(Context, !ClusterCodec::Encode(C, Bytes));
	C.Vertices.pop_back();
	C.Triangles.push_back(C.Triangles.back());
	MAHO_TEST_CHECK(Context, !ClusterCodec::Encode(C, Bytes));
}
} // namespace

MAHO_TEST_CASE("GeometryClusterCodec.Exact", Exact)
MAHO_TEST_CASE("GeometryClusterCodec.Canonical", Canonical)
MAHO_TEST_CASE("GeometryClusterCodec.Layout", LayoutChecks)
MAHO_TEST_CASE("GeometryClusterCodec.Capacity", Capacity)
