/// @file
/// @brief The procedural 《几猫》 harbour: berth 04 of the Jimao container terminal.
///
/// Everything in this file is generated at run time from `PCGGeom` primitives, `PCGMaterial` presets,
/// `PCGTex2D` ground / stencil maps and `Physics` boxes. There is not one imported model, texture or
/// material file anywhere: the whole level is code.
///
/// Layout (world metres, `+Y` up, the player spawns at the south apron looking `-Z`):
///
///     z = -32  ┌──────────────────────────── north fence ────────────────────────────┐
///              │  relay B  ●                    container maze                       │
///              │        ┌──────────────┐                                             │
///              │        │  transit shed │   (interior volume, rain-culled)            │
///     z = -14  │        └──────────────┘                    ● relay C               │
///              │                        ┌──── gantry crane ────┐                    │
///     z =  +8  │  ● relay A             │                      │                    │
///              │        ══════════ quay parapet ═══════════════╪═══ jetty ═══       │
///     z = +23  │~~~~~~~~~~~~~~~~~~~~~~~~ water ~~~~~~~~~~~~~~~~~~~~~~~~~~ boat ~~~~ │
///              └──────────────────────── cargo ship (moored, z = 34) ───────────────┘
///        x = -38                                                              x = +30
#include "JimaoWorldInternal.h"

