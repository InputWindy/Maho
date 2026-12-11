/// @file
/// @brief Implementation of the baked-in CPU math self test.
#include "MaterialCpuMath.h"

#include <Material/IMaterial.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>

namespace Maho::MaterialDetail
{

namespace
{

/// @brief One accumulated transcript + failure counter.
struct FSelfTest
{
	std::string   Report;
	std::uint32_t Failures = 0;

	void Check(bool bCondition, const char* Label, double Measured, double Expected)
	{
		Report += bCondition ? "PASS  " : "FAIL  ";
		Report += Label;
		char Buffer[192] = {};
		std::snprintf(Buffer, sizeof(Buffer), "  (measured=%.9g expected=%.9g)\n", Measured, Expected);
		Report += Buffer;
		if (!bCondition)
		{
			++Failures;
		}
	}

	void CheckTrue(bool bCondition, const char* Label)
	{
		Report += bCondition ? "PASS  " : "FAIL  ";
		Report += Label;
		Report += '\n';
		if (!bCondition)
		{
			++Failures;
		}
	}
};

/// @brief `true` when the value is a finite float (no NaN, no infinity).
[[nodiscard]] bool IsFinite(float Value) noexcept
{
	return std::isfinite(Value) != 0;
}

} // namespace

bool RunCpuMathSelfTest(std::string& OutReport, std::uint32_t& OutFailures)
{
	FSelfTest Test;

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 1) Perspective-correct barycentrics: analytic derivative vs finite difference
	//    (UE `Engine/Shaders/Private/Barycentrics.ush:29-70` + the `abs(H) < 1e-8` guard UE lacks)
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const FVec4 P0{ -0.8f, -0.6f, 0.5f, 1.0f };
		const FVec4 P1{ 0.9f, -0.5f, 0.7f, 1.2f };
		const FVec4 P2{ 0.0f, 0.9f, 0.6f, 0.9f };
		const FVec2 Pixel{ 0.05f, 0.02f };
		const FVec2 ViewInvSize{ 1.0f / 1920.0f, 1.0f / 1080.0f };

		const FMaterialBarycentricDeriv Deriv =
			CalcMaterialBarycentricDeriv(Pixel, P0, P1, P2, ViewInvSize);

		// The barycentrics must sum to exactly 1 (the quotient rule preserves it).
		const float Sum = Deriv.UVW.X + Deriv.UVW.Y + Deriv.UVW.Z;
		Test.Check(std::fabs(Sum - 1.0f) < 1e-5f, "barycentrics sum to 1", static_cast<double>(Sum), 1.0);

		// Finite difference: move the pixel one pixel in x (NDC spans 2 units across the viewport).
		constexpr float KEpsPixels = 1.0f;
		const float     NdcDeltaX  = KEpsPixels * 2.0f * ViewInvSize.X;
		const FVec2     Shifted{ Pixel.X + NdcDeltaX, Pixel.Y };
		const FMaterialBarycentricDeriv ShiftedDeriv =
			CalcMaterialBarycentricDeriv(Shifted, P0, P1, P2, ViewInvSize);

		float MaxError = 0.0f;
		const float Analytic[3] = { Deriv.DDX.X, Deriv.DDX.Y, Deriv.DDX.Z };
		const float Forward[3]  = { ShiftedDeriv.UVW.X, ShiftedDeriv.UVW.Y, ShiftedDeriv.UVW.Z };
		const float Origin[3]   = { Deriv.UVW.X, Deriv.UVW.Y, Deriv.UVW.Z };
		for (int Index = 0; Index < 3; ++Index)
		{
			const float FiniteDifference = (Forward[Index] - Origin[Index]) / KEpsPixels;
			const float Error = std::fabs(FiniteDifference - Analytic[Index]);
			if (Error > MaxError)
			{
				MaxError = Error;
			}
		}
		Test.Check(MaxError < 1e-3f, "analytic dUVW/dpx matches the finite difference (< 1e-3)",
			static_cast<double>(MaxError), 1.0e-3);

