/// @file
/// @brief `Importer.ManifestAtmosphereAndLux` -- the parse-side contract for the two fields R6B added to
///        the world manifest: `worldFx.skyAtmosphere` (the physical atmosphere a level authors) and
///        `intensityUnit: "Lux"` (the DIRECTIONAL light's unit).
///
/// WHY THIS CASE EXISTS. Both fields are pure passthroughs, and a passthrough that is wrong is invisible in
/// a picture: a manifest whose Rayleigh scale height never reached `FAtmosphereParams` still renders a sky
/// (Earth's), and a sun whose unit was silently read as `Lumens` still renders a lit frame (a `4*pi` too
/// dim, which auto exposure then hides). The only honest gate is "what did the parser produce for a
/// document that says exactly this", which is what this case asserts -- with no device, no window and no
/// scene.
///
/// It grades three documents, and each one is a real regression risk rather than a happy path:
///
///   1. **A fully authored bundle.** All eleven `skyAtmosphere` fields of a non-Earth planet arrive in
///      `FProjectManifest::WorldFx` with their authored values, `bSkyAtmosphereAuthored` is `true`, and
///      `sun_l0`'s `intensityUnit: "Lux"` parses to `EIntensityUnit::Lux` with
///      `bIntensityUnitAuthored == true`. The eleven keys are the native scene package's own spellings, so a
///      rename on either side fails HERE instead of silently defaulting.
///
///   2. **A bundle that predates both fields.** No `skyAtmosphere`, no `intensityUnit`: every atmosphere
///      member must equal `FAtmosphereParams`' own default, both `...Authored` flags must be `false`, and the
///      intensity unit must be `Lumens`. That is the byte-compatible promise the defaults make, so it is
///      asserted field by field -- including the two ground-albedo sources, which is the one place where a
///      "helpful" default could change an existing level's sky.
///
///   3. **A hostile bundle.** Negative coefficients, a `1e999` (which `strtod` turns into `+inf`), a
///      Henyey-Greenstein `g` far outside `[-1, 1]`, a zero scale height and a top radius BELOW the planet
///      radius. Nothing may become NaN, every value must land inside the domain the engine's kernels are
///      defined on, and the one cross-field invariant (extinction >= scattering, shell thickness > 0) must
///      hold -- because a NaN that reaches the LUT bake poisons every pixel of the frame.
///
/// The parser is reached through `IProjectImporter::LoadWorldManifest` (the manifest-only door appended in
/// R6B) with `ProjectImporter.dll` installed ANONYMOUSLY by `FEngineRuntime`, so this binary links no plugin
/// import library (R3) and the case exercises the exact function `ImportWorld` runs.
#include "TestFramework.h"

#include <ProjectImporter/IProjectImporter.h>

#include <Atmosphere/IAtmosphere.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>

namespace
{

using namespace ::Maho;

constexpr float KExactTolerance = 1.0e-6f;

/// @brief `true` when the two floats agree to a relative tolerance (values here are authored literals).
[[nodiscard]] bool NearlyEqual(float Left, float Right, float Tolerance = KExactTolerance) noexcept
{
	const float Scale = (std::max)(1.0f, (std::max)(std::fabs(Left), std::fabs(Right)));
	return std::fabs(Left - Right) <= Tolerance * Scale;
}

[[nodiscard]] bool NearlyEqual(const FVec3& Left, const FVec3& Right,
	float Tolerance = KExactTolerance) noexcept
{
	return NearlyEqual(Left.X, Right.X, Tolerance) && NearlyEqual(Left.Y, Right.Y, Tolerance)
		&& NearlyEqual(Left.Z, Right.Z, Tolerance);
}

[[nodiscard]] bool IsFinite(const FVec3& Value) noexcept
{
	return std::isfinite(Value.X) && std::isfinite(Value.Y) && std::isfinite(Value.Z);
}

[[nodiscard]] std::string Describe(const FVec3& Value)
{
	return "(" + std::to_string(Value.X) + ", " + std::to_string(Value.Y) + ", "
		+ std::to_string(Value.Z) + ")";
}

/// @brief A scratch directory under the OS temp root, removed on scope exit.
///
/// The fixture documents are written at RUN time, never committed: the repository carries no bundle, and no
/// absolute path of any machine appears in this file (R11). Removal is best-effort -- a leftover directory
/// under the temp root must never fail the case.
class FScopedScratchDirectory
{
public:
	explicit FScopedScratchDirectory(std::string_view Name)
	{
		std::error_code ErrorCode;
		Path = std::filesystem::temp_directory_path(ErrorCode) / std::filesystem::path(Name);
		if (ErrorCode)
		{
			Path.clear();
			return;
		}
		std::filesystem::remove_all(Path, ErrorCode);
		std::filesystem::create_directories(Path, ErrorCode);
	}