#include <Log/ILog.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace Maho::Jimao
{

namespace
{

/// @brief The extraction boat's mooring (it bobs on the water south-east of the jetty).
constexpr FVec3 kBoatHome{ 26.5f, -0.05f, 31.5f };

/// @brief The cargo ship's hull centre (moored along the quay, `+Z` of the water).
constexpr FVec3 kShipHome{ 6.0f, -0.55f, 40.0f };

/// @brief The gantry crane's footprint: two portal legs on the quay and a boom over the water.
constexpr float kCraneNearZ = 20.4f;
constexpr float kCraneFarZ  = 10.2f;
constexpr float kCraneLegX0 = 4.2f;
constexpr float kCraneLegX1 = 16.8f;
constexpr float kCraneHeight = 21.0f;

/// @brief Where the three relays stand (also read by `JimaoMissionHud.cpp`).
constexpr FVec3 KRelayPositions[3] = {
	{ -27.4f, 0.0f, 6.4f },  // A: the west apron
	{ -2.4f, 0.0f, -26.4f }, // B: the far end of the container aisle
	{ 20.6f, 0.0f, -7.2f },  // C: beside the crane's portal
};
constexpr float KRelayYaws[3] = { 0.7f, -0.4f, 2.2f };

/// @brief Applies a translation (and optional yaw) to a freshly built mesh.
void Translate(FPCGMeshData& Mesh, const FVec3& Offset)
{
	for (FVec3& Position : Mesh.Positions)
	{
		Position += Offset;
	}
}

/// @brief How a merged composite part is transformed before it is merged.
struct FPartSpec
{
	FPCGMeshData Mesh;
	FVec3        Offset{};
	FVec3        Euler{};
	FVec3        Scale{ 1.0f, 1.0f, 1.0f };
};

/// @brief Merges a set of transformed primitives into one drawable mesh.
FPCGMeshData Compose(IPCGGeomService& Geom, std::vector<FPartSpec>& Parts)
{
	std::vector<FPCGMeshData> Meshes;
	Meshes.reserve(Parts.size());
	for (FPartSpec& Part : Parts)
	{
		FPCGTransform Transform{};
		Transform.Position    = Part.Offset;
		Transform.RotationEuler = Part.Euler;
		Transform.Scale       = Part.Scale;
		Geom.TransformMesh(Part.Mesh, Transform);
		Meshes.push_back(std::move(Part.Mesh));
	}
	return Geom.MergeMeshes(Meshes);
}

/// @brief A box part with the given centre and extents.
FPartSpec BoxPart(IPCGGeomService& Geom, const FVec3& Centre, const FVec3& Extents, float Bevel = 0.02f)
{
	FPartSpec Part{};
	Part.Mesh   = Geom.MakeBeveledBox(Extents.X, Extents.Y, Extents.Z, Bevel, EPCGPivotType::Center);
	Part.Offset = Centre;
	return Part;
}

/// @brief A cylinder part spanning `From` -> `To` (via the engine's own strut primitive).
FPartSpec StrutPart(IPCGGeomService& Geom, const FVec3& From, const FVec3& To, float Radius,
	std::uint32_t Segments = 8)
{
	FPartSpec Part{};
	Part.Mesh = Geom.MakeStrut(From, To, Radius, Segments, true);
	return Part;
}

/// @brief The 26 authored puddles of berth 04 (the reference scene's wet-apron table).
constexpr FPCGPuddleDesc KPuddles[26] = {
	{ -6.0f, 8.0f, 7.0f, 5.0f, 0.28f },
	{ 10.0f, 4.0f, 5.0f, 3.5f, 0.22f },
	{ -22.0f, 2.0f, 6.0f, 4.0f, 0.18f },
	{ 18.0f, 14.0f, 8.0f, 5.0f, 0.24f },
	{ -12.0f, -4.0f, 4.5f, 3.0f, 0.20f },
	{ 2.0f, -6.0f, 6.0f, 6.0f, 0.26f },
	{ -30.0f, -8.0f, 5.0f, 4.0f, 0.19f },
	{ 24.0f, -2.0f, 4.0f, 3.2f, 0.21f },
	{ -16.0f, 12.0f, 9.0f, 3.0f, 0.16f },
	{ 8.0f, -16.0f, 7.0f, 4.5f, 0.23f },
	{ -4.0f, -20.0f, 5.5f, 5.0f, 0.25f },
	{ 20.0f, -18.0f, 6.0f, 3.6f, 0.20f },
	{ -26.0f, 16.0f, 4.0f, 3.0f, 0.17f },
	{ 14.0f, 18.0f, 5.0f, 3.0f, 0.22f },
	{ -34.0f, -2.0f, 3.5f, 4.5f, 0.18f },
	{ 6.0f, 10.0f, 3.0f, 2.4f, 0.15f },
	{ -10.0f, 16.0f, 4.0f, 2.6f, 0.19f },
	{ 26.0f, 6.0f, 3.6f, 3.6f, 0.23f },
	{ 0.0f, 0.0f, 3.2f, 3.2f, 0.21f },
	{ -20.0f, -22.0f, 4.5f, 3.0f, 0.18f },
	{ 16.0f, -26.0f, 4.0f, 4.0f, 0.20f },
	{ -8.0f, 20.0f, 5.0f, 2.5f, 0.24f },
	{ 22.0f, 20.0f, 4.0f, 2.2f, 0.26f },
	{ -30.0f, 10.0f, 3.0f, 3.0f, 0.16f },
	{ 12.0f, -8.0f, 3.4f, 2.8f, 0.18f },
	{ -14.0f, -12.0f, 3.8f, 3.4f, 0.20f },
};

} // namespace

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Meshes
// ══════════════════════════════════════════════════════════════════════════════════════════════

bool FJimaoWorldModule::BuildHarbour()
{
	if (Geom == nullptr || Jimao == nullptr || Material == nullptr || Tex2D == nullptr)
	{
		return false;
	}

	// ══════════════════════════════════════════════════════════════════════════════════════
	// 1) Materials. Every one is registered here (before the frame loop), so the single
	//    `PrebakeRegisteredMaterials()` in `Initialize` guarantees a live texture triple.
	// ══════════════════════════════════════════════════════════════════════════════════════
	Materials.Concrete      = RegisterMaterial("concrete", 0.35f, 0.35f, true, false);
	Materials.ConcreteDirty = RegisterMaterial("concrete_dirty", 0.35f, 0.35f, true, false);
	Materials.PaintRed      = RegisterMaterial("paint_red", 1.0f, 1.0f, false, false);
	Materials.PaintBlue     = RegisterMaterial("paint_blue", 1.0f, 1.0f, false, false);
	Materials.PaintTeal     = RegisterMaterial("paint_teal", 1.0f, 1.0f, false, false);
	Materials.PaintYellow   = RegisterMaterial("paint_yellow", 1.0f, 1.0f, false, false);
	Materials.PaintOrange   = RegisterMaterial("paint_orange", 1.0f, 1.0f, false, false);
	Materials.PaintWhite    = RegisterMaterial("paint_white", 1.0f, 1.0f, false, false);
	Materials.SteelGalv     = RegisterMaterial("steel_galv", 1.5f, 1.5f, true, false);
	Materials.SteelDark     = RegisterMaterial("steel_dark", 1.2f, 1.2f, true, false);
	Materials.SteelRust     = RegisterMaterial("steel_rust", 1.2f, 1.2f, true, false);
	Materials.DiamondPlate  = RegisterMaterial("diamond_plate", 1.5f, 1.5f, true, false);
	Materials.Corrugated    = RegisterMaterial("corrugated_roof", 1.0f, 1.0f, true, false);
	Materials.Chainlink     = RegisterMaterial("chainlink", 1.0f, 1.0f, false, false);
	Materials.Hazard        = RegisterMaterial("hazard_stripes", 1.0f, 1.0f, false, true);
	Materials.Gunmetal      = RegisterMaterial("gunmetal", 3.0f, 3.0f, false, false);
	Materials.PolymerBlack  = RegisterMaterial("polymer_black", 2.0f, 2.0f, false, false);
	Materials.PolymerTan    = RegisterMaterial("polymer_tan", 2.0f, 2.0f, false, false);
	Materials.Rubber        = RegisterMaterial("rubber", 2.0f, 2.0f, false, false);
	Materials.Carbon        = RegisterMaterial("carbon", 2.0f, 2.0f, false, false);
	Materials.GloveFabric   = RegisterMaterial("glove_fabric", 4.0f, 4.0f, false, false);
	Materials.ArmorWhite    = RegisterMaterial("armor_white", 2.0f, 2.0f, false, false);
	Materials.ArmorOrange   = RegisterMaterial("armor_orange", 2.0f, 2.0f, false, false);
	Materials.WoodPallet    = RegisterMaterial("wood_pallet", 2.0f, 2.0f, false, false);
	Materials.WoodDark      = RegisterMaterial("wood_dark", 2.0f, 2.0f, false, false);
	Materials.PlasticBlue   = RegisterMaterial("plastic_blue", 2.0f, 2.0f, false, false);
	Materials.PlasticRed    = RegisterMaterial("plastic_red", 2.0f, 2.0f, false, false);
	Materials.PlasticGrey   = RegisterMaterial("plastic_grey", 2.0f, 2.0f, false, false);
	Materials.Tarp          = RegisterMaterial("tarp", 1.0f, 1.0f, true, false);
	Materials.Tire          = RegisterMaterial("tire", 2.0f, 2.0f, false, false);
	Materials.GlassDirty    = RegisterMaterial("glass_dirty", 2.0f, 2.0f, false, false);
	Materials.HullPaint     = RegisterMaterial("hull_paint", 2.0f, 2.0f, true, false);
	Materials.HullRed       = RegisterMaterial("hull_red", 2.0f, 2.0f, true, false);
	Materials.WaterDark     = RegisterMaterial("water_dark", 1.0f, 1.0f, true, false);
	Materials.SteelBare     = RegisterMaterial("steel_bare", 1.5f, 1.5f, true, false);

	if (Materials.Concrete == 0 || Materials.PaintRed == 0 || Materials.SteelGalv == 0)
	{
		MAHO_LOG_ERROR("JimaoWorld", "the base PCGMaterial presets could not be registered");
		return false;
	}

	// ══════════════════════════════════════════════════════════════════════════════════════
	// 2) Meshes: the 33 prop types, the architecture and the landmark hardware.
	// ══════════════════════════════════════════════════════════════════════════════════════

	const auto Weather = [this](FPCGMeshData& Mesh, float Strength, std::uint32_t Seed)
	{
		FPCGWeatheringDesc Desc{};
		Desc.WeatheringStrength = Strength;
		Desc.EdgeWearStrength   = 0.35f * Strength;
		Desc.HeightAOStrength   = 0.28f * Strength;
		Desc.Seed               = Seed;
		Geom->ApplyVertexWeathering(Mesh, Desc);
	};

	// ── containers (corrugated steel boxes with a chamfer) ────────────────────────────────
	{
		FPCGMeshData Mesh = Geom->MakeBeveledBox(6.06f, 2.44f, 2.44f, 0.07f, EPCGPivotType::Bottom);
		Weather(Mesh, 0.55f, 17u);
		Meshes.Container20 = UploadMesh(Mesh, "Jimao.Container20");

		Mesh = Geom->MakeBeveledBox(12.19f, 2.44f, 2.44f, 0.07f, EPCGPivotType::Bottom);
		Weather(Mesh, 0.55f, 23u);
		Meshes.Container40 = UploadMesh(Mesh, "Jimao.Container40");
	}

	// ── crates / pallet / drum / bollard / barrier / bags / cones ─────────────────────────
	{
		FPCGMeshData Mesh = Geom->MakeBeveledBox(1.10f, 1.10f, 1.10f, 0.05f, EPCGPivotType::Center);
		Weather(Mesh, 0.7f, 3u);
		Meshes.Crate = UploadMesh(Mesh, "Jimao.Crate");

		Mesh = Geom->MakeBeveledBox(0.70f, 0.70f, 0.70f, 0.04f, EPCGPivotType::Center);
		Weather(Mesh, 0.7f, 5u);
		Meshes.CrateSmall = UploadMesh(Mesh, "Jimao.CrateSmall");

		Mesh = Geom->MakeBox(1.20f, 0.15f, 1.00f, EPCGPivotType::Bottom);
		Meshes.Pallet = UploadMesh(Mesh, "Jimao.Pallet");

		Mesh = Geom->MakeCylinder(0.29f, 0.29f, 0.88f, 16u, false, EPCGPivotType::Bottom,
			EPCGAxisType::Y);
		Meshes.Drum = UploadMesh(Mesh, "Jimao.Drum");

		const std::vector<FPCGLathePoint> BollardProfile{ { 0.0f, 0.0f }, { 0.34f, 0.0f },
			{ 0.34f, 0.12f }, { 0.19f, 0.18f }, { 0.16f, 0.60f }, { 0.22f, 0.66f }, { 0.22f, 0.72f },
			{ 0.0f, 0.74f } };
		Mesh = Geom->MakeLathe(BollardProfile, 14u, 0.5f);
		Meshes.Bollard = UploadMesh(Mesh, "Jimao.Bollard");

		FPCGExtrudeDesc Barrier{};
		Barrier.Contour = { FVec2{ -0.32f, 0.0f }, FVec2{ 0.32f, 0.0f }, FVec2{ 0.32f, 0.09f },
			FVec2{ 0.17f, 0.32f }, FVec2{ 0.10f, 0.86f }, FVec2{ -0.10f, 0.86f },
			FVec2{ -0.17f, 0.32f }, FVec2{ -0.32f, 0.09f } };
		Barrier.Depth     = 2.0f;
		Barrier.BevelSize = 0.03f;
		Mesh = Geom->MakeExtrudedPolygon(Barrier);
		Meshes.JerseyBarrier = UploadMesh(Mesh, "Jimao.JerseyBarrier");

		Mesh = Geom->MakeSphere(0.30f, 10u, 7u);
		FPCGTransform Squash{};
		Squash.Scale = FVec3{ 1.35f, 0.62f, 1.0f };
		Geom->TransformMesh(Mesh, Squash);
		Meshes.Sandbag = UploadMesh(Mesh, "Jimao.Sandbag");

		const std::vector<FPCGLathePoint> ConeProfile{ { 0.0f, 0.0f }, { 0.21f, 0.0f },
			{ 0.21f, 0.035f }, { 0.06f, 0.52f }, { 0.0f, 0.54f } };
		Mesh = Geom->MakeLathe(ConeProfile, 12u, 0.6f);
		Meshes.TrafficCone = UploadMesh(Mesh, "Jimao.TrafficCone");
	}

	// ── yard hardware (reel / forklift / generator / gatehouse / fence / pipe / ladder) ───
	{
		FPCGMeshData Mesh =
			Geom->MakeCylinder(0.55f, 0.55f, 0.92f, 18u, false, EPCGPivotType::Center, EPCGAxisType::X);
		Meshes.CableReel = UploadMesh(Mesh, "Jimao.CableReel");

		std::vector<FPartSpec> Forklift;
		Forklift.push_back(BoxPart(*Geom, { 0.0f, 0.42f, 0.0f }, { 1.30f, 0.62f, 2.10f }, 0.05f));
		Forklift.push_back(BoxPart(*Geom, { 0.0f, 1.28f, -0.42f }, { 1.16f, 1.10f, 1.00f }, 0.04f));
		Forklift.push_back(BoxPart(*Geom, { 0.0f, 1.30f, 0.94f }, { 0.20f, 2.30f, 0.16f }, 0.02f));
		Forklift.push_back(BoxPart(*Geom, { 0.30f, 0.13f, 1.72f }, { 0.14f, 0.07f, 1.30f }, 0.01f));
		Forklift.push_back(BoxPart(*Geom, { -0.30f, 0.13f, 1.72f }, { 0.14f, 0.07f, 1.30f }, 0.01f));
		Forklift.push_back(BoxPart(*Geom, { 0.0f, 1.94f, 0.94f }, { 0.90f, 0.10f, 0.14f }, 0.02f));
		for (int Side = 0; Side < 2; ++Side)
		{
			for (int End = 0; End < 2; ++End)
			{
				FPartSpec Wheel{};
				Wheel.Mesh = Geom->MakeCylinder(0.30f, 0.30f, 0.22f, 12u, false, EPCGPivotType::Center,
					EPCGAxisType::X);
				Wheel.Offset = FVec3{ (Side == 0 ? 0.62f : -0.62f), 0.30f, (End == 0 ? -0.66f : 0.66f) };
				Forklift.push_back(std::move(Wheel));
			}
		}
		Mesh = Compose(*Geom, Forklift);
		Meshes.Forklift = UploadMesh(Mesh, "Jimao.Forklift");

		std::vector<FPartSpec> Generator;
		Generator.push_back(BoxPart(*Geom, { 0.0f, 0.12f, 0.0f }, { 1.70f, 0.16f, 0.92f }, 0.02f));
		Generator.push_back(BoxPart(*Geom, { 0.0f, 0.58f, 0.0f }, { 1.50f, 0.78f, 0.78f }, 0.04f));
		Generator.push_back(BoxPart(*Geom, { -0.55f, 0.58f, 0.0f }, { 0.34f, 0.62f, 0.70f }, 0.03f));
		{
			FPartSpec Exhaust{};
			Exhaust.Mesh = Geom->MakeCylinder(0.06f, 0.07f, 1.30f, 8u, false, EPCGPivotType::Bottom,
				EPCGAxisType::Y);
			Exhaust.Offset = FVec3{ 0.56f, 0.94f, -0.24f };
			Generator.push_back(std::move(Exhaust));
			FPartSpec Tank{};
			Tank.Mesh = Geom->MakeCylinder(0.26f, 0.26f, 0.80f, 12u, false, EPCGPivotType::Center,
				EPCGAxisType::X);
			Tank.Offset = FVec3{ 0.0f, 1.08f, 0.22f };
			Generator.push_back(std::move(Tank));
		}
		Mesh = Compose(*Geom, Generator);
		Meshes.Generator = UploadMesh(Mesh, "Jimao.Generator");

		std::vector<FPartSpec> Gatehouse;
		Gatehouse.push_back(BoxPart(*Geom, { 0.0f, 1.30f, 0.0f }, { 2.20f, 2.60f, 2.10f }, 0.05f));
		Gatehouse.push_back(BoxPart(*Geom, { 0.0f, 2.66f, 0.0f }, { 2.50f, 0.16f, 2.40f }, 0.03f));
		Gatehouse.push_back(BoxPart(*Geom, { 0.0f, 1.70f, -1.08f }, { 1.40f, 0.70f, 0.06f }, 0.01f));
		Mesh = Compose(*Geom, Gatehouse);
		Meshes.Gatehouse = UploadMesh(Mesh, "Jimao.Gatehouse");

		Mesh = Geom->MakeBox(3.0f, 2.0f, 0.06f, EPCGPivotType::Bottom);
		Meshes.FencePanel = UploadMesh(Mesh, "Jimao.FencePanel");

		Mesh = Geom->MakeCylinder(0.20f, 0.20f, 4.0f, 14u, false, EPCGPivotType::Center,
			EPCGAxisType::X);
		Meshes.Pipe = UploadMesh(Mesh, "Jimao.Pipe");

		std::vector<FPartSpec> Ladder;
		Ladder.push_back(BoxPart(*Geom, { 0.22f, 1.80f, 0.0f }, { 0.05f, 3.60f, 0.05f }, 0.01f));
		Ladder.push_back(BoxPart(*Geom, { -0.22f, 1.80f, 0.0f }, { 0.05f, 3.60f, 0.05f }, 0.01f));
		for (int Rung = 0; Rung < 9; ++Rung)
		{
			Ladder.push_back(BoxPart(*Geom, { 0.0f, 0.30f + static_cast<float>(Rung) * 0.38f, 0.0f },
				{ 0.44f, 0.035f, 0.035f }, 0.008f));
		}
		Mesh = Compose(*Geom, Ladder);
		Meshes.Ladder = UploadMesh(Mesh, "Jimao.Ladder");
	}

	// ── flood light / sign plate / life ring / anchor / tyres / plank / chest ─────────────
	{
		std::vector<FPartSpec> Pole;
		{
			FPartSpec Mast{};
			Mast.Mesh = Geom->MakeCylinder(0.09f, 0.15f, 9.0f, 10u, false, EPCGPivotType::Bottom,
				EPCGAxisType::Y);
			Pole.push_back(std::move(Mast));
			Pole.push_back(BoxPart(*Geom, { 0.0f, 9.10f, 0.0f }, { 0.72f, 0.34f, 0.42f }, 0.03f));
			Pole.push_back(BoxPart(*Geom, { 0.0f, 0.10f, 0.0f }, { 0.44f, 0.20f, 0.44f }, 0.02f));
		}
		FPCGMeshData Mesh = Compose(*Geom, Pole);
		Meshes.FloodlightPole = UploadMesh(Mesh, "Jimao.FloodlightPole");

		Mesh = Geom->MakeBox(1.20f, 0.80f, 0.06f, EPCGPivotType::Center);
		Meshes.SignPlate = UploadMesh(Mesh, "Jimao.SignPlate");

		{
			std::vector<FVec3> Ring;
			constexpr int     KSegments = 14;
			for (int Index = 0; Index < KSegments; ++Index)
			{
				const float Angle = static_cast<float>(Index) * KTwoPi / static_cast<float>(KSegments);
				Ring.push_back(FVec3{ std::cos(Angle) * 0.34f, std::sin(Angle) * 0.34f, 0.0f });
			}
			Mesh = Geom->MakeTube(Ring, 0.075f, 7u, true, 0.5f);
		}
		Meshes.LifeRing = UploadMesh(Mesh, "Jimao.LifeRing");

		std::vector<FPartSpec> Anchor;
		Anchor.push_back(BoxPart(*Geom, { 0.0f, 0.55f, 0.0f }, { 0.16f, 1.10f, 0.16f }, 0.02f));
		Anchor.push_back(BoxPart(*Geom, { 0.0f, 1.10f, 0.0f }, { 1.20f, 0.12f, 0.12f }, 0.02f));
		Anchor.push_back(BoxPart(*Geom, { 0.55f, 0.10f, 0.0f }, { 0.60f, 0.12f, 0.22f }, 0.02f));
		Anchor.push_back(BoxPart(*Geom, { -0.55f, 0.10f, 0.0f }, { 0.60f, 0.12f, 0.22f }, 0.02f));
		Mesh = Compose(*Geom, Anchor);
		Meshes.Anchor = UploadMesh(Mesh, "Jimao.Anchor");

		{
			std::vector<FPartSpec> Tyres;
			for (int Index = 0; Index < 3; ++Index)
			{
				FPartSpec Tyre{};
				Tyre.Mesh = Geom->MakeCylinder(0.36f, 0.36f, 0.22f, 16u, false, EPCGPivotType::Bottom,
					EPCGAxisType::Y);
				Tyre.Offset = FVec3{ 0.0f, 0.22f * static_cast<float>(Index), 0.0f };
				Tyres.push_back(std::move(Tyre));
			}
			Mesh = Compose(*Geom, Tyres);
		}
		Meshes.TireStack = UploadMesh(Mesh, "Jimao.TireStack");

		Mesh = Geom->MakeBox(2.00f, 0.07f, 0.30f, EPCGPivotType::Center);
		Meshes.Plank = UploadMesh(Mesh, "Jimao.Plank");

		Mesh = Geom->MakeBeveledBox(0.82f, 0.52f, 0.46f, 0.03f, EPCGPivotType::Bottom);
		Meshes.ToolChest = UploadMesh(Mesh, "Jimao.ToolChest");

		std::vector<FPartSpec> Antenna;
		{
			FPartSpec Mast{};
			Mast.Mesh = Geom->MakeCylinder(0.035f, 0.055f, 6.0f, 8u, false, EPCGPivotType::Bottom,
				EPCGAxisType::Y);
			Antenna.push_back(std::move(Mast));
			for (int Bar = 0; Bar < 4; ++Bar)
			{
				Antenna.push_back(BoxPart(*Geom, { 0.0f, 1.60f + static_cast<float>(Bar) * 1.20f, 0.0f },
					{ 0.70f - static_cast<float>(Bar) * 0.12f, 0.03f, 0.03f }, 0.006f));
			}
		}
		Mesh = Compose(*Geom, Antenna);
		Meshes.Antenna = UploadMesh(Mesh, "Jimao.Antenna");

		std::vector<FPartSpec> Tank;
		Tank.push_back(BoxPart(*Geom, { 0.0f, 1.55f, 0.0f }, { 1.60f, 1.60f, 1.60f }, 0.10f));
		Tank.push_back(BoxPart(*Geom, { 0.0f, 0.35f, 0.0f }, { 1.20f, 0.70f, 1.20f }, 0.03f));
		Tank.push_back(BoxPart(*Geom, { 0.0f, 2.42f, 0.0f }, { 0.60f, 0.14f, 0.60f }, 0.02f));
		Mesh = Compose(*Geom, Tank);
		Meshes.WaterTank = UploadMesh(Mesh, "Jimao.WaterTank");

		std::vector<FPartSpec> Stair;
		for (int Step = 0; Step < 8; ++Step)
		{
			const float Height = 0.18f * static_cast<float>(Step + 1);
			Stair.push_back(BoxPart(*Geom,
				{ 0.0f, Height * 0.5f, 0.26f * static_cast<float>(Step) }, { 0.90f, Height, 0.28f },
				0.01f));
		}
		Mesh = Compose(*Geom, Stair);
		Meshes.Stair = UploadMesh(Mesh, "Jimao.Stair");

		std::vector<FPartSpec> Railing;
		Railing.push_back(BoxPart(*Geom, { 0.0f, 1.00f, 0.0f }, { 2.40f, 0.06f, 0.06f }, 0.01f));
		Railing.push_back(BoxPart(*Geom, { 0.0f, 0.55f, 0.0f }, { 2.40f, 0.05f, 0.05f }, 0.01f));
		Railing.push_back(BoxPart(*Geom, { -1.15f, 0.52f, 0.0f }, { 0.07f, 1.04f, 0.07f }, 0.01f));
		Railing.push_back(BoxPart(*Geom, { 1.15f, 0.52f, 0.0f }, { 0.07f, 1.04f, 0.07f }, 0.01f));
		Mesh = Compose(*Geom, Railing);
		Meshes.Railing = UploadMesh(Mesh, "Jimao.Railing");

		std::vector<FPartSpec> Vent;
		{
			FPartSpec Dome{};
			Dome.Mesh = Geom->MakeCylinder(0.60f, 0.72f, 0.42f, 14u, false, EPCGPivotType::Bottom,
				EPCGAxisType::Y);
			Vent.push_back(std::move(Dome));
			Vent.push_back(BoxPart(*Geom, { 0.0f, 0.02f, 0.0f }, { 1.70f, 0.06f, 1.70f }, 0.01f));
		}
		Mesh = Compose(*Geom, Vent);
		Meshes.AirVent = UploadMesh(Mesh, "Jimao.AirVent");

		std::vector<FPartSpec> Capstan;
		{
			FPartSpec Drum{};
			Drum.Mesh = Geom->MakeCylinder(0.38f, 0.42f, 0.46f, 14u, false, EPCGPivotType::Bottom,
				EPCGAxisType::Y);
			Capstan.push_back(std::move(Drum));
			Capstan.push_back(BoxPart(*Geom, { 0.0f, 0.50f, 0.0f }, { 0.62f, 0.08f, 0.62f }, 0.02f));
			Capstan.push_back(BoxPart(*Geom, { 0.0f, 0.06f, 0.0f }, { 0.90f, 0.12f, 0.90f }, 0.02f));
		}
		Mesh = Compose(*Geom, Capstan);
		Meshes.Capstan = UploadMesh(Mesh, "Jimao.Capstan");

		std::vector<FPartSpec> Rack;
		Rack.push_back(BoxPart(*Geom, { 0.0f, 0.60f, 0.0f }, { 2.60f, 0.10f, 1.00f }, 0.02f));
		Rack.push_back(BoxPart(*Geom, { 0.0f, 0.20f, 0.0f }, { 2.60f, 0.10f, 1.00f }, 0.02f));
		Rack.push_back(BoxPart(*Geom, { -1.22f, 0.60f, 0.0f }, { 0.10f, 1.30f, 1.00f }, 0.02f));
		Rack.push_back(BoxPart(*Geom, { 1.22f, 0.60f, 0.0f }, { 0.10f, 1.30f, 1.00f }, 0.02f));
		Mesh = Compose(*Geom, Rack);
		Meshes.BarrelRack = UploadMesh(Mesh, "Jimao.BarrelRack");

		std::vector<FPartSpec> Extinguisher;
		{
			FPartSpec Bottle{};
			Bottle.Mesh = Geom->MakeCylinder(0.13f, 0.13f, 0.58f, 12u, false, EPCGPivotType::Bottom,
				EPCGAxisType::Y);
			Extinguisher.push_back(std::move(Bottle));
			Extinguisher.push_back(BoxPart(*Geom, { 0.0f, 0.66f, 0.0f }, { 0.10f, 0.16f, 0.10f }, 0.01f));
		}
		Mesh = Compose(*Geom, Extinguisher);
		Meshes.FireExtinguisher = UploadMesh(Mesh, "Jimao.FireExtinguisher");

		std::vector<FPartSpec> Light;
		Light.push_back(BoxPart(*Geom, { 0.0f, 1.72f, 0.0f }, { 0.46f, 0.30f, 0.34f }, 0.03f));
		for (int Leg = 0; Leg < 3; ++Leg)
		{
			const float Angle = static_cast<float>(Leg) * KTwoPi / 3.0f;
			Light.push_back(StrutPart(*Geom, { 0.0f, 1.58f, 0.0f },
				{ std::cos(Angle) * 0.42f, 0.0f, std::sin(Angle) * 0.42f }, 0.028f, 6u));
		}
		Mesh = Compose(*Geom, Light);
		Meshes.WorkLight = UploadMesh(Mesh, "Jimao.WorkLight");
	}

	// ── architecture: unit wall / roof panel / beams / crane / ship / boat / relays ───────
	{
		FPCGMeshData Mesh = Geom->MakeBox(1.0f, 1.0f, 1.0f, EPCGPivotType::Bottom);
		Meshes.WarehouseWall = UploadMesh(Mesh, "Jimao.WallUnit");
		Meshes.ConcreteSlab  = Meshes.WarehouseWall;

		Mesh = Geom->MakeBox(1.0f, 0.16f, 1.0f, EPCGPivotType::Bottom);
		Weather(Mesh, 0.4f, 91u);
		Meshes.WarehouseRoof = UploadMesh(Mesh, "Jimao.RoofUnit");

		Mesh = Geom->MakeBeveledBox(0.30f, 0.44f, 1.0f, 0.02f, EPCGPivotType::Center);
		Meshes.WarehouseBeam = UploadMesh(Mesh, "Jimao.BeamUnit");

		Mesh = Geom->MakeBox(1.40f, kCraneHeight, 1.40f, EPCGPivotType::Bottom);
		Weather(Mesh, 0.45f, 41u);
		Meshes.CraneLeg = UploadMesh(Mesh, "Jimao.CraneLeg");

		Mesh = Geom->MakeBox(1.20f, 1.70f, 16.0f, EPCGPivotType::Center);
		Meshes.CraneBeam = UploadMesh(Mesh, "Jimao.CraneBeam");

		Mesh = Geom->MakeBox(1.05f, 1.30f, 26.0f, EPCGPivotType::Center);
		Meshes.CraneBoom = UploadMesh(Mesh, "Jimao.CraneBoom");

		std::vector<FPartSpec> Trolley;
		Trolley.push_back(BoxPart(*Geom, { 0.0f, 0.0f, 0.0f }, { 2.10f, 0.90f, 2.60f }, 0.05f));
		Trolley.push_back(BoxPart(*Geom, { 0.0f, 0.52f, 0.0f }, { 1.40f, 0.20f, 1.60f }, 0.03f));
		Mesh = Compose(*Geom, Trolley);
		Meshes.CraneTrolley = UploadMesh(Mesh, "Jimao.CraneTrolley");

		std::vector<FPartSpec> Hook;
		Hook.push_back(BoxPart(*Geom, { 0.0f, 0.0f, 0.0f }, { 0.90f, 0.70f, 0.70f }, 0.05f));
		Hook.push_back(BoxPart(*Geom, { 0.0f, -0.62f, 0.0f }, { 0.16f, 0.60f, 0.16f }, 0.02f));
		Mesh = Compose(*Geom, Hook);
		Meshes.CraneHook = UploadMesh(Mesh, "Jimao.CraneHook");

		// The cargo ship: a lofted hull profile extruded across the beam.
		{
			FPCGExtrudeDesc Hull{};
			Hull.Contour = { FVec2{ -19.0f, 0.0f }, FVec2{ 19.0f, 0.0f }, FVec2{ 21.0f, 2.30f },
				FVec2{ 19.6f, 5.60f }, FVec2{ -16.0f, 5.60f }, FVec2{ -19.4f, 2.80f } };
			Hull.Depth     = 13.0f;
			Hull.BevelSize = 0.35f;
			Meshes.ShipHull = UploadMesh(Geom->MakeExtrudedPolygon(Hull), "Jimao.ShipHull");
		}

		{
			std::vector<FPartSpec> Bridge;
			Bridge.push_back(BoxPart(*Geom, { 0.0f, 2.20f, 0.0f }, { 8.20f, 4.40f, 9.60f }, 0.10f));
			Bridge.push_back(BoxPart(*Geom, { 0.0f, 5.70f, -0.40f }, { 5.60f, 2.60f, 6.40f }, 0.08f));
			Bridge.push_back(BoxPart(*Geom, { 0.0f, 7.40f, -0.40f }, { 4.60f, 0.20f, 5.40f }, 0.04f));
			Bridge.push_back(BoxPart(*Geom, { 0.0f, 3.60f, 4.86f }, { 6.20f, 1.10f, 0.10f }, 0.02f));
			{
				FPartSpec Funnel{};
				Funnel.Mesh = Geom->MakeCylinder(0.90f, 1.10f, 4.20f, 14u, false,
					EPCGPivotType::Bottom, EPCGAxisType::Y);
				Funnel.Offset = FVec3{ 0.0f, 6.00f, -3.60f };
				Bridge.push_back(std::move(Funnel));
			}
			Meshes.ShipBridge = UploadMesh(Compose(*Geom, Bridge), "Jimao.ShipBridge");
		}

		{
			std::vector<FPartSpec> Radar;
			Radar.push_back(BoxPart(*Geom, { 0.0f, 0.55f, 0.0f }, { 0.16f, 1.10f, 0.16f }, 0.02f));
			Radar.push_back(BoxPart(*Geom, { 0.0f, 1.18f, 0.0f }, { 2.40f, 0.14f, 0.22f }, 0.02f));
			Radar.push_back(BoxPart(*Geom, { 0.0f, 1.34f, 0.0f }, { 2.40f, 0.06f, 0.40f }, 0.02f));
			Meshes.ShipRadar = UploadMesh(Compose(*Geom, Radar), "Jimao.ShipRadar");
		}

		{
			FPCGExtrudeDesc Boat{};
			Boat.Contour = { FVec2{ -3.10f, 0.0f }, FVec2{ 3.30f, 0.0f }, FVec2{ 3.55f, 0.62f },
				FVec2{ 2.30f, 1.05f }, FVec2{ -2.60f, 1.00f }, FVec2{ -3.25f, 0.55f } };
			Boat.Depth     = 2.30f;
			Boat.BevelSize = 0.10f;
			Meshes.BoatHull = UploadMesh(Geom->MakeExtrudedPolygon(Boat), "Jimao.BoatHull");

			std::vector<FPartSpec> Console;
			Console.push_back(BoxPart(*Geom, { 0.55f, 1.20f, 0.0f }, { 0.70f, 0.70f, 1.30f }, 0.04f));
			Console.push_back(BoxPart(*Geom, { 0.55f, 1.62f, 0.0f }, { 0.66f, 0.16f, 1.24f }, 0.02f));
			Console.push_back(BoxPart(*Geom, { 0.21f, 1.42f, 0.0f }, { 0.06f, 0.44f, 1.16f }, 0.01f));
			Console.push_back(BoxPart(*Geom, { -1.30f, 1.12f, 0.0f }, { 0.70f, 0.26f, 1.20f }, 0.03f));
			Console.push_back(BoxPart(*Geom, { -2.90f, 1.24f, 0.0f }, { 0.90f, 0.34f, 0.56f }, 0.03f));
			Console.push_back(BoxPart(*Geom, { -2.90f, 1.50f, 0.0f }, { 0.70f, 0.22f, 0.70f }, 0.02f));
			Meshes.BoatConsole = UploadMesh(Compose(*Geom, Console), "Jimao.BoatConsole");
		}

		{
			std::vector<FPartSpec> Tower;
			{
				FPartSpec Shell{};
				Shell.Mesh = Geom->MakeCylinder(0.46f, 0.72f, 5.60f, 10u, false,
					EPCGPivotType::Bottom, EPCGAxisType::Y);
				Tower.push_back(std::move(Shell));
			}
			Tower.push_back(BoxPart(*Geom, { 0.0f, 5.72f, 0.0f }, { 1.50f, 0.24f, 1.50f }, 0.02f));
			Tower.push_back(BoxPart(*Geom, { 0.0f, 0.12f, 0.0f }, { 1.80f, 0.24f, 1.80f }, 0.02f));
			for (int Strut = 0; Strut < 4; ++Strut)
			{
				const float Angle = static_cast<float>(Strut) * KTwoPi / 4.0f + 0.4f;
				Tower.push_back(StrutPart(*Geom,
					{ std::cos(Angle) * 0.70f, 0.10f, std::sin(Angle) * 0.70f },
					{ std::cos(Angle) * 0.40f, 5.40f, std::sin(Angle) * 0.40f }, 0.055f, 6u));
			}
			Meshes.RelayTower = UploadMesh(Compose(*Geom, Tower), "Jimao.RelayTower");

			std::vector<FPartSpec> Core;
			{
				FPartSpec Drum{};
				Drum.Mesh = Geom->MakeCylinder(0.40f, 0.40f, 0.90f, 14u, false,
					EPCGPivotType::Center, EPCGAxisType::Y);
				Core.push_back(std::move(Drum));
			}
			for (int Fin = 0; Fin < 4; ++Fin)
			{
				FPartSpec Blade{};
				Blade.Mesh   = Geom->MakeBeveledBox(0.14f, 0.86f, 0.44f, 0.02f, EPCGPivotType::Center);
				Blade.Euler  = FVec3{ 0.0f, static_cast<float>(Fin) * KPi * 0.5f, 0.0f };
				Blade.Offset = FVec3{ 0.0f, 0.0f, 0.0f };
				Core.push_back(std::move(Blade));
			}
			Meshes.RelayCore = UploadMesh(Compose(*Geom, Core), "Jimao.RelayCore");
		}

		// The water sheet, the jetty deck and the quay parapet.
		// The water sheet: 320 m wide, 397 m deep, from z = +23 (the quay line) to z = +420.
		Mesh = Geom->MakeBox(320.0f, 0.05f, 397.0f, EPCGPivotType::Bottom);
		Meshes.WaterPlane = UploadMesh(Mesh, "Jimao.Water");
		Mesh = Geom->MakeBox(6.0f, 0.40f, 5.60f, EPCGPivotType::Bottom);
		Meshes.JettyDeck = UploadMesh(Mesh, "Jimao.JettyDeck");
		Mesh = Geom->MakeBox(1.0f, 0.92f, 0.44f, EPCGPivotType::Bottom);
		Meshes.QuayParapet = UploadMesh(Mesh, "Jimao.QuayParapet");
	}

	if (Meshes.Container20 == KInvalidMeshId || Meshes.RelayTower == KInvalidMeshId
		|| Meshes.WaterPlane == KInvalidMeshId)
	{
		MAHO_LOG_ERROR("JimaoWorld", "a core harbour mesh failed to upload");
		return false;
	}

	// ══════════════════════════════════════════════════════════════════════════════════════
	// 3) The 33 prop TYPES, each with its mesh / material / collider.
	// ══════════════════════════════════════════════════════════════════════════════════════
	PropDescs.fill(FJimaoPropDesc{});
	PropDescs[static_cast<std::size_t>(EJimaoPropType::Container20)] = { Meshes.Container20,
		Materials.PaintRed, { 3.03f, 1.22f, 1.22f }, { 0.0f, 1.22f, 0.0f }, ESurfaceType::Metal };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::Container40)] = { Meshes.Container40,
		Materials.PaintBlue, { 6.10f, 1.22f, 1.22f }, { 0.0f, 1.22f, 0.0f }, ESurfaceType::Metal };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::Crate)] = { Meshes.Crate, Materials.WoodPallet,
		{ 0.55f, 0.55f, 0.55f }, { 0.0f, 0.55f, 0.0f }, ESurfaceType::Wood };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::CrateSmall)] = { Meshes.CrateSmall,
		Materials.PlasticGrey, { 0.35f, 0.35f, 0.35f }, { 0.0f, 0.35f, 0.0f }, ESurfaceType::Wood };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::Pallet)] = { Meshes.Pallet,
		Materials.WoodPallet, { 0.60f, 0.08f, 0.50f }, { 0.0f, 0.08f, 0.0f }, ESurfaceType::Wood };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::Drum)] = { Meshes.Drum, Materials.PlasticRed,
		{ 0.29f, 0.44f, 0.29f }, { 0.0f, 0.44f, 0.0f }, ESurfaceType::Metal };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::Bollard)] = { Meshes.Bollard,
		Materials.Gunmetal, { 0.34f, 0.37f, 0.34f }, { 0.0f, 0.37f, 0.0f }, ESurfaceType::Metal };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::JerseyBarrier)] = { Meshes.JerseyBarrier,
		Materials.Concrete, { 0.34f, 0.43f, 1.00f }, { 0.0f, 0.43f, 0.0f }, ESurfaceType::Concrete };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::Sandbag)] = { Meshes.Sandbag,
		Materials.Tarp, { 0.40f, 0.18f, 0.30f }, { 0.0f, 0.18f, 0.0f }, ESurfaceType::Dirt };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::TrafficCone)] = { Meshes.TrafficCone,
		Materials.PaintOrange, { 0.16f, 0.26f, 0.16f }, { 0.0f, 0.26f, 0.0f }, ESurfaceType::Rubber };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::CableReel)] = { Meshes.CableReel,
		Materials.WoodDark, { 0.46f, 0.55f, 0.55f }, { 0.0f, 0.55f, 0.0f }, ESurfaceType::Wood };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::Forklift)] = { Meshes.Forklift,
		Materials.PaintYellow, { 0.72f, 1.10f, 1.40f }, { 0.0f, 1.10f, 0.0f }, ESurfaceType::Metal };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::Generator)] = { Meshes.Generator,
		Materials.SteelDark, { 0.85f, 0.75f, 0.50f }, { 0.0f, 0.75f, 0.0f }, ESurfaceType::Metal };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::Gatehouse)] = { Meshes.Gatehouse,
		Materials.ConcreteDirty, { 1.25f, 1.40f, 1.20f }, { 0.0f, 1.40f, 0.0f }, ESurfaceType::Concrete };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::FencePanel)] = { Meshes.FencePanel,
		Materials.SteelGalv, { 1.50f, 1.00f, 0.08f }, { 0.0f, 1.00f, 0.0f }, ESurfaceType::Metal };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::Pipe)] = { Meshes.Pipe, Materials.SteelRust,
		{ 2.00f, 0.20f, 0.20f }, { 0.0f, 0.22f, 0.0f }, ESurfaceType::Metal };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::Ladder)] = { Meshes.Ladder,
		Materials.SteelGalv, { 0.30f, 1.80f, 0.08f }, { 0.0f, 1.80f, 0.0f }, ESurfaceType::Metal };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::FloodlightPole)] = { Meshes.FloodlightPole,
		Materials.SteelGalv, { 0.18f, 4.60f, 0.18f }, { 0.0f, 4.60f, 0.0f }, ESurfaceType::Metal };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::SignPlate)] = { Meshes.SignPlate,
		Materials.PaintWhite, { 0.60f, 0.40f, 0.05f }, { 0.0f, 0.0f, 0.0f }, ESurfaceType::Metal };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::LifeRing)] = { Meshes.LifeRing,
		Materials.PaintOrange, { 0.38f, 0.38f, 0.10f }, { 0.0f, 0.0f, 0.0f }, ESurfaceType::Rubber };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::Anchor)] = { Meshes.Anchor, Materials.SteelRust,
		{ 0.60f, 0.60f, 0.20f }, { 0.0f, 0.60f, 0.0f }, ESurfaceType::Metal };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::TireStack)] = { Meshes.TireStack,
		Materials.Rubber, { 0.36f, 0.33f, 0.36f }, { 0.0f, 0.33f, 0.0f }, ESurfaceType::Rubber };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::Plank)] = { Meshes.Plank, Materials.WoodDark,
		{ 1.00f, 0.04f, 0.15f }, { 0.0f, 0.04f, 0.0f }, ESurfaceType::Wood };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::ToolChest)] = { Meshes.ToolChest,
		Materials.PlasticGrey, { 0.41f, 0.26f, 0.23f }, { 0.0f, 0.26f, 0.0f }, ESurfaceType::Metal };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::Antenna)] = { Meshes.Antenna,
		Materials.SteelBare, { 0.10f, 3.00f, 0.10f }, { 0.0f, 3.00f, 0.0f }, ESurfaceType::Metal };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::WaterTank)] = { Meshes.WaterTank,
		Materials.SteelGalv, { 0.80f, 1.25f, 0.80f }, { 0.0f, 1.25f, 0.0f }, ESurfaceType::Metal };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::Stair)] = { Meshes.Stair, Materials.DiamondPlate,
		{ 0.45f, 0.72f, 0.90f }, { 0.0f, 0.72f, 0.90f }, ESurfaceType::Metal };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::Railing)] = { Meshes.Railing,
		Materials.SteelGalv, { 1.20f, 0.52f, 0.05f }, { 0.0f, 0.52f, 0.0f }, ESurfaceType::Metal };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::AirVent)] = { Meshes.AirVent,
		Materials.SteelGalv, { 0.72f, 0.24f, 0.72f }, { 0.0f, 0.24f, 0.0f }, ESurfaceType::Metal };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::Capstan)] = { Meshes.Capstan,
		Materials.SteelDark, { 0.45f, 0.30f, 0.45f }, { 0.0f, 0.30f, 0.0f }, ESurfaceType::Metal };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::BarrelRack)] = { Meshes.BarrelRack,
		Materials.SteelRust, { 1.30f, 0.65f, 0.50f }, { 0.0f, 0.65f, 0.0f }, ESurfaceType::Metal };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::FireExtinguisher)] = { Meshes.FireExtinguisher,
		Materials.PaintRed, { 0.15f, 0.34f, 0.15f }, { 0.0f, 0.34f, 0.0f }, ESurfaceType::Metal };
	PropDescs[static_cast<std::size_t>(EJimaoPropType::WorkLight)] = { Meshes.WorkLight,
		Materials.PaintYellow, { 0.30f, 0.90f, 0.30f }, { 0.0f, 0.90f, 0.0f }, ESurfaceType::Metal };

	// ── the layout: the prop table above is placed by `PlaceProp` (defined at the bottom of this file),
	//    so every block below shares the exact same mesh / material / collider derivation.

	// ══════════════════════════════════════════════════════════════════════════════════════
	// 4) The ground plane, the water and the quay edge.
	// ══════════════════════════════════════════════════════════════════════════════════════

	// The apron's collision floor. The render plugin draws the wet ground; PHYSICS needs a solid slab
	// under it, or the player's capsule would fall straight out of the harbour on frame 1. One huge
	// box whose top face is exactly `y = 0` is both the cheapest and the most predictable choice.
	AddCollider(FVec3{ -64.0f, -2.0f, -64.0f }, FVec3{ 64.0f, 0.0f, 64.0f }, ESurfaceType::Concrete,
		1u);

	{
		// The wet apron itself is the render plugin's own carrier geometry (it owns the wet-ground
		// shader), so the game only supplies the mask / markings / detail set it samples.
		FPCGGroundMaskDesc MaskDesc{};
		MaskDesc.Resolution = 512u;
		MaskDesc.OriginX    = -44.0f;
		MaskDesc.OriginZ    = -40.0f;
		MaskDesc.WorldSize  = 84.0f;
		MaskDesc.WaterLevel = 0.385f;
		MaskDesc.Seed       = 11u;
		MaskDesc.Puddles.assign(std::begin(KPuddles), std::end(KPuddles));
		const FPCGImage2D Mask = Tex2D->GenerateGroundMask(MaskDesc);

		FPCGGroundMarksDesc MarksDesc{};
		MarksDesc.Resolution = 1024u;
		MarksDesc.OriginX    = -40.0f;
		MarksDesc.OriginZ    = -32.0f;
		MarksDesc.WorldW     = 72.0f;
		MarksDesc.WorldH     = 56.0f;
		MarksDesc.Seed       = 90210u;
		const FPCGImage2D Marks = Tex2D->GenerateGroundMarks(MarksDesc);
		const FPCGGroundDetailPair Detail = Tex2D->GenerateGroundDetailPair(512u, 3u);

		if (!Jimao->ConfigureGroundTextures(Mask, Marks, Detail))
		{
			MAHO_LOG_WARN("JimaoWorld", "ConfigureGroundTextures was rejected (the ground keeps fallbacks)");
		}
	}

	// A single opaque water sheet covers everything SOUTH of the quay (z > 23). Its top face sits 5 cm
