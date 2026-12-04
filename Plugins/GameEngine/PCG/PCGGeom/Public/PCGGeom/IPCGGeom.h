/// @file
/// @brief Pure interface for the PROCEDURAL GEOMETRY mechanism (`IPCGGeomService`): hard-surface
///        primitives, bevels, lathes, polygon-with-hole extrusion, Catmull-Rom tube sweeps, struts,
///        deterministic 3D value-noise vertex weathering, mesh batching, and a bone rig with a closed
///        form two-bone IK solver.
///
/// Design red lines this header encodes (each one is a build-level guarantee, not a convention):
///   - **ZERO third-party geometry.** There is no libigl / CGAL / earcut / GLM include anywhere in this
///     target: the watertight primitives, the Mikk-style tangent frame, the 3D value noise, the
///     polygon-with-holes ear-clipping triangulator and the cosine-rule IK are all implemented here in
///     plain C++20.
///   - **ZERO app assumption.** The header never mentions an entity, a scene, a renderer, a material or
///     a game mode. `PCGGeom.dll` installs in a CLI / server / headless process exactly like it does
///     inside the game; the game side decides what to build out of the values returned here.
///   - **ZERO render dependency.** `FPCGMeshData` is a plain SoA value (positions / normals / tangents /
///     UV0 / colours / skin weights / 32-bit indices) that a project converts to its own upload
///     descriptor, so nothing below the plugin ever sees a GPU type.
///   - **Every field that names a category is called `Type`** (`EPCGPivotType`, `EPCGAxisType`), never
///     `Kind`, and every enum is a frozen `std::uint8_t` order because a script binding packs the
///     ordinal into a number.
///
/// @note Mesh conventions, uniform across every producer in this API:
///       - **Right-handed, `+Y` up**, `-Z` forward; the extrude/lathe/polygon primitives build in their
///         own natural plane and are then placed by `FPCGTransform`.
///       - **Counter-clockwise winding for outward faces** (`cross(v1 - v0, v2 - v0)` points out of the
///         solid), so a closed primitive has a strictly POSITIVE signed volume.
///       - **Unit normals and unit orthogonal tangents** (`xyz` = tangent, `w` = handedness `+1`/`-1`),
///         derived from the UV gradient, ready for a normal-mapped local vertex factory.
///       - **World-scale UV0**: one UV unit is one metre of surface, so a shared material tiles
///         identically on every primitive regardless of its size.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <type_traits>
#include <vector>

namespace Maho
{

/// @brief A procedural mesh as a flat structure-of-arrays: the value ABI every builder returns.
///
/// `Positions` / `Normals` / `UV0` / `Indices` are the required core; `Tangents`, `Colors`,
/// `BoneIndices` and `BoneWeights` are optional and, when present, are exactly as long as `Positions`
/// (`BoneIndices` is one packed `4 x uint8` word per vertex). A caller therefore only has to ask
/// `HasColors()` / `HasSkinning()` before uploading, and never has to size an optional attribute.
struct FPCGMeshData
{
	/// @brief Object-space vertex positions (one per vertex).
	std::vector<FVec3> Positions;

	/// @brief Unit outward vertex normals, parallel to `Positions`.
	std::vector<FVec3> Normals;

	/// @brief Orthogonal unit tangents: `xyz` = tangent, `w` = handedness (`+1` or `-1`).
	std::vector<FVec4> Tangents;

	/// @brief World-scale UV set 0 (`1` unit == `1` metre of surface), parallel to `Positions`.
	std::vector<FVec2> UV0;

	/// @brief Linear RGBA vertex colours (`1, 1, 1, 1` when present but never authored).
	std::vector<FVec4> Colors;

	/// @brief Packed `4 x uint8` bone indices per vertex (low byte = influence 0).
	std::vector<std::uint32_t> BoneIndices;

	/// @brief Four skin weights per vertex, summing to `1` (only when `BoneIndices` is present).
	std::vector<FVec4> BoneWeights;

	/// @brief 32-bit triangle list (three indices per triangle).
	std::vector<std::uint32_t> Indices;

	/// @brief `true` when the required core is self-consistent and every index addresses a vertex.
	[[nodiscard]] bool IsValid() const noexcept
	{
		if (Positions.empty() || Indices.empty() || (Indices.size() % 3u) != 0u)
		{
			return false;
		}
		if (Normals.size() != Positions.size() || UV0.size() != Positions.size())
		{
			return false;
		}
		if (!Tangents.empty() && Tangents.size() != Positions.size())
		{
			return false;
		}
		if (!Colors.empty() && Colors.size() != Positions.size())
		{
			return false;
		}
		if (!BoneWeights.empty() && BoneWeights.size() != Positions.size())
		{
			return false;
		}
		for (const std::uint32_t Index : Indices)
		{
			if (static_cast<std::size_t>(Index) >= Positions.size())
			{
				return false;
			}
		}
		return true;
	}

