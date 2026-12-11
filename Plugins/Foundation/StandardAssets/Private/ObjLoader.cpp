/// @file
/// @brief Wavefront `.obj` codec (positions / UVs / normals / faces) for `Asset.dll`.
///
/// The parser is intentionally forgiving rather than validating: an `.obj` exported by any tool should
/// load, so unknown directives are ignored, an omitted normal is computed and an omitted UV is zero.
/// What it never does is emit an out-of-range index -- every emitted index addresses a valid vertex,
/// which is the contract the renderer's `UploadMeshGeometry` relies on.
///
/// Numbers are read with `std::from_chars` and printed with `std::to_chars` rather than
/// `sscanf`/`sprintf`: both are locale-independent (an OBJ written with `.` decimals must not depend on
/// the process's C locale), the printer produces the shortest representation that round-trips exactly,
/// and neither drags the deprecated-CRT warning in at `/W4`.

#include "ObjLoader.h"

#include <Log/ILog.h>
#include <Math/IMath.h>

#include <array>
#include <charconv>
#include <cmath>
#include <cstring>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Maho::Asset
{

namespace
{

/// @brief Floats per vertex in the interleaved stream (`Pos(3) + Norm(3) + UV(2)`).
constexpr std::size_t KFloatsPerVertex = 8;

/// @brief One `f` corner before de-duplication: indices into the position / UV / normal arrays.
struct FCornerKey
{
	std::int32_t Position = -1;
	std::int32_t Uv       = -1;
	std::int32_t Normal   = -1;

	[[nodiscard]] bool operator==(const FCornerKey&) const noexcept = default;
};

struct FCornerKeyHash
{
	[[nodiscard]] std::size_t operator()(const FCornerKey& Key) const noexcept
	{
		// Three small ints folded with odd multipliers: collision quality is irrelevant here (a hash
		// collision only costs one extra vertex, never a wrong answer, because `operator==` decides).
		std::size_t Seed = static_cast<std::size_t>(Key.Position) * 0x9E3779B97F4A7C15ull;
		Seed ^= static_cast<std::size_t>(Key.Uv) + 0x7F4A7C15ull + (Seed << 6) + (Seed >> 2);
		Seed ^= static_cast<std::size_t>(Key.Normal) + 0x165667B1ull + (Seed << 6) + (Seed >> 2);
		return Seed;
	}
};

/// @brief One vertex while parsing (kept as eight floats so nothing has to be reinterpreted).
using FVertex = std::array<float, KFloatsPerVertex>;

/// @brief The three components of one face corner, exactly as written in the file.
struct FFaceCorner
{
	std::int32_t Position = 0;
	std::int32_t Uv       = 0;
	std::int32_t Normal   = 0;
};

/// @brief Skips spaces / tabs and reads `Count` floats, refusing a line that has fewer.
[[nodiscard]] bool ParseFloats(std::string_view Text, std::span<float> OutValues) noexcept
{
	std::size_t Found      = 0;
	const char* Cursor     = Text.data();
	const char* const End  = Cursor + Text.size();

	while (Found < OutValues.size())
	{
		while (Cursor < End && (*Cursor == ' ' || *Cursor == '\t' || *Cursor == '\r'))
		{
			++Cursor;
		}
		if (Cursor >= End)
		{
			break;
		}
		if (*Cursor == '+')
		{
			++Cursor; // `from_chars` rejects a leading '+'; an OBJ exporter may still write one
		}

		float      Value  = 0.0f;
		const auto Result = std::from_chars(Cursor, End, Value);
		if (Result.ec != std::errc{})
		{
			return false;
		}
		OutValues[Found++] = Value;
		Cursor             = Result.ptr;
	}
	return Found == OutValues.size();
}

/// @brief Reads one integer token (no leading '+' handling needed: OBJ indices are `1` / `-1`).
[[nodiscard]] bool ParseInt(std::string_view Token, std::int32_t& OutValue) noexcept
{
	if (Token.empty())
	{
		return false;
	}
	const auto Result = std::from_chars(Token.data(), Token.data() + Token.size(), OutValue);
	return Result.ec == std::errc{} && Result.ptr == Token.data() + Token.size();
}

/// @brief Resolves a 1-based / negative `.obj` index against `Count` (`-1` == the last element).
[[nodiscard]] std::int32_t ResolveIndex(std::int32_t Raw, std::size_t Count) noexcept
{
	if (Raw > 0)
	{
		const std::int32_t ZeroBased = Raw - 1;
		return (static_cast<std::size_t>(ZeroBased) < Count) ? ZeroBased : -1;
	}
	if (Raw < 0)
	{
		const std::int64_t Resolved = static_cast<std::int64_t>(Count) + Raw;
		return (Resolved >= 0) ? static_cast<std::int32_t>(Resolved) : -1;
	}
	return -1;
}

/// @brief Splits whitespace-separated tokens of one line (empty pieces skipped).
class FTokenReader
{
public:
	explicit FTokenReader(std::string_view InLine) noexcept
		: Line(InLine)
	{
	}

	[[nodiscard]] bool Next(std::string_view& OutToken)
	{
		while (Cursor < Line.size() && (Line[Cursor] == ' ' || Line[Cursor] == '\t'
									   || Line[Cursor] == '\r'))
		{
			++Cursor;
		}
		if (Cursor >= Line.size())
		{
			return false;
		}
		const std::size_t Start = Cursor;
		while (Cursor < Line.size() && Line[Cursor] != ' ' && Line[Cursor] != '\t'
			&& Line[Cursor] != '\r')
		{
			++Cursor;
		}
		OutToken = Line.substr(Start, Cursor - Start);
		return true;
	}

private:
	std::string_view Line;
	std::size_t      Cursor = 0;
};

/// @brief Parses one `f` corner token (`v`, `v/vt`, `v//vn`, `v/vt/vn`).
[[nodiscard]] bool ParseCorner(std::string_view Token, FFaceCorner& OutCorner) noexcept
{
	OutCorner = FFaceCorner{};

	std::int32_t Values[3]   = { 0, 0, 0 };
	bool         bPresent[3] = { false, false, false };

	std::size_t Slot = 0;
	while (Slot < 3)
	{
		const std::size_t      Slash = Token.find('/');
		const std::string_view Part  = Token.substr(0, Slash);

		if (!Part.empty())
		{
			if (!ParseInt(Part, Values[Slot]))
			{
				return false;
			}
			bPresent[Slot] = true;
		}

		if (Slash == std::string_view::npos)
		{
			break;
		}
		Token = Token.substr(Slash + 1);
		++Slot;
	}

	if (!bPresent[0])
	{
		return false;
	}
	OutCorner.Position = Values[0];
	OutCorner.Uv       = bPresent[1] ? Values[1] : 0;
	OutCorner.Normal   = bPresent[2] ? Values[2] : 0;
	return true;
}

/// @brief Iterates the (LF-terminated) lines of a byte buffer without copying it.
class FLineReader
{
public:
	explicit FLineReader(std::span<const std::byte> InBytes) noexcept
		: Bytes(InBytes)
	{
	}

	[[nodiscard]] bool Next(std::string_view& OutLine)
	{
		if (Cursor >= Bytes.size())
		{
			return false;
		}

		const std::size_t Start = Cursor;
		std::size_t       End   = Cursor;
		while (End < Bytes.size() && Bytes[End] != std::byte{ '\n' })
		{
			++End;
		}
		Cursor = End + 1u; // past the '\n' (or one past the end when there is none)

		std::size_t Length = End - Start;
		while (Length > 0 && Bytes[Start + Length - 1] == std::byte{ '\r' })
		{
			--Length;
		}

		OutLine = std::string_view(reinterpret_cast<const char*>(Bytes.data()) + Start, Length);
		return true;
	}

private:
	std::span<const std::byte> Bytes;
	std::size_t                Cursor = 0;
};

/// @brief Appends one float in the shortest form that `std::from_chars` reads back bit for bit.
void AppendFloat(std::string& Out, float Value)
{
	if (!std::isfinite(Value))
	{
		Out += '0'; // an OBJ has no spelling for inf / nan, and a 0 keeps the file loadable
		return;
	}

	char       Buffer[64] = {};
	const auto Result     = std::to_chars(Buffer, Buffer + sizeof(Buffer), Value);
	if (Result.ec != std::errc{})
	{
		Out += '0';
		return;
	}
	Out.append(Buffer, Result.ptr);
}

} // namespace

bool DecodeObjBytes(std::span<const std::byte> Bytes, std::vector<float>& OutInterleavedPosNormUv,
	std::vector<std::uint32_t>& OutIndices)
{
	OutInterleavedPosNormUv.clear();
	OutIndices.clear();
	if (Bytes.empty())
	{
		return false;
	}

	std::vector<Maho::FVec3>                                    Positions;
	std::vector<Maho::FVec2>                                    Uvs;
	std::vector<Maho::FVec3>                                    Normals;
	std::vector<FVertex>                                        Vertices;
	std::vector<std::uint32_t>                                  Indices;
	std::unordered_map<FCornerKey, std::uint32_t, FCornerKeyHash> CornerToVertex;

	FLineReader      Reader(Bytes);
	std::string_view Line;
	while (Reader.Next(Line))
	{
		if (Line.empty() || Line[0] == '#')
		{
			continue;
		}

		// ── `v` / `vt` / `vn` ────────────────────────────────────────────────────────────────
		if (Line[0] == 'v')
		{
			if (Line.size() > 2 && Line[1] == 't' && Line[2] == ' ')
			{
				std::array<float, 2> Values{};
				if (ParseFloats(Line.substr(3), Values))
				{
					Uvs.push_back(Maho::FVec2{ Values[0], Values[1] });
				}
				continue;
			}
			if (Line.size() > 2 && Line[1] == 'n' && Line[2] == ' ')
			{
				std::array<float, 3> Values{};
				if (ParseFloats(Line.substr(3), Values))
				{
					Normals.push_back(Maho::FVec3{ Values[0], Values[1], Values[2] });
				}
				continue;
			}
			if (Line.size() > 1 && Line[1] == ' ')
			{
				std::array<float, 3> Values{};
				if (ParseFloats(Line.substr(2), Values))
				{
					Positions.push_back(Maho::FVec3{ Values[0], Values[1], Values[2] });
				}
				continue;
			}
			continue; // `vp` / anything else: ignored
		}

		if (Line[0] != 'f' || Line.size() < 2 || Line[1] != ' ')
		{
			continue; // unknown directive (o / g / s / usemtl / mtllib / l / ...) -- ignored by design
		}

		// ── One face: collect its corners, then fan-triangulate ──────────────────────────────
		std::array<FFaceCorner, 64> Corners{};
		std::size_t                 CornerCount = 0;

		FTokenReader     TokenReader(Line.substr(2));
		std::string_view Token;
		while (CornerCount < Corners.size() && TokenReader.Next(Token))
		{
			if (!ParseCorner(Token, Corners[CornerCount]))
			{
				MAHO_LOG_WARN("Asset.Obj", "skipped a malformed face corner '{}'", std::string(Token));
				break;
			}
			++CornerCount;
		}
		if (CornerCount < 3)
		{
			continue;
		}

		// Resolve once per face corner; an out-of-range position makes the whole face unusable.
		std::array<FCornerKey, 64> Keys{};
		Maho::FVec3                FaceNormal{ 0.0f, 0.0f, 0.0f };
		bool                       bFaceUsable = true;

		for (std::size_t Corner = 0; Corner < CornerCount; ++Corner)
		{
			const std::int32_t Position = ResolveIndex(Corners[Corner].Position, Positions.size());
			if (Position < 0)
			{
				bFaceUsable = false;
				break;
			}
			Keys[Corner].Position = Position;
			Keys[Corner].Uv       = (Corners[Corner].Uv != 0)
				? ResolveIndex(Corners[Corner].Uv, Uvs.size())
				: -1;
			Keys[Corner].Normal   = (Corners[Corner].Normal != 0)
				? ResolveIndex(Corners[Corner].Normal, Normals.size())
				: -1;
		}
		if (!bFaceUsable)
		{
			continue;
		}

		// Newell's method: robust for the slightly non-planar quads most exporters emit.
		for (std::size_t Corner = 0; Corner < CornerCount; ++Corner)
		{
			const Maho::FVec3& Current = Positions[static_cast<std::size_t>(Keys[Corner].Position)];
			const Maho::FVec3& Next =
				Positions[static_cast<std::size_t>(Keys[(Corner + 1) % CornerCount].Position)];
			FaceNormal.X += (Current.Y - Next.Y) * (Current.Z + Next.Z);
			FaceNormal.Y += (Current.Z - Next.Z) * (Current.X + Next.X);
			FaceNormal.Z += (Current.X - Next.X) * (Current.Y + Next.Y);
		}
		const float       NormalLength    = FaceNormal.Length();
		const Maho::FVec3 GeometricNormal = (NormalLength > 1e-6f)
			? FaceNormal * (1.0f / NormalLength)
			: Maho::FVec3{ 0.0f, 1.0f, 0.0f };

		// Emit (or reuse) one vertex per distinct corner tuple, then fan-triangulate the polygon.
		std::array<std::uint32_t, 64> CornerVertices{};
		for (std::size_t Corner = 0; Corner < CornerCount; ++Corner)
		{
			const auto Found = CornerToVertex.find(Keys[Corner]);
			if (Found != CornerToVertex.end())
			{
				CornerVertices[Corner] = Found->second;
				continue;
			}

			const Maho::FVec3& Position = Positions[static_cast<std::size_t>(Keys[Corner].Position)];
			const Maho::FVec3& Normal   = (Keys[Corner].Normal >= 0)
				? Normals[static_cast<std::size_t>(Keys[Corner].Normal)]
				: GeometricNormal;
			const Maho::FVec2& Uv = (Keys[Corner].Uv >= 0)
				? Uvs[static_cast<std::size_t>(Keys[Corner].Uv)]
				: Maho::FVec2{ 0.0f, 0.0f };

			FVertex Vertex{};
			Vertex[0] = Position.X;
			Vertex[1] = Position.Y;
			Vertex[2] = Position.Z;
			Vertex[3] = Normal.X;
			Vertex[4] = Normal.Y;
			Vertex[5] = Normal.Z;
			Vertex[6] = Uv.X;
			Vertex[7] = Uv.Y;

			const std::uint32_t Index = static_cast<std::uint32_t>(Vertices.size());
			Vertices.push_back(Vertex);
			CornerToVertex.emplace(Keys[Corner], Index);
			CornerVertices[Corner] = Index;
		}

		for (std::size_t Corner = 1; Corner + 1 < CornerCount; ++Corner)
		{
			Indices.push_back(CornerVertices[0]);
			Indices.push_back(CornerVertices[Corner]);
			Indices.push_back(CornerVertices[Corner + 1]);
		}
	}

	if (Vertices.empty() || Indices.empty())
	{
		MAHO_LOG_ERROR("Asset.Obj", "the bytes contain no usable triangle");
		return false;
	}

	OutInterleavedPosNormUv.resize(Vertices.size() * KFloatsPerVertex);
	for (std::size_t Index = 0; Index < Vertices.size(); ++Index)
	{
		std::memcpy(OutInterleavedPosNormUv.data() + Index * KFloatsPerVertex, Vertices[Index].data(),
			KFloatsPerVertex * sizeof(float));
	}
	OutIndices = std::move(Indices);
	return true;
}

bool EncodeObjMesh(std::span<const float> InterleavedPosNormUv,
	std::span<const std::uint32_t> Indices, std::vector<std::byte>& OutObj)
{
	OutObj.clear();
	if (InterleavedPosNormUv.empty() || Indices.empty()
		|| (InterleavedPosNormUv.size() % KFloatsPerVertex) != 0u || (Indices.size() % 3u) != 0u)
	{
		MAHO_LOG_ERROR("Asset.Obj", "OBJ encode rejected a mesh of {} floats / {} indices",
			InterleavedPosNormUv.size(), Indices.size());
		return false;
	}

	const std::size_t VertexCount = InterleavedPosNormUv.size() / KFloatsPerVertex;
	for (const std::uint32_t Index : Indices)
	{
		if (static_cast<std::size_t>(Index) >= VertexCount)
		{
			MAHO_LOG_ERROR("Asset.Obj", "OBJ encode rejected an out-of-range index {}", Index);
			return false;
		}
	}

	std::string Text;
	Text.reserve((VertexCount * 96u) + (Indices.size() * 24u) + 128u);
	Text += "# Maho M3.5 generated Wavefront OBJ (pure CPU encode: Asset.dll ObjLoader)\n";
	Text += "o MahoMesh\n";

	for (std::size_t Index = 0; Index < VertexCount; ++Index)
	{
		const float* Values = InterleavedPosNormUv.data() + Index * KFloatsPerVertex;
		Text += "v ";
		AppendFloat(Text, Values[0]);
		Text += ' ';
		AppendFloat(Text, Values[1]);
		Text += ' ';
		AppendFloat(Text, Values[2]);
		Text += '\n';
	}
	for (std::size_t Index = 0; Index < VertexCount; ++Index)
	{
		const float* Values = InterleavedPosNormUv.data() + Index * KFloatsPerVertex;
		Text += "vt ";
		AppendFloat(Text, Values[6]);
		Text += ' ';
		AppendFloat(Text, Values[7]);
		Text += '\n';
	}
	for (std::size_t Index = 0; Index < VertexCount; ++Index)
	{
		const float* Values = InterleavedPosNormUv.data() + Index * KFloatsPerVertex;
		Text += "vn ";
		AppendFloat(Text, Values[3]);
		Text += ' ';
		AppendFloat(Text, Values[4]);
		Text += ' ';
		AppendFloat(Text, Values[5]);
		Text += '\n';
	}

	for (std::size_t Triangle = 0; Triangle < Indices.size(); Triangle += 3u)
	{
		Text += 'f';
		for (std::size_t Corner = 0; Corner < 3u; ++Corner)
		{
			// One `v/vt/vn` triple per vertex index, so every corner key is unique to its vertex and the
			// decoder therefore reproduces the array in file order.
			const std::string Number = std::to_string(Indices[Triangle + Corner] + 1u);
			Text += ' ';
			Text += Number;
			Text += '/';
			Text += Number;
			Text += '/';
			Text += Number;
		}
		Text += '\n';
	}

	OutObj.resize(Text.size());
	std::memcpy(OutObj.data(), Text.data(), Text.size());
	return true;
}

} // namespace Maho::Asset