// above the apron so the plugin's own ground plane is never visible through it, while the quay
// parapet hides the near edge and sells the height difference.
	AddStaticItem(Meshes.WaterPlane, Materials.WaterDark, FVec3{ 0.0f, 0.03f, 221.0f }, FVec3{},
		FVec3{ 1.0f, 1.0f, 0.92f }, FVec4{ 0.42f, 0.55f, 0.62f, 1.0f }, false);

	// The quay parapet: a low concrete wall that stops the player at the water, with a gap at the jetty.
	for (float X = -37.0f; X < 22.0f; X += 3.0f)
	{
		AddStaticItem(Meshes.QuayParapet, Materials.ConcreteDirty, FVec3{ X, 0.0f, 22.4f },
			FVec3{ 0.0f, 0.0f, 0.0f }, FVec3{ 3.0f, 1.0f, 1.0f }, FVec4{ 0.92f, 0.92f, 0.90f, 1.0f },
			true);
	}
	AddCollider(FVec3{ -38.0f, 0.0f, 22.2f }, FVec3{ 22.0f, 0.94f, 22.6f }, ESurfaceType::Concrete, 90u);
	AddCollider(FVec3{ 29.2f, 0.0f, 22.2f }, FVec3{ 30.5f, 0.94f, 22.6f }, ESurfaceType::Concrete, 90u);

	// The jetty: a raised pier the extraction zone stands on.
	AddStaticItem(Meshes.JettyDeck, Materials.DiamondPlate, FVec3{ 26.0f, 0.0f, 24.9f }, FVec3{},
		FVec3{ 1.0f, 1.0f, 1.0f }, FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, true);
	AddCollider(FVec3{ 23.0f, 0.0f, 22.1f }, FVec3{ 29.0f, 0.40f, 27.7f }, ESurfaceType::Metal, 91u);
	for (int Post = 0; Post < 4; ++Post)
	{
		PlaceProp(EJimaoPropType::Bollard,
			FVec3{ 23.6f + static_cast<float>(Post) * 1.7f, 0.40f, 27.3f }, 0.0f,
			FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, false);
	}

	// ══════════════════════════════════════════════════════════════════════════════════════
	// 5) The container yard: 24 stacks, with the aisles the autopilot / player use kept clear.
	// ══════════════════════════════════════════════════════════════════════════════════════
	{
		const FVec4 PaintTints[6] = {
			{ 0.86f, 0.26f, 0.20f, 1.0f }, // red
			{ 0.22f, 0.40f, 0.62f, 1.0f }, // blue
			{ 0.18f, 0.52f, 0.50f, 1.0f }, // teal
			{ 0.72f, 0.66f, 0.24f, 1.0f }, // yellow
			{ 0.78f, 0.44f, 0.18f, 1.0f }, // orange
			{ 0.82f, 0.82f, 0.80f, 1.0f }, // white
		};

		// `X` / `Z` are the stack centres; `Type` picks the 20ft or 40ft box; `Tier` the tier count.
		struct FStack
		{
			float          X;
			float          Z;
			float          Yaw;
			std::uint8_t   Tier;
			EJimaoPropType Type;
			std::uint8_t   Tint;
		};
		const FStack Stacks[] = {
			{ -30.0f, -8.0f, 0.0f, 2, EJimaoPropType::Container40, 0 },
			{ -30.0f, -14.0f, 0.0f, 1, EJimaoPropType::Container20, 3 },
			{ -30.0f, -20.0f, 0.0f, 2, EJimaoPropType::Container40, 1 },
			{ -30.0f, -26.0f, 0.0f, 1, EJimaoPropType::Container20, 5 },
			{ -22.5f, -8.0f, 0.0f, 1, EJimaoPropType::Container20, 4 },
			{ -22.5f, -14.0f, 0.0f, 2, EJimaoPropType::Container40, 2 },
			{ -22.5f, -20.0f, 0.0f, 1, EJimaoPropType::Container20, 5 },
			{ -22.5f, -26.0f, 0.0f, 2, EJimaoPropType::Container40, 0 },
			{ -15.0f, -8.0f, 1.5708f, 1, EJimaoPropType::Container20, 1 },
			{ -15.0f, -14.0f, 0.0f, 2, EJimaoPropType::Container40, 3 },
			{ -15.0f, -20.0f, 0.0f, 1, EJimaoPropType::Container20, 4 },
			{ -15.0f, -26.0f, 1.5708f, 1, EJimaoPropType::Container20, 2 },
			{ 4.6f, -10.0f, 0.0f, 2, EJimaoPropType::Container40, 1 },
			{ 4.6f, -16.0f, 0.0f, 1, EJimaoPropType::Container20, 0 },
			{ 4.6f, -22.0f, 0.0f, 2, EJimaoPropType::Container40, 5 },
			{ 11.0f, -10.0f, 0.0f, 1, EJimaoPropType::Container20, 2 },
			{ 11.0f, -16.0f, 0.0f, 3, EJimaoPropType::Container40, 3 },
			{ 11.0f, -22.0f, 0.0f, 1, EJimaoPropType::Container20, 4 },
			{ 18.5f, -12.0f, 0.0f, 2, EJimaoPropType::Container40, 0 },
			{ 18.5f, -18.0f, 0.0f, 1, EJimaoPropType::Container20, 5 },
			{ 18.5f, -24.0f, 0.0f, 2, EJimaoPropType::Container40, 1 },
			{ -8.0f, -30.0f, 1.5708f, 1, EJimaoPropType::Container20, 3 },
			{ 6.0f, -30.0f, 1.5708f, 2, EJimaoPropType::Container20, 2 },
			{ 22.0f, -28.0f, 1.5708f, 1, EJimaoPropType::Container20, 4 },
		};

		for (const FStack& Stack : Stacks)
		{
			for (std::uint8_t Tier = 0; Tier < Stack.Tier; ++Tier)
			{
				PlaceProp(Stack.Type, FVec3{ Stack.X, static_cast<float>(Tier) * 2.44f, Stack.Z },
					Stack.Yaw, PaintTints[Stack.Tint % 6u], true);
			}
		}

		// Number plates / hazard frames on a handful of the boxes (the PCGTex2D stencil pass).
		const FPCGSignDesc Plates[3] = {
			{ EPCGSignType::BerthNumber, "04", 256u, 256u, { 0.95f, 0.94f, 0.90f, 1.0f },
				{ 0.08f, 0.09f, 0.10f, 1.0f }, 0.40f, 23u },
			{ EPCGSignType::HazardVoltage, "400V", 256u, 160u, { 0.98f, 0.82f, 0.16f, 1.0f },
				{ 0.06f, 0.06f, 0.06f, 1.0f }, 0.45f, 31u },
			{ EPCGSignType::NoEntry, "", 192u, 192u, { 0.90f, 0.16f, 0.14f, 1.0f },
				{ 0.90f, 0.90f, 0.88f, 1.0f }, 0.30f, 37u },
		};
		for (int Index = 0; Index < 3; ++Index)
		{
			const FPCGImage2D   Image      = Tex2D->GenerateSignTexture(Plates[Index]);
			const std::uint32_t MaterialId = Jimao->RegisterSignMaterial(Image, 0.62f, false);
			if (MaterialId != 0)
			{
				AddStaticItem(Meshes.SignPlate, MaterialId,
					FVec3{ 3.5f + static_cast<float>(Index) * 3.6f, 2.1f, -8.7f }, FVec3{},
					FVec3{ 1.4f, 1.4f, 1.0f }, FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, true);
			}
		}
	}

	// ══════════════════════════════════════════════════════════════════════════════════════
	// 6) Scattered props: every one of the 33 types is placed at least once.
	// ══════════════════════════════════════════════════════════════════════════════════════
	{
		const FVec4 White{ 1.0f, 1.0f, 1.0f, 1.0f };

		// West apron / relay A surroundings.
		PlaceProp(EJimaoPropType::Forklift, { -25.0f, 0.0f, 12.5f }, 0.35f, White, true);
		PlaceProp(EJimaoPropType::Generator, { -31.5f, 0.0f, 11.0f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::Gatehouse, { -35.0f, 0.0f, 19.0f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::Drum, { -20.5f, 0.0f, 10.2f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::Drum, { -19.7f, 0.0f, 11.1f }, 0.6f, White, true);
		PlaceProp(EJimaoPropType::BarrelRack, { -18.4f, 0.0f, 10.6f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::Pallet, { -24.0f, 0.0f, 16.4f }, 0.2f, White, true);
		PlaceProp(EJimaoPropType::Pallet, { -24.1f, 0.15f, 16.5f }, 0.6f, White, false);
		PlaceProp(EJimaoPropType::Crate, { -24.0f, 0.30f, 16.45f }, 0.4f, White, true);
		PlaceProp(EJimaoPropType::CrateSmall, { -22.6f, 0.0f, 7.4f }, 0.9f, White, true);
		PlaceProp(EJimaoPropType::JerseyBarrier, { -33.0f, 0.0f, 4.0f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::JerseyBarrier, { -33.0f, 0.0f, 6.0f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::Sandbag, { -29.4f, 0.0f, 8.4f }, 0.3f, White, true);
		PlaceProp(EJimaoPropType::Sandbag, { -29.0f, 0.2f, 8.6f }, 1.2f, White, false);
		PlaceProp(EJimaoPropType::TrafficCone, { -26.0f, 0.0f, 3.0f }, 0.0f, White, false);
		PlaceProp(EJimaoPropType::TrafficCone, { -24.8f, 0.0f, 3.4f }, 0.0f, White, false);
		PlaceProp(EJimaoPropType::CableReel, { -21.0f, 0.55f, 16.0f }, 0.5f, White, true);
		PlaceProp(EJimaoPropType::FloodlightPole, { -18.0f, 0.0f, 20.0f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::WorkLight, { -13.0f, 0.0f, 18.5f }, 0.4f, White, true);
		PlaceProp(EJimaoPropType::FireExtinguisher, { -33.6f, 0.0f, 17.4f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::ToolChest, { -33.0f, 0.0f, 16.0f }, 0.3f, White, true);
		PlaceProp(EJimaoPropType::WaterTank, { -36.0f, 0.0f, -2.0f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::Ladder, { -18.2f, 0.0f, -14.5f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::Railing, { -22.0f, 0.0f, 22.0f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::Railing, { -19.5f, 0.0f, 22.0f }, 0.0f, White, true);

		// North yard / relay B surroundings.
		PlaceProp(EJimaoPropType::TireStack, { -6.0f, 0.0f, -28.6f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::Plank, { -9.5f, 0.0f, -27.0f }, 0.7f, White, false);
		PlaceProp(EJimaoPropType::Pipe, { 1.0f, 0.22f, -28.0f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::Antenna, { -14.0f, 0.0f, -31.0f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::AirVent, { -12.0f, 0.0f, -29.5f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::Bollard, { -9.0f, 0.0f, -21.0f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::Bollard, { -9.0f, 0.0f, -16.0f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::Stair, { -8.0f, 0.0f, -13.0f }, 1.5708f, White, true);
		PlaceProp(EJimaoPropType::FencePanel, { -8.1f, 0.0f, -18.5f }, 1.5708f, White, true);
		PlaceProp(EJimaoPropType::FencePanel, { -8.1f, 0.0f, -21.5f }, 1.5708f, White, true);

		// East yard / crane portal / relay C surroundings.
		PlaceProp(EJimaoPropType::Capstan, { 2.0f, 0.0f, 20.5f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::Bollard, { 6.0f, 0.0f, 21.4f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::Bollard, { 10.0f, 0.0f, 21.4f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::Bollard, { 14.0f, 0.0f, 21.4f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::Anchor, { 18.0f, 0.0f, 20.6f }, 0.4f, White, true);
		PlaceProp(EJimaoPropType::LifeRing, { 21.5f, 1.35f, 22.1f }, 0.0f, White, false);
		PlaceProp(EJimaoPropType::WorkLight, { 23.4f, 0.0f, -4.0f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::FloodlightPole, { 25.0f, 0.0f, 12.0f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::Generator, { 24.0f, 0.0f, -15.0f }, 0.9f, White, true);
		PlaceProp(EJimaoPropType::Crate, { 13.6f, 0.0f, 6.4f }, 0.2f, White, true);
		PlaceProp(EJimaoPropType::Crate, { 13.7f, 1.10f, 6.3f }, 0.5f, White, false);
		PlaceProp(EJimaoPropType::CrateSmall, { 14.6f, 0.0f, 7.0f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::Pallet, { 13.6f, 0.0f, -1.2f }, 0.15f, White, true);
		PlaceProp(EJimaoPropType::Drum, { 24.8f, 0.0f, -10.5f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::TireStack, { 26.8f, 0.0f, 18.0f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::Sandbag, { 12.6f, 0.0f, -25.0f }, 0.4f, White, true);
		PlaceProp(EJimaoPropType::Pallet, { 20.0f, 0.0f, 6.0f }, 0.4f, White, true);
	}

	// ══════════════════════════════════════════════════════════════════════════════════════
	// 7) The transit shed: steel portal frame, corrugated roof with a skylight hole, roll door.
	// ══════════════════════════════════════════════════════════════════════════════════════
	{
		const float MinX   = -34.0f;
		const float MaxX   = -18.0f;
		const float MinZ   = -28.0f;
		const float MaxZ   = -14.0f;
		const float Height = 7.2f;

		// Walls: the east wall leaves a 5 m roller-door opening the player can walk through.
		AddStaticItem(Meshes.WarehouseWall, Materials.ConcreteDirty, FVec3{ MinX, 0.0f, MinZ },
			FVec3{}, FVec3{ 0.40f, Height, MaxZ - MinZ }, FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, true);
		AddStaticItem(Meshes.WarehouseWall, Materials.ConcreteDirty, FVec3{ MaxX, 0.0f, MinZ },
			FVec3{}, FVec3{ 0.40f, Height, 6.0f }, FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, true);
		AddStaticItem(Meshes.WarehouseWall, Materials.ConcreteDirty, FVec3{ MaxX, 0.0f, -20.0f },
			FVec3{}, FVec3{ 0.40f, Height, 6.0f }, FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, true);
		AddStaticItem(Meshes.WarehouseWall, Materials.ConcreteDirty, FVec3{ MaxX, 2.7f, -23.0f },
			FVec3{}, FVec3{ 0.40f, Height - 2.7f, 5.0f }, FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, true);
		AddStaticItem(Meshes.WarehouseWall, Materials.ConcreteDirty, FVec3{ MinX, 0.0f, MaxZ },
			FVec3{}, FVec3{ MaxX - MinX, Height, 0.40f }, FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, true);
		AddStaticItem(Meshes.WarehouseWall, Materials.ConcreteDirty, FVec3{ MinX, 0.0f, MinZ },
			FVec3{}, FVec3{ MaxX - MinX, Height, 0.40f }, FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, true);

		AddCollider(FVec3{ MinX - 0.2f, 0.0f, MinZ - 0.2f }, FVec3{ MinX + 0.2f, Height, MaxZ + 0.2f },
			ESurfaceType::Concrete, 70u);
		AddCollider(FVec3{ MaxX - 0.2f, 0.0f, MinZ - 0.2f }, FVec3{ MaxX + 0.2f, Height, -25.5f },
			ESurfaceType::Metal, 70u);
		AddCollider(FVec3{ MaxX - 0.2f, 0.0f, -20.5f }, FVec3{ MaxX + 0.2f, Height, MaxZ + 0.2f },
			ESurfaceType::Metal, 70u);
		AddCollider(FVec3{ MaxX - 0.2f, 2.7f, -25.5f }, FVec3{ MaxX + 0.2f, Height, -20.5f },
			ESurfaceType::Metal, 70u);
		AddCollider(FVec3{ MinX - 0.2f, 0.0f, MinZ - 0.2f }, FVec3{ MaxX + 0.2f, Height, MinZ + 0.2f },
			ESurfaceType::Concrete, 70u);
		AddCollider(FVec3{ MinX - 0.2f, 0.0f, MaxZ - 0.2f }, FVec3{ MaxX + 0.2f, Height, MaxZ + 0.2f },
			ESurfaceType::Concrete, 70u);

		// Roof: eight panels, with a two-panel skylight gap over the middle of the shed.
		for (int Panel = 0; Panel < 8; ++Panel)
		{
			if (Panel == 3 || Panel == 4)
			{
				continue; // the skylight hole the dawn light falls through
			}
			const float PanelMinZ = MinZ + static_cast<float>(Panel) * 1.75f;
			AddStaticItem(Meshes.WarehouseRoof, Materials.Corrugated, FVec3{ MinX, Height, PanelMinZ },
				FVec3{}, FVec3{ MaxX - MinX, 1.0f, 1.75f }, FVec4{ 0.86f, 0.88f, 0.90f, 1.0f }, true);
		}
		AddCollider(FVec3{ MinX, Height - 0.2f, MinZ }, FVec3{ MaxX, Height + 0.2f, MaxZ },
			ESurfaceType::Metal, 71u);

		// Portal frame columns and rafters.
		for (int Column = 0; Column < 5; ++Column)
		{
			const float Z = MinZ + 1.6f + static_cast<float>(Column) * 3.1f;
			AddStaticItem(Meshes.WarehouseBeam, Materials.SteelDark, FVec3{ MinX + 0.6f, 3.6f, Z },
				FVec3{}, FVec3{ 0.5f, 7.2f, 1.0f }, FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, true);
			AddStaticItem(Meshes.WarehouseBeam, Materials.SteelDark, FVec3{ MaxX - 0.6f, 3.6f, Z },
				FVec3{}, FVec3{ 0.5f, 7.2f, 1.0f }, FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, true);
			AddStaticItem(Meshes.WarehouseBeam, Materials.SteelDark,
				FVec3{ 0.5f * (MinX + MaxX), 6.9f, Z }, FVec3{ 0.0f, 1.5708f, 0.0f },
				FVec3{ 0.4f, 0.4f, MaxX - MinX }, FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, true);
		}

		// The shed's own contents: racks, drums and a work light.
		const FVec4 White{ 1.0f, 1.0f, 1.0f, 1.0f };
		PlaceProp(EJimaoPropType::BarrelRack, { -31.0f, 0.0f, -26.0f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::Crate, { -29.0f, 0.0f, -17.0f }, 0.2f, White, true);
		PlaceProp(EJimaoPropType::Crate, { -29.0f, 1.10f, -17.0f }, 0.5f, White, false);
		PlaceProp(EJimaoPropType::Pallet, { -24.0f, 0.0f, -16.5f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::Drum, { -26.5f, 0.0f, -26.5f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::WorkLight, { -21.0f, 0.0f, -25.5f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::ToolChest, { -32.5f, 0.0f, -15.2f }, 0.0f, White, true);
		PlaceProp(EJimaoPropType::Pipe, { -20.0f, 0.22f, -19.0f }, 1.5708f, White, true);

		InteriorMin[0] = FVec3{ MinX, 0.0f, MinZ };
		InteriorMax[0] = FVec3{ MaxX, Height, MaxZ };
		InteriorCount  = 1;
	}

	// ══════════════════════════════════════════════════════════════════════════════════════
	// 8) The gantry crane: four legs, a portal beam, a boom over the water, a trolley.
	// ══════════════════════════════════════════════════════════════════════════════════════
	{
		const float Legs[4][2] = { { kCraneLegX0, kCraneFarZ }, { kCraneLegX1, kCraneFarZ },
			{ kCraneLegX0, kCraneNearZ }, { kCraneLegX1, kCraneNearZ } };
		for (const auto& Leg : Legs)
		{
			AddStaticItem(Meshes.CraneLeg, Materials.PaintOrange, FVec3{ Leg[0], 0.0f, Leg[1] },
				FVec3{}, FVec3{ 1.0f, 1.0f, 1.0f }, FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, true);
			AddColliderCentred(FVec3{ Leg[0], kCraneHeight * 0.5f, Leg[1] },
				FVec3{ 0.72f, kCraneHeight * 0.5f, 0.72f }, ESurfaceType::Metal, 60u);
		}
		for (int Side = 0; Side < 2; ++Side)
		{
			const float X = (Side == 0) ? kCraneLegX0 : kCraneLegX1;
			AddStaticItem(Meshes.CraneBeam, Materials.PaintOrange,
				FVec3{ X, kCraneHeight - 0.9f, 0.5f * (kCraneNearZ + kCraneFarZ) }, FVec3{},
				FVec3{ 1.0f, 1.0f, 0.75f }, FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, true);
			AddStaticItem(Meshes.CraneBeam, Materials.PaintOrange,
				FVec3{ X, 3.2f, 0.5f * (kCraneNearZ + kCraneFarZ) }, FVec3{}, FVec3{ 1.0f, 0.6f, 0.75f },
				FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, true);
		}
		AddStaticItem(Meshes.CraneBeam, Materials.PaintOrange,
			FVec3{ 0.5f * (kCraneLegX0 + kCraneLegX1), kCraneHeight - 0.9f, kCraneFarZ },
			FVec3{ 0.0f, 1.5708f, 0.0f }, FVec3{ 1.0f, 1.0f, 0.55f },
			FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, true);
		AddStaticItem(Meshes.CraneBeam, Materials.PaintOrange,
			FVec3{ 0.5f * (kCraneLegX0 + kCraneLegX1), kCraneHeight - 0.9f, kCraneNearZ },
			FVec3{ 0.0f, 1.5708f, 0.0f }, FVec3{ 1.0f, 1.0f, 0.55f },
			FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, true);

		// The boom: it cantilevers from the quay out over the water.
		AddStaticItem(Meshes.CraneBoom, Materials.PaintOrange,
			FVec3{ 0.5f * (kCraneLegX0 + kCraneLegX1), kCraneHeight + 0.2f, 33.0f }, FVec3{},
			FVec3{ 1.0f, 1.0f, 1.0f }, FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, true);
		AddStaticItem(Meshes.CraneBoom, Materials.SteelDark,
			FVec3{ 0.5f * (kCraneLegX0 + kCraneLegX1), kCraneHeight + 1.5f, 33.0f }, FVec3{},
			FVec3{ 0.25f, 0.25f, 0.98f }, FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, true);

		// Two diagonal stay struts, so the crane reads as an engineered structure.
		{
			const FPCGMeshData Stay = Geom->MakeStrut(
				FVec3{ 0.5f * (kCraneLegX0 + kCraneLegX1), kCraneHeight + 0.2f, 27.0f },
				FVec3{ 0.5f * (kCraneLegX0 + kCraneLegX1), kCraneHeight - 1.4f, kCraneNearZ }, 0.14f, 6u,
				true);
			AddStaticItem(UploadMesh(Stay, "Jimao.CraneStay"), Materials.PaintOrange, FVec3{}, FVec3{},
				FVec3{ 1.0f, 1.0f, 1.0f }, FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, true);
		}

		// The hoist cable (the trolley + hook themselves are animated per frame).
		{
			const FPCGMeshData Cable = Geom->MakeCylinder(0.03f, 0.03f, 13.0f, 6u, false,
				EPCGPivotType::Bottom, EPCGAxisType::Y);
			AddStaticItem(UploadMesh(Cable, "Jimao.CraneCable"), Materials.SteelBare,
				FVec3{ 10.5f, kCraneHeight + 0.1f, 30.0f }, FVec3{}, FVec3{ 1.0f, 1.0f, 1.0f },
				FVec4{ 0.6f, 0.62f, 0.64f, 1.0f }, false);
		}

		// A red aviation warning lamp on each leg top.
		for (const auto& Leg : Legs)
		{
			AddStaticItem(Meshes.CrateSmall, Materials.EmissiveRed,
				FVec3{ Leg[0], kCraneHeight + 0.2f, Leg[1] }, FVec3{}, FVec3{ 0.10f, 0.10f, 0.10f },
				FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, false);
		}
	}

	// ══════════════════════════════════════════════════════════════════════════════════════
	// 9) The moored cargo ship and the extraction boat.
	// ══════════════════════════════════════════════════════════════════════════════════════
	{
		AddStaticItem(Meshes.ShipHull, Materials.HullPaint, kShipHome, FVec3{}, FVec3{ 1.0f, 1.0f, 1.0f },
			FVec4{ 0.52f, 0.56f, 0.60f, 1.0f }, true);
		AddStaticItem(Meshes.ShipHull, Materials.HullRed, kShipHome + FVec3{ 0.0f, -1.6f, 0.0f },
			FVec3{}, FVec3{ 1.0f, 0.22f, 1.0f }, FVec4{ 0.78f, 0.20f, 0.16f, 1.0f }, true);

		for (int Bay = 0; Bay < 4; ++Bay)
		{
			for (int Row = 0; Row < 2; ++Row)
			{
				AddStaticItem(Meshes.Container40, Materials.PaintTeal,
					kShipHome + FVec3{ -13.0f + static_cast<float>(Bay) * 4.6f, 5.6f,
						-3.6f + static_cast<float>(Row) * 2.6f },
					FVec3{}, FVec3{ 0.62f, 0.85f, 0.85f }, FVec4{ 0.42f, 0.55f, 0.58f, 1.0f }, true);
			}
		}
		AddStaticItem(Meshes.ConcreteSlab, Materials.SteelGalv,
			kShipHome + FVec3{ 14.0f, 5.6f, 0.0f }, FVec3{}, FVec3{ 6.0f, 0.16f, 12.0f },
			FVec4{ 0.72f, 0.74f, 0.72f, 1.0f }, true);
		AddStaticItem(Meshes.Antenna, Materials.SteelBare, kShipHome + FVec3{ 15.6f, 5.7f, 0.0f },
			FVec3{}, FVec3{ 0.7f, 0.7f, 0.7f }, FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, true);

		// The extraction boat (its hull + console are re-emitted, animated, every frame).
		AddStaticItem(Meshes.BoatHull, Materials.PaintWhite, kBoatHome, FVec3{ 0.0f, 1.5708f, 0.0f },
			FVec3{ 1.0f, 1.0f, 1.0f }, FVec4{ 0.88f, 0.90f, 0.92f, 1.0f }, true);
		AddStaticItem(Meshes.BoatConsole, Materials.SteelDark, kBoatHome, FVec3{ 0.0f, 1.5708f, 0.0f },
			FVec3{ 1.0f, 1.0f, 1.0f }, FVec4{ 0.38f, 0.40f, 0.44f, 1.0f }, true);
	}

	// ══════════════════════════════════════════════════════════════════════════════════════
	// 10) The three relay towers.
	// ══════════════════════════════════════════════════════════════════════════════════════
	for (std::size_t Index = 0; Index < Mission.Relays.size(); ++Index)
	{
		FRelayState& Relay = Mission.Relays[Index];
		Relay.Position     = KRelayPositions[Index];
		Relay.Yaw          = KRelayYaws[Index];
		Relay.Index        = static_cast<std::uint32_t>(Index);
		Relay.bCut         = false;
		Relay.CutProgress  = 0.0f;

		AddStaticItem(Meshes.RelayTower, Materials.SteelDark, Relay.Position,
			FVec3{ 0.0f, Relay.Yaw, 0.0f }, FVec3{ 1.0f, 1.0f, 1.0f },
			FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, true);
		AddColliderCentred(Relay.Position + FVec3{ 0.0f, 2.6f, 0.0f }, FVec3{ 0.62f, 2.6f, 0.62f },
			ESurfaceType::Metal, 80u + static_cast<std::uint32_t>(Index));
		AddStaticItem(Meshes.ConcreteSlab, Materials.Hazard, Relay.Position,
			FVec3{ 0.0f, Relay.Yaw, 0.0f }, FVec3{ 1.9f, 0.28f, 1.9f },
			FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, true);
	}

	// ══════════════════════════════════════════════════════════════════════════════════════
	// 11) The boundary: a chain-link fence around the whole apron.
	// ══════════════════════════════════════════════════════════════════════════════════════
	{
		const FVec4 FenceTint{ 0.36f, 0.40f, 0.38f, 1.0f };
		for (float X = -37.0f; X <= 29.0f; X += 3.0f)
		{
			AddStaticItem(Meshes.FencePanel, Materials.SteelGalv, FVec3{ X, 0.0f, -31.4f }, FVec3{},
				FVec3{ 1.0f, 1.4f, 1.0f }, FenceTint, true);
		}
		AddCollider(FVec3{ -38.0f, 0.0f, -31.6f }, FVec3{ 30.0f, 2.8f, -31.2f }, ESurfaceType::Metal,
			95u);
		for (float Z = -31.0f; Z <= 22.0f; Z += 3.2f)
		{
			AddStaticItem(Meshes.FencePanel, Materials.SteelGalv, FVec3{ -37.2f, 0.0f, Z },
				FVec3{ 0.0f, 1.5708f, 0.0f }, FVec3{ 1.0f, 1.4f, 1.0f }, FenceTint, true);
			AddStaticItem(Meshes.FencePanel, Materials.SteelGalv, FVec3{ 29.4f, 0.0f, Z },
				FVec3{ 0.0f, 1.5708f, 0.0f }, FVec3{ 1.0f, 1.4f, 1.0f }, FenceTint, true);
		}
		AddCollider(FVec3{ -37.4f, 0.0f, -31.0f }, FVec3{ -37.0f, 2.8f, 22.0f }, ESurfaceType::Metal,
			95u);
		AddCollider(FVec3{ 29.2f, 0.0f, -31.0f }, FVec3{ 29.6f, 2.8f, 22.0f }, ESurfaceType::Metal, 95u);
	}

	MAHO_LOG_INFO("JimaoWorld", "berth 04 built: {} static draws, {} colliders, {} prop types",
		StaticItems.size(), Physics != nullptr ? Physics->GetBoxCount() : 0u, KJimaoPropTypeCount);
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Prop placement
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoWorldModule::PlaceProp(EJimaoPropType Type, const FVec3& Position, float Yaw,
	const FVec4& Tint, bool bCollide, const FVec3& Scale)
{
	const FJimaoPropDesc& Desc = PropDescs[static_cast<std::size_t>(Type)];
	if (Desc.MeshId == KInvalidMeshId)
	{
		return;
	}
	AddStaticItem(Desc.MeshId, Desc.Material, Position, FVec3{ 0.0f, Yaw, 0.0f }, Scale, Tint, true);
	if (!bCollide || Desc.HalfExtents.X <= 0.0f)
	{
		return;
	}
	// A yaw-rotated box is approximated by its enclosing axis-aligned extents: the harbour never
	// rotates a prop by more than 15 degrees, so this stays within a few centimetres.
	const float Cos    = std::fabs(std::cos(Yaw));
	const float Sin    = std::fabs(std::sin(Yaw));
	const FVec3 Local{ Desc.HalfExtents.X * Scale.X, Desc.HalfExtents.Y * Scale.Y,
		Desc.HalfExtents.Z * Scale.Z };
	const FVec3 Extent{ Local.X * Cos + Local.Z * Sin, Local.Y, Local.X * Sin + Local.Z * Cos };
	const FVec3 Offset = FVec3{ Desc.CenterOffset.X * Scale.X, Desc.CenterOffset.Y * Scale.Y,
		Desc.CenterOffset.Z * Scale.Z };
	AddColliderCentred(Position + Offset, Extent, Desc.SurfaceType,
		static_cast<std::uint32_t>(Type) + 1u);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// The animated landmarks
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoWorldModule::BuildLandmarkFrame(std::vector<FJimaoDrawItem>& Out, float TimeNow)
{
	const auto Push = [&Out](std::uint32_t MeshId, std::uint32_t MaterialId, const FVec3& Position,
		const FVec3& Euler, const FVec3& Scale, const FVec4& Tint, bool bCastShadow)
	{
		if (MeshId == KInvalidMeshId)
		{
			return;
		}
		FJimaoDrawItem Item{};
		Item.MeshId      = MeshId;
		Item.MaterialId  = MaterialId;
		Item.Model       = FMat4::MakeTRS(Position, Euler, Scale);
		Item.ColorTint   = Tint;
		Item.bCastShadow = bCastShadow;
		Out.push_back(Item);
	};

	// ── the crane trolley runs along the boom, trailing a swaying hook ─────────────────────
	{
		const float Travel   = 0.5f + 0.5f * std::sin(TimeNow * 0.12f);
		const float TrolleyZ = 24.0f + Travel * 12.0f;
		Push(Meshes.CraneTrolley, Materials.PaintYellow, FVec3{ 10.5f, kCraneHeight + 0.1f, TrolleyZ },
			FVec3{}, FVec3{ 1.0f, 1.0f, 1.0f }, FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, true);

		const float Sway = std::sin(TimeNow * 0.75f) * 0.10f;
		Push(Meshes.CraneHook, Materials.SteelDark,
			FVec3{ 10.5f + Sway * 2.4f, kCraneHeight - 4.6f, TrolleyZ + Sway * 1.2f },
			FVec3{ Sway * 0.4f, 0.0f, Sway * 0.4f }, FVec3{ 1.0f, 1.0f, 1.0f },
			FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, true);
	}

	// ── the ship's radar sweep + its deck lamps ────────────────────────────────────────────
	Push(Meshes.ShipRadar, Materials.SteelGalv, kShipHome + FVec3{ 0.0f, 8.4f, -0.4f },
		FVec3{ 0.0f, TimeNow * 0.6f, 0.0f }, FVec3{ 1.0f, 1.0f, 1.0f },
		FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, true);
	Push(Meshes.ShipBridge, Materials.HullPaint, kShipHome + FVec3{ -15.5f, 5.6f, 0.0f }, FVec3{},
		FVec3{ 1.0f, 1.0f, 1.0f }, FVec4{ 0.86f, 0.86f, 0.84f, 1.0f }, true);
	for (int Lamp = 0; Lamp < 4; ++Lamp)
	{
		Push(Meshes.CrateSmall, Materials.EmissiveWhite,
			kShipHome + FVec3{ -8.0f + static_cast<float>(Lamp) * 5.0f, 9.2f, 0.0f }, FVec3{},
			FVec3{ 0.10f, 0.10f, 0.10f }, FVec4{ 1.0f, 0.94f, 0.80f, 1.0f }, false);
	}

	// ── the extraction boat bobbing on the swell ───────────────────────────────────────────
	{
		const float Heave    = std::sin(TimeNow * 0.9f) * 0.12f;
		const float Roll     = std::sin(TimeNow * 0.7f + 0.8f) * 0.035f;
		const float YawBob   = std::sin(TimeNow * 0.31f) * 0.03f;
		const FVec3 Position = kBoatHome + FVec3{ 0.0f, Heave, 0.0f };
		Push(Meshes.BoatHull, Materials.PaintWhite, Position, FVec3{ Roll, 1.5708f + YawBob, 0.0f },
			FVec3{ 1.0f, 1.0f, 1.0f }, FVec4{ 0.88f, 0.90f, 0.92f, 1.0f }, true);
		Push(Meshes.BoatConsole, Materials.SteelDark, Position, FVec3{ Roll, 1.5708f + YawBob, 0.0f },
			FVec3{ 1.0f, 1.0f, 1.0f }, FVec4{ 0.38f, 0.40f, 0.44f, 1.0f }, true);

		// The extraction beacon: dark until the three relays are down, then a hard strobing light.
		if (Mission.bExtractionOpen)
		{
			const float Strobe = (std::fmod(TimeNow, 0.8f) < 0.16f) ? 1.0f : 0.30f;
			Push(Meshes.CrateSmall, Materials.EmissiveTeal, Position + FVec3{ 0.0f, 2.30f, 0.0f },
				FVec3{}, FVec3{ 0.18f, 0.18f, 0.18f }, FVec4{ Strobe, Strobe, Strobe, 1.0f }, false);
			Push(Meshes.RelayCore, Materials.EmissiveTeal, Position + FVec3{ 0.0f, 1.60f, 0.0f },
				FVec3{ 0.0f, TimeNow * 1.4f, 0.0f }, FVec3{ 0.22f, 0.22f, 0.22f },
				FVec4{ 0.6f, 1.0f, 1.0f, 1.0f }, false);
		}
	}

	// ── the three relays: a spinning core + a status lamp (amber live, teal cut) ───────────
	for (const FRelayState& Relay : Mission.Relays)
	{
		const float Spin     = Relay.bCut ? (TimeNow * 0.22f) : (TimeNow * 1.35f);
		const FVec4 CoreTint = Relay.bCut ? FVec4{ 0.35f, 1.0f, 0.88f, 1.0f }
										  : FVec4{ 1.0f, 0.62f, 0.24f, 1.0f };
		Push(Meshes.RelayCore, Relay.bCut ? Materials.EmissiveTeal : Materials.EmissiveAmber,
			Relay.Position + FVec3{ 0.0f, 5.95f, 0.0f }, FVec3{ 0.0f, Spin, 0.0f },
			FVec3{ 1.0f, 1.0f, 1.0f }, CoreTint, false);

		const float Blink = Relay.bCut
			? (0.20f + 0.10f * std::sin(TimeNow * 2.0f))
			: (0.55f + 0.45f * std::sin(TimeNow * (4.5f + Relay.AlarmPulse * 6.0f)));
		Push(Meshes.CrateSmall, Relay.bCut ? Materials.EmissiveTeal : Materials.EmissiveRed,
			Relay.Position + FVec3{ 0.0f, 6.62f, 0.0f }, FVec3{}, FVec3{ 0.16f, 0.16f, 0.16f },
			FVec4{ Blink, Blink, Blink, 1.0f }, false);

		// A hazard frame at the foot of each tower.
		Push(Meshes.Pallet, Materials.Hazard, Relay.Position + FVec3{ 0.0f, 0.02f, 0.0f },
			FVec3{ 0.0f, Relay.Yaw, 0.0f }, FVec3{ 1.8f, 1.0f, 1.8f },
			FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, false);
	}
}

} // namespace Maho::Jimao

