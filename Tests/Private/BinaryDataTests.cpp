#include "TestFramework.h"

#include <BinaryData/BitStream.h>
#include <BinaryData/ByteStream.h>
#include <BinaryData/DerivedKey.h>
#include <BinaryData/Morton.h>

#include <Asset/AssetContainer.h>
#include <Shader/ContentHash.h>

#include <array>
#include <cstring>

namespace
{
using namespace Maho;
using namespace Maho::BinaryData;

void TestByteLayout(Test::FCaseContext& Context)
{
	std::uint64_t Value = 9;
	MAHO_TEST_CHECK(Context, !CheckedAdd(UINT64_MAX, 1, Value) && Value == 9);
	MAHO_TEST_CHECK(Context, !CheckedMultiply(UINT64_MAX, 2, Value) && Value == 9);
	MAHO_TEST_CHECK(Context, !CheckedAlignUp(UINT64_MAX, 2, Value) && Value == 9);
	MAHO_TEST_CHECK(Context, !CheckedAlignUp(8, 0, Value) && !CheckedAlignUp(8, 3, Value));
	MAHO_TEST_CHECK(Context, CheckedAlignUp(Value, 8, Value) && Value == 16);
	MAHO_TEST_CHECK(Context, CheckedAlignUp(UINT64_MAX, 1, Value) && Value == UINT64_MAX);
	MAHO_TEST_CHECK(Context, CheckedMultiply(Value, 0, Value) && Value == 0);
	MAHO_TEST_CHECK(Context, CheckedAdd(Value, UINT64_MAX, Value) && Value == UINT64_MAX);

	constexpr std::uint8_t Expected[] = {
		0xcd, 0xab, 0x12, 0x34, 0x56, 0x78, 1, 2, 3, 4, 5, 6, 7, 8, 0, 0, 0x80, 0x3f
	};
	std::vector<std::byte> Bytes;
	AppendU16(Bytes, 0xabcdu);
	AppendU32(Bytes, 0x78563412u);
	AppendU64(Bytes, 0x0807060504030201ull);
	AppendF32(Bytes, 1.0f);
	MAHO_TEST_REQUIRE(Context, Bytes.size() == sizeof(Expected));
	MAHO_TEST_CHECK(Context, std::memcmp(Bytes.data(), Expected, sizeof(Expected)) == 0);
	FByteReader Reader(std::as_bytes(std::span{ Expected }));
	std::uint16_t U16 = 0;
	std::uint32_t U32 = 0;
	float Float = 0;
	MAHO_TEST_CHECK(Context, Reader.ReadU16(U16) && U16 == 0xabcdu);
	MAHO_TEST_CHECK(Context, Reader.ReadU32(U32) && U32 == 0x78563412u);
	MAHO_TEST_CHECK(Context, Reader.ReadU64(Value) && Value == 0x0807060504030201ull);
	MAHO_TEST_CHECK(Context, !Reader.ReadU64(Value) && Value == 0x0807060504030201ull && Reader.Position() == 14);
	MAHO_TEST_CHECK(Context, !Reader.Skip(SIZE_MAX) && Reader.ReadF32(Float) && Float == 1.0f);
	MAHO_TEST_CHECK(Context, Reader.Remaining() == 0);

	// Fixed .masset v1 image protects existing AssetContainer callers after extraction.
	constexpr std::uint8_t Legacy[] = {
		'M','A','S','T', 1,0,0,0, 1,0,0,0,0,0,0,0, 2,0,0,0,0,0,0,0,
		1,0,0,0,'X', 1,0,0,0, 3,0,0,0,0,0,0,0, 4,0,0,0,0,0,0,0, 1,0,0,0,0,0,0,0, 0xaa
	};
	const FMassetHeader Source{ { 1, 2 }, "X", { { 3, 4 } } };
	const auto Fixed = std::as_bytes(std::span{ Legacy });
	MAHO_TEST_REQUIRE(Context, PackMasset(Source, Fixed.last(1), Bytes));
	MAHO_TEST_REQUIRE(Context, Bytes.size() == Fixed.size());
	MAHO_TEST_CHECK(Context, std::memcmp(Bytes.data(), Fixed.data(), Fixed.size()) == 0);
	FMassetHeader Header;
	std::span<const std::byte> Payload;
	MAHO_TEST_REQUIRE(Context, UnpackMassetPayload(Fixed, Header, Payload));
	MAHO_TEST_CHECK(Context, Header.Guid == Source.Guid && Header.Dependencies == Source.Dependencies);
	MAHO_TEST_CHECK(Context, Header.TypeName == "X" && Payload.size() == 1 && Payload[0] == std::byte{ 0xaa });
	MAHO_TEST_CHECK(Context, !UnpackMassetPayload(Fixed.first(Fixed.size() - 1), Header, Payload));
}

void TestBits(Test::FCaseContext& Context)
{
	std::array<std::byte, 9> Bytes;
	Bytes.fill(std::byte{ 0xff });
	FBitWriter Writer(Bytes);
	MAHO_TEST_CHECK(Context, Writer.WriteBits(0, 0) && !Writer.WriteBits(1, 0));
	MAHO_TEST_CHECK(Context, !Writer.WriteBits(8, 3) && !Writer.WriteBits(0, 65));
	MAHO_TEST_REQUIRE(Context, Writer.WriteBits(5, 3) && Writer.WriteBits(26, 5) && Writer.WriteBits(0x1234, 16));
	std::span<const std::byte> Section;
	MAHO_TEST_CHECK(Context, !Writer.Finish(0, Section) && !Writer.Finish(16, Section));
	MAHO_TEST_REQUIRE(Context, Writer.Finish(4, Section) && Section.size() == 4 && Writer.BitCount() == 24);
	constexpr std::uint8_t Reference[] = { 0xd5, 0x34, 0x12, 0 };
	MAHO_TEST_CHECK(Context, std::memcmp(Section.data(), Reference, sizeof(Reference)) == 0);
	MAHO_TEST_CHECK(Context, Bytes[4] == std::byte{ 0xff } && !Writer.WriteBits(1, 1));
	FBitReader Reader(std::as_bytes(std::span{ Reference }), 24, 4);
	std::uint64_t Value = 0;
	MAHO_TEST_CHECK(Context, Reader.ReadBits(0, Value) && Value == 0);
	MAHO_TEST_CHECK(Context, Reader.ReadBits(3, Value) && Value == 5);
	MAHO_TEST_CHECK(Context, Reader.ReadBits(5, Value) && Value == 26);
	MAHO_TEST_CHECK(Context, Reader.ReadBits(16, Value) && Value == 0x1234);
	MAHO_TEST_CHECK(Context, !Reader.ReadBits(1, Value) && Reader.Position() == 24 && Value == 0x1234);
	MAHO_TEST_CHECK(Context, !FBitReader(Section.first(3), 24, 4).IsValid());
	Bytes[3] = std::byte{ 1 };
	MAHO_TEST_CHECK(Context, !FBitReader(Section, 24, 4).IsValid());

	FBitWriter Unaligned(Bytes);
	MAHO_TEST_REQUIRE(Context, Unaligned.WriteBits(1, 1) && Unaligned.WriteBits(UINT64_MAX, 64));
	const auto Before = Bytes;
	MAHO_TEST_CHECK(Context, !Unaligned.WriteBits(0, 8) && Bytes == Before && Unaligned.BitCount() == 65);
	MAHO_TEST_REQUIRE(Context, Unaligned.Finish(1, Section));
	MAHO_TEST_CHECK(Context, std::all_of(Bytes.begin(), Bytes.end() - 1,
		[](std::byte B) { return B == std::byte{ 0xff }; }) && Bytes.back() == std::byte{ 1 });
	FBitReader Full(Section, 65);
	MAHO_TEST_CHECK(Context, !Full.ReadBits(65, Value) && Full.ReadBits(1, Value) && Value == 1);
	MAHO_TEST_CHECK(Context, Full.ReadBits(64, Value) && Value == UINT64_MAX);
	Bytes.back() = std::byte{ 3 };
	MAHO_TEST_CHECK(Context, !FBitReader(Section, 65).IsValid());
	MAHO_TEST_CHECK(Context, !FBitReader(Section, UINT64_MAX).IsValid());

	// Independent bit-at-a-time oracle for every offset and width through a full 64-bit field.
	for (unsigned Offset = 0; Offset < 8; ++Offset)
	{
		for (unsigned Width = 0; Width <= 64; ++Width)
		{
			const std::uint64_t Input = 0x81714bceaa3579f1ull & (Width == 64 ? UINT64_MAX : (1ull << Width) - 1u);
			std::array<std::byte, 12> Expected{};
			for (unsigned I = 0; I < Width; ++I)
			{
				const auto Bit = Offset + I;
				Expected[Bit / 8] |= static_cast<std::byte>(((Input >> I) & 1u) << (Bit % 8u));
			}
			std::array<std::byte, 12> Actual;
			Actual.fill(std::byte{ 0xff });
			FBitWriter Fields(Actual);
			MAHO_TEST_REQUIRE(Context, Fields.WriteBits(0, Offset) && Fields.WriteBits(Input, Width));
			MAHO_TEST_REQUIRE(Context, Fields.Finish(4, Section));
			MAHO_TEST_CHECK(Context, std::equal(Section.begin(), Section.end(), Expected.begin()));
			FBitReader Check(std::span{ Expected }.first(Section.size()), Offset + Width, 4);
			MAHO_TEST_REQUIRE(Context, Check.ReadBits(Offset, Value) && Value == 0);
			MAHO_TEST_CHECK(Context, Check.ReadBits(Width, Value) && Value == Input);
		}
	}
}

void TestMorton(Test::FCaseContext& Context)
{
	std::uint32_t Code = 0;
	MAHO_TEST_CHECK(Context, EncodeMorton2D(3, 2, Code) && Code == 13);
	MAHO_TEST_CHECK(Context, EncodeMorton2D(0xffff, 0xffff, Code) && Code == UINT32_MAX);
	MAHO_TEST_CHECK(Context, !EncodeMorton2D(0x10000, 0, Code) && Code == UINT32_MAX);
	MAHO_TEST_CHECK(Context, EncodeMorton3D(1, 2, 3, Code) && Code == 53);
	MAHO_TEST_CHECK(Context, EncodeMorton3D(1023, 1023, 1023, Code) && Code == 0x3fffffffu);
	MAHO_TEST_CHECK(Context, !EncodeMorton3D(0, 0, 1024, Code) && Code == 0x3fffffffu);
	std::array<std::uint32_t, 3> Decoded{};
	MAHO_TEST_CHECK(Context, !DecodeMorton3D(0x40000000u, Decoded));
	// Prove every interleaved bit in isolation, independent of the inverse implementation.
	for (unsigned Index = 0; Index < 32; ++Index)
	{
		std::array<std::uint32_t, 2> XY{};
		XY[Index % 2] = 1u << (Index / 2);
		MAHO_TEST_CHECK(Context, EncodeMorton2D(XY[0], XY[1], Code) && Code == (1u << Index));
		MAHO_TEST_CHECK(Context, DecodeMorton2D(Code) == XY);
		if (Index < 30)
		{
			std::array<std::uint32_t, 3> XYZ{};
			XYZ[Index % 3] = 1u << (Index / 3);
			MAHO_TEST_CHECK(Context, EncodeMorton3D(XYZ[0], XYZ[1], XYZ[2], Code) && Code == (1u << Index));
			MAHO_TEST_CHECK(Context, DecodeMorton3D(Code, Decoded) && Decoded == XYZ);
		}
	}
}

void TestKeys(Test::FCaseContext& Context)
{
	const auto Hash = [](std::string_view Text) { return ComputeSha256(std::as_bytes(std::span(Text))); };
	// FIPS 180-4 SHA-256 examples, including the 56-byte two-block padding boundary.
	FContentHasher Stream;
	MAHO_TEST_CHECK(Context, Stream.Finalize256().ToHexString()
		== "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
	Stream.AppendBytes("a", 1);
	Stream.AppendBytes("bc", 2);
	MAHO_TEST_CHECK(Context, Stream.Finalize256().ToHexString()
		== "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
	MAHO_TEST_CHECK(Context, Stream.Finalize128() == ComputeSha256_128("abc"));
	MAHO_TEST_CHECK(Context, Stream.Finalize64() == 0xba7816bf8f01cfeaull);
	Stream.Reset();
	const std::string Block(1000, 'a');
	for (unsigned I = 0; I < 1000; ++I)
	{
		Stream.AppendBytes(Block.data(), Block.size());
	}
	MAHO_TEST_CHECK(Context, Stream.Finalize256().ToHexString()
		== "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
	MAHO_TEST_CHECK(Context, Hash("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq").ToHexString()
		== "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");

	std::array<FNamedDependency, 2> Deps{ { { "b", Hash("texture") }, { "a", Hash("mesh") } } };
	const FDerivedKeyInput Base{ "asset", 3, "encode.v2", "gpu", Hash("source"), Hash("settings"), Deps };
	FContentHash256 Key;
	MAHO_TEST_REQUIRE(Context, BuildDerivedKey(Base, Key));
	// Independently serialized with BinaryWriter and hashed by System.Security.Cryptography.SHA256.
	MAHO_TEST_CHECK(Context, Key.ToHexString() == "24f049806fa63d99a876f4360df5e9bfd5d734e67dd2bf25f6d2c43f4196fe00");
	std::swap(Deps[0], Deps[1]);
	FContentHash256 Other;
	MAHO_TEST_CHECK(Context, BuildDerivedKey(Base, Other) && Other == Key);
	const auto Different = [&](FDerivedKeyInput Input)
	{
		return BuildDerivedKey(Input, Other) && Other != Key;
	};
	FDerivedKeyInput Input = Base;
	Input.SchemaVersion++;
	MAHO_TEST_CHECK(Context, Different(Input));
	Input = Base;
	Input.Source = Hash("source2");
	MAHO_TEST_CHECK(Context, Different(Input));
	Input = Base;
	Input.Settings = Hash("settings2");
	MAHO_TEST_CHECK(Context, Different(Input));
	Input = Base;
	Input.Platform = "gpu2";
	MAHO_TEST_CHECK(Context, Different(Input));
	Input = Base;
	Input.Algorithm = "encode.v3";
	MAHO_TEST_CHECK(Context, Different(Input));
	Input = Base;
	Input.Domain = "texture";
	MAHO_TEST_CHECK(Context, Different(Input));
	Deps[0].Digest = Hash("updated");
	MAHO_TEST_CHECK(Context, Different(Base));
	Other = Key;
	Deps[0].Name = Deps[1].Name;
	MAHO_TEST_CHECK(Context, !BuildDerivedKey(Base, Other) && Other == Key);
	Deps[0].Name = "";
	MAHO_TEST_CHECK(Context, !BuildDerivedKey(Base, Other));
	Deps[0].Name = "a";
	Deps[0].Digest = {};
	MAHO_TEST_CHECK(Context, !BuildDerivedKey(Base, Other));
	Input.Dependencies = {};
	Input.SchemaVersion = 0;
	MAHO_TEST_CHECK(Context, !BuildDerivedKey(Input, Other));
}
} // namespace

MAHO_TEST_CASE("BinaryData.ByteLayout", TestByteLayout)
MAHO_TEST_CASE("BinaryData.BitStream", TestBits)
MAHO_TEST_CASE("BinaryData.Morton", TestMorton)
MAHO_TEST_CASE("BinaryData.DerivedKey", TestKeys)