	FScopedScratchDirectory(const FScopedScratchDirectory&)            = delete;
	FScopedScratchDirectory& operator=(const FScopedScratchDirectory&) = delete;

	~FScopedScratchDirectory()
	{
		if (Path.empty())
		{
			return;
		}
		std::error_code ErrorCode;
		std::filesystem::remove_all(Path, ErrorCode);
	}

	[[nodiscard]] const std::filesystem::path& Get() const noexcept { return Path; }

	/// @brief Writes `Text` as `world_scene_manifest.json` inside a NEW sub-directory named `Bundle`.
	[[nodiscard]] bool WriteManifest(std::string_view Bundle, std::string_view Text) const
	{
		if (Path.empty())
		{
			return false;
		}
		std::error_code ErrorCode;
		const std::filesystem::path Directory = Path / std::filesystem::path(Bundle);
		std::filesystem::create_directories(Directory, ErrorCode);
		if (ErrorCode)
		{
			return false;
		}
		std::ofstream Stream(Directory / "world_scene_manifest.json", std::ios::binary | std::ios::trunc);
		if (!Stream)
		{
			return false;
		}
		Stream.write(Text.data(), static_cast<std::streamsize>(Text.size()));
		return static_cast<bool>(Stream);
	}

private:
	std::filesystem::path Path;
};

/// @brief Boots `ProjectImporter` (plus the foundation modules its own install needs) and tears it down.
class FScopedImporterRuntime
{
public:
	FScopedImporterRuntime() = default;

	FScopedImporterRuntime(const FScopedImporterRuntime&)            = delete;
	FScopedImporterRuntime& operator=(const FScopedImporterRuntime&) = delete;

	~FScopedImporterRuntime() { Runtime.Shutdown(); }

	[[nodiscard]] FEngineRuntime& Get() noexcept { return Runtime; }

private:
	FEngineRuntime Runtime;
};

// ── The three fixture documents ─────────────────────────────────────────────────────────────────
//
// They are written as raw string literals on purpose: the JSON is the CONTRACT under test, so it must be
// readable and diffable here rather than assembled by string concatenation helpers that could hide a typo.

/// @brief A non-Earth planet with all eleven fields authored, plus a sun that states its unit.
constexpr std::string_view KAuthoredManifest = R"JSON({
	"worldName": "R6BAtmosphereFixture",
	"sourceEngine": "MahoStudio",
	"meshes": [
		{ "meshId": "SM_Block", "glbPath": "meshes/SM_Block.glb", "name": "Block" }
	],
	"instances": [
		{ "instanceId": "block_0001", "meshId": "SM_Block", "position": [0.0, 0.0, 0.0] }
	],
	"worldFx": {
		"skyLight": {
			"color": [0.55, 0.72, 0.95],
			"lowerHemisphereColor": [0.25, 0.24, 0.22],
			"intensityScale": 1.0
		},
		"skyAtmosphere": {
			"rayleighScattering": [0.006, 0.014, 0.034],
			"rayleighScaleHeightKm": 7.5,
			"mieScattering": 0.004,
			"mieExtinction": 0.0044,
			"mieAnisotropyG": 0.76,
			"mieScaleHeightKm": 1.1,
			"ozoneAbsorption": [0.0007, 0.0019, 0.00009],
			"groundAlbedo": [0.2, 0.3, 0.4],
			"cameraAltitudeKm": 0.3,
			"planetRadiusKm": 6400.0,
			"atmosphereRadiusKm": 6500.0
		}
	},
	"lights": [
		{
			"lightId": "sun_l0",
			"lightType": "Directional",
			"direction": [0.2, -0.9, 0.1],
			"color": [1.0, 0.6, 0.3],
			"intensity": 15.0,
			"intensityUnit": "Lux"
		},
		{
			"lightId": "lamp_explicit",
			"lightType": "Point",
			"direction": [0.0, -1.0, 0.0],
			"color": [1.0, 0.9, 0.8],
			"intensity": 900.0,
			"intensityUnit": "Lumens"
		},
		{
			"lightId": "lamp_silent",
			"lightType": "Point",
			"direction": [0.0, -1.0, 0.0],
			"color": [1.0, 1.0, 1.0],
			"intensity": 40.0
		}
	]
})JSON";