		// Same check on y, where the NDC-to-pixel scale is NEGATIVE (screen y points down).
		const float NdcDeltaY = KEpsPixels * -2.0f * ViewInvSize.Y;
		const FVec2 ShiftedY{ Pixel.X, Pixel.Y + NdcDeltaY };
		const FMaterialBarycentricDeriv ShiftedYDeriv =
			CalcMaterialBarycentricDeriv(ShiftedY, P0, P1, P2, ViewInvSize);
		const float AnalyticY[3] = { Deriv.DDY.X, Deriv.DDY.Y, Deriv.DDY.Z };
		const float ForwardY[3]  = { ShiftedYDeriv.UVW.X, ShiftedYDeriv.UVW.Y, ShiftedYDeriv.UVW.Z };
		float MaxErrorY = 0.0f;
		for (int Index = 0; Index < 3; ++Index)
		{
			const float FiniteDifference = (ForwardY[Index] - Origin[Index]) / KEpsPixels;
			const float ErrorY = std::fabs(FiniteDifference - AnalyticY[Index]);
			if (ErrorY > MaxErrorY)
			{
				MaxErrorY = ErrorY;
			}
		}
		Test.Check(MaxErrorY < 1e-3f, "analytic dUVW/dpy matches the finite difference (< 1e-3)",
			static_cast<double>(MaxErrorY), 1.0e-3);
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 2) Degenerate triangles: zero area (H == 0) and behind-the-eye (w == 0) must not produce a NaN
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const FVec4 P0{ 0.2f, 0.1f, 0.5f, 1.0f };
		const FVec4 P1{ 0.2f, 0.1f, 0.5f, 1.0f };
		const FVec4 P2{ 0.2f, 0.1f, 0.5f, 1.0f };
		const FMaterialBarycentricDeriv Deriv = CalcMaterialBarycentricDeriv(FVec2{ 0.1f, 0.1f }, P0, P1,
			P2, FVec2{ 0.001f, 0.001f });
		const bool bFinite = IsFinite(Deriv.UVW.X) && IsFinite(Deriv.UVW.Y) && IsFinite(Deriv.UVW.Z)
			&& IsFinite(Deriv.DDX.X) && IsFinite(Deriv.DDY.Z);
		const bool bCentroid = std::fabs(Deriv.UVW.X - (1.0f / 3.0f)) < 1e-6f
			&& std::fabs(Deriv.UVW.Y - (1.0f / 3.0f)) < 1e-6f;
		const bool bZeroDerivative = Deriv.DDX.X == 0.0f && Deriv.DDY.X == 0.0f;
		Test.CheckTrue(bFinite, "zero-area triangle produces finite barycentrics (no NaN/Inf)");
		Test.CheckTrue(bCentroid, "zero-area triangle falls back to the centroid");
		Test.CheckTrue(bZeroDerivative, "zero-area triangle zeroes both gradients");

		const FVec4 W0{ 0.0f, 0.0f, 0.0f, 0.0f }; // w == 0: the vertex is at the eye
		const FMaterialBarycentricDeriv Behind = CalcMaterialBarycentricDeriv(FVec2{ 0.0f, 0.0f }, W0, P1,
			P2, FVec2{ 0.001f, 0.001f });
		Test.CheckTrue(IsFinite(Behind.UVW.X) && std::fabs(Behind.UVW.Z - (1.0f / 3.0f)) < 1e-6f,
			"w == 0 (near-clipped) triangle falls back to the centroid instead of dividing by zero");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 3) The WHITE FURNACE: F0 == 1 must return an energy inside (0.95, 1.02] for every roughness
	//    (UE `ShadingEnergyConservationTemplate.ush:46-143`)
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const float Roughnesses[5] = { 0.1f, 0.3f, 0.5f, 0.7f, 0.9f };
		float MinEnergy = 10.0f;
		bool  bAllInside = true;
		for (const float Roughness : Roughnesses)
		{
			const float Energy = EvaluateMaterialWhiteFurnaceEnergy(1.0f, 1.0f, Roughness, 0.8f);
			if (Energy < MinEnergy)
			{
				MinEnergy = Energy;
			}
			if (!(Energy > 0.95f && Energy <= 1.02f) || !IsFinite(Energy))
			{
				bAllInside = false;
			}
		}
		Test.CheckTrue(bAllInside,
			"white furnace (F0 = F90 = 1) energy lands inside (0.95, 1.02] for roughness 0.1..0.9");
		Test.Check(static_cast<double>(MinEnergy) > 0.95, "white furnace lower bound",
			static_cast<double>(MinEnergy), 0.95);

		// A dielectric F0 must lose energy (it is NOT a white furnace).
		const float Dielectric = EvaluateMaterialWhiteFurnaceEnergy(0.04f, 1.0f, 0.5f, 0.8f);
		Test.Check(Dielectric < 0.95f, "a dielectric (F0 = 0.04) reflects measurably less than unity",
			static_cast<double>(Dielectric), 0.95);

		// `MakeRoughnessSafe` must keep `a2` finite at roughness 0.
		const float Safe = MakeMaterialRoughnessSafe(0.0f);
		Test.Check(std::fabs(Safe - 0.001f) < 1e-9f, "MakeRoughnessSafe clamps 0 to 0.001",
			static_cast<double>(Safe), 0.001);
		const float D = EvaluateMaterialDggx(Safe * Safe * Safe * Safe, 1.0f);
		Test.CheckTrue(IsFinite(D), "D_GGX at the clamped roughness floor stays finite");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 4) Vertical coverage algebra (UE `ShadingCommon.ush:225-240`)
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		bool bSums = true;
		bool bBounded = true;
		for (int TopStep = 0; TopStep <= 10; ++TopStep)
		{
			for (int BottomStep = 0; BottomStep <= 10; ++BottomStep)
			{
				const float TopCov = static_cast<float>(TopStep) / 10.0f;
				const float BotCov = static_cast<float>(BottomStep) / 10.0f;
				const FMaterialVerticalLayeringInfo Info = GetMaterialVerticalLayeringInfo(TopCov, BotCov);
				const float Sum = Info.OnlyTop + Info.OnlyBottom + Info.TopAndBottom + Info.NoSurface;
				if (std::fabs(Sum - 1.0f) > 1e-5f)
				{
					bSums = false;
				}
				const float ExpectedCoverage = TopCov + ((1.0f - TopCov) * BotCov);
				if (std::fabs(Info.Coverage - ExpectedCoverage) > 1e-5f)
				{
					bSums = false;
				}
				if (!(Info.Coverage >= 0.0f && Info.Coverage <= 1.0f))
				{
					bBounded = false;
				}
			}
		}
		Test.CheckTrue(bSums, "vertical layering conserves: OnlyTop + OnlyBottom + Both + NoSurface == 1");
		Test.CheckTrue(bBounded, "vertical layering coverage stays inside [0, 1] for every input pair");

		// A hostile pair (both above 1) must be saturated, not extrapolated.
		const FMaterialVerticalLayeringInfo Clamped = GetMaterialVerticalLayeringInfo(3.0f, -2.0f);
		Test.CheckTrue(Clamped.Coverage <= 1.0f && Clamped.Coverage >= 0.0f,
			"vertical layering stays bounded for out-of-range inputs");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 5) Clear coat / water film transmittance (UE `BRDF.ush:706-741`)
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const float HeadOn = EvaluateMaterialClearCoatTransmittance(1.0f, 1.0f, 0.35f, 1.0f);
		Test.Check(std::fabs(HeadOn - 1.0f) < 1e-5f, "clear coat HEAD-ON transmittance is exactly 1",
			static_cast<double>(HeadOn), 1.0);
		const float Grazing = EvaluateMaterialClearCoatTransmittance(0.08f, 0.08f, 0.35f, 1.0f);
		Test.Check(Grazing < 0.5f, "clear coat GRAZING transmittance is measurably below 1",
			static_cast<double>(Grazing), 0.5);
		const float NoCoverage = EvaluateMaterialClearCoatTransmittance(0.08f, 0.08f, 0.35f, 0.0f);
		Test.Check(std::fabs(NoCoverage - 1.0f) < 1e-5f, "zero clear-coat coverage is a no-op",
			static_cast<double>(NoCoverage), 1.0);
		const float Opaque = EvaluateMaterialClearCoatTransmittance(1.0f, 0.0001f, 0.0001f, 1.0f);
		Test.CheckTrue(IsFinite(Opaque) && Opaque >= 0.0f && Opaque <= 1.0f,
			"an almost fully absorbing coat stays finite (the 0.0001 log floor)");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 6) Two-sided foliage wrap + back scatter (UE `ShadingModels.ush:816-833`)
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const float WrapBack = EvaluateMaterialFoliageWrapNoL(-1.0f);
		Test.Check(std::fabs(WrapBack - (1.5f / 2.25f)) < 1e-6f,
			"WrapNoL at full back light is 1.5/2.25 (the energy-conserving wrap)",
			static_cast<double>(WrapBack), 1.5 / 2.25);
		const float WrapFront = EvaluateMaterialFoliageWrapNoL(1.0f);
		Test.Check(std::fabs(WrapFront) < 1e-6f, "WrapNoL at full front light is 0",
			static_cast<double>(WrapFront), 0.0);

		const float ScatterBack  = EvaluateMaterialFoliageBackScatter(-1.0f);
		const float ScatterFront = EvaluateMaterialFoliageBackScatter(1.0f);
		Test.Check(static_cast<double>(ScatterBack) > static_cast<double>(ScatterFront),
			"the D_GGX(0.36) back-scatter lobe peaks in BACK light", static_cast<double>(ScatterBack),
			static_cast<double>(ScatterFront));
		Test.CheckTrue(IsFinite(ScatterBack) && IsFinite(ScatterFront),
			"the foliage back-scatter lobe is finite at both extremes");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 7) Water optics (UE `SingleLayerWaterShading.ush:195, 234-239`)
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const FMaterialWaterSample ZeroDepth = EvaluateMaterialWaterOptical(2.0f, 1.0f, 0.0f);
		Test.Check(std::fabs(ZeroDepth.Transmittance - 1.0f) < 1e-6f, "water d == 0 gives T == 1",
			static_cast<double>(ZeroDepth.Transmittance), 1.0);
		Test.Check(std::fabs(ZeroDepth.ScatterAmount) < 1e-6f, "water d == 0 gives scatter == 0",
			static_cast<double>(ZeroDepth.ScatterAmount), 0.0);

		const FMaterialWaterSample Deep = EvaluateMaterialWaterOptical(8.0f, 3.0f, 12.0f);
		Test.Check(Deep.Transmittance < 1e-6f, "deep water drives T towards 0",
			static_cast<double>(Deep.Transmittance), 0.0);
		Test.Check(std::fabs(Deep.ScatterAmount - (3.0f / 8.0f)) < 1e-5f,
			"deep water scatter amount converges on sigmaS / sigmaT",
			static_cast<double>(Deep.ScatterAmount), 3.0 / 8.0);

		const FMaterialWaterSample ClearWater = EvaluateMaterialWaterOptical(0.0f, 0.0f, 10.0f);
		Test.CheckTrue(IsFinite(ClearWater.Transmittance) && IsFinite(ClearWater.ScatterAmount),
			"sigmaT == 0 (perfectly clear column) produces no NaN (the 1e-5 floor)");
		Test.Check(std::fabs(ClearWater.Transmittance - 1.0f) < 1e-6f,
			"sigmaT == 0 transmits everything", static_cast<double>(ClearWater.Transmittance), 1.0);

		// `SchlickPhase(g, cosTheta)` takes the NEGATED angle (`dot(-LightDir, ViewDir)`), exactly like UE
		// `ParticipatingMediaCommon.ush:107-117`, so the forward lobe is the one at cosTheta == -1.
		const float PhaseForward = EvaluateMaterialSchlickPhase(0.7f, -1.0f);
		const float PhaseBack    = EvaluateMaterialSchlickPhase(0.7f, 1.0f);
		Test.Check(static_cast<double>(PhaseForward) > static_cast<double>(PhaseBack),
			"Schlick phase is forward-peaked for g > 0 (the argument is the negated cosine)",
			static_cast<double>(PhaseForward), static_cast<double>(PhaseBack));
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 8) Height blend + RNM (distillation §4.4.3 / §4.4.5)
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const FMaterialHeightBlendInfo Equal = EvaluateMaterialHeightBlend(1.0f, 1.0f, 0.1f, 1.0f, 1.0f, 1.0f);
		Test.Check(std::fabs(Equal.KObject - 0.5f) < 1e-5f,
			"equal heights with mask 1 give an object weight of 0.5", static_cast<double>(Equal.KObject),
			0.5);
		Test.Check(std::fabs(Equal.Coverage - 1.0f) < 1e-5f, "equal heights keep full coverage",
			static_cast<double>(Equal.Coverage), 1.0);

		const FMaterialHeightBlendInfo ZeroWidth =
			EvaluateMaterialHeightBlend(2.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f);
		Test.CheckTrue(IsFinite(ZeroWidth.KObject) && IsFinite(ZeroWidth.KTerrain),
			"a zero blend width falls back to the 1e-4 floor instead of dividing by zero");

		const FMaterialHeightBlendInfo NoCoverage =
			EvaluateMaterialHeightBlend(0.0f, 5.0f, 0.5f, 4.0f, 0.0f, 0.0f);
		Test.CheckTrue(IsFinite(NoCoverage.KObject) && IsFinite(NoCoverage.KTerrain)
				&& NoCoverage.Coverage < 1e-4f,
			"zero coverage produces no NaN and reports an early-out");

		const FVec3 Base{ 0.1f, 0.2f, 0.97f };
		const FVec3 Detail{ 0.0f, 0.0f, 1.0f };
		const FVec3 Rnm = EvaluateMaterialRnmNormal(Base, Detail, 1.0f);
		const float Length = std::sqrt(Rnm.X * Rnm.X + Rnm.Y * Rnm.Y + Rnm.Z * Rnm.Z);
		Test.Check(std::fabs(Length - 1.0f) < 1e-5f, "RNM output is normalized",
			static_cast<double>(Length), 1.0);

		const FVec3 SteepBase{ 0.99f, 0.0f, 0.02f };
		const FVec3 Steep = EvaluateMaterialRnmNormal(SteepBase, Detail, 1.0f);
		Test.CheckTrue(IsFinite(Steep.X) && IsFinite(Steep.Y) && IsFinite(Steep.Z)
				&& std::fabs(std::sqrt(Steep.X * Steep.X + Steep.Y * Steep.Y + Steep.Z * Steep.Z) - 1.0f)
					< 1e-4f,
			"RNM falls back cleanly when the base normal is near-vertical (n.z < 0.05)");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// 9) The two-row TBN assembly (UE `MaterialTemplate.ush:4675-4686`)
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		const FVec3 Tangent{ 1.0f, 0.0f, 0.0f };
		const FVec4 NormalPositive{ 0.0f, 0.0f, 1.0f, 1.0f };
		const FVec4 NormalMirrored{ 0.0f, 0.0f, 1.0f, -1.0f };

		const FVec3 Bitangent = AssembleMaterialBitangent(Tangent, NormalPositive);
		Test.Check(std::fabs(Bitangent.Y - 1.0f) < 1e-6f,
			"the assembled bitangent is +Y for a +X tangent / +Z normal", static_cast<double>(Bitangent.Y),
			1.0);
		const FVec3 Mirrored = AssembleMaterialBitangent(Tangent, NormalMirrored);
		Test.Check(std::fabs(Mirrored.Y + 1.0f) < 1e-6f,
			"a mirrored (w == -1) instance flips the bitangent", static_cast<double>(Mirrored.Y), -1.0);
		const float Ortho = Tangent.Dot(Bitangent);
		Test.Check(std::fabs(Ortho) < 1e-6f, "the assembled frame is orthogonal",
			static_cast<double>(Ortho), 0.0);
	}

	OutReport += Test.Report;
	OutFailures += Test.Failures;
	return Test.Failures == 0u;
}

} // namespace Maho::MaterialDetail
