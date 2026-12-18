/// @file Offline texture contract. No device or project modules.
#include "TestFramework.h"

#include <TextureBuilder/TextureBuilder.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <initializer_list>
#include <limits>
#include <memory>
#include <utility>

namespace
{
using namespace Maho;
using namespace Maho::TextureBuilder;
using FBytes = std::vector<std::byte>;

class FStorage final : public IVFSBackend
{
public:
	FBytes Image;
	mutable std::size_t Reads = 0;
	EVFSMountType GetBackendType() const noexcept override { return EVFSMountType::Custom; }
	bool IsReadOnly() const noexcept override { return true; }
	bool Exists(std::string_view) const override { return true; }
	bool ReadFile(std::string_view, FBytes&) const override { return false; }
	bool WriteFile(std::string_view, std::span<const std::byte>) override { return false; }
	bool DeleteFile(std::string_view) override { return false; }
	void EnumerateFiles(std::string_view, bool, std::vector<std::string>&) const override {}
	bool GetFileSize(std::string_view, std::uint64_t& Out) const override { Out = Image.size(); return true; }
	bool ReadFileRange(std::string_view, std::uint64_t Offset, std::size_t Count, FBytes& Out) const override
	{
		if (Offset > Image.size() || Count > Image.size() - Offset) return false;
		++Reads;
		Out.assign(Image.data() + Offset, Image.data() + Offset + Count);
		return true;
	}
};

struct FArtifact
{
	std::shared_ptr<FStorage> Storage = std::make_shared<FStorage>();
	FVirtualResourceReader Reader;
	FDirectory Dir;

	bool Open(const FInput& Input)
	{
		FVirtualResourceId Id;
		if (!Identity(Input, Id) || !Build(Input, Storage->Image)) return false;
		return Reader.Open({ Storage, "texture", Storage->Image.size() }, Id)
			&& DecodeDirectory(*Reader.GetDirectory(), Dir);
	}