	/// @brief `true` when a per-vertex RGBA colour stream is present.
	[[nodiscard]] bool HasColors() const noexcept
	{
		return Colors.size() == Positions.size() && !Colors.empty();
	}

	/// @brief `true` when both skin attribute streams are present.
	[[nodiscard]] bool HasSkinning() const noexcept
	{
		return BoneIndices.size() == Positions.size() && BoneWeights.size() == Positions.size()
			&& !BoneIndices.empty();
	}
};

/// @brief Where the primitive's local origin sits on its vertical (`Y`) extent.
///
/// `Type` (not `Kind`) is the naming rule for "which type an identity belongs to". The values are a
/// FROZEN order because a script binding packs the ordinal into a number.
enum class EPCGPivotType : std::uint8_t
{
	Center = 0, ///< The origin is the centre of the bounding box (`Y` runs `-H/2 .. +H/2`).
	Bottom = 1, ///< The origin is the centre of the bottom face (`Y` runs `0 .. H`).
};

/// @brief Which world axis a swept primitive (`MakeCylinder`) is aligned to.
///
/// The values are a FROZEN order for the same reason `EPCGPivotType`'s are.
enum class EPCGAxisType : std::uint8_t
{
	X = 0, ///< The primitive's long axis is `+X`.
	Y = 1, ///< The primitive's long axis is `+Y` (the natural build axis, and the default).
	Z = 2, ///< The primitive's long axis is `+Z`.
};

/// @brief A rigid/affine placement: translation, `Rz * Ry * Rx` Euler rotation (radians) and scale.
struct FPCGTransform
{
	FVec3 Position{};
	FVec3 RotationEuler{};
	FVec3 Scale{ 1.0f, 1.0f, 1.0f };
};

/// @brief One profile point of a lathe (revolve) body: a radius and a height along `+Y`.
struct FPCGLathePoint
{
	float Radius = 0.0f;
	float Height = 0.0f;
};

/// @brief The description of an extruded polygon: a 2D contour, optional holes, depth and bevel.
///
/// The 2D shape lives in the `XY` plane and is extruded along `+Z` (from `z = 0` to `z = Depth`), so a
/// receiver-side `FPCGTransform` rotates it into place. The contour's winding is normalized internally
/// (the outer loop becomes CCW, every hole CW), so a caller may author either orientation.
struct FPCGExtrudeDesc
{
	/// @brief The outer boundary, in the `XY` plane (at least three points).
	std::vector<FVec2> Contour;

	/// @brief Optional holes, each an independent closed loop (bridged + ear-clipped, never filled).
	std::vector<std::vector<FVec2>> Holes;

	/// @brief Extrusion depth along `+Z` (`<= 0` yields an empty mesh).
	float Depth = 0.0f;

	/// @brief Chamfer radius of the top/bottom rim (`0` = a hard, unbevelled edge).
	float BevelSize = 0.0f;

	/// @brief Emit the front and back caps (off = an open shell, useful for decals and cutaways).
	bool bCapEnds = true;

	/// @brief Keep the wall normals per-face (hard surface) instead of smoothing them around the loop.
	bool bHardEdgeNormals = true;
};

/// @brief One bone of a procedural rig (a name, a parent, a local offset and its computed bind pose).
struct FPCGBoneDef
{
	/// @brief Diagnostic name (`"thighFL"`), never used as a lookup key by the service.
	std::string Name;

	/// @brief Index of the parent bone, or `-1` for a root.
	std::int32_t ParentIndex = -1;

	/// @brief Translation from the parent's bind position (ignored for a root, whose bind pose is it).
	FVec3 LocalOffset{};

	/// @brief The WORLD bind position, filled in by `BuildSkinnedRig` (a caller may pre-fill it).
	FVec3 WorldBindPos{};
};

/// @brief One rigid part bolted onto a bone: a mesh, a tint and the per-vertex vertical shade flag.
struct FPCGSkinnedPart
{
	/// @brief Index into the bone array the part is rigidly bound to.
	std::int32_t BoneIndex = 0;

	/// @brief The part's mesh, in its own local space around the origin.
	FPCGMeshData Mesh;

