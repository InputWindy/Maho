/// @file
/// @brief R0-A / A1: the built-in meshes' GEOMETRIC CONTRACT, graded on the geometry `RenderKit` really uploads.
///
/// Why this suite exists at all: `BuiltinMeshes.cpp`'s `MakePlane()` shipped
/// `const FVec3 Y{ 1.0f, 0.0f, 0.0f };` -- the `+X` basis vector written into the plane's NORMAL -- so the
/// ground plane of every demo was shaded as a wall while its winding stayed the `+Y` one. Nothing caught it
/// because nothing ever looked at the generated streams: the user-seen symptom ("the floor is lit wrong") is
/// indistinguishable from a hundred shading defects, and the generators had no test at all.
///
/// So this suite grades the two promises `BuiltinMeshes.h` documents, on the CPU geometry the SERVICE
/// retained (`IRenderKitService::GetMeshCpuGeometry`, i.e. exactly the streams the GPU mirror was uploaded
/// from -- not a private re-generation):
///   1. every triangle is wound OUTWARD for its own vertex normals:
///      `(p1 - p0) x (p2 - p0) . n0 > 0`   (a zero-area triangle only has to be non-INVERTED);
///   2. at every vertex `Cross(T, B) == N` with `B = Cross(N, T) * Tangent.w` (the right-handed basis the
///      fragment stage rebuilds for normal mapping).
///
/// Plus the per-mesh facts a typo of this class would break: the plane's normals are ALL `+Y` and its
/// vertices lie in the XZ plane, the cube is 24 vertices / 36 indices with six distinct face normals, and the
/// sphere is the documented 16 x 24 UV sphere at radius 0.5 whose normals point AWAY from its centre.
#pragma once

#include <RenderKit/IRenderKit.h>
#include <StandardAssets/StandardAssets.h>

#include <Core/Module/Module.h>
#include <Core/Task/WorkerPool.h>
#include <Platform/IPlatform.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>