/// @brief A bundle that predates `skyAtmosphere` and `intensityUnit` entirely.
constexpr std::string_view KLegacyManifest = R"JSON({
	"worldName": "R6BLegacyFixture",
	"meshes": [
		{ "meshId": "SM_Block", "glbPath": "meshes/SM_Block.glb", "name": "Block" }
	],
	"instances": [
		{ "instanceId": "block_0001", "meshId": "SM_Block", "position": [0.0, 0.0, 0.0] }
	],
	"worldFx": {
		"skyLight": {
			"color": [0.5, 0.6, 0.9],
			"lowerHemisphereColor": [0.10, 0.20, 0.30],
			"intensityScale": 0.75
		}
	},
	"lights": [
		{ "lightId": "sun_l0", "lightType": "Directional", "intensity": 15.0,
			"direction": [0.2, -0.9, 0.1] }
	]
})JSON";

/// @brief Every field illegal in a different way: negatives, `+inf`, a delta lobe, a degenerate shell.
constexpr std::string_view KHostileManifest = R"JSON({
	"worldName": "R6BHostileFixture",
	"meshes": [
		{ "meshId": "SM_Block", "glbPath": "meshes/SM_Block.glb", "name": "Block" }
	],
	"instances": [
		{ "instanceId": "block_0001", "meshId": "SM_Block", "position": [0.0, 0.0, 0.0] }
	],
	"worldFx": {
		"skyAtmosphere": {
			"rayleighScattering": [-0.5, 1e999, 0.02],
			"rayleighScaleHeightKm": -5.0,
			"mieScattering": 0.05,
			"mieExtinction": 0.01,
			"mieAnisotropyG": 5.0,
			"mieScaleHeightKm": 0.0,
			"ozoneAbsorption": [-0.001, 0.002, 0.0],
			"groundAlbedo": [2.0, -1.0, 0.5],
			"cameraAltitudeKm": -3.0,
			"planetRadiusKm": 0.0,
			"atmosphereRadiusKm": 1.0
		}
	},
	"lights": [
		{ "lightId": "sun_l0", "lightType": "Directional", "intensity": 15.0,
			"unit": "nonsense" }
	]
})JSON";

// ── The three checks ─────────────────────────────────────────────────────────────────────────────