	/// @brief Multiplied into every vertex colour of this part.
	FVec4 ColorTint{ 1.0f, 1.0f, 1.0f, 1.0f };

	/// @brief Apply the reference rig's `0.74 + 0.26 * (N.y * 0.5 + 0.5)` up-facing brightening.
	bool bVerticalShade = true;
};

/// @brief A complete procedural rig: the resolved bone hierarchy plus one merged skinnable mesh.
struct FPCGRigData
{
	/// @brief The bones with `WorldBindPos` resolved from the hierarchy.
	std::vector<FPCGBoneDef> Bones;

	/// @brief Every part, translated to its bind pose, tinted, weight-painted and merged into one mesh.
	FPCGMeshData MergedMesh;
};

/// @brief The closed-form two-bone IK answer (angles in RADIANS, ready to drive bone rotations).
///
/// `HipRad` / `KneeRad` are rotations about the bones' LOCAL `X`, `AbductionRad` about the abduction
/// bone's local `Z`; feeding them back through the rig's forward kinematics reproduces the requested
/// target to float precision (the property the sandbox asserts to `1e-3`).
struct FPCGTwoBoneIKResult
{
	float AbductionRad = 0.0f;
	float HipRad = 0.0f;
	float KneeRad = 0.0f;

	/// @brief Requested reach / maximum reach: `< 1` inside the arc, `> 1` when the target was clamped.
	float ReachRatio = 0.0f;
};

/// @brief Vertex-colour weathering: low-frequency 3D value noise, edge wear and a height-based AO.
struct FPCGWeatheringDesc
{
	/// @brief The base linear RGBA the weathering multiplies (and the alpha the mesh keeps).
	FVec4 BaseTint{ 1.0f, 1.0f, 1.0f, 1.0f };

	/// @brief Overall strength of the noise mottling (`0` disables it; `1` is the authored look).
	float WeatheringStrength = 1.0f;

	/// @brief Brightens faces whose normal points away from `+Y` (a cheap exposed-edge wear).
	float EdgeWearStrength = 0.0f;

	/// @brief Darkens the bottom of the mesh and brightens its top (`0` disables it).
	float HeightAOStrength = 0.0f;

	/// @brief Deterministic noise seed: the same seed always yields the same colours.
	std::uint32_t Seed = 0;
};

/// @brief Which silhouette a fantasy arch's opening follows (a FROZEN `std::uint8_t` order).
///
/// The values are a frozen order for the same reason every other enum here is: a script binding packs
/// the ordinal into a number, so a new shape may only ever be APPENDED.
enum class EPCGArchType : std::uint8_t
{
	/// @brief One half circle of radius `Span / 2` centred on the springing line (a Roman arch).
	Semicircular = 0,

	/// @brief Two arcs struck from the springing line (an equilateral / pointed Gothic arch).
	PointedGothic = 1,
};

/// @brief The description of a procedural fantasy tree (ancient broadleaf, conifer or cherry).
///
/// The builder is a recursive branch grower: a Root-Flare trunk (a lobed ellipse that shrinks with
/// height), `BranchLevels` generations of gravity-bent and twisted child branches, and a volumetric
/// leaf-cluster canopy at the deepest tips. Everything is a pure function of `Seed` + the parameters
/// below, so the same description always yields the byte-identical mesh.
struct FPCGTreeDesc
{
	/// @brief Deterministic grow seed: the same seed always produces the same tree.
	std::uint32_t Seed = 1;

	/// @brief Overall trunk height in metres (the trunk, not the canopy, ends here).
	float Height = 7.0f;

	/// @brief Trunk radius just under the first branch, in metres.
	float TrunkRadius = 0.32f;

	/// @brief Extra radius at the very base as a FRACTION of `TrunkRadius` (`0.65` = 65% wider).
	float RootFlare = 0.65f;

	/// @brief How many lobed buttress roots the flare is split into (`>= 3`).
	std::uint32_t RootLobes = 5;

	/// @brief Rings along the trunk (more rings = a smoother bend; clamped to `[2, 64]`).
	std::uint32_t TrunkRings = 14;

	/// @brief Segments around every tube (clamped to `[3, 32]`).
	std::uint32_t RadialSegments = 10;

	/// @brief Recursive branch generations BELOW the trunk (`0` = a bare trunk, clamped to `[0, 4]`).
	std::uint32_t BranchLevels = 3;

	/// @brief Children spawned per branch (clamped to `[0, 6]`).
	std::uint32_t BranchesPerLevel = 4;

	/// @brief Child length as a fraction of its parent's (the classic `0.62` self-similarity).
	float BranchLengthScale = 0.62f;

