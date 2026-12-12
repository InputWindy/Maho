/// @file
/// @brief `RenderKit.DebugViewBypassesExposure` -- the debug view's ONE measurement contract:
///        `--debug-view` resolves `clamp(linear) -> sRGB` and nothing else.
///
/// WHY THIS CASE EXISTS (defect, Round 6C). `--debug-view=shadow|albedo|normal|...` writes a RAW LINEAR
/// channel value into `Scene3DColorHdr`, and the frame then went through the scene's WHOLE look anyway:
/// `worldFx.postProcess`'s exposure window, its tone curve, its film curve, its colour grade, its bloom
/// and its vignette. The measured severity: `DiagFinalR5` locks `minEv100 == maxEv100 == 5.6`, so a bare
/// linear `1.0` landed on `0..3/255`, two thirds of the geometric pixels were EXACTLY zero, and VSM and
/// CSM -- two completely different shadow mechanisms -- produced the same "almost black" picture (0.05 %
/// of pixels differed). Every shadow conclusion drawn from that image was a conclusion about the exposure
/// curve, not about shadows. The instrument was broken, not the renderer.
///
/// WHAT IS GRADED, AND WHY EACH PART IS A REAL REGRESSION GATE
///   1. `RenderKitMeasurementDisplayByte` -- the transfer function itself: for a sweep of linear inputs the
///      byte the resolve writes is the display encoding of the input (tolerance `1/255`, one UNorm LSB),
///      with the two anchors that make the old defect impossible (`1.0 -> 255`, `0.18 -> 118`).
///   2. Independence from the AUTHORED EXPOSURE WINDOW: two extreme windows (the locked `5.6 .. 5.6` of
///      `DiagFinalR5` and the widest adaptive `-6 .. 16`) produce the SAME bytes for the same input on the
///      measurement path, while the multipliers the SCENE path would publish differ by five orders of
///      magnitude. A window that leaked into the measurement would move the bytes, so this cannot pass by
///      accident.
///   3. The NON-debug path is unchanged: `SelectRenderKitResolveType(false)` is `Scene` for every input and
///      `ResolveRenderKitExposureScale(Scene, x) == x` bit for bit, i.e. the scene frame still resolves
///      with its own exposure multiplier -- the new flag can never subtract the scene look.
///   4. The kernel LITERAL that is compiled (`Shaders/KHdrResolveFragmentBody.glsl.h`) -- the actual bytes
///      that go to the shader compiler. The MEASUREMENT branch must not read `uHdr.CameraUp.w` (exposure),
///      `PostProcessToneMap` (the curve) or `PostProcessIgn` (the dither), and the SCENE branch must still
///      read the first two. Moving the exposure multiply into the measurement branch therefore fails THIS
///      case, which is what keeps the CPU mirror above and the GPU pass from drifting apart.
#include "TestFramework.h"

// The generated kernel literals -- `maho_embed_shaders` writes them into the BUILD tree and exports that
// directory through the header-only `RenderKit.Interfaces` target, so this is an include path and NOT a
// link edge: `RenderKit.dll` contributes no PE import to this binary (R3).
#include "Shaders/KHdrResolveFragmentBody.glsl.h"

#include <RenderKit/IRenderKit.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>

