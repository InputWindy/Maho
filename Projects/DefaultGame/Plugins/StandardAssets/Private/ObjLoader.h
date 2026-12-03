/// @file
/// @brief Private Wavefront `.obj` codec of `StandardAssets.dll`: bytes -> vertices, mesh -> bytes.
///
/// @note Deliberately small: `v` / `vt` / `vn` / `f` only (no materials, no groups, no free-form
///       geometry). It is a pure byte codec -- no file IO, no GPU type -- so this plugin keeps zero
///       coupling to `Render` (the renderer converts the interleaved stream into its own vertex struct
///       when it uploads a mirror) and needs no third-party importer at all.
/// @note The interleaved layout is `Pos(3) + Norm(3) + UV(2)` floats per vertex (8 floats, 32 bytes),
///       which is exactly what `IStandardAssetCodecService::DecodeObjBytes` publishes: the public header never has to
///       name a vertex struct.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace Maho::Asset
{

/// @brief Parses `.obj` bytes into an interleaved `Pos(3) + Norm(3) + UV(2)` stream + 32-bit indices.
///
/// Handles `v x y z`, `vt u v`, `vn x y z` and `f` with 3+ corners (an n-gon is fan-triangulated).
/// Corner forms `v`, `v/vt`, `v//vn` and `v/vt/vn` are accepted; indices may be negative (relative).
/// A face without normals gets its geometric (Newell) face normal; a corner without a UV gets `(0, 0)`.
/// Vertices are emitted in FIRST-APPEARANCE order, which is what makes a `Encode` -> `Decode` round
/// trip of a mesh whose index list visits its vertices in ascending order exact.
/// @return `false` when the bytes contain no usable triangle (the outputs are then cleared).
bool DecodeObjBytes(std::span<const std::byte> Bytes, std::vector<float>& OutInterleavedPosNormUv,
	std::vector<std::uint32_t>& OutIndices);

/// @brief Serializes an indexed triangle list into a spec-conformant Wavefront `.obj` byte stream.
///
/// One `v` / `vt` / `vn` triple per vertex and one `f a/a/a b/b/b c/c/c` per triangle, so the decoder
/// recovers the very same vertex array and the very same index list (floats are printed with the
/// shortest representation that round-trips `std::from_chars` bit for bit).
/// @return `false` when the vertex buffer is not a multiple of eight floats, a mesh is empty, an index
///         is out of range, or the index count is not a multiple of three.
bool EncodeObjMesh(std::span<const float> InterleavedPosNormUv,
	std::span<const std::uint32_t> Indices, std::vector<std::byte>& OutObj);

} // namespace Maho::Asset