	/// @brief Child base radius as a fraction of its parent's.
	float BranchRadiusScale = 0.56f;

	/// @brief Angle between a child branch and its parent, in degrees.
	float BranchAngleDeg = 42.0f;

	/// @brief How strongly a branch droops toward `-Y` as it grows (`0` = rigid, `1` = strongly bent).
	float GravityBend = 0.28f;

	/// @brief Bark twisting: radians of spiral applied from the base to the tip.
	float TwistStrength = 0.16f;

	/// @brief Radial bark displacement amplitude as a fraction of the radius (`0` = smooth).
	float BarkRoughness = 0.06f;

	/// @brief How many volumetric leaf clusters the canopy carries (`0` = a bare tree).
	std::uint32_t LeafClusters = 32;

	/// @brief Radius of ONE leaf cluster in metres (the canopy is these blobs, not flat cards).
	float LeafClusterRadius = 0.85f;

	/// @brief Fraction of the clusters that are actually emitted (`1` = full canopy).
	float LeafCoverage = 1.0f;

	/// @brief Horizontal crown spread as a fraction of `Height` (how far the tips lean outward).
	float CrownSpread = 0.55f;

	/// @brief `true` = bare branch tips are pushed UP as well as OUT (a cherry/broadleaf crown).
	bool bRoundedCrown = true;
};

/// @brief The description of a procedural rock body, cliff boulder or FLOATING ISLAND.
///
/// The base is a subdivided icosahedron (so the topology is closed and the winding is outward by
/// construction) displaced by multi-octave 3D value noise, then FACETED by a set of deterministic
/// half-space planes (the stylised "chiselled rock" look) and finally TERRACED into sediment strata.
/// `bFloatingIsland` adds the two signatures of the fantasy landmark: a flattened mossy mesa on top
/// and inverted conical rock spikes hanging from the underside.
struct FPCGRockDesc
{
	/// @brief Deterministic shape seed.
	std::uint32_t Seed = 1;

	/// @brief Mean radius in metres (the object fits roughly `2 * Radius` on `X` and `Z`).
	float Radius = 1.0f;

	/// @brief Vertical stretch: `1` = a round boulder, `0.4` = a flat slab, `2` = a standing stone.
	float HeightScale = 1.0f;

	/// @brief Icosahedron subdivisions (`0..3`; clamped, so the sphere stays closed and outward).
	std::uint32_t Subdivisions = 2;

	/// @brief Peak radial displacement as a fraction of `Radius`.
	float NoiseAmplitude = 0.22f;

	/// @brief Base frequency of the displacement noise (higher = more, smaller lumps).
	float NoiseFrequency = 2.2f;

	/// @brief Octave count of the displacement noise (clamped to `[1, 6]`).
	std::int32_t NoiseOctaves = 4;

	/// @brief Strength of the Voronoi facet clipping (`0` = a smooth blob, `1` = hard chiselled planes).
	float FacetStrength = 0.45f;

	/// @brief How many clipping planes the faceting uses (`0` disables the facet pass).
	std::uint32_t FacetPlanes = 14;

	/// @brief Number of sediment strata steps (`0` disables terracing).
	std::uint32_t TerraceSteps = 7;

	/// @brief Blend weight of the terraced radius against the smooth one.
	float TerraceStrength = 0.55f;

	/// @brief `true` = the fantasy floating island (flat mossy mesa + inverted hanging spikes).
	bool bFloatingIsland = false;

	/// @brief Height of the flat mesa as a fraction of `Radius` (only used when floating).
	float PlateauHeight = 0.42f;

	/// @brief How many rock spikes hang from the underside (only used when floating).
	std::uint32_t HangingSpikes = 5;

	/// @brief Length of the longest hanging spike as a fraction of `Radius`.
	float SpikeDepth = 1.35f;
};

/// @brief The description of a procedural fantasy stone arch (a ruin portal, a bridge arch, a gate).
///
/// The builder is fully parametric: two piers (plinth + shaft + capital, each a bevelled block),
/// then `VoussoirCount` wedge-shaped arch stones swept from the springing line along a semicircular
/// or pointed-Gothic intrados, with an emphasised, protruding KEYSTONE at the crown.
struct FPCGArchDesc
{
	/// @brief Deterministic weathering seed (bark-like mottling on every vertex colour).
	std::uint32_t Seed = 1;

	/// @brief Which intrados curve the opening follows.
	EPCGArchType ArchType = EPCGArchType::Semicircular;

	/// @brief Clear width of the opening (the intrados diameter), in metres.
	float Span = 3.0f;