/// @brief Fixture 1: all eleven fields arrive, in the units the engine defines, with the flags set.
void CheckAuthoredAtmosphere(::Maho::Test::FCaseContext& Context, IProjectImporter& Importer,
	const FScopedScratchDirectory& Scratch)
{
	MAHO_TEST_REQUIRE(Context, Scratch.WriteManifest("authored", KAuthoredManifest));

	FProjectManifest Manifest;
	std::string      Error;
	MAHO_TEST_REQUIRE_MSG(Context, Importer.LoadWorldManifest(Scratch.Get() / "authored", Manifest, &Error),
		"LoadWorldManifest refused the authored fixture: " + Error);

	MAHO_TEST_CHECK_MSG(Context, Manifest.WorldName == "R6BAtmosphereFixture",
		"world name: " + Manifest.WorldName);
	MAHO_TEST_CHECK(Context, Manifest.WorldFx.bSkyAtmosphereAuthored);

	const FProjectWorldFx& Fx = Manifest.WorldFx;
	MAHO_TEST_CHECK_MSG(Context, NearlyEqual(Fx.AtmosphereRayleighScattering, FVec3{ 0.006f, 0.014f, 0.034f }),
		"rayleighScattering: " + Describe(Fx.AtmosphereRayleighScattering));
	MAHO_TEST_CHECK_MSG(Context, NearlyEqual(Fx.AtmosphereRayleighScaleHeightKm, 7.5f),
		"rayleighScaleHeightKm: " + std::to_string(Fx.AtmosphereRayleighScaleHeightKm));
	MAHO_TEST_CHECK_MSG(Context, NearlyEqual(Fx.AtmosphereMieScattering, 0.004f),
		"mieScattering: " + std::to_string(Fx.AtmosphereMieScattering));
	MAHO_TEST_CHECK_MSG(Context, NearlyEqual(Fx.AtmosphereMieExtinction, 0.0044f),
		"mieExtinction: " + std::to_string(Fx.AtmosphereMieExtinction));
	MAHO_TEST_CHECK_MSG(Context, NearlyEqual(Fx.AtmosphereMieAnisotropyG, 0.76f),
		"mieAnisotropyG: " + std::to_string(Fx.AtmosphereMieAnisotropyG));
	MAHO_TEST_CHECK_MSG(Context, NearlyEqual(Fx.AtmosphereMieScaleHeightKm, 1.1f),
		"mieScaleHeightKm: " + std::to_string(Fx.AtmosphereMieScaleHeightKm));
	MAHO_TEST_CHECK_MSG(Context, NearlyEqual(Fx.AtmosphereOzoneAbsorption, FVec3{ 0.0007f, 0.0019f, 0.00009f }),
		"ozoneAbsorption: " + Describe(Fx.AtmosphereOzoneAbsorption));
	MAHO_TEST_CHECK_MSG(Context, NearlyEqual(Fx.AtmosphereGroundAlbedo, FVec3{ 0.2f, 0.3f, 0.4f }),
		"groundAlbedo: " + Describe(Fx.AtmosphereGroundAlbedo));
	MAHO_TEST_CHECK_MSG(Context, Fx.bAtmosphereGroundAlbedoAuthored,
		"an authored groundAlbedo must be flagged, or the skyLight ground bounce silently wins");
	MAHO_TEST_CHECK_MSG(Context, NearlyEqual(Fx.AtmosphereCameraAltitudeKm, 0.3f),
		"cameraAltitudeKm: " + std::to_string(Fx.AtmosphereCameraAltitudeKm));
	MAHO_TEST_CHECK_MSG(Context, NearlyEqual(Fx.AtmospherePlanetRadiusKm, 6400.0f),
		"planetRadiusKm: " + std::to_string(Fx.AtmospherePlanetRadiusKm));
	MAHO_TEST_CHECK_MSG(Context, NearlyEqual(Fx.AtmosphereRadiusKm, 6500.0f),
		"atmosphereRadiusKm: " + std::to_string(Fx.AtmosphereRadiusKm));

	// The authored physics must be a REAL planet, not the engine's Earth defaults echoed back: the two
	// radius defaults are 6360 / 6460, so "nothing was parsed" cannot pass the assertions above by accident.
	MAHO_TEST_CHECK(Context, !NearlyEqual(Fx.AtmospherePlanetRadiusKm, FAtmosphereParams{}.PlanetRadiusKm));
	MAHO_TEST_CHECK(Context, !NearlyEqual(Fx.AtmosphereRayleighScaleHeightKm,
		FAtmosphereParams{}.RayleighScaleHeightKm));

	MAHO_TEST_REQUIRE_MSG(Context, Manifest.Lights.size() == 3u,
		"expected 3 lights, got " + std::to_string(Manifest.Lights.size()));
	MAHO_TEST_CHECK_MSG(Context, Manifest.Lights[0].LightId == "sun_l0",
		"first light id: " + Manifest.Lights[0].LightId);
	MAHO_TEST_CHECK_MSG(Context, Manifest.Lights[0].LightType == 0u,
		"`Directional` must parse to LightType 0");
	MAHO_TEST_CHECK_MSG(Context,
		Manifest.Lights[0].IntensityUnit == FProjectLightDesc::EIntensityUnit::Lux,
		"intensityUnit \"Lux\" must parse to EIntensityUnit::Lux");
	MAHO_TEST_CHECK_MSG(Context, Manifest.Lights[0].bIntensityUnitAuthored,
		"an authored intensityUnit must be flagged");
	MAHO_TEST_CHECK_MSG(Context, NearlyEqual(Manifest.Lights[0].Intensity, 15.0f),
		"the sun's authored lux must survive verbatim: " + std::to_string(Manifest.Lights[0].Intensity));

	// The suffix matcher must not swallow its neighbours: `Lumens` still parses to Lumens, and an ABSENT key
	// still means the pre-F4 default with the flag clear.
	MAHO_TEST_CHECK_MSG(Context,
		Manifest.Lights[1].IntensityUnit == FProjectLightDesc::EIntensityUnit::Lumens,
		"an explicit \"Lumens\" must stay Lumens (the `lux` suffix must not match it)");
	MAHO_TEST_CHECK(Context, Manifest.Lights[1].bIntensityUnitAuthored);
	MAHO_TEST_CHECK_MSG(Context,
		Manifest.Lights[2].IntensityUnit == FProjectLightDesc::EIntensityUnit::Lumens,
		"an absent unit keeps the pre-F4 Lumens default");
	MAHO_TEST_CHECK_MSG(Context, !Manifest.Lights[2].bIntensityUnitAuthored,
		"an absent unit must leave bIntensityUnitAuthored false");
}