	bool Mip(std::uint32_t Layer, std::uint32_t Level, FBytes& Out) const
	{
		return ReadMip(Dir, Reader, Layer, Level, Out);
	}
};

FBytes Bytes(std::initializer_list<unsigned> List)
{
	FBytes Result;
	for (const auto Value : List) Result.push_back(static_cast<std::byte>(Value));
	return Result;
}

void CheckResident(Test::FCaseContext& Context)
{
	const auto Pair = Bytes({ 0, 0, 0, 10, 255, 255, 255, 11 });
	const auto Normals = Bytes({ 255, 128, 127, 0, 128, 255, 128, 255 });
	FInput Input{ 2, 1, EStorageType::Resident };
	Input.Layers = { { ESemanticType::ColorSrgb, 0, Pair }, { ESemanticType::Data, 0, Pair },
		{ ESemanticType::Normal, 0, Pair }, { ESemanticType::Normal, 0, Normals } };
	FArtifact A;
	MAHO_TEST_REQUIRE(Context, A.Open(Input));
	MAHO_TEST_CHECK(Context, !A.Dir.TileSize && !A.Dir.BorderSize && !A.Dir.FirstResidentMip);
	MAHO_TEST_CHECK(Context, A.Dir.Mips.size() == 2 && A.Dir.Pages.size() == 8);
	FBytes Result;
	MAHO_TEST_CHECK(Context, A.Mip(0, 0, Result) && Result == Pair);
	MAHO_TEST_CHECK(Context, A.Mip(2, 0, Result) && Result == Pair);
	MAHO_TEST_CHECK(Context, A.Mip(0, 1, Result) && Result == Bytes({ 188, 188, 188, 11 }));
	MAHO_TEST_CHECK(Context, A.Mip(1, 1, Result) && Result == Bytes({ 128, 128, 128, 11 }));
	MAHO_TEST_CHECK(Context, A.Mip(2, 1, Result) && Result == Bytes({ 128, 128, 255, 11 }));
	MAHO_TEST_CHECK(Context, A.Mip(3, 1, Result) && Result == Bytes({ 218, 218, 128, 128 }));

	// All half-code boundaries for RGB and alpha must round up.
	FBytes Steps;
	for (unsigned I = 0; I < 255; ++I)
	{
		Steps.insert(Steps.end(), 4, static_cast<std::byte>(I));
		Steps.insert(Steps.end(), 4, static_cast<std::byte>(I + 1));
	}
	Input.Width = 510;
	Input.Layers = { { ESemanticType::ColorLinear, 0, Steps } };
	MAHO_TEST_REQUIRE(Context, A.Open(Input) && A.Mip(0, 1, Result) && Result.size() == 255 * 4);
	for (unsigned I = 0; I < Result.size(); ++I)
		MAHO_TEST_CHECK(Context, Result[I] == static_cast<std::byte>(I / 4 + 1));

	// All sRGB half-code decisions wholly inside the transfer function's
	// linear segment. Replicate rows to exercise 2x2 mip filtering.
	FBytes Toe(Steps.begin(), Steps.begin() + 20 * 4);
	Toe.insert(Toe.end(), Steps.begin(), Steps.begin() + 20 * 4);
	Input.Width = 20;
	Input.Height = 2;
	Input.Layers = { { ESemanticType::ColorSrgb, 0, Toe } };
	MAHO_TEST_REQUIRE(Context, A.Open(Input) && A.Mip(0, 1, Result) && Result.size() == 10 * 4);
	for (unsigned I = 0; I < Result.size(); ++I)
		MAHO_TEST_CHECK(Context, Result[I] == static_cast<std::byte>(I / 4 + 1));

	Input.Height = 1;
	const auto Up = Bytes({ 0, 0, 150, 240, 20, 40, 0, 0, 120, 0, 0, 200, 4, 20, 40, 0 });
	const auto Down = Bytes({ 0, 0, 0, 255, 0, 0, 0, 40, 0, 0, 0, 255, 0, 0, 0, 120 });
	Input.Width = 4;
	Input.Layers = { { ESemanticType::Data, 0, Up }, { ESemanticType::Data, 0.5f, Up },
		{ ESemanticType::Data, 0.5f, Down } };
	MAHO_TEST_REQUIRE(Context, A.Open(Input));
	MAHO_TEST_CHECK(Context, A.Mip(1, 0, Result) && Result == Up);
	MAHO_TEST_CHECK(Context, A.Mip(0, 1, Result) && Result == Bytes({ 10, 20, 75, 120, 62, 10, 20, 100 }));
	MAHO_TEST_CHECK(Context, A.Mip(1, 1, Result) && Result == Bytes({ 10, 20, 75, 128, 62, 10, 20, 106 }));
	MAHO_TEST_REQUIRE(Context, A.Mip(2, 1, Result) && Result.size() == 8);
	MAHO_TEST_CHECK(Context, Result[3] == std::byte{127} && Result[7] == std::byte{162});
	// A single pixel cannot represent exactly half coverage. Preserve it on ties.
	MAHO_TEST_REQUIRE(Context, A.Mip(1, 2, Result) && Result.size() == 4);
	MAHO_TEST_CHECK(Context, Result[3] == std::byte{110});

	// The exact 127 UNORM code passes at equality and fails one float above it.
	const auto Edge = Bytes({ 0,0,0,127, 0,0,0,127, 0,0,0,127, 0,0,0,0 });
	constexpr float Threshold = 127.f / 255.f;
	Input.Layers = { { ESemanticType::Data, Threshold, Edge },
		{ ESemanticType::Data, std::nextafter(Threshold, 1.f), Edge } };
	MAHO_TEST_REQUIRE(Context, A.Open(Input));
	MAHO_TEST_CHECK(Context, A.Mip(0, 2, Result) && Result == Bytes({ 0, 0, 0, 127 }));
	MAHO_TEST_CHECK(Context, A.Mip(1, 2, Result) && Result == Bytes({ 0, 0, 0, 95 }));
}

std::array<double, 4> Reference(const FBytes& Pixels, int Width, int Height,
	double U, double V, EAddressType AddressU, EAddressType AddressV, bool bSrgb)
{
	const auto Wrap = [](int Index, int N, EAddressType Mode)
	{
		if (Mode == EAddressType::Clamp) return (std::clamp)(Index, 0, N - 1);
		while (Index < 0 || Index >= N)
		{
			if (Mode == EAddressType::Mirror) Index = Index < 0 ? -Index - 1 : 2 * N - Index - 1;
			else Index += Index < 0 ? N : -N;
		}
		return Index;
	};
	const auto X = U * Width - 0.5;
	const auto Y = V * Height - 0.5;
	const auto I = static_cast<int>(std::floor(X));
	const auto J = static_cast<int>(std::floor(Y));
	std::array<double, 4> Result{};
	for (int Row = J; Row <= J + 1; ++Row)
		for (int Col = I; Col <= I + 1; ++Col)
		{
			const auto Weight = (1 - std::abs(Row - Y)) * (1 - std::abs(Col - X));
			const auto Index = Wrap(Row, Height, AddressV) * Width + Wrap(Col, Width, AddressU);
			for (unsigned C = 0; C < 4; ++C)
			{
				const auto Code = std::to_integer<unsigned>(Pixels[Index * 4 + C]);
				auto Value = Code / 255.0;
				if (bSrgb && C < 3) Value = Code < 11 ? Value / 12.92 : std::pow((Value + 0.055) / 1.055, 2.4);
				Result[C] += Value * Weight;
			}
		}
	return Result;
}

void CheckVirtual(Test::FCaseContext& Context)
{
	FBytes Grid(9 * 5 * 4);
	for (std::size_t I = 0; I < Grid.size(); ++I) Grid[I] = static_cast<std::byte>((I * 47 + 9) % 256);
	auto Data = Grid;
	std::reverse(Data.begin(), Data.end());
	FInput Input{ 9, 5, EStorageType::Virtual, 2, 2 };
	Input.Layers = { { ESemanticType::ColorSrgb, 0, Grid }, { ESemanticType::Data, 0, Data } };
	FArtifact A;
	for (const auto Mode : { EAddressType::Repeat, EAddressType::Clamp, EAddressType::Mirror })
	{
		Input.AddressU = Mode;
		Input.AddressV = Mode == EAddressType::Mirror ? EAddressType::Repeat : EAddressType::Mirror;
		MAHO_TEST_REQUIRE(Context, A.Open(Input));
		const auto& Dir = A.Dir;
		const auto& Stored = *A.Reader.GetDirectory();
		MAHO_TEST_REQUIRE(Context, Dir.FirstResidentMip == 2 && Dir.Mips.size() == 4 && Dir.Pages.size() == 38);
		constexpr std::array<unsigned, 15> Codes{ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 12, 13, 16, 18, 24 };
		for (unsigned I = 0; I < Codes.size(); ++I)
			MAHO_TEST_CHECK(Context, Dir.Pages[2 * I].Morton == Codes[I] && Dir.Pages[2 * I + 1].Morton == Codes[I]);
		MAHO_TEST_CHECK(Context, !Dir.FindPage(0, 0, 0, 3) && !Dir.FindPage(2, 0, 0, 0));
		for (const auto& Page : Dir.Pages)
		{
			const auto& Packed = Stored.Pages[Page.PageId - 1];
			MAHO_TEST_CHECK(Context, Page.PhysicalWidth == 6 && Page.PhysicalHeight == 6 && Packed.LogicalBytes == 144);
			MAHO_TEST_CHECK(Context, Dir.FindPage(Page.Layer, Page.Mip, Page.TileX, Page.TileY) == &Page);
			if (Page.Mip >= 2)
			{
				MAHO_TEST_CHECK(Context, Packed.Dependencies.empty() && Packed.ChunkIndex == Stored.Pages.back().ChunkIndex);
				continue;
			}
			const bool bSpansParentBoundary = Page.Mip == 0 && Page.TileX == 2;
			MAHO_TEST_CHECK(Context, Packed.Dependencies.size() == (bSpansParentBoundary ? 2u : 1u));
			for (const auto ParentId : Packed.Dependencies)
			{
				const auto& Parent = Dir.Pages[ParentId - 1];
				MAHO_TEST_CHECK(Context, Parent.Mip == Page.Mip + 1 && Parent.Layer == Page.Layer);
			}
		}
		FBytes Pixels;
		for (std::uint32_t Layer = 0; Layer < 2; ++Layer)
			for (std::uint32_t Mip = 0; Mip < Dir.Mips.size(); ++Mip)
			{
				MAHO_TEST_REQUIRE(Context, A.Mip(Layer, Mip, Pixels));
				if (!Mip) MAHO_TEST_CHECK(Context, Pixels == (Layer ? Data : Grid));
				const auto W = static_cast<int>(Dir.Mips[Mip].Width);
				const auto H = static_cast<int>(Dir.Mips[Mip].Height);
				for (const double X : { -3.4, -0.25, 0.0, 1.8, 2.0, 4.2, 8.0, 9.0, 9.8 })
					for (const double Y : { -0.1, 0.0, 1.5, 2.0, 4.2, 5.0, 6.8 })
					{
						const auto Expected = Reference(Pixels, W, H, X / W, Y / H,
							Input.AddressU, Input.AddressV, Layer == 0);
						std::array<double, 4> Sample{};
						const auto Before = A.Storage->Reads;
						MAHO_TEST_REQUIRE(Context, SampleBilinear(Dir, A.Reader, Layer, Mip, X / W, Y / H, Sample));
						MAHO_TEST_CHECK(Context, A.Storage->Reads == Before + 1);
						for (std::size_t C = 0; C < 4; ++C)
							MAHO_TEST_CHECK(Context, std::abs(Expected[C] - Sample[C]) < 1.e-12);
					}
			}
	}
	// Odd-axis footprints [0, 2.5) and [2.5, 5) each take half of the middle texel.
	const auto Stripe = Bytes({ 0,0,0,0, 0,0,0,0, 250,0,0,0, 0,0,0,0, 0,250,0,0 });
	Input.Width = 1;
	Input.Height = 5;
	Input.Layers = { { ESemanticType::Data, 0, Stripe } };
	MAHO_TEST_REQUIRE(Context, A.Open(Input));
	FBytes Pixels;
	MAHO_TEST_CHECK(Context, A.Mip(0, 1, Pixels) && Pixels == Bytes({ 50,0,0,0, 50,100,0,0 }));
	MAHO_TEST_CHECK(Context, A.Mip(0, 2, Pixels) && Pixels == Bytes({ 50,50,0,0 }));
}

void CheckValidation(Test::FCaseContext& Context)
{
	FBytes Source(20, std::byte{42});
	FInput Input{ 5, 1, EStorageType::Virtual, 2, 1 };
	Input.Layers = { { ESemanticType::Data, 0, Source }, { ESemanticType::ColorLinear, 0, Source } };
	FArtifact A;
	MAHO_TEST_REQUIRE(Context, A.Open(Input));
	FBytes BytesAgain;
	MAHO_TEST_CHECK(Context, Build(Input, BytesAgain) && BytesAgain == A.Storage->Image);
	// 3 + 1 + 1 tiles, each with two layers of 4x4 physical pixels.
	constexpr auto BytesRequired = 5u * 2 * 4 * 4 * 4;
	MAHO_TEST_CHECK(Context, !Build(Input, BytesAgain, BytesRequired - 1) && BytesAgain == A.Storage->Image);
	MAHO_TEST_CHECK(Context, Build(Input, BytesAgain, BytesRequired) && BytesAgain == A.Storage->Image);
	const auto Different = [&](const FInput& Changed)
	{
		FVirtualResourceId Key;
		return Identity(Changed, Key) && Key != A.Dir.Identity;
	};
	auto Changed = Input;
	Changed.BorderSize++;
	MAHO_TEST_CHECK(Context, Different(Changed));
	Changed = Input;
	std::swap(Changed.Layers[0], Changed.Layers[1]);
	MAHO_TEST_CHECK(Context, Different(Changed));
	Changed = Input;
	Changed.AddressV = EAddressType::Clamp;
	MAHO_TEST_CHECK(Context, Different(Changed));
	Changed = Input;
	Changed.Layers[0].AlphaThreshold = 0.5f;
	MAHO_TEST_CHECK(Context, Different(Changed));
	Source.front() ^= std::byte{1};
	MAHO_TEST_CHECK(Context, Different(Input));
	Source.front() ^= std::byte{1};
	const auto Invalid = [&](const FInput& Bad)
	{
		return !Build(Bad, BytesAgain) && BytesAgain == A.Storage->Image;
	};
	Changed.Layers[0].AlphaThreshold = std::numeric_limits<float>::quiet_NaN();
	MAHO_TEST_CHECK(Context, Invalid(Changed));
	Changed = Input;
	Changed.Layers[1].Rgba8 = std::span(Source).first(19);
	MAHO_TEST_CHECK(Context, Invalid(Changed));
	Changed = Input;
	Changed.Width = Changed.Height = UINT32_MAX;
	MAHO_TEST_CHECK(Context, Invalid(Changed));
	Changed = Input;
	Changed.BorderSize = UINT32_MAX;
	MAHO_TEST_CHECK(Context, Invalid(Changed));
	Changed = Input;
	Changed.TileSize = 0;
	MAHO_TEST_CHECK(Context, Invalid(Changed));
	Changed.TileSize = 1;
	Changed.BorderSize = 2047;
	MAHO_TEST_CHECK(Context, !Build(Changed, BytesAgain, FVirtualResourceLimits{}.MaxPageBytes));

	const auto& Stored = *A.Reader.GetDirectory();
	auto Broken = Stored;
	FDirectory Decoded;
	Broken.Metadata.back() ^= std::byte{1};
	MAHO_TEST_CHECK(Context, !DecodeDirectory(Broken, Decoded));
	Broken = Stored;
	Broken.Pages.front().Dependencies.clear();
	MAHO_TEST_CHECK(Context, !DecodeDirectory(Broken, Decoded));
	Broken = Stored;
	Broken.Pages.back().GpuBytes++;
	MAHO_TEST_CHECK(Context, !DecodeDirectory(Broken, Decoded));
	Broken = Stored;
	Broken.Metadata.pop_back();
	MAHO_TEST_CHECK(Context, !DecodeDirectory(Broken, Decoded));
	std::array<double, 4> Result{};
	MAHO_TEST_CHECK(Context, !SampleBilinear(A.Dir, A.Reader, 0, 0, std::numeric_limits<double>::infinity(), 0, Result));
	const auto Before = BytesAgain;
	A.Storage->Image.back() ^= std::byte{1};
	MAHO_TEST_CHECK(Context, !A.Mip(1, 2, BytesAgain) && BytesAgain == Before);
	MAHO_TEST_CHECK(Context, A.Mip(0, 0, BytesAgain) && BytesAgain == Source);
}
unsigned PassingCode(float Threshold)
{
	if (!(Threshold > 0)) return 0;
	unsigned Pass = 1;
	while (static_cast<float>(Pass) / 255.f < Threshold) ++Pass;
	return Pass;
}

std::size_t CountAtLeast(const FBytes& Pixels, unsigned Code)
{
	std::size_t Count = 0;
	for (std::size_t I = 3; I < Pixels.size(); I += 4)
		if (std::to_integer<unsigned>(Pixels[I]) >= Code) ++Count;
	return Count;
}

std::size_t ClosestCoverage(const FBytes& Base, unsigned Pass, std::size_t Total, std::size_t Passing)
{
	std::array<std::size_t, 256> Histogram{};
	for (std::size_t I = 3; I < Base.size(); I += 4)
		++Histogram[std::to_integer<unsigned>(Base[I])];
	const std::size_t Pixels = Base.size() / 4;
	const double Target = static_cast<double>(Passing) * static_cast<double>(Pixels);
	double BestError = (std::numeric_limits<double>::max)();
	double BestChange = BestError;
	std::size_t BestCovered = 0, Covered = 0;
	for (unsigned First = 256; First > 0; --First)
	{
		if (First < 256) Covered += Histogram[First];
		const bool bLower = First > Pass;
		const unsigned Numerator = First == Pass ? 1u : 2 * Pass - 1;
		const unsigned Denominator = First == Pass ? 1u : 2 * (bLower ? First - 1 : First);
		const double Error = std::abs(static_cast<double>(Covered) * static_cast<double>(Total) - Target);
		const double Change = std::abs(static_cast<double>(Numerator) / Denominator - 1);
		if (Error < BestError || (Error == BestError && Change < BestChange))
		{
			BestError = Error;
			BestChange = Change;
			BestCovered = Covered;
		}
	}
	return BestCovered;
}

void CheckCoverageMips(Test::FCaseContext& Context, const FInput& Input,
	std::initializer_list<std::pair<std::uint32_t, std::uint32_t>> Sizes)
{
	FInput OffInput = Input;
	for (auto& Layer : OffInput.Layers) Layer.AlphaThreshold = 0;
	FArtifact On, Off;
	MAHO_TEST_REQUIRE(Context, On.Open(Input));
	MAHO_TEST_REQUIRE(Context, Off.Open(OffInput));
	MAHO_TEST_REQUIRE(Context, On.Dir.Mips.size() == Sizes.size());
	std::size_t Index = 0;
	for (const auto& Size : Sizes)
	{
		MAHO_TEST_CHECK(Context, On.Dir.Mips[Index].Width == Size.first
			&& On.Dir.Mips[Index].Height == Size.second);
		++Index;
	}
	for (std::size_t L = 0; L < Input.Layers.size(); ++L)
	{
		const float Threshold = Input.Layers[L].AlphaThreshold;
		if (!(Threshold > 0)) continue;
		const unsigned Pass = PassingCode(Threshold);
		FBytes Mip0;
		MAHO_TEST_REQUIRE(Context, On.Mip(static_cast<std::uint32_t>(L), 0, Mip0));
		MAHO_TEST_CHECK(Context, Mip0.size() == Input.Layers[L].Rgba8.size()
			&& std::equal(Mip0.begin(), Mip0.end(), Input.Layers[L].Rgba8.begin()));
		const std::size_t Total = Mip0.size() / 4;
		const std::size_t Passing = CountAtLeast(Mip0, Pass);
		for (std::uint32_t Mip = 0; Mip < On.Dir.Mips.size(); ++Mip)
		{
			FBytes Pixels;
			MAHO_TEST_REQUIRE(Context, On.Mip(static_cast<std::uint32_t>(L), Mip, Pixels));
			MAHO_TEST_CHECK(Context, Pixels.size()
				== 4ull * On.Dir.Mips[Mip].Width * On.Dir.Mips[Mip].Height);
			if (!Mip)
			{
				MAHO_TEST_CHECK(Context, CountAtLeast(Pixels, Pass) == Passing);
				continue;
			}
			FBytes Base;
			MAHO_TEST_REQUIRE(Context, Off.Mip(static_cast<std::uint32_t>(L), Mip, Base));
			MAHO_TEST_CHECK(Context, CountAtLeast(Pixels, Pass)
				== ClosestCoverage(Base, Pass, Total, Passing));
		}
	}
}

void CheckAlphaCoverageBoundaries(Test::FCaseContext& Context)
{
	const auto Pattern = []()
	{
		FBytes Pixels(16 * 4);
		const unsigned Alpha[16] = { 255,255,255,255, 105,105,65,65,
			128,255,128,255, 99,78,65,64 };
		for (unsigned I = 0; I < 16; ++I)
		{
			Pixels[4*I+0] = std::byte{10};
			Pixels[4*I+1] = std::byte{20};
			Pixels[4*I+2] = std::byte{30};
			Pixels[4*I+3] = static_cast<std::byte>(Alpha[I]);
		}
		return Pixels;
	}();
	FInput Boundary{ 4, 4, EStorageType::Resident };
	Boundary.Layers = { { ESemanticType::Data, 0.5f, Pattern } };
	{
		FArtifact On, Off;
		MAHO_TEST_REQUIRE(Context, On.Open(Boundary));
		FInput OffInput = Boundary;
		OffInput.Layers[0].AlphaThreshold = 0;
		MAHO_TEST_REQUIRE(Context, Off.Open(OffInput));
		MAHO_TEST_REQUIRE(Context, On.Dir.Mips.size() == 3);
		FBytes Mip0, OnChild, OffChild;
		MAHO_TEST_REQUIRE(Context, On.Mip(0, 0, Mip0));
		MAHO_TEST_CHECK(Context, Mip0 == Pattern);
		MAHO_TEST_CHECK(Context, PassingCode(0.5f) == 128);
		// Exactly the 128 and 255 pixels pass: the comparison is >=.
		MAHO_TEST_CHECK(Context, CountAtLeast(Mip0, 128) == 8);
		MAHO_TEST_REQUIRE(Context, On.Mip(0, 1, OnChild));
		MAHO_TEST_REQUIRE(Context, Off.Mip(0, 1, OffChild));
		MAHO_TEST_CHECK(Context, OnChild != OffChild);
		MAHO_TEST_CHECK(Context, CountAtLeast(OnChild, 128) == 2);
		MAHO_TEST_CHECK(Context, CountAtLeast(OnChild, 128)
			== ClosestCoverage(OffChild, 128, 16, 8));
	}
	CheckCoverageMips(Context, Boundary, { {4, 4}, {2, 2}, {1, 1} });

	// Threshold zero disables scaling. These are the plain box averages of
	// the pattern above, including the next level's working-pixel average.
	{
		FInput Disabled{ 4, 4, EStorageType::Resident };
		Disabled.Layers = { { ESemanticType::Data, 0, Pattern } };
		FArtifact A;
		MAHO_TEST_REQUIRE(Context, A.Open(Disabled));
		FBytes Mip1, Mip2;
		MAHO_TEST_REQUIRE(Context, A.Mip(0, 1, Mip1));
		MAHO_TEST_REQUIRE(Context, A.Mip(0, 2, Mip2));
		MAHO_TEST_CHECK(Context, Mip1 == Bytes({ 10,20,30,180, 10,20,30,160,
			10,20,30,140, 10,20,30,128 }));
		MAHO_TEST_CHECK(Context, Mip2 == Bytes({ 10,20,30,152 }));
	}

	// All-transparent and all-opaque images keep their constant alpha and
	// coverage target zero or one across every mip.
	for (unsigned Alpha : { 0u, 255u })
	{
		FBytes Pixels(16 * 4);
		for (unsigned I = 0; I < 16; ++I)
		{
			Pixels[4*I+0] = std::byte{5};
			Pixels[4*I+1] = std::byte{6};
			Pixels[4*I+2] = std::byte{7};
			Pixels[4*I+3] = static_cast<std::byte>(Alpha);
		}
		for (float Threshold : { 0.5f, 1.0f })
		{
			FInput Input{ 4, 4, EStorageType::Resident };
			Input.Layers = { { ESemanticType::Data, Threshold, Pixels } };
			FArtifact A;
			MAHO_TEST_REQUIRE(Context, A.Open(Input));
			const unsigned Pass = PassingCode(Threshold);
			for (std::uint32_t Mip = 0; Mip < A.Dir.Mips.size(); ++Mip)
			{
				FBytes Out;
				MAHO_TEST_REQUIRE(Context, A.Mip(0, Mip, Out));
				MAHO_TEST_CHECK(Context, Out.size()
					== 4ull * A.Dir.Mips[Mip].Width * A.Dir.Mips[Mip].Height);
				for (std::size_t I = 0; I < Out.size(); I += 4)
					MAHO_TEST_CHECK(Context, std::to_integer<unsigned>(Out[I+3]) == Alpha
						&& std::to_integer<unsigned>(Out[I]) == 5
						&& std::to_integer<unsigned>(Out[I+1]) == 6
						&& std::to_integer<unsigned>(Out[I+2]) == 7);
				MAHO_TEST_CHECK(Context, CountAtLeast(Out, Pass)
					== (Alpha >= Pass ? Out.size() / 4 : 0u));
			}
		}
	}

	// A single texel has no reduced level and must not be altered.
	for (unsigned Alpha : { 0u, 128u, 255u })
	{
		const auto Pixels = Bytes({ 10,20,30,Alpha });
		FInput Input{ 1, 1, EStorageType::Resident };
		Input.Layers = { { ESemanticType::Data, 0.5f, Pixels } };
		FArtifact A;
		MAHO_TEST_REQUIRE(Context, A.Open(Input));
		MAHO_TEST_CHECK(Context, A.Dir.Mips.size() == 1);
		FBytes Out;
		MAHO_TEST_REQUIRE(Context, A.Mip(0, 0, Out));
		MAHO_TEST_CHECK(Context, Out == Pixels);
		MAHO_TEST_CHECK(Context, CountAtLeast(Out, 128) == (Alpha >= 128 ? 1u : 0u));
	}

	// Odd extents still use the exact area box filter and achieve the
	// nearest reachable Mip0 target at every packed level.
	const auto CheckOdd = [&](std::uint32_t Width, std::uint32_t Height,
		EStorageType Storage, std::uint32_t Tile, std::uint32_t Border)
	{
		FBytes Pixels(static_cast<std::size_t>(Width) * Height * 4);
		for (std::uint32_t Y = 0; Y < Height; ++Y)
			for (std::uint32_t X = 0; X < Width; ++X)
			{
				const auto I = (static_cast<std::size_t>(Y) * Width + X) * 4;
				Pixels[I+0] = static_cast<std::byte>((X * 31 + Y * 17) & 255);
				Pixels[I+1] = static_cast<std::byte>((X * 13 + Y * 47) & 255);
				Pixels[I+2] = static_cast<std::byte>((X * 7 + Y * 29) & 255);
				Pixels[I+3] = static_cast<std::byte>((X * 53 + Y * 97 + 41) & 255);
			}
		FInput Input{ Width, Height, Storage, Tile, Border };
		Input.Layers = { { ESemanticType::Data, 0.5f, Pixels } };
		if (Width == 5) CheckCoverageMips(Context, Input, { {5, 3}, {2, 1}, {1, 1} });
		else CheckCoverageMips(Context, Input, { {7, 5}, {3, 2}, {1, 1} });
	};
	CheckOdd(5, 3, EStorageType::Virtual, 2, 1);
	CheckOdd(7, 5, EStorageType::Resident, 128, 4);

	// Constant alpha never triggers a spurious scale: the byte is preserved
	// at every level for both below- and above-threshold constants.
	for (unsigned Alpha : { 0u, 64u, 128u, 200u, 255u })
		for (float Threshold : { 0.25f, 0.5f, 1.0f })
		{
			FBytes Pixels(16 * 4);
			for (unsigned I = 0; I < 16; ++I)
			{
				Pixels[4*I+0] = std::byte{3};
				Pixels[4*I+1] = std::byte{4};
				Pixels[4*I+2] = std::byte{5};
				Pixels[4*I+3] = static_cast<std::byte>(Alpha);
			}
			FInput Input{ 4, 4, EStorageType::Resident };
			Input.Layers = { { ESemanticType::Data, Threshold, Pixels } };
			FArtifact A;
			MAHO_TEST_REQUIRE(Context, A.Open(Input));
			const unsigned Pass = PassingCode(Threshold);
			for (std::uint32_t Mip = 0; Mip < A.Dir.Mips.size(); ++Mip)
			{
				FBytes Out;
				MAHO_TEST_REQUIRE(Context, A.Mip(0, Mip, Out));
				for (std::size_t I = 0; I < Out.size(); I += 4)
					MAHO_TEST_CHECK(Context, std::to_integer<unsigned>(Out[I+3]) == Alpha);
				MAHO_TEST_CHECK(Context, CountAtLeast(Out, Pass)
					== (Alpha >= Pass ? Out.size() / 4 : 0u));
			}
		}
}
} // namespace

MAHO_TEST_CASE("TextureBuilder.Resident", CheckResident)
MAHO_TEST_CASE("TextureBuilder.Virtual", CheckVirtual)
MAHO_TEST_CASE("TextureBuilder.Validation", CheckValidation)
MAHO_TEST_CASE("TextureBuilder.AlphaCoverageBoundaries", CheckAlphaCoverageBoundaries)