	/// @brief Height of the springing line, i.e. where the arch curve starts, in metres.
	float SpringHeight = 2.4f;

	/// @brief Thickness of the arch through `Z` (the wall depth), in metres.
	float Depth = 0.7f;

	/// @brief Radial thickness of the arch ring (`extrados - intrados`), in metres.
	float RingThickness = 0.55f;

	/// @brief Number of wedge stones around the arch (clamped to `[3, 48]`).
	std::uint32_t VoussoirCount = 11;

	/// @brief The keystone's radial extent as a multiple of a normal voussoir's (`1.25` = proud).
	float KeystoneScale = 1.25f;

	/// @brief Width of each pier face-on, in metres.
	float PierWidth = 0.78f;

	/// @brief Height of the plinth under each pier (`0` disables it).
	float PlinthHeight = 0.45f;

	/// @brief Height of the capital on top of each pier (`0` disables it).
	float CapitalHeight = 0.32f;

	/// @brief Weathering chamfer on every block edge, in metres (`0` = a hard, sharp block).
	float BevelSize = 0.03f;

	/// @brief Strength of the per-vertex weathering mottling (`0` = pristine).
	float Weathering = 1.0f;
};

/// @brief The description of a procedural fantasy tower (a spire, a mill, a castle lookout).
///
/// The builder stacks, bottom to top: a stepped stone base, a hollow stone shaft whose wall carries
/// REAL recessed window openings (the reveals are modelled, so the niches are geometric, not a
/// texture), a corbelled overhang, a timber-framed upper storey, and a curved lathe roof whose tiles
/// are scalloped by a radial lobe modulation.
struct FPCGTowerDesc
{
	/// @brief Deterministic weathering / layout seed.
	std::uint32_t Seed = 1;

	/// @brief Radius of the stone shaft at its base, in metres.
	float BaseRadius = 2.2f;

	/// @brief Height of the stone shaft (from the top of the base to the corbel), in metres.
	float BodyHeight = 9.0f;

	/// @brief Wall thickness of the hollow shaft (the window reveals are this deep at minimum).
	float WallThickness = 0.45f;

	/// @brief Segments around the shaft (clamped to `[6, 48]`).
	std::uint32_t RadialSegments = 16;

	/// @brief Vertical window courses (clamped to `[0, 8]`).
	std::uint32_t WindowRows = 3;

	/// @brief Windows per course (clamped to `[0, 16]`; a course wraps the shaft evenly).
	std::uint32_t WindowsPerRow = 3;

	/// @brief How far a window is recessed past the wall face, in metres.
	float WindowRecessDepth = 0.28f;

	/// @brief Window width as a fraction of one wall cell (`0.1..0.9`).
	float WindowWidthFraction = 0.42f;

	/// @brief Window height as a fraction of one wall cell (`0.1..0.9`).
	float WindowHeightFraction = 0.55f;

	/// @brief Radial overhang of the corbelled timber storey, in metres.
	float CorbelOverhang = 0.38f;

	/// @brief Height of the timber-framed upper storey, in metres.
	float UpperHeight = 2.2f;

	/// @brief Height of the conical / curved lathe roof, in metres.
	float RoofHeight = 4.2f;

	/// @brief How many scallop lobes the roof carries around its circumference (`0` = a plain cone).
	std::uint32_t RoofTileLobes = 12;

	/// @brief Depth of the roof scallop as a fraction of the local roof radius.
	float RoofTileDepth = 0.07f;

	/// @brief Number of vertical buttresses around the shaft (`0` = none).
	std::uint32_t ButtressCount = 4;

	/// @brief How far a buttress stands proud of the wall, in metres.
	float ButtressDepth = 0.22f;

	/// @brief Weathering chamfer on every stone block edge, in metres.
	float BevelSize = 0.03f;

	/// @brief Strength of the per-vertex weathering mottling (`0` = pristine).
	float Weathering = 1.0f;
};

/// @brief The procedural-geometry mechanism: primitives in, plain SoA meshes out.
///
/// Every method is `const` because the service owns no mutable state at all -- it is a pure function
/// table behind a DLL boundary, so any number of threads may build meshes concurrently.
class IPCGGeomService
{
public:
	virtual ~IPCGGeomService() = default;

	// ── hard-surface primitives ───────────────────────────────────────────────────────────────

