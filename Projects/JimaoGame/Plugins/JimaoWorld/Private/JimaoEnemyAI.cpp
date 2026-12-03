/// @file
/// @brief The 《几猫》 machines: the four-legged `Hound` and the quad-rotor `Gull`.
///
/// Both are procedurally RIGGED skeletons built by `PCGGeom::BuildSkinnedRig`: one merged skinned mesh
/// plus a bone array, with every `ComputeSkinMatrices` result uploaded through
/// `FJimaoFrameScene::SkinMatrices`. Nothing here is a keyframed animation clip -- the pose is solved
/// every frame:
///
///   - **Hound** (18 bones: root / body / neck / head / turret / gun + 4 x abd / thigh / shin). Each leg
///     is a real two-bone IK chain: the gait writes a foot target in body space, then
///     `PCGGeom::SolveTwoBoneIK` returns the abduction / hip / knee angles that reach it. The trot uses
///     a diagonal pair phase (FL+BR against FR+BL), so the machine never "hobbles".
///   - **Gull** (8 bones: root / body / turret / gun + 4 rotors). The rotor bones spin about their own
///     local `Y`, which the skin matrix table turns into a real four-rotor blur.
///
/// Behaviour: a patrol -> alert/search -> engage state machine driven by `IPhysicsService::LineOfSight`
/// (so a container really does break the machine's sight line), with a fair ATTACK-TOKEN scheduler --
/// at most two machines may fire at once, and each shot is preceded by an audible / visible telegraph.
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

/// @brief Fixed spawn anchors around the harbour (Hounds walk on the apron, Gulls hold the air).
constexpr FVec3 KHoundAnchors[] = {
	{ -18.0f, 0.0f, -12.0f }, { -26.0f, 0.0f, -22.0f }, { 6.0f, 0.0f, -14.0f },
	{ 14.0f, 0.0f, -20.0f },  { -6.0f, 0.0f, -22.0f },  { 22.0f, 0.0f, -2.0f },
	{ 10.0f, 0.0f, 4.0f },    { -30.0f, 0.0f, 2.0f },   { 18.0f, 0.0f, -28.0f },
	{ -14.0f, 0.0f, 9.0f },   { 2.0f, 0.0f, -28.0f },   { 26.0f, 0.0f, 6.0f },
};

constexpr FVec3 KGullAnchors[] = {
	{ 0.0f, 5.2f, -18.0f },  { -20.0f, 5.4f, -4.0f }, { 16.0f, 5.6f, 6.0f },
	{ -8.0f, 5.0f, -28.0f }, { 24.0f, 5.4f, -14.0f }, { 8.0f, 5.2f, 16.0f },
};

constexpr std::size_t KHoundAnchorCount = sizeof(KHoundAnchors) / sizeof(KHoundAnchors[0]);
constexpr std::size_t KGullAnchorCount  = sizeof(KGullAnchors) / sizeof(KGullAnchors[0]);

/// @brief How many machines may fire at the same time (the reference game's fair token scheduler).
constexpr std::uint32_t KMaxAttackTokens = 2;

/// @brief Hound locomotion / rig constants.
constexpr float KHoundBodyHeight = 0.62f;
constexpr float KHoundUpperLen   = 0.26f;
constexpr float KHoundLowerLen   = 0.30f;
constexpr float KHoundHipOffset  = 0.05f;
constexpr float KHoundWalkSpeed  = 3.3f;

[[nodiscard]] float Distance2D(const FVec3& A, const FVec3& B) noexcept
{
	const float Dx = A.X - B.X;
	const float Dz = A.Z - B.Z;
	return std::sqrt(Dx * Dx + Dz * Dz);
}

/// @brief Builds one box part translated to its bone-local offset.
[[nodiscard]] FPCGSkinnedPart PartBox(IPCGGeomService& Geom, std::int32_t Bone, const FVec3& Centre,
	const FVec3& Extents, const FVec4& Tint, float Bevel = 0.02f)
{
	FPCGSkinnedPart Part{};
	Part.BoneIndex = Bone;
	Part.Mesh      = Geom.MakeBeveledBox(Extents.X, Extents.Y, Extents.Z, Bevel, EPCGPivotType::Center);
	FPCGTransform Offset{};
	Offset.Position = Centre;
	Geom.TransformMesh(Part.Mesh, Offset);
	Part.ColorTint = Tint;
	return Part;
}

/// @brief Builds one cylinder part spanning `From` -> `To` in bone-local space.
[[nodiscard]] FPCGSkinnedPart PartStrut(IPCGGeomService& Geom, std::int32_t Bone, const FVec3& From,
	const FVec3& To, float Radius, const FVec4& Tint)
{
	FPCGSkinnedPart Part{};
	Part.BoneIndex = Bone;
	Part.Mesh      = Geom.MakeStrut(From, To, Radius, 8u, true);
	Part.ColorTint = Tint;
	return Part;
}

} // namespace

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Rig construction
// ══════════════════════════════════════════════════════════════════════════════════════════════