/// @brief Fixture 2: no `skyAtmosphere`, no `intensityUnit` -- the pre-field behaviour, field by field.
void CheckLegacyDefaults(::Maho::Test::FCaseContext& Context, IProjectImporter& Importer,
	const FScopedScratchDirectory& Scratch)
{
	MAHO_TEST_REQUIRE(Context, Scratch.WriteManifest("legacy", KLegacyManifest));

	FProjectManifest Manifest;
	std::string      Error;
	MAHO_TEST_REQUIRE_MSG(Context, Importer.LoadWorldManifest(Scratch.Get() / "legacy", Manifest, &Error),
		"LoadWorldManifest refused the legacy fixture: " + Error);

	const FProjectWorldFx& Fx = Manifest.WorldFx;
	MAHO_TEST_CHECK_MSG(Context, !Fx.bSkyAtmosphereAuthored,
		"a bundle without `skyAtmosphere` must not claim one was authored");
	MAHO_TEST_CHECK_MSG(Context, !Fx.bAtmosphereGroundAlbedoAuthored,
		"without `groundAlbedo` the skyLight ground bounce must keep ownership");

	// The eleven defaults ARE `FAtmosphereParams`' defaults: that equality is the whole backward-compatibility
	// argument, so it is asserted against the engine's struct rather than against copied literals.
	const FAtmosphereParams Defaults{};
	MAHO_TEST_CHECK_MSG(Context, NearlyEqual(Fx.AtmosphereRayleighScattering, Defaults.RayleighScattering),
		"rayleighScattering default: " + Describe(Fx.AtmosphereRayleighScattering));
	MAHO_TEST_CHECK(Context, NearlyEqual(Fx.AtmosphereRayleighScaleHeightKm, Defaults.RayleighScaleHeightKm));
	MAHO_TEST_CHECK(Context, NearlyEqual(Fx.AtmosphereMieScattering, Defaults.MieScattering));
	MAHO_TEST_CHECK(Context, NearlyEqual(Fx.AtmosphereMieExtinction, Defaults.MieExtinction));
	MAHO_TEST_CHECK(Context, NearlyEqual(Fx.AtmosphereMieAnisotropyG, Defaults.MieAnisotropyG));
	MAHO_TEST_CHECK(Context, NearlyEqual(Fx.AtmosphereMieScaleHeightKm, Defaults.MieScaleHeightKm));
	MAHO_TEST_CHECK_MSG(Context, NearlyEqual(Fx.AtmosphereOzoneAbsorption, Defaults.OzoneAbsorption),
		"ozoneAbsorption default: " + Describe(Fx.AtmosphereOzoneAbsorption));
	MAHO_TEST_CHECK_MSG(Context, NearlyEqual(Fx.AtmosphereGroundAlbedo, Defaults.GroundAlbedo),
		"groundAlbedo default: " + Describe(Fx.AtmosphereGroundAlbedo));
	MAHO_TEST_CHECK(Context, NearlyEqual(Fx.AtmosphereCameraAltitudeKm, Defaults.CameraAltitudeKm));
	MAHO_TEST_CHECK(Context, NearlyEqual(Fx.AtmospherePlanetRadiusKm, Defaults.PlanetRadiusKm));
	MAHO_TEST_CHECK(Context, NearlyEqual(Fx.AtmosphereRadiusKm, Defaults.AtmosphereRadiusKm));

	// The fields that DID exist before R6B are untouched by the new block.
	MAHO_TEST_CHECK_MSG(Context, NearlyEqual(Fx.SkyIntensityScale, 0.75f),
		"skyLight.intensityScale: " + std::to_string(Fx.SkyIntensityScale));
	MAHO_TEST_CHECK_MSG(Context, NearlyEqual(Fx.SkyLowerHemisphereColor, FVec3{ 0.10f, 0.20f, 0.30f }),
		"skyLight.lowerHemisphereColor: " + Describe(Fx.SkyLowerHemisphereColor));

	MAHO_TEST_REQUIRE_MSG(Context, Manifest.Lights.size() == 1u,
		"expected 1 light, got " + std::to_string(Manifest.Lights.size()));
	MAHO_TEST_CHECK_MSG(Context,
		Manifest.Lights[0].IntensityUnit == FProjectLightDesc::EIntensityUnit::Lumens,
		"an absent intensityUnit keeps the pre-F4 Lumens default");
	MAHO_TEST_CHECK(Context, !Manifest.Lights[0].bIntensityUnitAuthored);
}