	/// @brief An axis-aligned box with exact face normals and world-scale UVs (24 verts, 12 tris).
	/// @param Width  Size along `X` (clamped to `> 0`).
	/// @param Height Size along `Y` (clamped to `> 0`).
	/// @param Depth  Size along `Z` (clamped to `> 0`).
	/// @param Pivot  `Center` puts the origin mid-height, `Bottom` puts it on the bottom face.
	virtual FPCGMeshData MakeBox(float Width, float Height, float Depth,
		EPCGPivotType Pivot = EPCGPivotType::Center) const = 0;

	/// @brief A rounded box: the same extents as `MakeBox`, every edge/corner replaced by an arc of
	///        `BevelRadius` with EXACT (spherified) normals and world-scale UVs.
	/// @note The bounding box is still exactly `Width x Height x Depth`, so a bevel never changes a
	///       layout; `BevelRadius <= 0` (or a huge one) falls back to / clamps toward `MakeBox`.
	virtual FPCGMeshData MakeBeveledBox(float Width, float Height, float Depth,
		float BevelRadius = 0.02f, EPCGPivotType Pivot = EPCGPivotType::Center) const = 0;

	/// @brief A (possibly tapered) cylinder / cone around the requested axis, optionally open-ended.
	/// @param RadiusTop    Radius at the `+Axis` end.
	/// @param RadiusBottom Radius at the `-Axis` end.
	/// @param Height       Length along `Axis`.
	/// @param RadialSegments Segments around the circumference (clamped to `>= 3`).
	/// @param bOpenEnded   Skip the two caps (a pipe / sleeve).
	/// @param Pivot        `Center` or `Bottom` along `Axis`.
	/// @param Axis         `X`, `Y` or `Z` (winding stays outward for every choice).
	virtual FPCGMeshData MakeCylinder(float RadiusTop, float RadiusBottom, float Height,
		std::uint32_t RadialSegments = 16, bool bOpenEnded = false,
		EPCGPivotType Pivot = EPCGPivotType::Center, EPCGAxisType Axis = EPCGAxisType::Y) const = 0;

	/// @brief A UV sphere around the origin (`WidthSegments` around, `HeightSegments` pole to pole).
	/// @note The polar rows collapse to one shared vertex, so no degenerate triangle is emitted.
	virtual FPCGMeshData MakeSphere(float Radius, std::uint32_t WidthSegments = 16,
		std::uint32_t HeightSegments = 12) const = 0;

	/// @brief A tube swept along a Catmull-Rom (cardinal) spline through `ControlPoints`.
	/// @param ControlPoints At least two points; `bClosed` makes the spline wrap into a loop.
	/// @param Radius        Tube radius (clamped to `> 0`).
	/// @param RadialSegments Segments around the circumference (clamped to `>= 3`).
	/// @param bClosed       Close the spline into a ring (a torus-like sweep, no caps).
	/// @param Tension       Cardinal tension: `0.5` is the classic Catmull-Rom, `0` is a polyline.
	/// @note The cross-section is carried by a rotation-minimizing (parallel transport) frame, so the
	///       tube never twists even through a 90-degree bend; UVs follow the arc length.
	virtual FPCGMeshData MakeTube(std::span<const FVec3> ControlPoints, float Radius,
		std::uint32_t RadialSegments = 8, bool bClosed = false, float Tension = 0.5f) const = 0;

	/// @brief A capsule-free support strut: the cylinder that spans `From` -> `To`.
	/// @note The primitive is oriented automatically (no Euler angle is ever computed by the caller),
	///       which is what a hard-surface kit uses for braces, piston rods and roll-cage bars.
	virtual FPCGMeshData MakeStrut(const FVec3& From, const FVec3& To, float Radius,
		std::uint32_t RadialSegments = 6, bool bCapped = true) const = 0;

	/// @brief A body of revolution: `Profile` (radius / height pairs) revolved around `+Y`.
	/// @param Profile          At least two points, ordered along the profile (either direction).
	/// @param RadialSegments   Segments around the circumference (clamped to `>= 3`).
	/// @param EdgeWearStrength When `> 0`, writes a vertex colour that brightens the hard profile
	///                         corners (the weathering hook a lathed barrel wants).
	/// @note Profile corners sharper than 30 degrees stay HARD (duplicated ring, per-face normal);
	///       smoother corners are shared and averaged, so a barrel is smooth and a bolt head is not.
	virtual FPCGMeshData MakeLathe(std::span<const FPCGLathePoint> Profile,
		std::uint32_t RadialSegments = 16, float EdgeWearStrength = 0.0f) const = 0;

