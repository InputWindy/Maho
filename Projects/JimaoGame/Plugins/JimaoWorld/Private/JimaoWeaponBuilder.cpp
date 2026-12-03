/// @file
/// @brief The first-person PAC-9 assault rifle, the tactical gloves and the whole shooting feel.
///
/// The rifle is a split part set (receiver / rail / barrel / flash hider / magazine / grip / stock /
/// holo-sight frame / lens) so the view-model can animate the parts independently, exactly like the
/// reference weapon: the magazine drops out of the well during a reload, the charging handle rides
/// back with the bolt, and the whole gun lags behind the camera with a critically damped spring.
///
/// Every mesh is procedural (`PCGGeom::MakeExtrudedPolygon` for the hard-surface profiles,
/// `MakeLathe` / `MakeCylinder` for the barrel group), and every material is a `PCGMaterial` preset:
/// there is no weapon model file and no texture file anywhere.
///
/// Gun space convention: `+X` = forward (toward the muzzle), `+Y` = up, `+Z` = right. The view-model
/// matrix rotates that into camera space with a `+90 deg` yaw, which maps gun `+X` to camera `-Z`.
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

/// @brief Rounds per minute -> seconds between shots.
[[nodiscard]] float FireInterval(float Rpm) noexcept
{
	return 60.0f / (std::max)(60.0f, Rpm);
}

} // namespace

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Content
// ══════════════════════════════════════════════════════════════════════════════════════════════