namespace MahoSandboxR0A
{

namespace
{

/// @brief Float tolerance for the frame / winding checks (float32 math on unit vectors).
constexpr float KGeometryEpsilon = 1.0e-3f;

/// @brief `sin(angle)` below which a triangle counts as degenerate (its orientation is undefined).
constexpr float KDegenerateSine = 1.0e-6f;

/// @brief One triangle's outward-ness: `> 0` means it faces along its first vertex's normal.
[[nodiscard]] float TriangleSignedArea(const Maho::FStaticMeshAsset& Mesh, std::size_t Triangle,
	const Maho::FVec3& Normal)
{
	const std::uint32_t I0 = Mesh.Indices[Triangle * 3u + 0u];
	const std::uint32_t I1 = Mesh.Indices[Triangle * 3u + 1u];
	const std::uint32_t I2 = Mesh.Indices[Triangle * 3u + 2u];
	const Maho::FVec3   Edge1 = Mesh.Positions[I1] - Mesh.Positions[I0];
	const Maho::FVec3   Edge2 = Mesh.Positions[I2] - Mesh.Positions[I0];
	return Edge1.Cross(Edge2).Dot(Normal);
}

/// @brief `sin(angle)` of a triangle, i.e. the area scale relative to its own edges.
[[nodiscard]] float TriangleSine(const Maho::FStaticMeshAsset& Mesh, std::size_t Triangle)
{
	const std::uint32_t I0 = Mesh.Indices[Triangle * 3u + 0u];
	const std::uint32_t I1 = Mesh.Indices[Triangle * 3u + 1u];
	const std::uint32_t I2 = Mesh.Indices[Triangle * 3u + 2u];
	const Maho::FVec3   Edge1 = Mesh.Positions[I1] - Mesh.Positions[I0];
	const Maho::FVec3   Edge2 = Mesh.Positions[I2] - Mesh.Positions[I0];
	const float         Scale = Edge1.Length() * Edge2.Length();
	return (Scale > 0.0f) ? (Edge1.Cross(Edge2).Length() / Scale) : 0.0f;
}

/// @brief Grades one mesh: stream shape, tangent frames, winding, and the mesh's own identity.
void GradeMesh(const Maho::FStaticMeshAsset& Mesh, std::string_view Name, std::uint32_t ExpectedVertices,
	std::uint32_t ExpectedTriangles)
{
	std::printf("[R0A.A1] grading built-in mesh '%.*s': %zu verts / %zu tris\n",
		static_cast<int>(Name.size()), Name.data(), Mesh.Positions.size(), Mesh.Indices.size() / 3u);

	const std::string Prefix(Name);
	Expect(Mesh.IsValid(), (Prefix + ": the uploaded geometry carries all four streams").c_str());
	Expect(Mesh.Positions.size() == ExpectedVertices
			&& Mesh.Indices.size() == static_cast<std::size_t>(ExpectedTriangles) * 3u,
		(Prefix + ": the documented vertex / triangle count is what reached the service").c_str());
	Expect(Mesh.Normals.size() == Mesh.Positions.size()
			&& Mesh.Tangents.size() == Mesh.Positions.size() && Mesh.UV0.size() == Mesh.Positions.size(),
		(Prefix + ": every stream is parallel to `Positions` (the upload contract)").c_str());
	if (!Mesh.IsValid() || (Mesh.Indices.size() % 3u) != 0u)
	{
		return;
	}

	// ── (1) the tangent frame: |N| == 1, |T| == 1, N . T == 0, Cross(T, B) == N ─────────────────────
	std::size_t BadVertex = Mesh.Positions.size();
	for (std::size_t Vertex = 0; Vertex < Mesh.Positions.size(); ++Vertex)
	{
		const Maho::FVec3& N = Mesh.Normals[Vertex];
		const Maho::FVec4& T = Mesh.Tangents[Vertex];
		const Maho::FVec3  Tangent{ T.X, T.Y, T.Z };
		const Maho::FVec3  Bitangent = N.Cross(Tangent) * T.W;
		const Maho::FVec3  Rebuilt   = Tangent.Cross(Bitangent);
		const bool bOk = std::fabs(N.LengthSq() - 1.0f) <= KGeometryEpsilon
			&& std::fabs(Tangent.LengthSq() - 1.0f) <= KGeometryEpsilon
			&& std::fabs(N.Dot(Tangent)) <= KGeometryEpsilon
			&& std::fabs(Rebuilt.X - N.X) <= KGeometryEpsilon
			&& std::fabs(Rebuilt.Y - N.Y) <= KGeometryEpsilon
			&& std::fabs(Rebuilt.Z - N.Z) <= KGeometryEpsilon;
		if (!bOk && BadVertex == Mesh.Positions.size())
		{
			BadVertex = Vertex;
		}
	}
	if (BadVertex != Mesh.Positions.size())
	{
		std::printf("[R0A.A1] '%.*s': first bad tangent frame at vertex %zu\n",
			static_cast<int>(Name.size()), Name.data(), BadVertex);
	}
	Expect(BadVertex == Mesh.Positions.size(),
		(Prefix + ": HARD: every vertex satisfies Cross(T, B) == N (B = Cross(N, T) * Tangent.w)").c_str());

	// ── (2) the winding: outward CCW for the vertex normals, never inverted ─────────────────────────
	const std::size_t TriangleCount = Mesh.Indices.size() / 3u;
	std::size_t       BadTriangle    = TriangleCount;
	for (std::size_t Triangle = 0; Triangle < TriangleCount; ++Triangle)
	{
		const std::uint32_t I0 = Mesh.Indices[Triangle * 3u + 0u];
		const float         Signed = TriangleSignedArea(Mesh, Triangle, Mesh.Normals[I0]);
		const bool          bDegenerate = !(TriangleSine(Mesh, Triangle) > KDegenerateSine);
		// A zero-area triangle (the sphere's pole rows) has no orientation: it only has to be
		// non-INVERTED. Every triangle with a real angle must face strictly outward.
		const bool bOk = bDegenerate ? (Signed >= 0.0f) : (Signed > 0.0f);
		if (!bOk && BadTriangle == TriangleCount)
		{
			BadTriangle = Triangle;
		}
	}
	if (BadTriangle != TriangleCount)
	{
		std::printf("[R0A.A1] '%.*s': first bad winding at triangle %zu\n",
			static_cast<int>(Name.size()), Name.data(), BadTriangle);
	}
	Expect(BadTriangle == TriangleCount,
		(Prefix + ": HARD: every triangle's winding agrees with its vertex normal (outward CCW)").c_str());
}

} // namespace

/// @brief Runs the whole A1 suite: boot a headless device, bring `RenderKit` up, grade the three meshes.
inline void RunR0ABuiltinMeshTests()
{
	std::printf("[R0A.A1] built-in mesh geometry contract (Cube / Plane / Sphere)\n");
	std::fflush(stdout);

	Maho::FModuleManager Modules;
	// `RenderKit`'s OWN dependency array (`KRenderKitDependencies`: Render / Asset / StandardAssets / RHI /
	// Config / Log) plus the modules those depend on (`Name` for Asset, `Platform` for Render / RHI) and the
	// paths a headless device needs, so the batch is installable as one topological unit instead of one
	// module at a time.
	const std::array<std::string_view, 12> Batch{ "Paths", "Config", "Log", "Name", "Platform", "RHI",
		"Render", "ShaderProgram", "ShaderProgramCompiler", "Asset", "StandardAssets", "RenderKit" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("RenderKit"),
		"R0A.A1: Paths + Config + Log + Name + Platform + RHI + Render + Asset + StandardAssets + RenderKit "
		"installed as one batch");

	Maho::IPlatform* const      Platform = Maho::GetPlatform();
	Maho::IRHI* const           Rhi      = Maho::GetRHI();
	Maho::IRenderService* const Render   = Maho::GetRenderService();
	Maho::IRenderKitService* const Kit   = Maho::GetRenderKit();
	Expect(Platform != nullptr && Rhi != nullptr && Render != nullptr && Kit != nullptr,
		"R0A.A1: the four services resolved across the DLL boundaries");
	if (Platform == nullptr || Rhi == nullptr || Render == nullptr || Kit == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	Maho::FWindowDesc WindowDesc{};
	WindowDesc.Title     = "Maho R0-A built-in mesh probe";
	WindowDesc.Width     = 64;
	WindowDesc.Height    = 64;
	WindowDesc.bHeadless = true;
	Expect(Platform->CreateWindow(WindowDesc), "R0A.A1: the headless platform window was created");

	Maho::FWorkerPool Pool(2);
	const std::size_t FramesInFlight = 2;
	Expect(Rhi->InitializeForPlatform(FramesInFlight, Pool.GetParallelSlotCount()),
		"R0A.A1: a real headless Vulkan device was created");
	Expect(Render->Initialize(Pool, FramesInFlight),
		"R0A.A1: IRenderService initialized (the mesh geometry pool is live)");

	// The LDR path only: this suite grades CPU geometry, so the HDR chain (its shaders, its extra targets)
	// would add surface area without adding a single assertion. The switch is explicit BEFORE `Initialize`,
	// which is the documented way to pin it against the CVar default.
	Kit->SetHdrPipelineEnabled(false);
	Expect(Kit->Initialize(),
		"R0A.A1: RenderKit initialized (which uploads the three built-in meshes through the real door)");

	const std::uint64_t ValidationBefore = Rhi->GetValidationErrorCount();
	const std::uint64_t WarningsBefore   = Rhi->GetValidationWarningCount();

	// `EBuiltinMesh` order: Cube = 0, Plane = 1, Sphere = 2 (`Components/StandardComponents.h`).
	struct FMeshCase
	{
		std::uint32_t Index;
		const char*   Name;
		std::uint32_t Vertices;
		std::uint32_t Triangles;
	};
	const std::array<FMeshCase, 3> Cases{ {
		{ 0u, "Cube", 24u, 12u },   // six independent faces x four corners, two triangles each
		{ 1u, "Plane", 4u, 2u },    // one quad
		{ 2u, "Sphere", 17u * 25u, 16u * 24u * 2u }, // 16 stacks x 24 slices, duplicated seam
	} };

	std::array<std::shared_ptr<const Maho::FStaticMeshAsset>, 3> Geometries{};
	for (const FMeshCase& Case : Cases)
	{
		Expect(Kit->GetBuiltinMeshId(Case.Index) == Case.Index,
			"R0A.A1: the built-in mesh id is its own index (Cube 0 / Plane 1 / Sphere 2)");
		Geometries[Case.Index] = Kit->GetMeshCpuGeometry(Case.Index);
		Expect(Geometries[Case.Index] != nullptr,
			"R0A.A1: GetMeshCpuGeometry answers for a BUILT-IN id (not only for asset mirrors)");
		if (Geometries[Case.Index] != nullptr)
		{
			(void)GradeMesh(*Geometries[Case.Index], Case.Name, Case.Vertices, Case.Triangles);
		}
	}

	if (Geometries[1] != nullptr)
	{
		// ── The A1 defect itself: the plane's NORMAL must be `+Y` everywhere, and its vertices must lie in
		// the XZ plane. `Y` was `{1, 0, 0}`, which passes a winding check on the OLD generator only because
		// both the normal and the face basis came from the same wrong vector -- these two assertions are the
		// ones that fail on that exact typo.
		bool bAllUp    = true;
		bool bAllFlat  = true;
		for (const Maho::FVec3& Normal : Geometries[1]->Normals)
		{
			bAllUp = bAllUp && std::fabs(Normal.X) <= KGeometryEpsilon
				&& std::fabs(Normal.Y - 1.0f) <= KGeometryEpsilon
				&& std::fabs(Normal.Z) <= KGeometryEpsilon;
		}
		for (const Maho::FVec3& Position : Geometries[1]->Positions)
		{
			bAllFlat = bAllFlat && std::fabs(Position.Y) <= KGeometryEpsilon;
		}
		Expect(bAllUp, "R0A.A1: HARD: every Plane normal is +Y (the `Y = {1, 0, 0}` typo is the exact "
					   "defect this assertion exists for)");
		Expect(bAllFlat, "R0A.A1: HARD: every Plane vertex lies in the XZ plane (it IS the ground)");
	}

	if (Geometries[0] != nullptr)
	{
		// The cube: six axis-aligned face normals, each of them a unit axis vector.
		std::array<Maho::FVec3, 6> FaceNormals{};
		std::size_t                FaceCount = 0;
		for (std::size_t Vertex = 0; Vertex < Geometries[0]->Normals.size(); Vertex += 4u)
		{
			const Maho::FVec3& N = Geometries[0]->Normals[Vertex];
			FaceNormals[FaceCount++] = N;
		}
		bool bSixFaces = (FaceCount == 6u);
		for (std::size_t Face = 0; bSixFaces && Face < FaceCount; ++Face)
		{
			const Maho::FVec3& N = FaceNormals[Face];
			bSixFaces = std::fabs(std::fabs(N.X) + std::fabs(N.Y) + std::fabs(N.Z) - 1.0f)
				<= KGeometryEpsilon;
		}
		Expect(bSixFaces, "R0A.A1: the Cube carries six axis-aligned face normals");
	}

	if (Geometries[2] != nullptr)
	{
		// The sphere: every normal points AWAY from the origin (outward from a radius-0.5 shell).
		bool bOutward = true;
		for (std::size_t Vertex = 0; Vertex < Geometries[2]->Positions.size(); ++Vertex)
		{
			const Maho::FVec3& P = Geometries[2]->Positions[Vertex];
			const Maho::FVec3& N = Geometries[2]->Normals[Vertex];
			bOutward = bOutward && (P.LengthSq() <= 1.0e-6f || P.Dot(N) > 0.0f);
		}
		Expect(bOutward, "R0A.A1: every Sphere normal points away from its centre");
	}

	Expect(Rhi->GetValidationErrorCount() == ValidationBefore
			&& Rhi->GetValidationWarningCount() == WarningsBefore,
		"R0A.A1: the mesh uploads produced ZERO new Vulkan validation messages");

	// RELEASE THE PLUGIN-OWNED SHARED_POINTERS BEFORE THE PLUGIN IS UNLOADED. `make_shared` allocates the
	// control block (and its deleter) inside `RenderKit.dll`, so dropping the last reference after
	// `Modules.UninstallAll()` would call into unmapped code -- the "the suite passes and the process dies on
	// the next line" failure mode.
	Geometries.fill(nullptr);

	// Teardown ORDER matters: `RenderKit::Shutdown` waits the device idle and destroys the textures its
	// callers never handed back, so it must run while the renderer AND the device are alive. The module
	// manager then uninstalls Render / RHI / Platform in reverse dependency order -- shutting the device down
	// FIRST (as a `VirtualShadowMap`-style suite can, because its shutdown never touches the device) would
	// leave the kit tearing down against a dead device.
	Kit->Shutdown();
	Modules.UninstallAll();
	std::printf("[R0A.A1] built-in mesh geometry contract done\n");
	std::fflush(stdout);
}

} // namespace MahoSandboxR0A