/// @brief Fixture 3: every illegal spelling at once -- no NaN, and every value inside the engine's domain.
void CheckHostileAtmosphere(::Maho::Test::FCaseContext& Context, IProjectImporter& Importer,
	const FScopedScratchDirectory& Scratch)
{
	MAHO_TEST_REQUIRE(Context, Scratch.WriteManifest("hostile", KHostileManifest));

	FProjectManifest Manifest;
	std::string      Error;
	MAHO_TEST_REQUIRE_MSG(Context, Importer.LoadWorldManifest(Scratch.Get() / "hostile", Manifest, &Error),
		"LoadWorldManifest refused the hostile fixture: " + Error);

	const FProjectWorldFx& Fx = Manifest.WorldFx;
	MAHO_TEST_CHECK(Context, Fx.bSkyAtmosphereAuthored);

	// ── nothing became NaN / inf ────────────────────────────────────────────────────────────────
	MAHO_TEST_CHECK_MSG(Context, IsFinite(Fx.AtmosphereRayleighScattering),
		"rayleighScattering went non-finite: " + Describe(Fx.AtmosphereRayleighScattering));
	MAHO_TEST_CHECK_MSG(Context, IsFinite(Fx.AtmosphereOzoneAbsorption),
		"ozoneAbsorption went non-finite: " + Describe(Fx.AtmosphereOzoneAbsorption));
	MAHO_TEST_CHECK_MSG(Context, IsFinite(Fx.AtmosphereGroundAlbedo),
		"groundAlbedo went non-finite: " + Describe(Fx.AtmosphereGroundAlbedo));
	MAHO_TEST_CHECK(Context, std::isfinite(Fx.AtmosphereRayleighScaleHeightKm));
	MAHO_TEST_CHECK(Context, std::isfinite(Fx.AtmosphereMieScattering));
	MAHO_TEST_CHECK(Context, std::isfinite(Fx.AtmosphereMieExtinction));
	MAHO_TEST_CHECK(Context, std::isfinite(Fx.AtmosphereMieAnisotropyG));
	MAHO_TEST_CHECK(Context, std::isfinite(Fx.AtmosphereMieScaleHeightKm));
	MAHO_TEST_CHECK(Context, std::isfinite(Fx.AtmosphereCameraAltitudeKm));
	MAHO_TEST_CHECK(Context, std::isfinite(Fx.AtmospherePlanetRadiusKm));
	MAHO_TEST_CHECK(Context, std::isfinite(Fx.AtmosphereRadiusKm));

	// ── every value landed in the domain the kernels are defined on ─────────────────────────────
	MAHO_TEST_CHECK_MSG(Context, Fx.AtmosphereRayleighScattering.X == 0.0f,
		"a negative coefficient must clamp to 0, got " + std::to_string(Fx.AtmosphereRayleighScattering.X));
	MAHO_TEST_CHECK_MSG(Context,
		NearlyEqual(Fx.AtmosphereRayleighScattering.Y, FAtmosphereParams{}.RayleighScattering.Y),
		"a `1e999` channel must keep the engine default, got "
			+ std::to_string(Fx.AtmosphereRayleighScattering.Y));
	MAHO_TEST_CHECK(Context, NearlyEqual(Fx.AtmosphereRayleighScattering.Z, 0.02f));
	MAHO_TEST_CHECK_MSG(Context, Fx.AtmosphereRayleighScaleHeightKm > 0.0f,
		"a negative scale height must clamp above zero");
	MAHO_TEST_CHECK(Context, Fx.AtmosphereMieScattering >= 0.0f);
	MAHO_TEST_CHECK_MSG(Context, Fx.AtmosphereMieExtinction >= Fx.AtmosphereMieScattering,
		"extinction below scattering describes an amplifying medium: " + std::to_string(Fx.AtmosphereMieExtinction)
			+ " < " + std::to_string(Fx.AtmosphereMieScattering));
	MAHO_TEST_CHECK_MSG(Context, Fx.AtmosphereMieAnisotropyG < 1.0f && Fx.AtmosphereMieAnisotropyG > -1.0f,
		"the Henyey-Greenstein `g` must stay inside (-1, 1): " + std::to_string(Fx.AtmosphereMieAnisotropyG));
	MAHO_TEST_CHECK(Context, Fx.AtmosphereMieScaleHeightKm > 0.0f);
	MAHO_TEST_CHECK(Context, Fx.AtmosphereOzoneAbsorption.X >= 0.0f);
	MAHO_TEST_CHECK(Context, Fx.AtmosphereOzoneAbsorption.Y >= 0.0f);
	MAHO_TEST_CHECK(Context, Fx.AtmosphereOzoneAbsorption.Z >= 0.0f);
	MAHO_TEST_CHECK(Context, Fx.AtmosphereGroundAlbedo.X <= 1.0f && Fx.AtmosphereGroundAlbedo.Y >= 0.0f);
	MAHO_TEST_CHECK(Context, Fx.AtmosphereGroundAlbedo.Z >= 0.0f && Fx.AtmosphereGroundAlbedo.Z <= 1.0f);
	MAHO_TEST_CHECK(Context, Fx.AtmosphereCameraAltitudeKm >= 0.0f);
	MAHO_TEST_CHECK_MSG(Context, Fx.AtmospherePlanetRadiusKm > 0.0f,
		"a zero planet radius must not reach the renderer");
	MAHO_TEST_CHECK_MSG(Context, Fx.AtmosphereRadiusKm > Fx.AtmospherePlanetRadiusKm,
		"the atmospheric shell must have a non-zero thickness: " + std::to_string(Fx.AtmosphereRadiusKm) + " <= "
			+ std::to_string(Fx.AtmospherePlanetRadiusKm));

	// A light whose only unit-ish key is misspelled (`unit`, not `intensityUnit`) keeps the pre-F4 default.
	MAHO_TEST_REQUIRE_MSG(Context, Manifest.Lights.size() == 1u,
		"expected 1 light, got " + std::to_string(Manifest.Lights.size()));
	MAHO_TEST_CHECK(Context, !Manifest.Lights[0].bIntensityUnitAuthored);
	MAHO_TEST_CHECK(Context,
		Manifest.Lights[0].IntensityUnit == FProjectLightDesc::EIntensityUnit::Lumens);
}

