/// @file
/// @brief The 《几猫》 mission flow and the complete 2D vector HUD.
///
/// Mission loop (the reference game's three-beat structure):
///   1. hold `E` within 3.2 m of one of the three harbour relays for 2.4 s -> the relay is cut;
///   2. every cut raises the harbour alarm and spawns a reinforcement wave (Hounds + a Gull);
///   3. once all three are down the extraction boat's beacon lights up, and reaching the jetty ends the
///      mission with a graded briefing (S / A / B, time, accuracy, kills, retries).
///
/// The HUD is drawn entirely through `FJimaoFrameScene::HudPrimitives`: filled rects, stroked lines,
/// ring arcs and the render plugin's built-in 5x7 vector font. No font file, no sprite, no atlas.
#include "JimaoWorldInternal.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Maho::Jimao
{

namespace
{

/// @brief The extraction landing at the head of the jetty.
constexpr FVec3 KExtractionZone{ 26.0f, 0.4f, 26.2f };

/// @brief How close the player must stand to a relay to be able to cut it.
constexpr float KRelayReach = 3.2f;

/// @brief The colour language of the whole HUD (linear RGBA).
constexpr FVec4 KInk{ 0.90f, 0.93f, 0.86f, 0.94f };
constexpr FVec4 KInkDim{ 0.62f, 0.66f, 0.62f, 0.80f };
constexpr FVec4 KAmber{ 0.98f, 0.72f, 0.22f, 0.96f };
constexpr FVec4 KBlood{ 0.96f, 0.20f, 0.16f, 0.90f };
constexpr FVec4 KTeal{ 0.22f, 0.95f, 0.80f, 0.95f };
constexpr FVec4 KPanel{ 0.030f, 0.038f, 0.042f, 0.62f };
// The card fill. It used to look darker because every HUD quad was drawn as two OVERLAPPING
// triangles, so the alpha was applied twice; with the quad geometry fixed it needs to be genuinely
// opaque to still read as a panel.
constexpr FVec4 KPanelSolid{ 0.020f, 0.026f, 0.030f, 0.97f };

/// @brief A tiny immediate-mode canvas over the frame's HUD primitive array.
///
/// The layout below is authored against a 1280x720 frame and scaled by `H / 720`, so the HUD reads the
/// same at 720p, 1080p and at a resized window without a second layout pass.
class FHudCanvas
{
public:
	FHudCanvas(std::vector<FJimaoHudPrimitive>& InOut, float InWidth, float InHeight)
		: Out(InOut)
		, W(InWidth)
		, H(InHeight)
		, S(InHeight / 720.0f)
	{
		Out.reserve(Out.size() + 320u);
	}

	void Rect(float X, float Y, float Width, float Height, const FVec4& Color)
	{
		FJimaoHudPrimitive Primitive{};
		Primitive.Type            = EJimaoHudPrimitiveType::FilledRect;
		Primitive.RectOrEndpoints = FVec4{ X * S, Y * S, Width * S, Height * S };
		Primitive.Color           = Color;
		Out.push_back(Primitive);
	}

	void Line(float X0, float Y0, float X1, float Y1, float Thickness, const FVec4& Color)
	{
		FJimaoHudPrimitive Primitive{};
		Primitive.Type            = EJimaoHudPrimitiveType::Line;
		Primitive.RectOrEndpoints = FVec4{ X0 * S, Y0 * S, X1 * S, Y1 * S };
		Primitive.Color           = Color;
		Primitive.Thickness       = Thickness * S;
		Out.push_back(Primitive);
	}

	void Arc(float Cx, float Cy, float Radius, float StartRad, float EndRad, float Thickness,
		const FVec4& Color)
	{
		FJimaoHudPrimitive Primitive{};
		Primitive.Type            = EJimaoHudPrimitiveType::RingArc;
		Primitive.RectOrEndpoints = FVec4{ Cx * S, Cy * S, Radius * S, 0.0f };
		Primitive.Color           = Color;
		Primitive.Thickness       = Thickness * S;
		Primitive.StartAngleRad   = StartRad;
		Primitive.EndAngleRad     = EndRad;
		Out.push_back(Primitive);
	}

	void Text(float X, float Y, float Scale, std::string Value, const FVec4& Color)
	{
		if (Value.empty())
		{
			return;
		}
		FJimaoHudPrimitive Primitive{};
		Primitive.Type            = EJimaoHudPrimitiveType::Text;
		Primitive.RectOrEndpoints = FVec4{ X * S, Y * S, Scale * S, 1.0f };
		Primitive.Color           = Color;
		Primitive.Scale           = Scale * S;
		Primitive.Text            = std::move(Value);
		Out.push_back(Primitive);
	}

	/// @brief Centres `Value` on `CentreX`.
	/// @note The advance MUST match the renderer's glyph advance (`12 * Scale`, see
	///       `FJimaoRenderModule::BuildHudInstances`): a stale `11` drifted every centred label
	///       further right the longer it was, which is what made the results rows overlap.
	void TextCentred(float CentreX, float Y, float Scale, const std::string& Value,
		const FVec4& Color)
	{
		const float Width = 12.0f * Scale * static_cast<float>(Value.size());
		Text(CentreX - Width * 0.5f, Y, Scale, Value, Color);
	}

	/// @brief A framed panel: a translucent fill plus four edge lines.
	void Panel(float X, float Y, float Width, float Height, const FVec4& Fill, const FVec4& Edge)
	{
		Rect(X, Y, Width, Height, Fill);
		Line(X, Y, X + Width, Y, 1.5f, Edge);
		Line(X, Y + Height, X + Width, Y + Height, 1.5f, Edge);
		Line(X, Y, X, Y + Height, 1.5f, Edge);
		Line(X + Width, Y, X + Width, Y + Height, 1.5f, Edge);
	}

	[[nodiscard]] float Scale() const noexcept { return S; }
	[[nodiscard]] float Width() const noexcept { return W; }
	[[nodiscard]] float Height() const noexcept { return H; }

private:
	std::vector<FJimaoHudPrimitive>& Out;
	float                            W;
	float                            H;
	float                            S;
};

/// @brief Wraps a radian angle into `[-pi, pi]`.
[[nodiscard]] float WrapPi(float Radians) noexcept
{
	while (Radians > KPi)
	{
		Radians -= KTwoPi;
	}
	while (Radians < -KPi)
	{
		Radians += KTwoPi;
	}
	return Radians;
}

/// @brief The compass heading in degrees: `0` is `-Z` (the harbour's north), growing clockwise.
[[nodiscard]] float HeadingDegrees(float YawRadians) noexcept
{
	float Degrees = YawRadians * (180.0f / KPi);
	while (Degrees < 0.0f)
	{
		Degrees += 360.0f;
	}
	while (Degrees >= 360.0f)
	{
		Degrees -= 360.0f;
	}
	return Degrees;
}

/// @brief Formats seconds as `M:SS`.
[[nodiscard]] std::string FormatClock(float Seconds)
{
	const int Total = static_cast<int>((std::max)(0.0f, Seconds));
	const int Minutes = Total / 60;
	const int Rest    = Total % 60;
	std::string Text = std::to_string(Minutes);
	Text += ':';
	if (Rest < 10)
	{
		Text += '0';
	}
	Text += std::to_string(Rest);
	return Text;
}

/// @brief The mission grade from the run's time / accuracy / retries.
[[nodiscard]] char ComputeGrade(float Elapsed, std::uint32_t Retries, std::uint32_t ShotsFired,
	std::uint32_t ShotsHit)
{
	const float Accuracy = (ShotsFired > 0u)
		? static_cast<float>(ShotsHit) / static_cast<float>(ShotsFired)
		: 0.0f;
	float Score = 100.0f;
	Score -= Elapsed * 0.14f;
	Score -= static_cast<float>(Retries) * 14.0f;
	Score += (Accuracy - 0.32f) * 46.0f;
	if (Score >= 86.0f)
	{
		return 'S';
	}
	if (Score >= 70.0f)
	{
		return 'A';
	}
	return 'B';
}

} // namespace

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Mission flow
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoWorldModule::UpdateMission(float Dt)
{
	if (Dt <= 0.0f)
	{
		return;
	}

	Mission.AlarmTimer = (std::max)(0.0f, Mission.AlarmTimer - Dt);
	Mission.ThreatLevel = (std::max)(0.0f, Mission.ThreatLevel - Dt * 0.12f);
	for (FRelayState& Relay : Mission.Relays)
	{
		Relay.AlarmPulse = (std::max)(0.0f, Relay.AlarmPulse - Dt * 0.8f);
	}

	if (StateType != EJimaoGameStateType::Playing)
	{
		ActiveRelay = -1;
		return;
	}

	// ── relay interaction ──────────────────────────────────────────────────────────────────
	std::int32_t Nearest = -1;
	float        NearestDistance = KRelayReach;
	for (std::size_t Index = 0; Index < Mission.Relays.size(); ++Index)
	{
		const FRelayState& Relay = Mission.Relays[Index];
		if (Relay.bCut)
		{
			continue;
		}
		const float Dx = Player.Position.X - Relay.Position.X;
		const float Dz = Player.Position.Z - Relay.Position.Z;
		const float Distance = std::sqrt(Dx * Dx + Dz * Dz);
		if (Distance < NearestDistance)
		{
			NearestDistance = Distance;
			Nearest         = static_cast<std::int32_t>(Index);
		}
	}
	ActiveRelay = Nearest;
	if (ActiveRelay >= 0)
	{
		FRelayState& Relay = Mission.Relays[static_cast<std::size_t>(ActiveRelay)];
		if (Input.bUse)
		{
			Relay.CutProgress += Dt / (std::max)(0.4f, Tuning.CutSeconds);
			Relay.AlarmPulse = 1.0f;

			// The cutting arc: sparks off the relay's core, plus a short electrical "chatter".
			if (Random01() < 0.55f)
			{
				FJimaoParticle Spark{};
				Spark.Pos = Relay.Position
					+ FVec3{ (Random01() - 0.5f) * 0.7f, 4.4f + Random01() * 1.4f,
						  (Random01() - 0.5f) * 0.7f };
				Spark.Size         = 0.028f;
				Spark.ColorHdr     = FVec4{ 3.8f, 2.9f, 1.4f, 1.0f };
				Spark.Type         = EJimaoParticleType::AdditiveSpark;
				Spark.AxisOrNormal = FVec3{ 0.0f, 1.0f, 0.0f };
				SpawnEffect(Spark,
					FVec3{ (Random01() - 0.5f) * 4.0f, (Random01() - 0.4f) * 3.0f,
						(Random01() - 0.5f) * 4.0f },
					0.35f, 7.0f, 1.0f, 0.008f);
			}
			if (Random01() < 0.08f)
			{
				PlaySfx(EPCGSoundType::ImpactMetal, Relay.Position + FVec3{ 0.0f, 5.0f, 0.0f }, 0.30f,
					1.35f + Random01() * 0.2f, true, 6.0f, 40.0f);
			}

			if (Relay.CutProgress >= 1.0f)
			{
				Relay.CutProgress = 1.0f;
				Relay.bCut        = true;
				++Mission.RelaysCut;
				Mission.AlarmTimer = 4.0f;
				Mission.ThreatLevel = (std::min)(1.2f, Mission.ThreatLevel + 0.55f);
				PlaySfx(EPCGSoundType::RelayCut, Relay.Position, 0.9f, 1.0f, true, 12.0f, 90.0f);
				PlaySfx(EPCGSoundType::ObjectiveDone, Relay.Position, 0.7f, 1.0f, false);
				PlaySfx(EPCGSoundType::Alert, Relay.Position, 0.6f, 0.9f, true, 20.0f, 140.0f);

				// The relay's core blows out: a hot white flash, then a long column of smoke.
				for (int Fire = 0; Fire < 12; ++Fire)
				{
					FJimaoParticle Flame{};
					Flame.Pos = Relay.Position
						+ FVec3{ (Random01() - 0.5f) * 0.6f, 5.4f + (Random01() - 0.5f) * 0.6f,
							  (Random01() - 0.5f) * 0.6f };
					Flame.Size     = 0.32f + Random01() * 0.3f;
					Flame.ColorHdr = FVec4{ 4.2f, 2.2f, 0.9f, 0.95f };
					Flame.Type     = EJimaoParticleType::FireEmissive;
					Flame.AtlasFrame = 4.0f;
					SpawnEffect(Flame,
						FVec3{ (Random01() - 0.5f) * 2.0f, 1.4f + Random01(), (Random01() - 0.5f) * 2.0f },
						1.6f, -0.5f, 1.0f, 0.10f, 1.4f);
				}
				for (int Smoke = 0; Smoke < 8; ++Smoke)
				{
					FJimaoParticle Puff{};
					Puff.Pos = Relay.Position + FVec3{ (Random01() - 0.5f) * 0.5f, 5.2f,
													   (Random01() - 0.5f) * 0.5f };
					Puff.Size     = 0.5f + Random01() * 0.5f;
					Puff.ColorHdr = FVec4{ 0.13f, 0.13f, 0.12f, 0.6f };
					Puff.Type     = EJimaoParticleType::SmokeLit;
					Puff.AtlasFrame = static_cast<float>(Smoke % 8);
					SpawnEffect(Puff,
						FVec3{ (Random01() - 0.5f) * 1.2f, 2.4f + Random01(), (Random01() - 0.5f) * 1.2f },
						3.6f, -0.3f, 0.5f, 1.9f, 0.4f);
				}

				// Each cut brings a reinforcement wave from the far side of the harbour.
				SpawnReinforcements(Tuning.WaveSize, false);
				Mission.WavesSpawned += 1u;

				if (Mission.RelaysCut >= 3u)
				{
					Mission.bExtractionOpen = true;
					PlaySfx(EPCGSoundType::ObjectiveDone, Player.Position, 0.8f, 1.1f, false);
					PlaySfx(EPCGSoundType::Alert, Player.Position, 0.5f, 1.25f, false);
				}
			}
		}
		else
		{
			// Releasing `E` bleeds the progress back down: the cut has to be held.
			Relay.CutProgress = (std::max)(0.0f, Relay.CutProgress - Dt * 0.85f);
		}
	}

	// ── the extraction beacon: a column of additive light over the boat ────────────────────
	if (Mission.bExtractionOpen)
	{
		if (Random01() < 0.30f)
		{
			FJimaoParticle Beam{};
			Beam.Pos = FVec3{ 26.5f, 2.2f + Random01() * 16.0f, 31.5f };
			Beam.Size         = 0.55f + Random01() * 0.45f;
			Beam.ColorHdr     = FVec4{ 0.45f, 2.4f, 3.2f, 0.55f };
			Beam.Type         = EJimaoParticleType::AdditiveSpark;
			Beam.AxisOrNormal = FVec3{ 0.0f, 1.0f, 0.0f };
			Beam.AtlasFrame   = 3.0f;
			SpawnEffect(Beam, FVec3{ 0.0f, 1.6f, 0.0f }, 2.4f, -0.2f, 0.4f, 1.2f);
		}

		const float Dx = Player.Position.X - KExtractionZone.X;
		const float Dz = Player.Position.Z - KExtractionZone.Z;
		if ((Dx * Dx + Dz * Dz) < 3.4f * 3.4f)
		{
			Mission.Grade = ComputeGrade(Mission.Elapsed, Mission.Retries, Weapon.ShotsFired,
				Weapon.ShotsHit);
			Mission.CompleteTimer = 0.0f;
			PlaySfx(EPCGSoundType::MissionComplete, Player.Position, 0.9f, 1.0f, false);
			SetState(EJimaoGameStateType::Complete);
		}
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// HUD
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoWorldModule::BuildHud(FJimaoFrameScene& Scene, std::uint32_t ViewportWidth,
	std::uint32_t ViewportHeight)
{
	FHudCanvas Canvas(Scene.HudPrimitives, static_cast<float>(ViewportWidth),
		static_cast<float>(ViewportHeight));
	const float Cx = ViewportWidth * 0.5f / Canvas.Scale();
	const float Cy = ViewportHeight * 0.5f / Canvas.Scale();

	const bool bPlaying = (StateType == EJimaoGameStateType::Playing);
	const bool bTitle   = (StateType == EJimaoGameStateType::Title);

	// ══════════════════════════════════════════════════════════════════════════════════════
	// In-world HUD: only while the mission is live (plus a ghosted version while paused)
	// ══════════════════════════════════════════════════════════════════════════════════════
	if (bPlaying || StateType == EJimaoGameStateType::Paused)
	{
		const float HUDAlpha = bPlaying ? 1.0f : 0.35f;

		// ── 1) the compass ribbon ────────────────────────────────────────────────────────────
		{
			const float StripW = 420.0f;
			const float StripX = Cx - StripW * 0.5f;
			Canvas.Rect(StripX, 16.0f, StripW, 24.0f, FVec4{ 0.03f, 0.04f, 0.05f, 0.42f * HUDAlpha });
			Canvas.Line(StripX, 40.0f, StripX + StripW, 40.0f, 1.0f,
				FVec4{ 0.55f, 0.58f, 0.55f, 0.35f * HUDAlpha });

			const float Heading = HeadingDegrees(Player.Yaw);
			const float HalfSpan = 90.0f; // degrees visible on each side
			for (int Tick = 0; Tick < 37; ++Tick)
			{
				const float TickAngle = static_cast<float>(Tick) * 10.0f;
				float Delta = TickAngle - Heading;
				if (Delta > 180.0f)
				{
					Delta -= 360.0f;
				}
				if (Delta < -180.0f)
				{
					Delta += 360.0f;
				}
				if (std::fabs(Delta) > HalfSpan)
				{
					continue;
				}
				const float X = Cx + (Delta / HalfSpan) * (StripW * 0.5f);
				const bool  bMajor = (Tick % 9) == 0;
				const float Fade = 1.0f - std::fabs(Delta) / HalfSpan * 0.55f;
				Canvas.Line(X, 18.0f, X, bMajor ? 30.0f : 24.0f, bMajor ? 2.0f : 1.0f,
					FVec4{ 0.80f, 0.84f, 0.80f, 0.75f * Fade * HUDAlpha });
				if (bMajor)
				{
					const char* Label = "N";
					if (Tick == 9)
					{
						Label = "E";
					}
					else if (Tick == 18)
					{
						Label = "S";
					}
					else if (Tick == 27)
					{
						Label = "W";
					}
					Canvas.Text(X + 3.0f, 20.0f, 1.0f, Label,
						FVec4{ 0.94f, 0.95f, 0.88f, 0.85f * Fade * HUDAlpha });
				}
			}

			// The objective diamond, projected onto the ribbon.
			FVec3 Objective = KExtractionZone;
			if (!Mission.bExtractionOpen)
			{
				float BestDistance = 1.0e9f;
				for (const FRelayState& Relay : Mission.Relays)
				{
					if (Relay.bCut)
					{
						continue;
					}
					const float D = (Relay.Position - Player.Position).Length();
					if (D < BestDistance)
					{
						BestDistance = D;
						Objective    = Relay.Position;
					}
				}
			}
			const FVec3 ToObjective{ Objective.X - Player.Position.X, 0.0f,
				Objective.Z - Player.Position.Z };
			if (ToObjective.LengthSq() > 0.01f)
			{
				float Delta = HeadingDegrees(std::atan2(ToObjective.X, -ToObjective.Z)) - Heading;
				if (Delta > 180.0f)
				{
					Delta -= 360.0f;
				}
				if (Delta < -180.0f)
				{
					Delta += 360.0f;
				}
				const float X = Cx + (std::max)(-1.0f, (std::min)(1.0f, Delta / HalfSpan))
					* (StripW * 0.5f);
				const FVec4 Marker{ 0.98f, 0.72f, 0.22f, 0.95f * HUDAlpha };
				Canvas.Line(X - 5.0f, 28.0f, X, 22.0f, 2.0f, Marker);
				Canvas.Line(X, 22.0f, X + 5.0f, 28.0f, 2.0f, Marker);
				Canvas.Line(X + 5.0f, 28.0f, X, 34.0f, 2.0f, Marker);
				Canvas.Line(X, 34.0f, X - 5.0f, 28.0f, 2.0f, Marker);
			}
			Canvas.Text(Cx - 14.0f, 44.0f, 1.0f,
				std::to_string(static_cast<int>(Heading)), FVec4{ 0.85f, 0.87f, 0.82f, 0.6f * HUDAlpha });
		}

		// ── 2) the objective panel + the three relay pips ───────────────────────────────────
		{
			Canvas.Rect(24.0f, 62.0f, 250.0f, 74.0f, FVec4{ 0.03f, 0.04f, 0.05f, 0.40f * HUDAlpha });
			Canvas.Line(24.0f, 62.0f, 24.0f, 136.0f, 2.0f, FVec4{ 0.98f, 0.72f, 0.22f, 0.8f * HUDAlpha });
			Canvas.Text(36.0f, 68.0f, 1.0f, "OPERATION BERTH 04",
				FVec4{ 0.72f, 0.75f, 0.70f, 0.85f * HUDAlpha });
			Canvas.Text(36.0f, 84.0f, 1.4f,
				Mission.bExtractionOpen ? "REACH THE EXTRACTION BOAT" : "CUT THE RELAYS",
				FVec4{ 0.94f, 0.95f, 0.88f, HUDAlpha });
			for (std::size_t Index = 0; Index < Mission.Relays.size(); ++Index)
			{
				const FRelayState& Relay = Mission.Relays[Index];
				const float X = 36.0f + static_cast<float>(Index) * 24.0f;
				const FVec4 Fill = Relay.bCut ? FVec4{ 0.22f, 0.95f, 0.80f, 0.95f * HUDAlpha }
											  : FVec4{ 0.40f, 0.32f, 0.20f, 0.75f * HUDAlpha };
				Canvas.Rect(X, 114.0f, 16.0f, 12.0f, Fill);
				Canvas.Line(X, 114.0f, X + 16.0f, 114.0f, 1.0f,
					FVec4{ 0.85f, 0.87f, 0.80f, 0.45f * HUDAlpha });
				if (!Relay.bCut && Relay.CutProgress > 0.01f)
				{
					Canvas.Rect(X, 114.0f, 16.0f * Relay.CutProgress, 12.0f,
						FVec4{ 0.98f, 0.72f, 0.22f, 0.95f * HUDAlpha });
				}
			}
			Canvas.Text(120.0f, 112.0f, 1.0f,
				std::to_string(Mission.RelaysCut) + " / 3",
				FVec4{ 0.90f, 0.92f, 0.86f, HUDAlpha });
		}

		// ── 3) the crosshair (it opens with the spread and fades out under ADS) ─────────────
		{
			const float Spread = (std::max)(0.0f, Weapon.Spread);
			const float Gap    = 7.0f + Spread * 900.0f;
			const float Length = 7.0f;
			const float Alpha  = (1.0f - Weapon.AdsFactor) * HUDAlpha;
			const FVec4 Ink{ 0.92f, 0.95f, 0.88f, 0.85f * Alpha };
			Canvas.Line(Cx - Gap - Length, Cy, Cx - Gap, Cy, 1.6f, Ink);
			Canvas.Line(Cx + Gap, Cy, Cx + Gap + Length, Cy, 1.6f, Ink);
			Canvas.Line(Cx, Cy - Gap - Length, Cx, Cy - Gap, 1.6f, Ink);
			Canvas.Line(Cx, Cy + Gap, Cx, Cy + Gap + Length, 1.6f, Ink);
			Canvas.Rect(Cx - 1.0f, Cy - 1.0f, 2.0f, 2.0f, Ink);
		}

		// ── 4) the hit marker (X, red on a weak-point hit) ──────────────────────────────────
		if (HitMarkerTimer > 0.0f)
		{
			const float Alpha = (std::min)(1.0f, HitMarkerTimer / 0.18f);
			const FVec4 Ink = bLastHitWasCrit ? FVec4{ 1.0f, 0.22f, 0.18f, Alpha }
											  : FVec4{ 0.98f, 0.96f, 0.90f, Alpha };
			const float R = bLastHitWasCrit ? 12.0f : 9.0f;
			Canvas.Line(Cx - R, Cy - R, Cx - R * 0.45f, Cy - R * 0.45f, 2.0f, Ink);
			Canvas.Line(Cx + R, Cy - R, Cx + R * 0.45f, Cy - R * 0.45f, 2.0f, Ink);
			Canvas.Line(Cx - R, Cy + R, Cx - R * 0.45f, Cy + R * 0.45f, 2.0f, Ink);
			Canvas.Line(Cx + R, Cy + R, Cx + R * 0.45f, Cy + R * 0.45f, 2.0f, Ink);
		}

		// ── 5) the damage-direction arc ─────────────────────────────────────────────────────
		if (Player.LastDamageTimer > 0.0f && Player.DamageFlash > 0.02f)
		{
			const float DamageYaw = std::atan2(Player.LastDamageDir.X, -Player.LastDamageDir.Z);
			const float Relative  = WrapPi(DamageYaw - Player.Yaw);
			const float ScreenAngle = Relative - KPi * 0.5f;
			const float Alpha = (std::min)(1.0f, Player.DamageFlash);
			Canvas.Arc(Cx, Cy, 132.0f, ScreenAngle - 0.22f, ScreenAngle + 0.22f, 7.0f,
				FVec4{ 0.98f, 0.16f, 0.12f, 0.85f * Alpha });
		}

		// ── 6) the interaction prompt + the cut progress ring ───────────────────────────────
		if (ActiveRelay >= 0)
		{
			const FRelayState& Relay = Mission.Relays[static_cast<std::size_t>(ActiveRelay)];
			const float RingX = Cx;
			const float RingY = Cy + 92.0f;
			Canvas.Arc(RingX, RingY, 20.0f, 0.0f, KTwoPi, 2.5f, FVec4{ 0.55f, 0.58f, 0.55f, 0.45f });
			Canvas.Arc(RingX, RingY, 20.0f, -KPi * 0.5f, -KPi * 0.5f + KTwoPi * Relay.CutProgress,
				4.5f, FVec4{ 0.98f, 0.72f, 0.22f, 0.95f });
			const bool bHolding = Input.bUse;
			Canvas.TextCentred(RingX, RingY - 7.0f, 1.2f, "E",
				bHolding ? FVec4{ 0.98f, 0.82f, 0.35f, 1.0f } : FVec4{ 0.92f, 0.94f, 0.88f, 0.9f });
			Canvas.TextCentred(RingX, RingY + 28.0f, 1.2f,
				bHolding ? "CUTTING RELAY..." : "HOLD [E] TO CUT RELAY",
				FVec4{ 0.94f, 0.95f, 0.88f, 0.95f });
		}
		else if (Mission.bExtractionOpen)
		{
			const float Dx = Player.Position.X - KExtractionZone.X;
			const float Dz = Player.Position.Z - KExtractionZone.Z;
			if ((Dx * Dx + Dz * Dz) < 12.0f * 12.0f)
			{
				Canvas.TextCentred(Cx, Cy + 92.0f, 1.3f, "EXTRACTION BEACON LOCKED",
					FVec4{ 0.30f, 0.96f, 0.86f, 0.95f });
			}
		}

		// ── 7) vitals (bottom-left; it only shows once the player has been hit) ─────────────
		{
			const bool bShow = Player.Health < Tuning.PlayerHealth - 0.1f || bPlaying;
			const float Low = (std::max)(0.0f, 1.0f - Player.Health / 36.0f);
			const float Pulse = 0.55f + 0.45f * std::sin(TimeSeconds * 7.5f);
			const FVec4 Fill = (Low > 0.02f) ? FVec4{ 0.98f, 0.24f, 0.16f, (0.55f + 0.45f * Pulse) * HUDAlpha }
											: FVec4{ 0.92f, 0.94f, 0.86f, 0.85f * HUDAlpha };
			if (bShow)
			{
				Canvas.Text(30.0f, 640.0f, 1.0f, "VITALS", KInkDim);
				Canvas.Rect(30.0f, 658.0f, 210.0f, 12.0f, FVec4{ 0.06f, 0.07f, 0.08f, 0.65f * HUDAlpha });
				Canvas.Rect(30.0f, 658.0f, 210.0f * (Player.Health / 100.0f), 12.0f, Fill);
				Canvas.Text(252.0f, 656.0f, 1.4f,
					std::to_string(static_cast<int>((std::max)(0.0f, Player.Health))),
					(Low > 0.02f) ? FVec4{ 1.0f, 0.35f, 0.25f, HUDAlpha } : KInk);
				// Damage vignette bar: the more hurt, the wider the red edge marker.
				if (Low > 0.02f)
				{
					Canvas.Rect(30.0f, 676.0f, 210.0f * Low, 3.0f,
						FVec4{ 0.98f, 0.16f, 0.12f, 0.55f * HUDAlpha });
				}
			}
		}

		// ── 8) ammo (bottom-right): the big number, the magazine ticks and the weapon name ──
		{
			const float Right = ViewportWidth / Canvas.Scale();
			const std::uint32_t InMag = Weapon.AmmoInMag;
			const FVec4 AmmoColor = (InMag <= 6u) ? FVec4{ 1.0f, 0.34f, 0.24f, HUDAlpha }
												  : FVec4{ 0.95f, 0.96f, 0.90f, HUDAlpha };
			Canvas.Text(Right - 150.0f, 604.0f, 3.4f, std::to_string(InMag), AmmoColor);
			Canvas.Text(Right - 62.0f, 648.0f, 1.6f, "/ " + std::to_string(Weapon.AmmoReserve),
				FVec4{ 0.68f, 0.71f, 0.66f, 0.9f * HUDAlpha });
			// Short enough to stay inside the right edge: the 5x7 font advances 12 px per unit scale,
			// so `"PAC-9 // 5.56x45"` used to run ~90 px past the screen.
			Canvas.Text(Right - 150.0f, 670.0f, 1.1f, "PAC-9  5.56",
				FVec4{ 0.86f, 0.72f, 0.36f, 0.9f * HUDAlpha });

			// One tick per round, so the magazine drains visibly.
			for (std::uint32_t Round = 0; Round < 30u; ++Round)
			{
				const float X = Right - 150.0f + static_cast<float>(Round) * 4.6f;
				const bool  bLoaded = Round < InMag;
				Canvas.Rect(X, 700.0f, 3.0f, bLoaded ? 9.0f : 4.0f,
					bLoaded ? FVec4{ 0.92f, 0.78f, 0.34f, 0.9f * HUDAlpha }
							: FVec4{ 0.30f, 0.31f, 0.29f, 0.5f * HUDAlpha });
			}
			if (Weapon.bReloading)
			{
				const float Progress = 1.0f - (std::max)(0.0f, Weapon.ReloadTimer)
					/ (std::max)(0.1f, Tuning.WeaponReloadSeconds);
				Canvas.Text(Right - 150.0f, 570.0f, 1.2f, "RELOADING",
					FVec4{ 0.98f, 0.72f, 0.22f, 0.95f * HUDAlpha });
				Canvas.Rect(Right - 150.0f, 588.0f, 120.0f, 4.0f,
					FVec4{ 0.15f, 0.16f, 0.16f, 0.7f * HUDAlpha });
				Canvas.Rect(Right - 150.0f, 588.0f, 120.0f * Progress, 4.0f,
					FVec4{ 0.98f, 0.72f, 0.22f, 0.95f * HUDAlpha });
			}
		}

		// ── 9) the harbour alarm banner ─────────────────────────────────────────────────────
		if (Mission.AlarmTimer > 0.0f)
		{
			const float Alpha = (std::min)(1.0f, Mission.AlarmTimer / 0.6f)
				* (0.62f + 0.38f * std::sin(TimeSeconds * 14.0f));
			Canvas.Rect(Cx - 160.0f, 96.0f, 320.0f, 26.0f, FVec4{ 0.30f, 0.03f, 0.03f, 0.55f * Alpha });
			Canvas.TextCentred(Cx, 102.0f, 1.4f, "HARBOUR ALERT // REINFORCEMENTS INBOUND",
				FVec4{ 1.0f, 0.42f, 0.30f, Alpha });
		}

		// ── 10) the kill feed + the command subtitle ────────────────────────────────────────
		if (KillFeedTimer > 0)
		{
			Canvas.TextCentred(Cx, 424.0f, 1.3f, "MACHINE DESTROYED",
				FVec4{ 0.98f, 0.72f, 0.22f, 0.9f * HUDAlpha });
		}
		{
			const char* Line1 = "COMMAND: DOWN THE RELAYS AND REACH THE BOAT";
			if (Mission.bExtractionOpen)
			{
				Line1 = "COMMAND: ALL RELAYS DOWN - GET TO THE BOAT";
			}
			else if (Mission.RelaysCut > 0)
			{
				Line1 = "COMMAND: RELAY DOWN - THEY KNOW YOU ARE HERE";
			}
			Canvas.Rect(Cx - 262.0f, 548.0f, 524.0f, 42.0f, FVec4{ 0.03f, 0.04f, 0.05f, 0.45f * HUDAlpha });
			Canvas.Text(Cx - 250.0f, 556.0f, 1.0f, Line1, FVec4{ 0.86f, 0.89f, 0.82f, 0.85f * HUDAlpha });
			Canvas.Text(Cx - 250.0f, 574.0f, 1.0f,
				"T " + FormatClock(Mission.Elapsed) + "   HOSTILES " + std::to_string(Enemies.size()),
				FVec4{ 0.62f, 0.66f, 0.62f, 0.7f * HUDAlpha });
		}
	}

	// ══════════════════════════════════════════════════════════════════════════════════════
	// Title screen
	// ══════════════════════════════════════════════════════════════════════════════════════
	if (bTitle)
	{
		Canvas.Rect(0.0f, 0.0f, ViewportWidth / Canvas.Scale(), 720.0f,
			FVec4{ 0.01f, 0.015f, 0.02f, 0.22f });

		// The masthead: a hazard block, the wordmark and the berth line.
		Canvas.Rect(Cx - 300.0f, 176.0f, 8.0f, 96.0f, KAmber);
		Canvas.Text(Cx - 276.0f, 172.0f, 7.0f, "JIMAO 3A", FVec4{ 0.97f, 0.97f, 0.93f, 1.0f });
		Canvas.Text(Cx - 274.0f, 240.0f, 1.8f, "BERTH 04  //  SHIPPING BUILD",
			FVec4{ 0.98f, 0.72f, 0.22f, 0.95f });

		Canvas.Line(Cx - 300.0f, 292.0f, Cx + 300.0f, 292.0f, 1.5f, FVec4{ 0.55f, 0.58f, 0.52f, 0.5f });

		Canvas.TextCentred(Cx, 314.0f, 1.5f,
			"THREE RELAYS. ONE EXTRACTION. NO SECOND CHANCES.",
			FVec4{ 0.82f, 0.85f, 0.78f, 0.88f });

		const float Blink = 0.55f + 0.45f * std::sin(TimeSeconds * 4.2f);
		Canvas.TextCentred(Cx, 396.0f, 2.6f, "[ENTER / CLICK] DEPLOY",
			FVec4{ 0.98f, 0.86f, 0.42f, Blink });

		// The key legend.
		const char* Controls[4] = { "WASD MOVE   SHIFT SPRINT   C CROUCH   SPACE JUMP",
			"LMB FIRE   RMB ADS   R RELOAD   F MELEE",
			"E HOLD TO CUT A RELAY   ESC / P PAUSE",
			"F12 SCREENSHOT   -   EXTRACT AT THE BOAT" };
		for (int Row = 0; Row < 4; ++Row)
		{
			Canvas.TextCentred(Cx, 452.0f + static_cast<float>(Row) * 18.0f, 1.15f, Controls[Row],
				FVec4{ 0.70f, 0.74f, 0.68f, 0.80f });
		}

		Canvas.Text(28.0f, 690.0f, 1.0f, "Maho ENGINE  //  PROC GEOM + PROC MAT + PROC AUDIO",
			FVec4{ 0.55f, 0.60f, 0.55f, 0.65f });
	}

	// ══════════════════════════════════════════════════════════════════════════════════════
	// Pause screen
	// ══════════════════════════════════════════════════════════════════════════════════════
	if (StateType == EJimaoGameStateType::Paused)
	{
		Canvas.Rect(0.0f, 0.0f, ViewportWidth / Canvas.Scale(), 720.0f,
			FVec4{ 0.01f, 0.012f, 0.016f, 0.62f });
		Canvas.Panel(Cx - 210.0f, 236.0f, 420.0f, 220.0f, KPanelSolid, FVec4{ 0.55f, 0.58f, 0.52f, 0.6f });
		Canvas.TextCentred(Cx, 260.0f, 3.4f, "PAUSED", FVec4{ 0.97f, 0.97f, 0.92f, 1.0f });
		Canvas.TextCentred(Cx, 318.0f, 1.3f, "ESC / P   RESUME", KInk);
		Canvas.TextCentred(Cx, 344.0f, 1.3f, "R         RESTART MISSION", KInk);
		Canvas.TextCentred(Cx, 370.0f, 1.3f, "Q         ABANDON AND QUIT", KInk);
		Canvas.TextCentred(Cx, 414.0f, 1.0f,
			"RELAYS " + std::to_string(Mission.RelaysCut) + "/3   TIME " + FormatClock(Mission.Elapsed),
			KInkDim);
	}

	// ══════════════════════════════════════════════════════════════════════════════════════
	// Death screen
	// ══════════════════════════════════════════════════════════════════════════════════════
	if (StateType == EJimaoGameStateType::Dead)
	{
		const float Pulse = 0.30f + 0.16f * std::sin(TimeSeconds * 3.0f);
		Canvas.Rect(0.0f, 0.0f, ViewportWidth / Canvas.Scale(), 720.0f,
			FVec4{ 0.22f, 0.01f, 0.01f, Pulse });
		Canvas.TextCentred(Cx, 280.0f, 5.0f, "SIGNAL LOST", FVec4{ 0.98f, 0.28f, 0.20f, 1.0f });
		Canvas.TextCentred(Cx, 352.0f, 1.4f, "ALL VITALS FLATLINE - THE RELAYS STAY LIVE", KInk);
		const float Blink = 0.5f + 0.5f * std::sin(TimeSeconds * 4.0f);
		Canvas.TextCentred(Cx, 404.0f, 2.2f, "R / ENTER  RETRY",
			FVec4{ 0.98f, 0.90f, 0.55f, Blink });
		Canvas.TextCentred(Cx, 452.0f, 1.1f,
			"RELAYS " + std::to_string(Mission.RelaysCut) + "/3   KILLS "
				+ std::to_string(Mission.EnemiesKilled) + "   RETRIES "
				+ std::to_string(Mission.Retries),
			KInkDim);
	}

	// ══════════════════════════════════════════════════════════════════════════════════════
	// Mission-complete briefing
	// ══════════════════════════════════════════════════════════════════════════════════════
	if (StateType == EJimaoGameStateType::Complete)
	{
		Canvas.Rect(0.0f, 0.0f, ViewportWidth / Canvas.Scale(), 720.0f,
			FVec4{ 0.01f, 0.02f, 0.02f, 0.55f });
		Canvas.Panel(Cx - 290.0f, 132.0f, 580.0f, 424.0f, KPanelSolid,
			FVec4{ 0.30f, 0.86f, 0.76f, 0.55f });

		Canvas.TextCentred(Cx, 156.0f, 2.8f, "EXTRACTION COMPLETE",
			FVec4{ 0.42f, 0.98f, 0.86f, 1.0f });
		Canvas.Line(Cx - 240.0f, 200.0f, Cx + 240.0f, 200.0f, 1.5f,
			FVec4{ 0.42f, 0.98f, 0.86f, 0.45f });

		// The grade medallion.
		Canvas.Arc(Cx - 168.0f, 272.0f, 58.0f, 0.0f, KTwoPi, 4.0f,
			FVec4{ 0.42f, 0.98f, 0.86f, 0.85f });
		Canvas.Arc(Cx - 168.0f, 272.0f, 52.0f, -KPi * 0.5f, KPi * 1.5f, 2.0f,
			FVec4{ 0.98f, 0.86f, 0.42f, 0.55f });
		Canvas.TextCentred(Cx - 168.0f, 240.0f, 5.4f, std::string(1, Mission.Grade),
			FVec4{ 1.0f, 0.96f, 0.82f, 1.0f });
		// Below the row block: at 344 the caption shared a line with the RETRIES row and the two
		// strings ran into each other.
		Canvas.TextCentred(Cx - 168.0f, 362.0f, 1.05f, "MISSION GRADE", KInkDim);

		const float Accuracy = (Weapon.ShotsFired > 0u)
			? 100.0f * static_cast<float>(Weapon.ShotsHit) / static_cast<float>(Weapon.ShotsFired)
			: 0.0f;
		// LABEL + VALUE IN TWO COLUMNS. The dotted-leader string laid the value out right after a
		// variable-length label, so six rows of numbers ended up in six different columns -- the
		// briefing looked like it had been typed by hand. The value column is right-aligned to a fixed
		// x, and the advance (12 px per glyph at scale 1) is the renderer's own, so it lines up.
		const std::string Labels[6] = { "TIME", "RELAYS CUT", "MACHINES DESTROYED",
			"ACCURACY", "ROUNDS FIRED", "RETRIES" };
		const std::string Values[6] = {
			FormatClock(Mission.Elapsed),
			std::to_string(Mission.RelaysCut) + " / 3",
			std::to_string(Mission.EnemiesKilled),
			std::to_string(static_cast<int>(Accuracy)) + " %",
			std::to_string(Weapon.ShotsFired),
			std::to_string(Mission.Retries),
		};
		constexpr float KRowScale  = 1.15f;
		constexpr float KGlyphAdv  = 12.0f;
		const float     ValueRight = Cx + 258.0f;
		for (int Row = 0; Row < 6; ++Row)
		{
			const float Y = 222.0f + static_cast<float>(Row) * 24.0f;
			Canvas.Text(Cx - 82.0f, Y, KRowScale, Labels[Row], FVec4{ 0.90f, 0.93f, 0.88f, 0.95f });
			const float ValueWidth = KGlyphAdv * KRowScale * static_cast<float>(Values[Row].size());
			Canvas.Text(ValueRight - ValueWidth, Y, KRowScale, Values[Row],
				FVec4{ 0.42f, 0.98f, 0.86f, 1.0f });
		}

		Canvas.TextCentred(Cx, 404.0f, 1.1f,
			"THE HARBOUR IS BLIND. THE BOAT IS CLEAR. GOOD WORK, OPERATOR.",
			FVec4{ 0.62f, 0.68f, 0.62f, 0.8f });
		const float Blink = 0.5f + 0.5f * std::sin(TimeSeconds * 3.4f);
		Canvas.TextCentred(Cx, 462.0f, 1.8f, "ENTER  RETURN TO TITLE",
			FVec4{ 0.98f, 0.90f, 0.55f, Blink });
	}
}

} // namespace Maho::Jimao