	/// @brief An extruded 2D polygon with optional holes and a chamfered rim.
	///
	/// The triangulator is a self-contained ear-clipping implementation: every hole is first bridged
	/// into the outer loop (the standard earcut bridge: rightmost hole vertex, `+X` ray to the outer
	/// boundary, visibility-corrected splice), then the resulting weakly-simple polygon is ear-clipped.
	/// No third-party library is involved, and the hole interior is never covered by a triangle.
	virtual FPCGMeshData MakeExtrudedPolygon(const FPCGExtrudeDesc& Desc) const = 0;

	// ── transforms, attribute maths, weathering and batching ─────────────────────────────────

	/// @brief Applies `Transform` in place: positions by `M`, normals/tangents by the inverse
	///        transpose of `M` (so a non-uniform scale still yields correct unit normals).
	/// @note A mirrored transform (negative determinant) also flips the triangle winding and every
	///       tangent's handedness, so an outward face stays outward.
	virtual void TransformMesh(FPCGMeshData& Mesh, const FPCGTransform& Transform) const = 0;

	/// @brief Recomputes tangents from the UV gradient (Mikk-style orthogonal, unit, with handedness).
	/// @param bRecomputeNormals Also rebuild the normals as area-weighted smooth vertex normals.
	virtual void ComputeNormalsAndTangents(FPCGMeshData& Mesh,
		bool bRecomputeNormals = false) const = 0;

	/// @brief Bakes the `FPCGWeatheringDesc` into `Mesh.Colors` (allocating it when absent).
	/// @note Fully deterministic: the same mesh, seed and parameters always produce the same colours.
	virtual void ApplyVertexWeathering(FPCGMeshData& Mesh, const FPCGWeatheringDesc& Desc) const = 0;

	/// @brief Concatenates meshes into one, remapping every index and padding optional attributes.
	/// @note If ANY input carries `Colors` / `BoneIndices` / `BoneWeights`, the result carries them for
	///       every vertex (the missing ones are filled with the neutral value), so the merged mesh is
	///       always uploadable without a second pass.
	virtual FPCGMeshData MergeMeshes(std::span<const FPCGMeshData> Meshes) const = 0;

	/// @brief Deterministic, smooth (quintic-faded) 3D value noise in `[-1, 1]`.
	/// @note Shared with the upper layers on purpose: props, terrain decals and shader-side parameters
	///       all sample the SAME function, so a baked vertex colour and a runtime effect agree.
	virtual float SampleValueNoise3D(const FVec3& P) const noexcept = 0;

	// ── bone rigs, analytic 2-bone IK and GPU skin matrices ──────────────────────────────────

	/// @brief Resolves `WorldBindPos`, binds every part to its bone and merges the rig into one mesh.
	///
	/// The bind pose is a pure translation hierarchy (a bone's bind pose is its world bind position),
	/// which is why `ComputeSkinMatrices(..., zero rotations, ...)` must return identity matrices.
	/// A part whose `BoneIndex` is out of range is skipped rather than trusted.
	virtual FPCGRigData BuildSkinnedRig(std::span<const FPCGBoneDef> Bones,
		std::span<const FPCGSkinnedPart> Parts) const = 0;

	/// @brief The closed-form two-bone IK a quadruped leg needs, in ONE call and with no iteration.
	///
	/// Solves the abduction (the plane that contains the hip), then the cosine-rule triangle for the
	/// hip and knee. Clamping keeps it total: a target beyond `UpperLen + LowerLen` is pulled back to
	/// `0.995 * (UpperLen + LowerLen)` (and `ReachRatio > 1` reports it), a target inside the dead zone
	/// is pushed out to `|UpperLen - LowerLen| + 0.03`, and a target exactly on the hip axis is handled
	/// by the `max(..., 1e-6)` guard instead of producing a NaN.
	/// @param LocalX  Target `X` in the abduction bone's parent space, relative to the bone origin.
	/// @param LocalY  Target `Y` in the abduction bone's parent space, relative to the bone origin.
	/// @param LocalZ  Target `Z` in the abduction bone's parent space, relative to the bone origin.
	/// @param SideSign `+1` / `-1`: which way the thigh is offset from the abduction bone.
	/// @param HipOffset Lateral distance from the abduction bone to the thigh (always `>= 0`).
	/// @param UpperLen Length of the upper (thigh) bone (`> 0`).
	/// @param LowerLen Length of the lower (shin) bone (`> 0`).
	virtual FPCGTwoBoneIKResult SolveTwoBoneIK(float LocalX, float LocalY, float LocalZ,
		float SideSign, float HipOffset, float UpperLen, float LowerLen) const noexcept = 0;