/// @brief The manifest-only door itself: a directory with no manifest is a `false` + a reason, never a throw.
void CheckMissingManifest(::Maho::Test::FCaseContext& Context, IProjectImporter& Importer,
	const FScopedScratchDirectory& Scratch)
{
	if (Scratch.Get().empty())
	{
		return;
	}
	FProjectManifest Manifest;
	Manifest.WorldName = "stale";
	std::string Error;
	MAHO_TEST_CHECK(Context, !Importer.LoadWorldManifest(Scratch.Get() / "no_such_bundle", Manifest, &Error));
	MAHO_TEST_CHECK_MSG(Context, !Error.empty(), "a failed load must report WHY");
	MAHO_TEST_CHECK_MSG(Context, Manifest.WorldName.empty(),
		"a failed load must leave a zeroed manifest, not a half-parsed one");
}

/// @brief The case body: boot `ProjectImporter` once, then grade the three documents through its door.
void RunManifestAtmosphereAndLux(::Maho::Test::FCaseContext& Context)
{
	FScopedImporterRuntime Scoped;
	FEngineRuntime&        Runtime = Scoped.Get();

	FEngineConfig Config;
	Config.NumWorkers = 1;
	// `ProjectImporter` DECLARES `ECS / GameWorld / Asset / StandardAssets / Log` as module dependencies (the
	// services its import path drives through `GetService<T>()`), and `InstallBatch` refuses a batch with a
	// missing declared dependency by design -- so the whole closure is named here. `LoadWorldManifest` itself
	// touches none of them: the extra modules are what the plugin's own descriptor requires, not what this
	// case grades.
	Config.StartupModules = { "Paths", "Config", "Log", "ECS", "Name", "Asset", "StandardAssets", "GameWorld",
		"ProjectImporter" };
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));

	IProjectImporter* Importer = GetProjectImporter();
	MAHO_TEST_REQUIRE_MSG(Context, Importer != nullptr,
		"ProjectImporter.dll did not publish IProjectImporter");

	FScopedScratchDirectory Scratch("maho_r6b_manifest_atmosphere_lux");
	MAHO_TEST_REQUIRE_MSG(Context, !Scratch.Get().empty(),
		"the OS temp directory is not usable, so the fixture documents cannot be written");

	CheckAuthoredAtmosphere(Context, *Importer, Scratch);
	if (Context.IsAborted())
	{
		return;
	}
	CheckLegacyDefaults(Context, *Importer, Scratch);
	if (Context.IsAborted())
	{
		return;
	}
	CheckHostileAtmosphere(Context, *Importer, Scratch);
	if (Context.IsAborted())
	{
		return;
	}
	CheckMissingManifest(Context, *Importer, Scratch);
}

} // namespace

MAHO_TEST_CASE("Importer.ManifestAtmosphereAndLux", RunManifestAtmosphereAndLux)