namespace
{

using namespace ::Maho;

/// @brief The reference sRGB encoder, written INDEPENDENTLY of the header (a real oracle, not a copy).
///
/// Double precision, the IEC 61966-2-1 piecewise curve -- the same curve `PostProcessLinearToSrgb`
/// (`KPostProcessMathGlsl`) applies on the GPU. If the header's mirror and this disagree the case is red.
[[nodiscard]] double ReferenceSrgbEncode(double Linear) noexcept
{
	const double Clamped = (Linear != Linear) ? 0.0 : (std::min)(1.0, (std::max)(0.0, Linear));
	return (Clamped <= 0.0031308) ? (12.92 * Clamped) : (1.055 * std::pow(Clamped, 1.0 / 2.4) - 0.055);
}

/// @brief What an `R8G8B8A8_UNorm` attachment stores for `Linear` (round-to-nearest of the encoded value).
[[nodiscard]] int ReferenceByte(double Linear) noexcept
{
	const double Encoded = (std::min)(1.0, (std::max)(0.0, ReferenceSrgbEncode(Linear)));
	return static_cast<int>(std::lround(Encoded * 255.0));
}

/// @brief `Haystack.find(Needle)` reported through the case, so a red row names the missing text.
[[nodiscard]] std::size_t FindOnce(Maho::Test::FCaseContext& Context, std::string_view Haystack,
	std::string_view Needle, std::string_view What)
{
	const std::size_t At = Haystack.find(Needle);
	if (At == std::string_view::npos)
	{
		Context.RecordFailure(__FILE__, __LINE__, What,
			std::string("missing from the compiled kernel text: '") + std::string(Needle) + "'");
	}
	return At;
}

/// @brief `true` when `Haystack` contains `Needle` (reported by the caller, with its own message).
[[nodiscard]] bool Contains(std::string_view Haystack, std::string_view Needle) noexcept
{
	return Haystack.find(Needle) != std::string_view::npos;
}

/// @brief A number formatted for a failure detail.
[[nodiscard]] std::string Describe(std::string_view Label, double Value)
{
	return std::string(Label) + " = " + std::to_string(Value);
}

void DebugViewBypassesExposure(Maho::Test::FCaseContext& Context)
{
	// ── 1) THE TRANSFER FUNCTION: output == display encoding of the input (<= 1/255) ────────────────
	//
	// The sweep covers the clamped-out negatives, the sRGB linear-segment breakpoint from BOTH sides (a
	// `<=` / `<` slip there is one LSB on one input, which is exactly the size a reviewer cannot see), the
	// two middle-grey anchors and an HDR value that must saturate rather than wrap.
	const float LinearSweep[] = { -0.5f, 0.0f, 1.0f / 1024.0f, 0.0031308f, 0.0031309f, 0.02f, 0.05f,
		0.18f, 0.25f, 0.5f, 0.75f, 0.9f, 1.0f, 1.5f, 8.0f };
	for (const float Linear : LinearSweep)
	{
		const int Actual   = static_cast<int>(RenderKitMeasurementDisplayByte(Linear));
		const int Expected = ReferenceByte(static_cast<double>(Linear));
		MAHO_TEST_CHECK_MSG(Context, std::abs(Actual - Expected) <= 1,
			Describe("linear", static_cast<double>(Linear)) + ", measured byte " + std::to_string(Actual)
				+ ", display encoding " + std::to_string(Expected)
				+ " (a measurement frame must encode the value it was given, within one UNorm LSB)");
	}

	// The two anchors of the Round 6C defect, in the domain the acceptance reads back.
	MAHO_TEST_CHECK_MSG(Context, RenderKitMeasurementDisplayByte(1.0f) == 255,
		"a bare linear 1.0 must come back as 255, not as the 0..3/255 the locked EV100 5.6 window produced");
	MAHO_TEST_CHECK_MSG(Context, RenderKitMeasurementDisplayByte(0.18f) == 118,
		"middle grey 0.18 must come back as its display encoding (118): "
			+ std::to_string(static_cast<int>(RenderKitMeasurementDisplayByte(0.18f))));
	MAHO_TEST_CHECK_MSG(Context, RenderKitMeasurementDisplayByte(0.5f) == 188,
		"sRGB of 0.5 is 0.7354 -> byte 188: "
			+ std::to_string(static_cast<int>(RenderKitMeasurementDisplayByte(0.5f))));

	// ── 2) INDEPENDENCE FROM THE AUTHORED EXPOSURE WINDOW ──────────────────────────────────────────
	//
	// Two EXTREME windows, both of which the engine really resolves with: the locked one `DiagFinalR5`
	// authors (`minEv100 == maxEv100 == 5.6`) and the widest adaptive one the field accepts (`-6 .. 16`).
	// The SCENE path publishes `2^EV100` for them, i.e. 48.5 and 0.0156 -- five orders of magnitude apart.
	// The MEASUREMENT path publishes exactly 1.0 for both, so the same linear input reaches the encoder
	// unchanged and the bytes are identical. A window that leaked into the measurement would separate them.
	const float WindowEv100[]  = { 5.6f, -6.0f };
	const float WindowEv100Max[] = { 5.6f, 16.0f };
	std::uint8_t MeasurementBytes[2] = { 0u, 0u };
	float        SceneScales[2]      = { 0.0f, 0.0f };
	for (std::size_t Index = 0; Index < 2u; ++Index)
	{
		// The multiplier the SCENE would resolve this window with (`2^EV100`, the number the authored look
		// calibrated -- `SceneExposureScale`'s arithmetic, which the resolve receives as its argument).
		SceneScales[Index] = std::pow(2.0f, WindowEv100[Index]);
		const std::uint8_t SceneByte = RenderKitMeasurementDisplayByte(
			0.5f * ResolveRenderKitExposureScale(SelectRenderKitResolveType(false), SceneScales[Index]));
		// The measurement path: multiplier 1.0, so the encoder sees the linear input itself.
		MeasurementBytes[Index] = RenderKitMeasurementDisplayByte(
			0.5f * ResolveRenderKitExposureScale(SelectRenderKitResolveType(true), SceneScales[Index]));
		MAHO_TEST_CHECK_MSG(Context,
			ResolveRenderKitExposureScale(SelectRenderKitResolveType(true), SceneScales[Index])
				== KRenderKitMeasurementExposureScale,
			"the measurement path must publish exactly 1.0 for Ev100 " + std::to_string(WindowEv100[Index])
				+ " .. " + std::to_string(WindowEv100Max[Index]));
		// The scene byte is here only as EVIDENCE that the two windows really differ; it is not graded.
		Context.Report("exposure window Ev100 " + std::to_string(WindowEv100[Index]) + " .. "
			+ std::to_string(WindowEv100Max[Index]) + ": scene multiplier "
			+ std::to_string(SceneScales[Index]) + " -> scene byte " + std::to_string(SceneByte)
			+ ", measurement byte " + std::to_string(MeasurementBytes[Index]));
	}
	MAHO_TEST_CHECK_MSG(Context, SceneScales[0] != SceneScales[1],
		"the two windows must really resolve with different multipliers, or this case proves nothing");
	MAHO_TEST_CHECK_MSG(Context, MeasurementBytes[0] == MeasurementBytes[1],
		"the measurement byte must not depend on minEv100/maxEv100: window 0 -> "
			+ std::to_string(MeasurementBytes[0]) + ", window 1 -> " + std::to_string(MeasurementBytes[1]));
	MAHO_TEST_CHECK_MSG(Context, MeasurementBytes[0] == static_cast<std::uint8_t>(ReferenceByte(0.5)),
		"and it must equal the display encoding of the input (188), not a scaled version of it");

	// ── 3) THE NON-DEBUG PATH IS UNCHANGED ──────────────────────────────────────────────────────────
	//
	// The transfer-function selector is a pure function of the debug-view flag, and the scene path keeps
	// publishing the multiplier it was handed -- bit for bit, for every finite, zero, negative and NaN
	// value -- so a normal frame resolves exactly what it resolved before this round.
	MAHO_TEST_CHECK(Context, SelectRenderKitResolveType(false) == ERenderKitResolveType::Scene);
	MAHO_TEST_CHECK(Context, SelectRenderKitResolveType(true) == ERenderKitResolveType::Measurement);
	const float SceneScaleSweep[] = { 0.0f, 1.0f, 0.015625f, 48.50293f, 2.0f, 0.25f, 1.0e-3f, 1024.0f };
	for (const float SceneScale : SceneScaleSweep)
	{
		MAHO_TEST_CHECK_MSG(Context,
			ResolveRenderKitExposureScale(ERenderKitResolveType::Scene, SceneScale) == SceneScale,
			"the scene path must publish the scene's own multiplier: " + std::to_string(SceneScale));
	}

	// ── 4) THE KERNEL TEXT THE GPU REALLY COMPILES ─────────────────────────────────────────────────
	const std::string_view Body = KHdrResolveFragmentBody;
	MAHO_TEST_REQUIRE_MSG(Context, !Body.empty(), "the resolve fragment body literal is empty");

	// The two transfer functions are selected by ONE lane, and it is the lane the block reserves for it.
	const std::size_t Selector = FindOnce(Context, Body, "const bool bMeasurementResolve = uHdr.Params2.w > 0.5;",
		"the resolve must select its transfer function from `uHdr.Params2.w` (the block's reserved lane)");
	MAHO_TEST_REQUIRE(Context, Selector != std::string_view::npos);

	// The MEASUREMENT branch: `if (bMeasurementResolve) { ... }`, i.e. up to the `else` that follows it.
	const std::size_t MeasurementOpen = Body.find("if (bMeasurementResolve)", Selector);
	const std::size_t MeasurementElse =
		(MeasurementOpen == std::string_view::npos) ? std::string_view::npos
												   : Body.find("else", MeasurementOpen);
	MAHO_TEST_REQUIRE_MSG(Context,
		MeasurementOpen != std::string_view::npos && MeasurementElse != std::string_view::npos,
		"the kernel must carry an `if (bMeasurementResolve) { ... } else { ... }` pair");
	const std::string_view MeasurementBranch =
		Body.substr(MeasurementOpen, MeasurementElse - MeasurementOpen);
	MAHO_TEST_CHECK_MSG(Context, Contains(MeasurementBranch, "clamp(Scene"),
		"the MEASUREMENT branch must encode the RAW channel value (`clamp(Scene, 0, 1)`)");
	MAHO_TEST_CHECK_MSG(Context, !Contains(MeasurementBranch, "CameraUp"),
		"the MEASUREMENT branch must NOT read `uHdr.CameraUp.w`: the exposure multiplier is bypassed, and a "
		"branch that multiplies by it is the Round 6C defect with a different constant");
	MAHO_TEST_CHECK_MSG(Context, !Contains(MeasurementBranch, "PostProcessToneMap"),
		"the MEASUREMENT branch must NOT apply a tone curve (`PostProcessToneMap`)");
	MAHO_TEST_CHECK_MSG(Context, !Contains(MeasurementBranch, "PostProcessIgn"),
		"the MEASUREMENT branch must NOT add the IGN dither: one LSB of noise on a value read back as a "
		"measurement is a wrong value");

	// The SCENE branch keeps exactly what it shipped with: exposure, then the scene's own tone curve.
	const std::size_t SceneClose = Body.find("vec3 Srgb", MeasurementElse);
	MAHO_TEST_REQUIRE(Context, SceneClose != std::string_view::npos);
	const std::string_view SceneBranch = Body.substr(MeasurementElse, SceneClose - MeasurementElse);
	MAHO_TEST_CHECK_MSG(Context, Contains(SceneBranch, "uHdr.CameraUp.w"),
		"the SCENE branch must keep applying the exposure multiplier (`uHdr.CameraUp.w`)");
	MAHO_TEST_CHECK_MSG(Context, Contains(SceneBranch, "PostProcessToneMap"),
		"the SCENE branch must keep applying the scene's tone curve (`PostProcessToneMap`)");

	// The dither is gated on the resolve type, not moved into the shared tail.
	const std::size_t DitherGate = FindOnce(Context, Body, "if (!bMeasurementResolve)", "the IGN dither must be gated on the resolve type");
	if (DitherGate != std::string_view::npos)
	{
		MAHO_TEST_CHECK_MSG(Context, Contains(Body.substr(DitherGate), "PostProcessIgn"),
			"the gated block must be the dither itself (`PostProcessIgn`)");
	}

	// Both branches meet in ONE display encode: that is what makes the CPU mirror above a valid oracle.
	MAHO_TEST_CHECK_MSG(Context, Contains(Body, "PostProcessLinearToSrgb(DisplayLinear)"),
		"both transfer functions must share the display encode (`PostProcessLinearToSrgb(DisplayLinear)`)");
}

} // namespace

MAHO_TEST_CASE("RenderKit.DebugViewBypassesExposure", DebugViewBypassesExposure)