	/// @brief Builds the `WorldPose * InverseBindPose` matrix table a GPU skinning SSBO uploads.
	/// @param Bones                 The rig (its `WorldBindPos` is the bind pose, `ParentIndex` the order).
	/// @param LocalRotationsEuler   Per-bone local Euler rotation (radians); shorter arrays mean zero.
	/// @param OutSkinMatrices       Filled with exactly one matrix per bone, in bone order.
	/// @note Bones are visited in array order, so a child must come after its parent (which is exactly
	///       how `BuildSkinnedRig` returns them); a forward parent reference is treated as a root.
	virtual void ComputeSkinMatrices(std::span<const FPCGBoneDef> Bones,
		std::span<const FVec3> LocalRotationsEuler,
		std::vector<FMat4>& OutSkinMatrices) const = 0;

	// ── natural / fantasy-world generators (M4-A; appended, never re-ordered) ────────────────
	//
	// These four slots are APPENDED to the end of the vtable on purpose: an existing consumer that was
	// built against the previous header keeps every slot it knows about, because nothing above moved.
	// All four are pure CPU, fully deterministic (same `Seed` => byte-identical mesh) and always return a
	// `Mesh.IsValid()` SoA with unit normals, unit orthogonal tangents and world-scale UV0.

	/// @brief A recursive-branch fantasy tree: Root-Flare trunk, gravity-bent branches, leaf canopy.
	///
	/// The bark tubes are swept along a Catmull-Rom-smoothed spine with a rotation-minimizing frame (so
	/// the bark never twists), and the canopy is a set of volumetric leaf clusters rather than cards.
	/// @note `Mesh.Colors` (always present) carries the wind / lighting channels a foliage shader wants:
	///       - `R` = primary-branch sway weight (grows with the distance from the trunk axis),
	///       - `G` = per-cluster leaf-tip flutter phase (deterministic, one value per cluster),
	///       - `B` = canopy ambient occlusion (dark deep inside the crown, bright at its rim),
	///       - `A` = `0` for bark, `1` for the leaf canopy (the material split a two-draw tree uses).
	virtual FPCGMeshData MakeTree(const FPCGTreeDesc& Desc) const = 0;

	/// @brief A noise-displaced, faceted, terraced rock body -- optionally a floating island.
	///
	/// @note `Mesh.Colors` carries `R` = top moss / grass coverage weight (up-facing surfaces), `B` =
	///       crack ambient occlusion (the Voronoi crease depth) and `A` = `1`.
	virtual FPCGMeshData MakeRock(const FPCGRockDesc& Desc) const = 0;

	/// @brief A parametric stone arch: piers, wedge voussoirs, a proud keystone and a weathered chamfer.
	virtual FPCGMeshData MakeFantasyArch(const FPCGArchDesc& Desc) const = 0;

	/// @brief A parametric fantasy tower: stepped base, hollow shaft with real window niches, a
	///        corbelled timber storey and a curved lathe roof with scalloped tiles.
	virtual FPCGMeshData MakeFantasyTower(const FPCGTowerDesc& Desc) const = 0;
};

/// @brief Anonymous cross-DLL lookup of the procedural geometry service (`nullptr` when absent).
[[nodiscard]] inline IPCGGeomService* GetPCGGeomService() noexcept
{
	return GetService<IPCGGeomService>();
}

static_assert(std::is_trivially_copyable_v<FPCGTransform> && std::is_trivially_copyable_v<FPCGLathePoint>
		&& std::is_trivially_copyable_v<FPCGTwoBoneIKResult> && std::is_trivially_copyable_v<FPCGWeatheringDesc>,
	"Every PCG value that crosses the DLL boundary must stay trivially copyable");

static_assert(std::is_trivially_copyable_v<FPCGTreeDesc> && std::is_trivially_copyable_v<FPCGRockDesc>
		&& std::is_trivially_copyable_v<FPCGArchDesc> && std::is_trivially_copyable_v<FPCGTowerDesc>,
	"The M4-A nature / fantasy descriptors cross the same DLL boundary, so they must stay plain values "
	"(a caller may memcpy one into its own job description)");

static_assert(std::is_trivially_copyable_v<EPCGArchType>,
	"EPCGArchType is packed into a script number as its ordinal, so it must stay a plain uint8 enum");

static_assert(!std::is_polymorphic_v<FPCGMeshData> && std::is_default_constructible_v<FPCGMeshData>,
	"FPCGMeshData must stay a vtable-free, default-constructible SoA value (a project memcpys the arrays "
	"straight into its own upload descriptor; no virtual function may ever appear in this ABI)");

} // namespace Maho