bool FJimaoWorldModule::BuildWeaponContent()
{
	if (Geom == nullptr || Jimao == nullptr)
	{
		return false;
	}

	// ── the three pure-emission materials the harbour / hostiles tint with ──────────────────
	Materials.EmissiveAmber = Jimao->RegisterEmissiveMaterial(FVec3{ 1.0f, 0.46f, 0.12f }, 9.0f);
	Materials.EmissiveRed   = Jimao->RegisterEmissiveMaterial(FVec3{ 1.0f, 0.16f, 0.10f }, 7.0f);
	Materials.EmissiveTeal  = Jimao->RegisterEmissiveMaterial(FVec3{ 0.20f, 1.0f, 0.78f }, 6.0f);
	Materials.EmissiveWhite = Jimao->RegisterEmissiveMaterial(FVec3{ 1.0f, 0.96f, 0.86f }, 5.0f);

	// ── receiver: a chamfered extrusion with the trigger-guard / magwell hole ───────────────
	{
		FPCGExtrudeDesc Receiver{};
		Receiver.Contour = { FVec2{ -0.28f, -0.045f }, FVec2{ 0.30f, -0.045f }, FVec2{ 0.34f, 0.005f },
			FVec2{ 0.34f, 0.048f }, FVec2{ 0.10f, 0.062f }, FVec2{ -0.06f, 0.062f },
			FVec2{ -0.20f, 0.082f }, FVec2{ -0.28f, 0.062f } };
		// The ejection-port / trigger-guard cut-out: one small rectangular hole through the receiver.
		Receiver.Holes.push_back({ FVec2{ -0.02f, -0.040f }, FVec2{ 0.09f, -0.040f },
			FVec2{ 0.09f, -0.004f }, FVec2{ -0.02f, -0.004f } });
		Receiver.Depth        = 0.078f;
		Receiver.BevelSize    = 0.006f;
		Receiver.bHardEdgeNormals = true;
		FPCGMeshData Mesh = Geom->MakeExtrudedPolygon(Receiver);
		// Centre the extrusion across the weapon's width (the profile extrudes from z = 0 to +Depth).
		FPCGTransform Centre{};
		Centre.Position = FVec3{ 0.0f, 0.0f, -0.039f };
		Geom->TransformMesh(Mesh, Centre);
		Meshes.Pac9Receiver = UploadMesh(Mesh, "Jimao.Pac9Receiver");
	}

	// ── the 49-tooth picatinny rail (one box: the teeth are a texture, not 49 meshes) ───────
	{
		FPCGMeshData Mesh = Geom->MakeBeveledBox(0.44f, 0.030f, 0.056f, 0.006f, EPCGPivotType::Center);
		FPCGTransform Offset{};
		Offset.Position = FVec3{ 0.02f, 0.075f, 0.0f };
		Geom->TransformMesh(Mesh, Offset);
		Meshes.Pac9Rail = UploadMesh(Mesh, "Jimao.Pac9Rail");
	}

	// ── barrel: a lathed chamber + a slim tube, both lying along `+X` ───────────────────────
	{
		FPCGMeshData Mesh = Geom->MakeCylinder(0.0125f, 0.0145f, 0.34f, 12u, false,
			EPCGPivotType::Center, EPCGAxisType::X);
		FPCGTransform Offset{};
		Offset.Position = FVec3{ 0.30f, 0.012f, 0.0f };
		Geom->TransformMesh(Mesh, Offset);
		Meshes.Pac9Barrel = UploadMesh(Mesh, "Jimao.Pac9Barrel");
	}

	// ── flash hider: a lathed birdcage with three slots (the profile notches read as slots) ─
	{
		const std::vector<FPCGLathePoint> Profile{ { 0.026f, 0.0f }, { 0.026f, 0.010f },
			{ 0.021f, 0.014f }, { 0.021f, 0.030f }, { 0.026f, 0.034f }, { 0.026f, 0.062f },
			{ 0.018f, 0.068f }, { 0.0f, 0.068f } };
		FPCGMeshData Mesh = Geom->MakeLathe(Profile, 10u, 0.55f);
		// The lathe builds around `+Y`; rotate it onto `+X` and move it to the muzzle.
		FPCGTransform Rotate{};
		Rotate.RotationEuler = FVec3{ 0.0f, 0.0f, -1.5707964f };
		Geom->TransformMesh(Mesh, Rotate);
		FPCGTransform Offset{};
		Offset.Position = FVec3{ 0.50f, 0.012f, 0.0f };
		Geom->TransformMesh(Mesh, Offset);
		Meshes.Pac9Muzzle = UploadMesh(Mesh, "Jimao.Pac9Muzzle");
	}

	// ── magazine: a curved box extrusion, pivot at the magwell so the reload can drop it ────
	{
		FPCGExtrudeDesc Magazine{};
		Magazine.Contour = { FVec2{ -0.040f, 0.0f }, FVec2{ 0.040f, 0.0f }, FVec2{ 0.062f, -0.185f },
			FVec2{ 0.030f, -0.215f }, FVec2{ -0.030f, -0.215f }, FVec2{ -0.020f, -0.120f } };
		Magazine.Depth     = 0.072f;
		Magazine.BevelSize = 0.005f;
		FPCGMeshData Mesh = Geom->MakeExtrudedPolygon(Magazine);
		FPCGTransform Offset{};
		Offset.Position = FVec3{ -0.02f, -0.035f, -0.036f };
		Geom->TransformMesh(Mesh, Offset);
		Meshes.Pac9Magazine = UploadMesh(Mesh, "Jimao.Pac9Magazine");
	}

	// ── pistol grip ────────────────────────────────────────────────────────────────────────
	{
		FPCGExtrudeDesc Grip{};
		Grip.Contour = { FVec2{ -0.040f, 0.0f }, FVec2{ 0.036f, 0.0f }, FVec2{ 0.010f, -0.130f },
			FVec2{ -0.060f, -0.130f } };
		Grip.Depth     = 0.058f;
		Grip.BevelSize = 0.006f;
		FPCGMeshData Mesh = Geom->MakeExtrudedPolygon(Grip);
		FPCGTransform Offset{};
		Offset.Position = FVec3{ -0.16f, -0.040f, -0.029f };
		Geom->TransformMesh(Mesh, Offset);
		Meshes.Pac9Grip = UploadMesh(Mesh, "Jimao.Pac9Grip");
	}

	// ── collapsible stock ──────────────────────────────────────────────────────────────────
	{
		FPCGExtrudeDesc Stock{};
		Stock.Contour = { FVec2{ -0.26f, 0.050f }, FVec2{ -0.02f, 0.050f }, FVec2{ -0.02f, -0.010f },
			FVec2{ -0.20f, -0.030f }, FVec2{ -0.30f, -0.030f }, FVec2{ -0.32f, 0.090f },
			FVec2{ -0.26f, 0.090f } };
		Stock.Depth     = 0.050f;
		Stock.BevelSize = 0.005f;
		FPCGMeshData Mesh = Geom->MakeExtrudedPolygon(Stock);
		FPCGTransform Offset{};
		Offset.Position = FVec3{ 0.0f, 0.0f, -0.025f };
		Geom->TransformMesh(Mesh, Offset);
		Meshes.Pac9Stock = UploadMesh(Mesh, "Jimao.Pac9Stock");
	}

	// ── holo-sight frame: a rectangular hood with a rectangular window ─────────────────────
	{
		FPCGExtrudeDesc Sight{};
		Sight.Contour = { FVec2{ -0.052f, -0.050f }, FVec2{ 0.052f, -0.050f }, FVec2{ 0.052f, 0.050f },
			FVec2{ -0.052f, 0.050f } };
		Sight.Holes.push_back({ FVec2{ -0.036f, -0.034f }, FVec2{ 0.036f, -0.034f },
			FVec2{ 0.036f, 0.034f }, FVec2{ -0.036f, 0.034f } });
		Sight.Depth     = 0.030f;
		Sight.BevelSize = 0.004f;
		FPCGMeshData Mesh = Geom->MakeExtrudedPolygon(Sight);
		FPCGTransform Offset{};
		Offset.Position = FVec3{ 0.055f, 0.128f, -0.015f };
		Geom->TransformMesh(Mesh, Offset);
		Meshes.Pac9SightFrame = UploadMesh(Mesh, "Jimao.Pac9SightFrame");
	}

	// ── the holo lens card (a thin, alpha-blended pane the shader projects the reticle on) ──
	{
		FPCGMeshData Mesh = Geom->MakeBox(0.070f, 0.062f, 0.003f, EPCGPivotType::Center);
		FPCGTransform Offset{};
		Offset.Position = FVec3{ 0.055f, 0.128f, -0.001f };
		Geom->TransformMesh(Mesh, Offset);
		Meshes.Pac9Lens = UploadMesh(Mesh, "Jimao.Pac9Lens");
	}

	// ── the tactical gloves: a palm block, four fingers, a thumb and the cuff ──────────────
	{
		const auto BuildGlove = [this](bool bLeft)
		{
			std::vector<FPCGMeshData> Parts;
			const float Side = bLeft ? -1.0f : 1.0f;

			FPCGMeshData Palm = Geom->MakeBeveledBox(0.085f, 0.052f, 0.105f, 0.014f,
				EPCGPivotType::Center);
			FPCGTransform PalmOffset{};
			PalmOffset.Position = FVec3{ 0.0f, 0.0f, 0.0f };
			Geom->TransformMesh(Palm, PalmOffset);
			Parts.push_back(Palm);

			for (int Finger = 0; Finger < 4; ++Finger)
			{
				FPCGMeshData FingerMesh = Geom->MakeBeveledBox(0.026f, 0.024f, 0.062f, 0.008f,
					EPCGPivotType::Center);
				FPCGTransform Offset{};
				Offset.Position = FVec3{ 0.0f, 0.020f - static_cast<float>(Finger) * 0.016f,
					-0.074f - static_cast<float>(Finger % 2) * 0.004f };
				Offset.RotationEuler = FVec3{ 0.22f, 0.0f, 0.0f };
				Geom->TransformMesh(FingerMesh, Offset);
				Parts.push_back(FingerMesh);
			}

			FPCGMeshData Thumb = Geom->MakeBeveledBox(0.028f, 0.026f, 0.060f, 0.009f,
				EPCGPivotType::Center);
			FPCGTransform ThumbOffset{};
			ThumbOffset.Position    = FVec3{ Side * 0.040f, -0.020f, -0.030f };
			ThumbOffset.RotationEuler = FVec3{ 0.0f, Side * 0.7f, 0.0f };
			Geom->TransformMesh(Thumb, ThumbOffset);
			Parts.push_back(Thumb);

			FPCGMeshData Cuff = Geom->MakeCylinder(0.048f, 0.052f, 0.075f, 10u, false,
				EPCGPivotType::Center, EPCGAxisType::X);
			FPCGTransform CuffOffset{};
			CuffOffset.Position = FVec3{ 0.0f, 0.0f, 0.088f };
			CuffOffset.RotationEuler = FVec3{ 1.5707964f, 0.0f, 0.0f };
			Geom->TransformMesh(Cuff, CuffOffset);
			Parts.push_back(Cuff);

			return Geom->MergeMeshes(Parts);
		};

		Meshes.GloveLeft  = UploadMesh(BuildGlove(true), "Jimao.GloveLeft");
		Meshes.GloveRight = UploadMesh(BuildGlove(false), "Jimao.GloveRight");

		FPCGMeshData Sleeve = Geom->MakeCylinder(0.058f, 0.066f, 0.30f, 10u, true,
			EPCGPivotType::Center, EPCGAxisType::X);
		FPCGTransform SleeveOffset{};
		SleeveOffset.Position = FVec3{ 0.0f, 0.0f, 0.20f };
		Geom->TransformMesh(Sleeve, SleeveOffset);
		Meshes.Sleeve = UploadMesh(Sleeve, "Jimao.Sleeve");
	}

	if (Meshes.Pac9Receiver == KInvalidMeshId || Meshes.Pac9Barrel == KInvalidMeshId)
	{
		MAHO_LOG_ERROR("JimaoWorld", "a PAC-9 mesh failed to upload");
		return false;
	}
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Ballistics
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoWorldModule::FireWeaponRound()
{
	if (Physics == nullptr)
	{
		return;
	}

	++Weapon.ShotsFired;
	--Weapon.AmmoInMag;
	Weapon.FireCooldown = FireInterval(Tuning.WeaponRpm);
	Weapon.MuzzleFlashTimer = 0.045f;
	Weapon.BoltBack = 1.0f;
	Weapon.ShellTimer = 0.0f;

	// ── recoil: a physical pitch kick on the controller plus a view-model kick ──────────────
	const float KickScale = 1.0f - Weapon.AdsFactor * 0.42f;
	Player.Pitch += (0.0085f + Random01() * 0.0045f) * KickScale;
	Player.Pitch = (std::min)(Player.Pitch, 1.50f);
	Player.Yaw += (Random01() - 0.5f) * 0.0045f * KickScale;
	Weapon.RecoilKick += 0.055f * KickScale;
	Weapon.RecoilPitch = (std::min)(0.20f, Weapon.RecoilPitch + 0.030f * KickScale);

	// ── the round's direction: the aim cone widens while moving and while hip-firing ───────
	// The basis comes straight from the player's yaw/pitch, NOT from `CameraForward`: the camera matrix is
	// refreshed at the END of the frame, so aiming with it would fire one presented frame behind the
	// crosshair (very visible under `--autoplay`, where one frame is many simulated substeps).
	const float AimPitch = (std::max)(-1.50f, (std::min)(1.50f, Player.Pitch));
	const FVec3 AimForward{ std::sin(Player.Yaw) * std::cos(AimPitch), std::sin(AimPitch),
		-cos(Player.Yaw) * std::cos(AimPitch) };
	const FVec3 AimRight{ std::cos(Player.Yaw), 0.0f, std::sin(Player.Yaw) };
	const FVec3 AimUp = AimRight.Cross(AimForward);

	const float MoveFactor = (std::fabs(Player.Velocity.X) + std::fabs(Player.Velocity.Z)) > 1.5f
		? 1.0f
		: 0.0f;
	const float Spread = Weapon.Spread + MoveFactor * 0.004f;
	const FVec3 Dir = (AimForward + AimRight * ((Random01() - 0.5f) * Spread)
						  + AimUp * ((Random01() - 0.5f) * Spread))
						  .Normalized();

	// ── the muzzle's world position (also the tracer's origin and the audio's position) ────
	const FVec3 Muzzle = CameraPos + AimForward * 0.72f
		+ AimRight * (0.13f - Weapon.AdsFactor * 0.10f)
		- AimUp * (0.10f - Weapon.AdsFactor * 0.06f);
	Weapon.MuzzleWorld   = Muzzle;
	Weapon.MuzzleForward = Dir;

	PlaySfx(EPCGSoundType::RifleShot, Muzzle, 0.95f, 0.98f + Random01() * 0.05f, false);
	PlaySfx(EPCGSoundType::RifleTailOut, Muzzle, 0.35f, 1.0f, true, 6.0f, 90.0f);

	// ── world hit-scan ────────────────────────────────────────────────────────────────────
	FRaycastHit Hit{};
	const bool  bHitWorld = Physics->Raycast(CameraPos, Dir, 220.0f, Hit, 0xFFFFFFFFu);
	float       Distance  = bHitWorld ? Hit.Distance : 220.0f;

	// ── hostile hit-scan: every live machine is a body sphere plus a smaller weak-point sphere ─
	std::int32_t HitEnemy  = -1;
	bool         bWeakHit  = false;
	FVec3        HitPoint  = bHitWorld ? Hit.Point : (CameraPos + Dir * 60.0f);
	float        BestT     = Distance;

	const auto RaySphere = [](const FVec3& Origin, const FVec3& Direction, const FVec3& Centre,
							   float Radius, float& OutT) -> bool
	{
		const FVec3 ToCentre = Centre - Origin;
		const float Along    = ToCentre.Dot(Direction);
		if (Along < 0.0f)
		{
			return false;
		}
		const FVec3  Closest = Origin + Direction * Along;
		const float   Dist2  = (Centre - Closest).LengthSq();
		if (Dist2 > Radius * Radius)
		{
			return false;
		}
		const float Half = std::sqrt((std::max)(0.0f, Radius * Radius - Dist2));
		OutT = Along - Half;
		return OutT > 0.0f;
	};

	for (std::size_t Index = 0; Index < Enemies.size(); ++Index)
	{
		FJimaoEnemyState& Enemy = Enemies[Index];
		if (!Enemy.bAlive)
		{
			continue;
		}
		const bool  bGull = (Enemy.ClassType == EJimaoEnemyClassType::Gull);
		const FVec3 BodyCentre = Enemy.Position + FVec3{ 0.0f, bGull ? 0.0f : 0.62f, 0.0f };
		const FVec3 WeakCentre = Enemy.Position + FVec3{ 0.0f, bGull ? 0.06f : 0.92f, 0.0f };
		const float BodyRadius = bGull ? 0.46f : 0.52f;
		const float WeakRadius = bGull ? 0.22f : 0.24f;

		float BodyT = 0.0f;
		float WeakT = 0.0f;
		const bool bBody = RaySphere(CameraPos, Dir, BodyCentre, BodyRadius, BodyT);
		const bool bWeak = RaySphere(CameraPos, Dir, WeakCentre, WeakRadius, WeakT);
		const float Candidate = bWeak ? (std::min)(bWeak ? WeakT : 1.0e9f, bBody ? BodyT : 1.0e9f)
									  : (bBody ? BodyT : 1.0e9f);
		if (!bBody && !bWeak)
		{
			continue;
		}
		if (Candidate < BestT)
		{
			BestT    = Candidate;
			HitEnemy = static_cast<std::int32_t>(Index);
			bWeakHit = bWeak && (!bBody || WeakT <= BodyT + 1.0e-3f);
			HitPoint = CameraPos + Dir * Candidate;
		}
	}

	if (HitEnemy >= 0)
	{
		++Weapon.ShotsHit;
		HitMarkerTimer = 0.22f;
		bLastHitWasCrit = bWeakHit;
		const float Falloff = (BestT > 40.0f) ? 0.8f : 1.0f;
		DamageEnemy(static_cast<std::size_t>(HitEnemy), Tuning.WeaponDamage * Falloff, HitPoint,
			bWeakHit);
		Distance = BestT;
	}
	else if (bHitWorld)
	{
		// Surface impacts: sparks, a puff of dust, a decal and the matching impact voice.
		EPCGSoundType ImpactSound = EPCGSoundType::ImpactConcrete;
		switch (Hit.SurfaceType)
		{
		case ESurfaceType::Metal:
			ImpactSound = EPCGSoundType::ImpactMetal;
			break;
		case ESurfaceType::Wood:
			ImpactSound = EPCGSoundType::ImpactWood;
			break;
		case ESurfaceType::Water:
			ImpactSound = EPCGSoundType::ImpactWater;
			break;
		case ESurfaceType::Glass:
			ImpactSound = EPCGSoundType::ImpactGlass;
			break;
		default:
			ImpactSound = EPCGSoundType::ImpactConcrete;
			break;
		}
		PlaySfx(ImpactSound, Hit.Point, 0.42f, 0.94f + Random01() * 0.14f, true, 5.0f, 55.0f);
		if (Hit.SurfaceType == ESurfaceType::Metal && Random01() > 0.7f)
		{
			PlaySfx(EPCGSoundType::Ricochet, Hit.Point, 0.34f, 1.0f + Random01() * 0.2f, true, 5.0f,
				55.0f);
		}

		for (int Spark = 0; Spark < 4; ++Spark)
		{
			FJimaoParticle Particle{};
			Particle.Pos          = Hit.Point + Hit.Normal * 0.02f;
			Particle.Size         = 0.022f;
			Particle.AxisOrNormal = Hit.Normal;
			Particle.ColorHdr     = FVec4{ 3.2f, 1.9f, 0.85f, 1.0f };
			Particle.Type         = EJimaoParticleType::AdditiveSpark;
			Particle.AtlasFrame   = 2.0f;
			const FVec3 Spray = (Hit.Normal + FVec3{ (Random01() - 0.5f) * 1.6f,
									 (Random01() - 0.5f) * 1.6f, (Random01() - 0.5f) * 1.6f })
									.Normalized();
			SpawnEffect(Particle, Spray * (2.4f + Random01() * 3.4f), 0.22f + Random01() * 0.18f, 6.0f,
				1.4f, 0.008f);
		}

		FJimaoParticle Dust{};
		Dust.Pos          = Hit.Point + Hit.Normal * 0.03f;
		Dust.Size         = 0.10f;
		Dust.AxisOrNormal = FVec3{ 0.0f, 1.0f, 0.0f };
		Dust.ColorHdr     = FVec4{ 0.44f, 0.42f, 0.38f, 0.55f };
		Dust.Type         = EJimaoParticleType::SmokeLit;
		Dust.AtlasFrame   = static_cast<float>(Random01() * 7.0f);
		Dust.Extra        = 0.6f;
		SpawnEffect(Dust, Hit.Normal * 0.55f + FVec3{ 0.0f, 0.22f, 0.0f }, 0.9f, 0.2f, 2.2f, 0.42f,
			0.6f);

		FJimaoParticle Decal{};
		Decal.Pos          = Hit.Point + Hit.Normal * 0.006f;
		Decal.Size         = 0.055f;
		Decal.AxisOrNormal = Hit.Normal;
		Decal.ColorHdr     = FVec4{ 0.05f, 0.045f, 0.04f, 0.95f };
		Decal.Type         = EJimaoParticleType::Decal;
		Decal.AtlasFrame   = (Hit.SurfaceType == ESurfaceType::Metal) ? 1.0f : 0.0f;
		SpawnEffect(Decal, FVec3{}, 9.0f, 0.0f, 0.0f, 0.055f);
	}

	// ── the tracer: a short additive beam from the muzzle to the impact ────────────────────
	{
		FJimaoParticle Tracer{};
		const FVec3 Start = Muzzle;
		const FVec3 End   = CameraPos + Dir * Distance;
		const FVec3 Axis  = (End - Start);
		const float Length = (std::max)(0.4f, Axis.Length());
		Tracer.Pos          = Start + Axis * 0.5f;
		Tracer.Size         = 0.020f;
		Tracer.AxisOrNormal = Axis.Normalized();
		Tracer.ColorHdr     = FVec4{ 5.4f, 2.7f, 1.3f, 1.0f };
		Tracer.Type         = EJimaoParticleType::TracerBeam;
		Tracer.Extra        = Length;
		SpawnEffect(Tracer, FVec3{}, 0.055f, 0.0f, 0.0f, 0.020f);
	}

	// ── the ejected case: a tumbling brass spark behind the shooter's shoulder ─────────────
	{
		FJimaoParticle Shell{};
		Shell.Pos          = CameraPos + CameraRight * 0.30f + CameraUp * 0.05f;
		Shell.Size         = 0.014f;
		Shell.ColorHdr     = FVec4{ 1.5f, 1.05f, 0.35f, 1.0f };
		Shell.Type         = EJimaoParticleType::AdditiveSpark;
		Shell.AtlasFrame   = 1.0f;
		const FVec3 Eject = (CameraRight * (2.2f + Random01()) + CameraUp * (1.3f + Random01())
								+ CameraForward * -0.4f)
								.Normalized();
		SpawnEffect(Shell, Eject * 3.2f, 0.55f, 9.0f, 0.6f, 0.012f, 6.0f);
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Per-substep weapon state
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoWorldModule::UpdateWeapon(float Dt)
{
	if (Dt <= 0.0f)
	{
		return;
	}

	// ── reload ────────────────────────────────────────────────────────────────────────────
	if (Weapon.bReloadRequested)
	{
		Weapon.bReloadRequested = false;
		if (!Weapon.bReloading && Weapon.AmmoInMag < 30u && Weapon.AmmoReserve > 0u)
		{
			Weapon.bReloading = true;
			Weapon.ReloadTimer = Tuning.WeaponReloadSeconds;
			Weapon.ReloadStage = 0.0f;
			PlaySfx(EPCGSoundType::ReloadMagOut, CameraPos, 0.55f, 1.0f, false);
		}
	}
	if (Weapon.bReloading)
	{
		Weapon.ReloadTimer -= Dt;
		const float Progress = 1.0f - (std::max)(0.0f, Weapon.ReloadTimer) / Tuning.WeaponReloadSeconds;

		// Three-stage audio: magazine out -> magazine in -> bolt release.
		if (Weapon.ReloadStage < 1.0f && Progress > 0.42f)
		{
			Weapon.ReloadStage = 1.0f;
			PlaySfx(EPCGSoundType::ReloadMagIn, CameraPos, 0.55f, 1.0f, false);
		}
		if (Weapon.ReloadStage < 2.0f && Progress > 0.86f)
		{
			Weapon.ReloadStage = 2.0f;
			PlaySfx(EPCGSoundType::ReloadBolt, CameraPos, 0.6f, 1.0f, false);
		}
		if (Weapon.ReloadTimer <= 0.0f)
		{
			const std::uint32_t Wanted = 30u - Weapon.AmmoInMag;
			const std::uint32_t Taken  = (std::min)(Wanted, Weapon.AmmoReserve);
			Weapon.AmmoInMag += Taken;
			Weapon.AmmoReserve -= Taken;
			Weapon.bReloading = false;
			Weapon.ReloadTimer = 0.0f;
		}
	}

	// ── fire cadence ─────────────────────────────────────────────────────────────────────
	Weapon.FireCooldown = (std::max)(0.0f, Weapon.FireCooldown - Dt);
	const bool bWantFire = Input.bFire && !Weapon.bReloading && Weapon.MeleeTimer <= 0.0f;
	if (bWantFire && Weapon.FireCooldown <= 0.0f)
	{
		if (Weapon.AmmoInMag > 0u)
		{
			FireWeaponRound();
		}
		else
		{
			Weapon.FireCooldown = 0.28f;
			PlaySfx(EPCGSoundType::UiClick, CameraPos, 0.28f, 1.6f, false);
		}
	}

	// ── ADS blend (holster the sight when sprinting or reloading) ──────────────────────────
	const bool  bWantAds = Input.bAds && !Weapon.bReloading && !Input.bSprint;
	const float AdsTarget = bWantAds ? 1.0f : 0.0f;
	Weapon.AdsFactor = Weapon.AdsFactor + (AdsTarget - Weapon.AdsFactor) * (std::min)(1.0f, Dt * 9.0f);

	// ── the spring-damped sway: the gun lags behind the camera and breathes ───────────────
	Weapon.SwayTargetX = (std::max)(-1.0f, (std::min)(1.0f, -Input.MouseDeltaX * 0.02f
		- Player.Velocity.X * 0.02f));
	Weapon.SwayTargetY = (std::max)(-1.0f, (std::min)(1.0f, -Input.MouseDeltaY * 0.02f
		+ Player.Velocity.Z * 0.01f));
	Weapon.BreathPhase += Dt * 1.15f;
	const float Breath = std::sin(Weapon.BreathPhase) * (1.0f - Weapon.AdsFactor * 0.8f) * 0.35f;
	const float Spring  = 42.0f;
	const float Damping = 11.0f;
	Weapon.SwayX += ((Weapon.SwayTargetX - Weapon.SwayX) * Spring - Weapon.SwayX * Damping) * Dt;
	Weapon.SwayY += ((Weapon.SwayTargetY - Weapon.SwayY) * Spring - Weapon.SwayY * Damping) * Dt;
	Weapon.SwayX = (std::max)(-0.6f, (std::min)(0.6f, Weapon.SwayX));
	Weapon.SwayY = (std::max)(-0.6f, (std::min)(0.6f, Weapon.SwayY + Breath * 0.02f));

	// ── recoil decay + bolt return ────────────────────────────────────────────────────────
	Weapon.RecoilPitch = (std::max)(0.0f, Weapon.RecoilPitch - Dt * 1.35f);
	Weapon.RecoilKick  = (std::max)(0.0f, Weapon.RecoilKick - Dt * 0.85f);
	Weapon.BoltBack    = (std::max)(0.0f, Weapon.BoltBack - Dt * 12.0f);

	// ── dynamic spread: hip fire is loose, ADS is tight, movement widens both ─────────────
	const float MoveFactor = ((std::fabs)(Player.Velocity.X) + (std::fabs)(Player.Velocity.Z)) > 1.5f
		? 1.0f
		: 0.0f;
	Weapon.Spread = (0.011f * (1.0f - Weapon.AdsFactor * 0.72f)) + MoveFactor * 0.006f
		+ Weapon.RecoilPitch * 0.05f;

	// ── the FOV: the camera narrows from 65 to 44 degrees across the ADS blend ─────────────
	const float TargetFov = Tuning.WeaponHipFovDegrees
		+ (Tuning.WeaponAdsFovDegrees - Tuning.WeaponHipFovDegrees) * Weapon.AdsFactor;
	const float SprintFov = Input.bSprint ? 3.0f : 0.0f;
	CurrentFovDegrees = CurrentFovDegrees
		+ (TargetFov + SprintFov - CurrentFovDegrees) * (std::min)(1.0f, Dt * 7.0f);

	// ── melee: a quick butt-stroke that can finish a Hound at close range ─────────────────
	if (Weapon.bMeleeRequested)
	{
		Weapon.bMeleeRequested = false;
		if (Weapon.MeleeTimer <= 0.0f && !Weapon.bReloading)
		{
			Weapon.MeleeTimer = 0.55f;
			PlaySfx(EPCGSoundType::StepMetal, CameraPos, 0.5f, 0.7f, false);
			const FVec3 StrikePoint = CameraPos + CameraForward * 1.6f;
			for (std::size_t Index = 0; Index < Enemies.size(); ++Index)
			{
				FJimaoEnemyState& Enemy = Enemies[Index];
				if (!Enemy.bAlive)
				{
					continue;
				}
				const FVec3 Centre = Enemy.Position + FVec3{ 0.0f, 0.6f, 0.0f };
				if ((Centre - StrikePoint).Length() < 1.5f)
				{
					DamageEnemy(Index, 58.0f, Centre, true);
					HitMarkerTimer  = 0.25f;
					bLastHitWasCrit = true;
					PlaySfx(EPCGSoundType::ImpactEnemy, Centre, 0.8f, 0.9f, true, 4.0f, 40.0f);
					break;
				}
			}
		}
	}

	// A tiny weapon "whine" while the sight is live: the holo emitter.
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// View model
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoWorldModule::BuildViewModel(FJimaoFrameScene& Scene, const FMat4& ViewInverse)
{
	// No weapon in hand on the title screen: the deploy is what puts the PAC-9 in the frame.
	if (Meshes.Pac9Receiver == KInvalidMeshId || bSuppressHud
		|| StateType == EJimaoGameStateType::Title)
	{
		return;
	}

	// The whole gun hangs off one camera-space anchor; the ADS blend slides it onto the sight line.
	// The view model is deliberately SMALLER than life (`0.72`) and pushed further from the eye than a
	// real cheek weld, which is the standard FPS trick for a readable weapon that never eats the frame.
	const float  Ads      = Weapon.AdsFactor;
	const float  Bob      = std::sin(Player.ViewBobPhase) * 0.008f * (1.0f - Ads * 0.7f);
	const float  GunScale = 0.62f;
	const FVec3  Anchor{ 0.180f - Ads * 0.180f + Weapon.SwayX * 0.014f,
		-0.150f + Ads * 0.072f + Bob + Weapon.SwayY * 0.011f - Weapon.RecoilKick * 0.08f,
		-0.50f + Ads * 0.080f + Weapon.RecoilKick * 0.045f };

	// Gun-space `+X` -> camera `-Z`, so the muzzle points down the view axis. The small yaw/pitch cant
	// is the classic FPS "canted view model": the receiver reads as a 3D object instead of a slab.
	const FVec3 Euler{ Weapon.RecoilPitch * 0.55f + 0.020f, 1.5707964f - 0.075f,
		Weapon.SwayX * 0.03f + 0.020f };
	const FMat4 GunModel = ViewInverse
		* FMat4::MakeTRS(Anchor, Euler, FVec3{ GunScale, GunScale, GunScale });

	const auto PushPart = [&Scene, &GunModel](std::uint32_t MeshId, std::uint32_t MaterialId,
		const FMat4& Local, const FVec4& Tint, bool bAlpha)
	{
		if (MeshId == KInvalidMeshId)
		{
			return;
		}
		FJimaoDrawItem Item{};
		Item.MeshId      = MeshId;
		Item.MaterialId  = MaterialId;
		Item.Model       = GunModel * Local;
		Item.ColorTint   = Tint;
		Item.bCastShadow = false;
		Item.bAlphaBlend = bAlpha;
		Scene.ViewModelItems.push_back(Item);
	};

	const FVec4 Steel{ 1.35f, 1.34f, 1.30f, 1.0f };
	const FVec4 Polymer{ 0.72f, 0.70f, 0.64f, 1.0f };

	PushPart(Meshes.Pac9Receiver, Materials.SteelBare, FMat4::Identity(), Steel, false);
	PushPart(Meshes.Pac9Rail, Materials.Carbon, FMat4::Identity(), FVec4{ 1.0f, 1.0f, 1.0f, 1.0f },
		false);
	PushPart(Meshes.Pac9Barrel, Materials.SteelBare, FMat4::Identity(), FVec4{ 1.0f, 1.0f, 1.0f, 1.0f },
		false);
	PushPart(Meshes.Pac9Muzzle, Materials.SteelDark, FMat4::Identity(), FVec4{ 1.0f, 1.0f, 1.0f, 1.0f },
		false);
	PushPart(Meshes.Pac9Stock, Materials.PolymerTan, FMat4::Identity(), Polymer, false);
	PushPart(Meshes.Pac9SightFrame, Materials.Gunmetal, FMat4::Identity(), Steel, false);
	PushPart(Meshes.Pac9Lens, Materials.GlassDirty, FMat4::Identity(), FVec4{ 0.9f, 0.55f, 0.4f, 0.30f },
		true);

	// The magazine drops out of the well during the first two thirds of a reload.
	{
		FMat4 Magazine = FMat4::Identity();
		if (Weapon.bReloading)
		{
			const float Progress =
				1.0f - (std::max)(0.0f, Weapon.ReloadTimer) / Tuning.WeaponReloadSeconds;
			const float Drop = (Progress < 0.5f) ? (Progress / 0.5f)
				: (1.0f - (Progress - 0.5f) / 0.5f);
			Magazine = FMat4::Translation(FVec3{ -0.02f, -0.16f * Drop, 0.30f * Drop })
				* FMat4::RotationX(-0.35f * Drop);
		}
		PushPart(Meshes.Pac9Magazine, Materials.SteelDark, Magazine, Polymer, false);
	}

	// The grip and both gloves; the support hand slides to the handguard as the player aims.
	PushPart(Meshes.Pac9Grip, Materials.PolymerTan, FMat4::Identity(), Polymer, false);
	{
		const FMat4 RightHand = FMat4::MakeTRS(
			FVec3{ -0.145f, -0.075f, 0.0f }, FVec3{ 0.0f, -0.30f, 0.25f }, FVec3{ 1.0f, 1.0f, 1.0f });
		PushPart(Meshes.GloveRight, Materials.GloveFabric, RightHand, FVec4{ 1.0f, 1.0f, 1.0f, 1.0f },
			false);

		FMat4 LeftHand = FMat4::MakeTRS(
			FVec3{ 0.24f - Ads * 0.05f, -0.055f, 0.010f }, FVec3{ 0.0f, 0.22f, -0.30f },
			FVec3{ 1.0f, 1.0f, 1.0f });
		PushPart(Meshes.GloveLeft, Materials.GloveFabric, LeftHand, FVec4{ 1.0f, 1.0f, 1.0f, 1.0f },
			false);

		PushPart(Meshes.Sleeve, Materials.GloveFabric, RightHand * FMat4::RotationY(1.5707964f),
			FVec4{ 0.72f, 0.74f, 0.66f, 1.0f }, false);
	}

	// The holo sight is a plugin-side card: it draws the exact reticle the player aims with.
	Scene.bShowHolosight = Weapon.AdsFactor > 0.08f && Weapon.AdsFactor < 0.995f
		? true
		: (Weapon.AdsFactor >= 0.995f);
	Scene.HolosightModel = GunModel
		* FMat4::MakeTRS(FVec3{ 0.055f, 0.128f, -0.001f }, FVec3{ 0.0f, 1.5707964f, 0.0f },
			FVec3{ 0.052f, 0.062f, 1.0f });

	// The muzzle flash card: only while the flash timer is alive.
	Scene.bShowMuzzleFlash  = Weapon.MuzzleFlashTimer > 0.0f;
	Scene.MuzzleFlashModel  = GunModel
		* FMat4::MakeTRS(FVec3{ 0.58f, 0.012f, 0.0f }, FVec3{ 0.0f, 1.5707964f, 0.0f },
			FVec3{ 0.10f, 0.10f, 1.0f });
}

} // namespace Maho::Jimao