bool FJimaoWorldModule::BuildEnemyContent()
{
	if (Geom == nullptr || Jimao == nullptr)
	{
		return false;
	}

	// ══════════════════════════════════════════════════════════════════════════════════════
	// The Hound: 18 bones, four two-bone IK legs.
	// ══════════════════════════════════════════════════════════════════════════════════════
	{
		std::vector<FPCGBoneDef> Bones(18);
		const auto MakeBone = [&Bones](std::int32_t Index, const char* Name, std::int32_t Parent,
									const FVec3& Offset)
		{
			Bones[static_cast<std::size_t>(Index)].Name        = Name;
			Bones[static_cast<std::size_t>(Index)].ParentIndex = Parent;
			Bones[static_cast<std::size_t>(Index)].LocalOffset = Offset;
		};

		MakeBone(0, "root", -1, FVec3{ 0.0f, 0.0f, 0.0f });
		MakeBone(1, "body", 0, FVec3{ 0.0f, KHoundBodyHeight, 0.0f });
		MakeBone(2, "neck", 1, FVec3{ 0.0f, 0.100f, -0.34f });
		MakeBone(3, "head", 2, FVec3{ 0.0f, 0.020f, -0.24f });
		MakeBone(4, "turret", 1, FVec3{ 0.0f, 0.200f, 0.020f });
		MakeBone(5, "gun", 4, FVec3{ 0.0f, 0.000f, -0.280f });

		// Four legs: FL, FR, BL, BR. The abduction bone hangs just under the body.
		const float LegX[4] = { 0.24f, -0.24f, 0.24f, -0.24f };
		const float LegZ[4] = { -0.26f, -0.26f, 0.26f, 0.26f };
		for (std::int32_t Leg = 0; Leg < 4; ++Leg)
		{
			const std::int32_t Abd   = 6 + Leg * 3;
			const std::int32_t Thigh = Abd + 1;
			const std::int32_t Shin  = Abd + 2;
			const float        Side  = (LegX[Leg] >= 0.0f) ? 1.0f : -1.0f;
			MakeBone(Abd, "abd", 1, FVec3{ LegX[Leg], -0.06f, LegZ[Leg] });
			MakeBone(Thigh, "thigh", Abd, FVec3{ Side * KHoundHipOffset, 0.0f, 0.0f });
			MakeBone(Shin, "shin", Thigh, FVec3{ 0.0f, -KHoundUpperLen, 0.0f });

			HoundSkeleton.Abd[static_cast<std::size_t>(Leg)]   = Abd;
			HoundSkeleton.Thigh[static_cast<std::size_t>(Leg)] = Thigh;
			HoundSkeleton.Shin[static_cast<std::size_t>(Leg)]  = Shin;
			HoundSkeleton.HipBind[static_cast<std::size_t>(Leg)] =
				FVec3{ LegX[Leg], KHoundBodyHeight - 0.06f, LegZ[Leg] };
		}
		HoundSkeleton.Root   = 0;
		HoundSkeleton.Body   = 1;
		HoundSkeleton.Neck   = 2;
		HoundSkeleton.Head   = 3;
		HoundSkeleton.Turret = 4;
		HoundSkeleton.Gun    = 5;
		HoundSkeleton.UpperLen  = KHoundUpperLen;
		HoundSkeleton.LowerLen  = KHoundLowerLen;
		HoundSkeleton.HipOffset = KHoundHipOffset;

		const FVec4 Shell{ 0.60f, 0.62f, 0.58f, 1.0f };
		const FVec4 Plate{ 0.78f, 0.58f, 0.28f, 1.0f };
		const FVec4 Joint{ 0.26f, 0.27f, 0.26f, 1.0f };
		const FVec4 Eye{ 1.00f, 0.30f, 0.16f, 1.0f };

		std::vector<FPCGSkinnedPart> Parts;
		Parts.reserve(22);
		Parts.push_back(PartBox(*Geom, 1, FVec3{ 0.0f, 0.0f, 0.0f }, FVec3{ 0.44f, 0.24f, 0.66f },
			Shell, 0.05f));
		Parts.push_back(PartBox(*Geom, 1, FVec3{ 0.0f, 0.155f, 0.02f }, FVec3{ 0.50f, 0.075f, 0.52f },
			Plate, 0.03f));
		Parts.push_back(PartBox(*Geom, 1, FVec3{ 0.0f, -0.10f, 0.0f }, FVec3{ 0.30f, 0.06f, 0.48f },
			Joint, 0.02f));
		Parts.push_back(PartStrut(*Geom, 2, FVec3{ 0.0f, 0.0f, 0.02f },
			FVec3{ 0.0f, -0.01f, -0.20f }, 0.075f, Shell));
		Parts.push_back(PartBox(*Geom, 3, FVec3{ 0.0f, 0.010f, -0.08f }, FVec3{ 0.24f, 0.17f, 0.28f },
			Shell, 0.05f));
		Parts.push_back(PartBox(*Geom, 3, FVec3{ 0.0f, 0.020f, -0.225f }, FVec3{ 0.16f, 0.055f, 0.03f },
			Eye, 0.01f));
		Parts.push_back(PartBox(*Geom, 4, FVec3{ 0.0f, 0.0f, 0.0f }, FVec3{ 0.26f, 0.13f, 0.24f },
			Joint, 0.03f));
		Parts.push_back(PartBox(*Geom, 5, FVec3{ 0.0f, 0.0f, -0.02f }, FVec3{ 0.10f, 0.10f, 0.14f },
			Shell, 0.02f));
		{
			FPCGSkinnedPart Barrel = PartStrut(*Geom, 5, FVec3{ 0.0f, 0.0f, -0.06f },
				FVec3{ 0.0f, 0.0f, -0.40f }, 0.042f, Joint);
			Parts.push_back(std::move(Barrel));
		}

		for (std::size_t Leg = 0; Leg < 4; ++Leg)
		{
			const std::int32_t Thigh = HoundSkeleton.Thigh[Leg];
			const std::int32_t Shin  = HoundSkeleton.Shin[Leg];
			// The thigh bone sits at the top of its segment, so the cylinder runs downward from it.
			Parts.push_back(PartStrut(*Geom, Thigh, FVec3{ 0.0f, 0.0f, 0.0f },
				FVec3{ 0.0f, -KHoundUpperLen, 0.0f }, 0.058f, Joint));
			Parts.push_back(PartBox(*Geom, Thigh, FVec3{ 0.0f, -0.02f, 0.0f },
				FVec3{ 0.13f, 0.10f, 0.15f }, Plate, 0.03f));
			Parts.push_back(PartStrut(*Geom, Shin, FVec3{ 0.0f, 0.0f, 0.0f },
				FVec3{ 0.0f, -KHoundLowerLen, 0.0f }, 0.044f, Joint));
			Parts.push_back(PartBox(*Geom, Shin, FVec3{ 0.0f, -KHoundLowerLen, 0.03f },
				FVec3{ 0.11f, 0.06f, 0.20f }, Shell, 0.02f));
		}

		const FPCGRigData Rig = Geom->BuildSkinnedRig(Bones, Parts);
		if (Rig.Bones.size() != 18 || !Rig.MergedMesh.HasSkinning() || !Rig.MergedMesh.IsValid())
		{
			MAHO_LOG_ERROR("JimaoWorld", "the Hound rig failed to build");
			return false;
		}
		HoundRig.Bones  = Rig.Bones;
		HoundRig.MeshId = UploadMesh(Rig.MergedMesh, "Jimao.Hound");
		if (HoundRig.MeshId == KInvalidMeshId)
		{
			return false;
		}
	}

	// ══════════════════════════════════════════════════════════════════════════════════════
	// The Gull: 8 bones, four counter-rotating rotors and a searchlight turret.
	// ══════════════════════════════════════════════════════════════════════════════════════
	{
		std::vector<FPCGBoneDef> Bones(8);
		const auto MakeBone = [&Bones](std::int32_t Index, const char* Name, std::int32_t Parent,
									const FVec3& Offset)
		{
			Bones[static_cast<std::size_t>(Index)].Name        = Name;
			Bones[static_cast<std::size_t>(Index)].ParentIndex = Parent;
			Bones[static_cast<std::size_t>(Index)].LocalOffset = Offset;
		};
		MakeBone(0, "root", -1, FVec3{ 0.0f, 0.0f, 0.0f });
		MakeBone(1, "body", 0, FVec3{ 0.0f, 0.0f, 0.0f });
		MakeBone(2, "turret", 1, FVec3{ 0.0f, -0.085f, -0.02f });
		MakeBone(3, "gun", 2, FVec3{ 0.0f, -0.020f, -0.16f });
		const float RotorX[4] = { 0.34f, -0.34f, 0.34f, -0.34f };
		const float RotorZ[4] = { -0.34f, -0.34f, 0.34f, 0.34f };
		for (std::int32_t Rotor = 0; Rotor < 4; ++Rotor)
		{
			MakeBone(4 + Rotor, "rotor", 1,
				FVec3{ RotorX[Rotor], 0.055f, RotorZ[Rotor] });
			GullSkeleton.Rotor[static_cast<std::size_t>(Rotor)] = 4 + Rotor;
		}
		GullSkeleton.Root   = 0;
		GullSkeleton.Body   = 1;
		GullSkeleton.Turret = 2;
		GullSkeleton.Gun    = 3;

		const FVec4 Shell{ 0.52f, 0.56f, 0.52f, 1.0f };
		const FVec4 Dark{ 0.22f, 0.24f, 0.23f, 1.0f };
		const FVec4 Eye{ 1.00f, 0.34f, 0.18f, 1.0f };

		std::vector<FPCGSkinnedPart> Parts;
		Parts.reserve(16);
		Parts.push_back(PartBox(*Geom, 1, FVec3{ 0.0f, 0.0f, 0.0f }, FVec3{ 0.34f, 0.13f, 0.44f },
			Shell, 0.05f));
		Parts.push_back(PartBox(*Geom, 1, FVec3{ 0.0f, 0.075f, 0.02f }, FVec3{ 0.22f, 0.05f, 0.26f },
			Dark, 0.02f));
		Parts.push_back(PartBox(*Geom, 1, FVec3{ 0.0f, -0.02f, -0.235f }, FVec3{ 0.12f, 0.06f, 0.03f },
			Eye, 0.01f));
		for (std::size_t Rotor = 0; Rotor < 4; ++Rotor)
		{
			const std::int32_t Bone = GullSkeleton.Rotor[Rotor];
			// The arm runs from the body out to the rotor hub.
			Parts.push_back(PartStrut(*Geom, Bone, FVec3{ -RotorX[Rotor], 0.0f, -RotorZ[Rotor] },
				FVec3{ 0.0f, 0.0f, 0.0f }, 0.030f, Dark));
			{
				FPCGSkinnedPart Hub{};
				Hub.BoneIndex = Bone;
				Hub.Mesh = Geom->MakeCylinder(0.030f, 0.030f, 0.070f, 8u, false,
					EPCGPivotType::Center, EPCGAxisType::Y);
				Hub.ColorTint = Shell;
				Parts.push_back(std::move(Hub));
			}
			{
				// The blade disc: a very thin, very wide cylinder that reads as a spinning rotor blur.
				FPCGSkinnedPart Blade{};
				Blade.BoneIndex = Bone;
				Blade.Mesh = Geom->MakeCylinder(0.185f, 0.185f, 0.008f, 12u, false,
					EPCGPivotType::Center, EPCGAxisType::Y);
				Blade.ColorTint = FVec4{ 0.30f, 0.32f, 0.31f, 0.55f };
				Blade.bVerticalShade = false;
				Parts.push_back(std::move(Blade));
			}
		}
		Parts.push_back(PartBox(*Geom, 2, FVec3{ 0.0f, 0.0f, 0.0f }, FVec3{ 0.17f, 0.12f, 0.18f },
			Dark, 0.03f));
		Parts.push_back(PartBox(*Geom, 2, FVec3{ 0.0f, 0.0f, 0.10f }, FVec3{ 0.11f, 0.09f, 0.03f },
			Eye, 0.01f));
		Parts.push_back(PartStrut(*Geom, 3, FVec3{ 0.0f, 0.0f, 0.02f },
			FVec3{ 0.0f, 0.0f, -0.20f }, 0.036f, Dark));
		// Two landing skids.
		Parts.push_back(PartStrut(*Geom, 1, FVec3{ 0.16f, -0.075f, -0.18f },
			FVec3{ 0.16f, -0.16f, 0.16f }, 0.016f, Dark));
		Parts.push_back(PartStrut(*Geom, 1, FVec3{ -0.16f, -0.075f, -0.18f },
			FVec3{ -0.16f, -0.16f, 0.16f }, 0.016f, Dark));

		const FPCGRigData Rig = Geom->BuildSkinnedRig(Bones, Parts);
		if (Rig.Bones.size() != 8 || !Rig.MergedMesh.HasSkinning() || !Rig.MergedMesh.IsValid())
		{
			MAHO_LOG_ERROR("JimaoWorld", "the Gull rig failed to build");
			return false;
		}
		GullRig.Bones  = Rig.Bones;
		GullRig.MeshId = UploadMesh(Rig.MergedMesh, "Jimao.Gull");
		if (GullRig.MeshId == KInvalidMeshId)
		{
			return false;
		}
	}

	MAHO_LOG_INFO("JimaoWorld", "machine rigs built: Hound={} bones, Gull={} bones", HoundRig.Bones.size(),
		GullRig.Bones.size());
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Spawning
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoWorldModule::SpawnReinforcements(std::uint32_t Count, bool bNearPlayer)
{
	if (Enemies.size() >= 9u)
	{
		return;
	}

	for (std::uint32_t Spawn = 0; Spawn < Count; ++Spawn)
	{
		++HostileWaveIndex;
		const bool bGull = (HostileWaveIndex % 3u) == 0u;

		FJimaoEnemyState Enemy{};
		Enemy.ClassType = bGull ? EJimaoEnemyClassType::Gull : EJimaoEnemyClassType::Hound;

		// Choose the anchor that best matches the request: a reinforcement wave arrives BEHIND the
		// player (a "far" anchor), while the opening garrison can start close.
		const FVec3 PlayerFeet = Player.Position;
		std::size_t Best       = 0;
		float       BestScore  = bNearPlayer ? 1.0e9f : -1.0e9f;
		if (bGull)
		{
			for (std::size_t Index = 0; Index < KGullAnchorCount; ++Index)
			{
				const float Score = Distance2D(KGullAnchors[Index], PlayerFeet);
				const bool  bBetter = bNearPlayer ? (Score < BestScore) : (Score > BestScore);
				if (bBetter)
				{
					BestScore = Score;
					Best      = Index;
				}
			}
			Enemy.Position = KGullAnchors[Best];
		}
		else
		{
			for (std::size_t Index = 0; Index < KHoundAnchorCount; ++Index)
			{
				const float Score = Distance2D(KHoundAnchors[Index], PlayerFeet);
				const bool  bBetter = bNearPlayer ? (Score < BestScore) : (Score > BestScore);
				if (bBetter)
				{
					BestScore = Score;
					Best      = Index;
				}
			}
			Enemy.Position = KHoundAnchors[Best];
		}

		Enemy.HomePosition = Enemy.Position;
		Enemy.MaxHealth    = bGull ? Tuning.EnemyHealthGull : Tuning.EnemyHealthHound;
		Enemy.Health       = Enemy.MaxHealth;
		Enemy.StateType    = EJimaoEnemyStateType::Patrol;
		Enemy.bAlive       = true;
		Enemy.GaitPhase    = Random01() * 6.28f;
		Enemy.RotorPhase   = Random01() * 6.28f;
		Enemy.FireCooldown = 1.2f + Random01() * 1.8f;
		Enemy.Yaw          = Random01() * 6.28f;
		Enemy.BoneRotations.assign(
			(bGull ? GullRig.Bones.size() : HoundRig.Bones.size()), FVec3{});
		Enemy.SkinMatrices.assign(Enemy.BoneRotations.size(), FMat4::Identity());
		Enemies.push_back(std::move(Enemy));
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Simulation
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoWorldModule::UpdateEnemies(float Dt)
{
	if (Dt <= 0.0f)
	{
		return;
	}
	const bool bCombatAllowed = (StateType == EJimaoGameStateType::Playing);
	const FVec3 PlayerEye = Player.Position + FVec3{ 0.0f, 1.55f, 0.0f };

	// ── the fair attack-token scheduler: at most `KMaxAttackTokens` machines may fire at once ─
	std::uint32_t ActiveTokens = 0;
	for (const FJimaoEnemyState& Enemy : Enemies)
	{
		if (Enemy.bAlive && Enemy.bHasToken)
		{
			++ActiveTokens;
		}
	}

	for (std::size_t Index = 0; Index < Enemies.size(); ++Index)
	{
		FJimaoEnemyState& Enemy = Enemies[Index];

		// ── the wreck keeps tumbling for a while, then stops being simulated ────────────────
		if (!Enemy.bAlive)
		{
			Enemy.DeathTimer += Dt;
			if (Enemy.ClassType == EJimaoEnemyClassType::Hound)
			{
				Enemy.GaitPhase += Dt * 0.4f;
			}
			else
			{
				Enemy.Position.Y = (std::max)(0.25f, Enemy.Position.Y - Dt * 3.2f);
				Enemy.RotorPhase += Dt * 9.0f;
			}
			Enemy.HitFlash = (std::max)(0.0f, Enemy.HitFlash - Dt * 3.0f);
			continue;
		}

		Enemy.HitFlash = (std::max)(0.0f, Enemy.HitFlash - Dt * 5.0f);

		const FVec3 Eye = Enemy.Position
			+ FVec3{ 0.0f, (Enemy.ClassType == EJimaoEnemyClassType::Gull) ? 0.0f : 0.95f, 0.0f };
		const float Distance = Distance2D(Enemy.Position, Player.Position);
		const bool  bVisible = bCombatAllowed && Distance < 58.0f
			&& (Physics == nullptr || Physics->LineOfSight(Eye, PlayerEye, 0xFFFFFFFFu));

		// ── state machine ──────────────────────────────────────────────────────────────────
		switch (Enemy.StateType)
		{
		case EJimaoEnemyStateType::Patrol:
		{
			if (bVisible && Distance < 46.0f)
			{
				Enemy.StateType  = EJimaoEnemyStateType::Engage;
				Enemy.StateTimer = 0.0f;
				Enemy.LastKnownPlayer = Player.Position;
				PlaySfx(EPCGSoundType::Alert, Enemy.Position, 0.55f, 1.0f, true, 8.0f, 80.0f);
			}
			break;
		}
		case EJimaoEnemyStateType::Alert:
		{
			Enemy.StateTimer += Dt;
			if (bVisible)
			{
				Enemy.StateType = EJimaoEnemyStateType::Engage;
			}
			else if (Enemy.StateTimer > 1.2f)
			{
				Enemy.StateType = EJimaoEnemyStateType::Search;
				Enemy.SearchTimer = 0.0f;
			}
			break;
		}
		case EJimaoEnemyStateType::Search:
		{
			Enemy.SearchTimer += Dt;
			if (bVisible)
			{
				Enemy.StateType = EJimaoEnemyStateType::Engage;
			}
			else if (Enemy.SearchTimer > 7.0f)
			{
				Enemy.StateType = EJimaoEnemyStateType::Patrol;
				Enemy.bHasToken = false;
			}
			break;
		}
		case EJimaoEnemyStateType::Engage:
		{
			Enemy.StateTimer += Dt;
			if (bVisible)
			{
				Enemy.LastKnownPlayer = Player.Position;
				Enemy.SearchTimer     = 0.0f;
			}
			else
			{
				Enemy.SearchTimer += Dt;
				if (Enemy.SearchTimer > 3.5f)
				{
					Enemy.StateType = EJimaoEnemyStateType::Search;
					Enemy.SearchTimer = 0.0f;
					Enemy.bHasToken = false;
				}
			}
			break;
		}
		default:
			break;
		}

		// ── token acquisition / release ────────────────────────────────────────────────────
		if (Enemy.StateType == EJimaoEnemyStateType::Engage && bVisible)
		{
			if (!Enemy.bHasToken && ActiveTokens < KMaxAttackTokens)
			{
				Enemy.bHasToken = true;
				++ActiveTokens;
			}
		}
		else if (Enemy.bHasToken && Enemy.StateType != EJimaoEnemyStateType::Engage)
		{
			Enemy.bHasToken = false;
			if (ActiveTokens > 0)
			{
				--ActiveTokens;
			}
		}

		// ── locomotion ────────────────────────────────────────────────────────────────────
		FVec3 DesiredVelocity{};
		float Speed = 0.0f;
		if (Enemy.StateType == EJimaoEnemyStateType::Engage)
		{
			const FVec3 ToPlayer{ Player.Position.X - Enemy.Position.X, 0.0f,
				Player.Position.Z - Enemy.Position.Z };
			const float Flat = (std::max)(0.01f, ToPlayer.Length());
			const FVec3 Direction = ToPlayer / Flat;
			if (Enemy.ClassType == EJimaoEnemyClassType::Hound)
			{
				// Keep a machine-gun stand-off: close to ~7 m, then strafe to a firing solution.
				if (Flat > 7.0f)
				{
					Speed = KHoundWalkSpeed;
					DesiredVelocity = Direction * Speed;
				}
				else if (Flat < 3.6f)
				{
					Speed = KHoundWalkSpeed * 0.55f;
					DesiredVelocity = Direction * -Speed;
				}
				else
				{
					Speed = KHoundWalkSpeed * 0.45f;
					DesiredVelocity = FVec3{ Direction.Z, 0.0f, -Direction.X } * Speed;
				}
			}
			else
			{
				Speed = 0.0f;
			}
		}
		else if (Enemy.StateType == EJimaoEnemyStateType::Search)
		{
			const FVec3 ToTarget{ Enemy.LastKnownPlayer.X - Enemy.Position.X, 0.0f,
				Enemy.LastKnownPlayer.Z - Enemy.Position.Z };
			const float Flat = (std::max)(0.01f, ToTarget.Length());
			Speed = KHoundWalkSpeed * 0.7f;
			DesiredVelocity = (ToTarget / Flat) * Speed;
		}
		else
		{
			// Patrol: orbit the anchor slowly.
			const float Angle = TimeSeconds * 0.22f + static_cast<float>(Index) * 1.7f;
			const FVec3 Target{ Enemy.HomePosition.X + std::cos(Angle) * 3.6f, 0.0f,
				Enemy.HomePosition.Z + std::sin(Angle) * 3.6f };
			const FVec3 ToTarget{ Target.X - Enemy.Position.X, 0.0f, Target.Z - Enemy.Position.Z };
			const float Flat = ToTarget.Length();
			if (Flat > 1.2f)
			{
				Speed = KHoundWalkSpeed * 0.32f;
				DesiredVelocity = (ToTarget / Flat) * Speed;
			}
		}

		if (Enemy.ClassType == EJimaoEnemyClassType::Hound)
		{
			if (Physics != nullptr)
			{
				const FCapsuleMoveResult Move = Physics->MoveCapsule(Enemy.Position,
					FVec3{ DesiredVelocity.X, Enemy.Velocity.Y, DesiredVelocity.Z }, 0.34f, 0.95f, Dt,
					0.38f, 0xFFFFFFFFu);
				Enemy.Position = Move.FinalPosition;
				Enemy.Velocity = Move.Velocity;
			}
			Enemy.GaitPhase += Dt * (2.4f + Speed * 1.9f);
			Enemy.BodyBob = std::sin(Enemy.GaitPhase * 2.0f) * 0.018f * (0.3f + Speed * 0.2f);
		}
		else
		{
			// The Gull holds a station above and around the player, and dives while engaging.
			const float Orbit = TimeSeconds * 0.35f + static_cast<float>(Index) * 2.1f;
			const float Radius = (Enemy.StateType == EJimaoEnemyStateType::Engage) ? 9.0f : 13.0f;
			const FVec3 Station{ Player.Position.X + std::cos(Orbit) * Radius, 0.0f,
				Player.Position.Z + std::sin(Orbit) * Radius };
			const FVec3 Target{ Station.X,
				5.2f + std::sin(TimeSeconds * 0.8f + static_cast<float>(Index)) * 1.1f, Station.Z };
			Enemy.Position = Enemy.Position + (Target - Enemy.Position) * (std::min)(1.0f, Dt * 1.1f);
			Enemy.Position.Y = (std::max)(2.4f, Enemy.Position.Y);
			Enemy.RotorPhase += Dt * 46.0f;
			Enemy.BodyBob = std::sin(TimeSeconds * 3.1f + static_cast<float>(Index)) * 0.05f;
		}

		// ── facing ────────────────────────────────────────────────────────────────────────
		{
			const FVec3 Face = (Enemy.StateType == EJimaoEnemyStateType::Engage)
				? (Player.Position - Enemy.Position)
				: DesiredVelocity;
			if (Face.LengthSq() > 0.04f)
			{
				const float DesiredYaw = std::atan2(Face.X, -Face.Z);
				float Delta = DesiredYaw - Enemy.Yaw;
				while (Delta > KPi)
				{
					Delta -= KTwoPi;
				}
				while (Delta < -KPi)
				{
					Delta += KTwoPi;
				}
				Enemy.Yaw += Delta * (std::min)(1.0f, Dt * 5.0f);
			}
		}

		// ── attack: telegraph, then a burst ──────────────────────────────────────────────
		Enemy.FireCooldown = (std::max)(0.0f, Enemy.FireCooldown - Dt);
		if (Enemy.TelegraphTimer > 0.0f)
		{
			Enemy.TelegraphTimer -= Dt;
			if (Enemy.TelegraphTimer <= 0.0f)
			{
				Enemy.TelegraphTimer = 0.0f;
				Enemy.FireCooldown   = Tuning.EnemyFireInterval * (0.8f + Random01() * 0.45f);

				const bool bGull = (Enemy.ClassType == EJimaoEnemyClassType::Gull);
				const FVec3 Muzzle = Enemy.Position
					+ FVec3{ 0.0f, bGull ? -0.06f : 0.62f, 0.0f };
				PlaySfx(bGull ? EPCGSoundType::GullFire : EPCGSoundType::HoundFire, Muzzle, 0.62f,
					0.96f + Random01() * 0.1f, true, 10.0f, 90.0f);

				// Accuracy: a burst at range is genuinely less likely to connect, which keeps the fight
				// fair without any aim-bot snapping.
				const float HitChance = (std::max)(0.14f,
					(std::min)(0.58f, 0.60f - Distance * 0.010f));
				const bool bHits = bVisible && (Random01() < HitChance);
				const FVec3 AimPoint = bHits
					? PlayerEye
					: (PlayerEye + FVec3{ (Random01() - 0.5f) * 2.4f, (Random01() - 0.5f) * 1.8f,
						  (Random01() - 0.5f) * 2.4f });

				FJimaoParticle Tracer{};
				const FVec3 Axis = AimPoint - Muzzle;
				const float Length = (std::max)(1.0f, Axis.Length());
				Tracer.Pos          = Muzzle + Axis * 0.5f;
				Tracer.Size         = 0.020f;
				Tracer.AxisOrNormal = Axis.Normalized();
				Tracer.ColorHdr     = bGull ? FVec4{ 0.7f, 2.6f, 3.4f, 1.0f }
											: FVec4{ 3.4f, 1.6f, 0.7f, 1.0f };
				Tracer.Type         = EJimaoParticleType::TracerBeam;
				Tracer.Extra        = Length;
				SpawnEffect(Tracer, FVec3{}, 0.06f, 0.0f, 0.0f, 0.02f);

				if (bHits && bCombatAllowed)
				{
					Player.Health = (std::max)(0.0f, Player.Health - Tuning.EnemyDamage);
					Player.DamageFlash = 1.0f;
					Player.LastDamageTimer = 5.0f;
					const FVec3 FromEnemy = Enemy.Position - Player.Position;
					if (FromEnemy.LengthSq() > 0.01f)
					{
						Player.LastDamageDir = FromEnemy.Normalized();
					}
					PlaySfx(EPCGSoundType::Hurt, Player.Position, 0.55f, 1.0f, false);
					for (int Spark = 0; Spark < 3; ++Spark)
					{
						FJimaoParticle SparkP{};
						SparkP.Pos          = PlayerEye + FVec3{ (Random01() - 0.5f) * 0.3f,
												 (Random01() - 0.5f) * 0.3f, (Random01() - 0.5f) * 0.3f };
						SparkP.Size         = 0.03f;
						SparkP.ColorHdr     = FVec4{ 2.4f, 0.6f, 0.4f, 1.0f };
						SparkP.Type         = EJimaoParticleType::AdditiveSpark;
						SpawnEffect(SparkP, FVec3{ (Random01() - 0.5f) * 2.0f, Random01() * 1.4f,
										 (Random01() - 0.5f) * 2.0f },
							0.35f, 5.0f, 1.0f, 0.01f);
					}

					if (Player.Health <= 0.0f && StateType == EJimaoGameStateType::Playing)
					{
						Player.Health = 0.0f;
						PlaySfx(EPCGSoundType::Death, Player.Position, 0.9f, 0.9f, false);
						Mission.DeathTimer = 0.0f;
						SetState(EJimaoGameStateType::Dead);
					}
				}
			}
		}
		else if (Enemy.bHasToken && bVisible && Enemy.FireCooldown <= 0.0f && bCombatAllowed)
		{
			// Wind up: the machine's eye flares and the telegraph voice warns the player first.
			Enemy.TelegraphTimer = Tuning.EnemyTelegraph;
			PlaySfx(EPCGSoundType::Telegraph, Enemy.Position, 0.5f, 1.0f, true, 9.0f, 70.0f);
		}
	}

	// Drop the wrecks that have finished burning, so the roster never grows without bound.
	if (Enemies.size() > 3u)
	{
		Enemies.erase(std::remove_if(Enemies.begin(), Enemies.end(),
						  [](const FJimaoEnemyState& Enemy)
						  { return !Enemy.bAlive && Enemy.DeathTimer > 14.0f; }),
			Enemies.end());
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Damage / death
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoWorldModule::DamageEnemy(std::size_t EnemyIndex, float Damage, const FVec3& HitPoint,
	bool bWeakPoint)
{
	if (EnemyIndex >= Enemies.size())
	{
		return;
	}
	FJimaoEnemyState& Enemy = Enemies[EnemyIndex];
	if (!Enemy.bAlive)
	{
		return;
	}

	const float Applied = Damage * (bWeakPoint ? 2.0f : 1.0f);
	Enemy.Health -= Applied;
	Enemy.HitFlash = 1.0f;
	Enemy.StateType = (Enemy.StateType == EJimaoEnemyStateType::Patrol)
		? EJimaoEnemyStateType::Alert
		: Enemy.StateType;

	// Sparks + a puff of hot hydraulic smoke at the impact point.
	for (int Spark = 0; Spark < 5; ++Spark)
	{
		FJimaoParticle Particle{};
		Particle.Pos          = HitPoint;
		Particle.Size         = 0.026f;
		Particle.ColorHdr     = bWeakPoint ? FVec4{ 4.0f, 2.6f, 1.2f, 1.0f }
										   : FVec4{ 3.0f, 1.5f, 0.6f, 1.0f };
		Particle.Type         = EJimaoParticleType::AdditiveSpark;
		Particle.AxisOrNormal = FVec3{ 0.0f, 1.0f, 0.0f };
		SpawnEffect(Particle,
			FVec3{ (Random01() - 0.5f) * 3.0f, (Random01() - 0.2f) * 3.0f, (Random01() - 0.5f) * 3.0f },
			0.3f + Random01() * 0.2f, 5.0f, 1.2f, 0.008f);
	}
	{
		FJimaoParticle Puff{};
		Puff.Pos          = HitPoint;
		Puff.Size         = 0.10f;
		Puff.ColorHdr     = FVec4{ 0.30f, 0.30f, 0.29f, 0.5f };
		Puff.Type         = EJimaoParticleType::SmokeLit;
		Puff.AxisOrNormal = FVec3{ 0.0f, 1.0f, 0.0f };
		Puff.AtlasFrame   = 5.0f;
		SpawnEffect(Puff, FVec3{ 0.0f, 0.35f, 0.0f }, 0.8f, 0.4f, 1.8f, 0.40f, 0.4f);
	}
	PlaySfx(EPCGSoundType::ImpactEnemy, HitPoint, 0.5f, 0.95f + Random01() * 0.15f, true, 5.0f, 50.0f);

	if (Enemy.Health > 0.0f)
	{
		return;
	}

	// ── destroyed ──────────────────────────────────────────────────────────────────────────
	Enemy.Health    = 0.0f;
	Enemy.bAlive    = false;
	Enemy.bHasToken = false;
	Enemy.DeathTimer = 0.0f;
	++Mission.EnemiesKilled;
	KillFeedTimer = 220;
	Mission.ThreatLevel = (std::max)(0.0f, Mission.ThreatLevel - 0.15f);

	const bool bGull = (Enemy.ClassType == EJimaoEnemyClassType::Gull);
	PlaySfx(bGull ? EPCGSoundType::GullDie : EPCGSoundType::HoundDie, Enemy.Position, 0.9f, 0.95f,
		true, 12.0f, 90.0f);
	PlaySfx(EPCGSoundType::Explosion, Enemy.Position, 0.8f, 0.9f + Random01() * 0.2f, true, 14.0f,
		110.0f);

	const FVec3 Core = Enemy.Position + FVec3{ 0.0f, bGull ? 0.0f : 0.6f, 0.0f };
	for (int Fire = 0; Fire < 14; ++Fire)
	{
		FJimaoParticle Flame{};
		Flame.Pos          = Core + FVec3{ (Random01() - 0.5f) * 0.4f, (Random01() - 0.5f) * 0.4f,
							 (Random01() - 0.5f) * 0.4f };
		Flame.Size         = 0.28f + Random01() * 0.24f;
		Flame.ColorHdr     = FVec4{ 3.4f, 1.35f, 0.42f, 0.9f };
		Flame.Type         = EJimaoParticleType::FireEmissive;
		Flame.AxisOrNormal = FVec3{ 0.0f, 1.0f, 0.0f };
		Flame.AtlasFrame   = 4.0f;
		SpawnEffect(Flame, FVec3{ (Random01() - 0.5f) * 1.6f, 1.2f + Random01(), (Random01() - 0.5f) * 1.6f },
			1.4f, -0.6f, 1.1f, 0.10f, 1.5f);
	}
	for (int Smoke = 0; Smoke < 10; ++Smoke)
	{
		FJimaoParticle Puff{};
		Puff.Pos          = Core + FVec3{ (Random01() - 0.5f) * 0.5f, 0.2f, (Random01() - 0.5f) * 0.5f };
		Puff.Size         = 0.35f + Random01() * 0.4f;
		Puff.ColorHdr     = FVec4{ 0.16f, 0.15f, 0.14f, 0.65f };
		Puff.Type         = EJimaoParticleType::SmokeLit;
		Puff.AxisOrNormal = FVec3{ 0.0f, 1.0f, 0.0f };
		Puff.AtlasFrame   = static_cast<float>(Smoke % 8);
		SpawnEffect(Puff, FVec3{ (Random01() - 0.5f) * 1.1f, 1.6f + Random01(), (Random01() - 0.5f) * 1.1f },
			2.8f + Random01() * 1.4f, -0.35f, 0.7f, 1.5f, 0.5f);
	}
	for (int SparkIndex = 0; SparkIndex < 18; ++SparkIndex)
	{
		FJimaoParticle Spark{};
		Spark.Pos      = Core;
		Spark.Size     = 0.032f;
		Spark.ColorHdr = FVec4{ 4.6f, 2.4f, 0.9f, 1.0f };
		Spark.Type     = EJimaoParticleType::AdditiveSpark;
		SpawnEffect(Spark,
			FVec3{ (Random01() - 0.5f) * 9.0f, Random01() * 7.0f, (Random01() - 0.5f) * 9.0f },
			0.5f + Random01() * 0.5f, 11.0f, 0.9f, 0.01f);
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// The per-frame skinned submission (IK + skin matrices)
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoWorldModule::BuildEnemyFrame(FJimaoFrameScene& Scene, float Dt)
{
	(void)Dt;
	Scene.SkinMatrices.clear();
	Scene.SkinMatrices.reserve(Enemies.size() * 18u);

	for (FJimaoEnemyState& Enemy : Enemies)
	{
		const bool bGull = (Enemy.ClassType == EJimaoEnemyClassType::Gull);
		const std::vector<FPCGBoneDef>& Bones = bGull ? GullRig.Bones : HoundRig.Bones;
		if (Bones.empty() || Enemy.BoneRotations.size() != Bones.size())
		{
			continue;
		}
		std::fill(Enemy.BoneRotations.begin(), Enemy.BoneRotations.end(), FVec3{});

		if (bGull)
		{
			// Four rotors spinning about their own `Y`; the front pair counter-rotates.
			for (std::size_t Rotor = 0; Rotor < 4; ++Rotor)
			{
				const std::int32_t Bone = GullSkeleton.Rotor[Rotor];
				const float Sign = (Rotor < 2) ? 1.0f : -1.0f;
				Enemy.BoneRotations[static_cast<std::size_t>(Bone)] =
					FVec3{ 0.0f, Enemy.RotorPhase * Sign, 0.0f };
			}
			// The searchlight turret tracks the player.
			{
				const FVec3 ToPlayer = Player.Position - Enemy.Position;
				const float Yaw = std::atan2(ToPlayer.X, -ToPlayer.Z) - Enemy.Yaw;
				Enemy.BoneRotations[static_cast<std::size_t>(GullSkeleton.Turret)] =
					FVec3{ 0.0f, (std::max)(-0.7f, (std::min)(0.7f, Yaw)), 0.0f };
				const float Pitch = std::atan2(-ToPlayer.Y, (std::max)(0.1f, Distance2D(Enemy.Position,
					Player.Position)));
				Enemy.BoneRotations[static_cast<std::size_t>(GullSkeleton.Gun)] =
					FVec3{ (std::max)(-0.6f, (std::min)(0.35f, Pitch)), 0.0f, 0.0f };
			}
		}
		else
		{
			// ── the four-leg gait + analytic two-bone IK ─────────────────────────────────────
			const bool bMoving = Enemy.StateType != EJimaoEnemyStateType::Patrol
				? (Enemy.StateType != EJimaoEnemyStateType::Alert)
				: true;
			for (std::size_t Leg = 0; Leg < 4; ++Leg)
			{
				const std::int32_t Abd   = HoundSkeleton.Abd[Leg];
				const std::int32_t Thigh = HoundSkeleton.Thigh[Leg];
				const std::int32_t Shin  = HoundSkeleton.Shin[Leg];

				// Diagonal trot: FL+BR swing against FR+BL.
				const float Phase = Enemy.GaitPhase + ((Leg == 0 || Leg == 3) ? 0.0f : KPi);
				const float Swing = bMoving ? std::sin(Phase) * 0.115f : 0.0f;
				const float Lift  = bMoving ? (std::max)(0.0f, std::sin(Phase)) * 0.085f : 0.0f;

				const FVec3 Hip = HoundSkeleton.HipBind[Leg];
				// The foot target in body space, then expressed in the abduction bone's own space.
				const FVec3 Foot{ Hip.X, 0.0f + Lift, Hip.Z + Swing };
				const FVec3 Local = Foot - Hip;

				const float SideSign = (Hip.X >= 0.0f) ? 1.0f : -1.0f;
				const FPCGTwoBoneIKResult IK = Geom->SolveTwoBoneIK(Local.X, Local.Y + 0.56f, Local.Z,
					SideSign, HoundSkeleton.HipOffset, HoundSkeleton.UpperLen, HoundSkeleton.LowerLen);

				Enemy.BoneRotations[static_cast<std::size_t>(Abd)] =
					FVec3{ 0.0f, 0.0f, IK.AbductionRad * 0.55f };
				Enemy.BoneRotations[static_cast<std::size_t>(Thigh)] = FVec3{ IK.HipRad, 0.0f, 0.0f };
				Enemy.BoneRotations[static_cast<std::size_t>(Shin)]  = FVec3{ IK.KneeRad, 0.0f, 0.0f };
			}
			// The head + turret track the player.
			{
				const FVec3 ToPlayer = Player.Position - Enemy.Position;
				const float Yaw = std::atan2(ToPlayer.X, -ToPlayer.Z) - Enemy.Yaw;
				Enemy.BoneRotations[static_cast<std::size_t>(HoundSkeleton.Head)] =
					FVec3{ 0.0f, (std::max)(-0.6f, (std::min)(0.6f, Yaw)), 0.0f };
				Enemy.BoneRotations[static_cast<std::size_t>(HoundSkeleton.Turret)] =
					FVec3{ 0.0f, (std::max)(-0.9f, (std::min)(0.9f, Yaw)), 0.0f };
			}
		}

		Geom->ComputeSkinMatrices(Bones, Enemy.BoneRotations, Enemy.SkinMatrices);

		const std::uint32_t BoneCount = static_cast<std::uint32_t>(Enemy.SkinMatrices.size());
		if (Scene.SkinMatrices.size() + BoneCount > KJimaoMaxSkinMatrices)
		{
			break;
		}

		FJimaoSkinnedDrawItem Item{};
		Item.MeshId = bGull ? GullRig.MeshId : HoundRig.MeshId;
		Item.MaterialId = bGull ? Materials.ArmorWhite : Materials.ArmorOrange;

		FVec3 Position = Enemy.Position;
		FVec3 Euler{ 0.0f, Enemy.Yaw, 0.0f };
		FVec4 Tint{ 1.0f, 1.0f, 1.0f, 1.0f };
		if (bGull)
		{
			Position.Y += Enemy.BodyBob;
		}
		else
		{
			Position.Y += Enemy.BodyBob;
			Euler.Z = std::sin(Enemy.GaitPhase) * 0.02f;
		}
		if (!Enemy.bAlive)
		{
			// A wreck rolls onto its side and burns out.
			const float Collapse = (std::min)(1.0f, Enemy.DeathTimer * 1.6f);
			Euler.Z = 1.15f * Collapse;
			Position.Y = (std::max)(-0.15f, Position.Y - 0.10f * Collapse);
			Tint = FVec4{ 0.22f, 0.20f, 0.19f, 1.0f };
		}
		else if (Enemy.HitFlash > 0.0f)
		{
			Tint = FVec4{ 1.0f + Enemy.HitFlash * 1.6f, 1.0f + Enemy.HitFlash * 0.9f,
				1.0f + Enemy.HitFlash * 0.6f, 1.0f };
		}

		Item.Model             = FMat4::MakeTRS(Position, Euler, FVec3{ 1.0f, 1.0f, 1.0f });
		Item.ColorTint         = Tint;
		Item.BoneMatrixOffset  = static_cast<std::uint32_t>(Scene.SkinMatrices.size());
		Item.BoneCount         = BoneCount;
		Item.bCastShadow       = true;
		Scene.SkinnedDrawItems.push_back(Item);

		Scene.SkinMatrices.insert(Scene.SkinMatrices.end(), Enemy.SkinMatrices.begin(),
			Enemy.SkinMatrices.end());
	}
}

} // namespace Maho::Jimao