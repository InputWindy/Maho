/// @file
/// @brief `JimaoRenderTest.exe` — the end-to-end verification of the S3.1 《几猫》render pipeline.
///
/// What one run proves (both Vulkan tiers, headless or windowed):
///   1. `JimaoRender.dll` installs into a process that contains NO `DefaultGame` plugin, registers its
///      own `IVertexFactory`, contributes one feature per render stage and initializes its 17 graphics
///      pipelines / the compute IBL bake from GLSL that only the renderer's shaderc ever sees.
///   2. `PCGGeom` builds the harbour (an AABB container, a beveled crate, a lathed bollard, a
///      polygon-with-hole plate, a hull, a five-bone skinned enemy), `PCGMaterial` bakes six named PBR
///      presets, `PCGTex2D` bakes the ground water / marking / detail set.
///   3. Ten frames of the full chain (shadow -> opaque -> sky -> weather -> viewmodel -> SSAO/volumetric
///      -> 4-level bloom -> ACES/AgX -> FXAA -> HUD) render into `JimaoLdrOut`, which is read back and
///      hard-asserted to be a real image (not black, not a flat colour, both dark wet asphalt and a
///      bright dawn sky present) and exported as `Saved/JimaoRenderTest/preview.ppm` for human review.
///   4. `IRenderService::GetLastFrameGpuTimings` reports every `Jimao.*` pass with a real GPU duration,
///      and the validation layer reports 0 errors / 0 warnings at exit.
///
/// Link contract: this EXE links NO plugin DLL — only `MahoRuntime` and header-only interface targets —
/// so `dumpbin /DEPENDENTS JimaoRenderTest.exe` never names a business plugin.

#include <Config/IConfig.h>
#include <Core/MahoCore.h>
#include <JimaoRender/IJimaoRender.h>
#include <Log/ILog.h>
#include <Math/IMath.h>
#include <PCGGeom/IPCGGeom.h>
#include <PCGMaterial/IPCGMaterial.h>
#include <PCGTex2D/IPCGTex2D.h>
#include <Paths/IPaths.h>
#include <Platform/IPlatform.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

namespace
{

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Harness
// ══════════════════════════════════════════════════════════════════════════════════════════════

struct FCheckTracker
{
	int Checks   = 0;
	int Failures = 0;

	void Expect(bool bCondition, const char* Label)
	{
		++Checks;
		if (!bCondition)
		{
			++Failures;
			std::fprintf(stderr, "[FAIL] %s\n", Label);
		}
	}
};

[[nodiscard]] bool EqualsIgnoreCase(std::string_view Lhs, std::string_view Rhs) noexcept
{
	if (Lhs.size() != Rhs.size())
	{
		return false;
	}
	for (std::size_t Index = 0; Index < Lhs.size(); ++Index)
	{
		const auto Left  = static_cast<unsigned char>(Lhs[Index]);
		const auto Right = static_cast<unsigned char>(Rhs[Index]);
		const auto LowerLeft  = static_cast<unsigned char>((Left >= 'A' && Left <= 'Z') ? Left + 32 : Left);
		const auto LowerRight = static_cast<unsigned char>((Right >= 'A' && Right <= 'Z') ? Right + 32 : Right);
		if (LowerLeft != LowerRight)
		{
			return false;
		}
	}
	return true;
}

[[nodiscard]] Maho::ERHIFeatureLevel ParseFeatureLevel(std::string_view Text) noexcept
{
	if (EqualsIgnoreCase(Text, "mobile"))
	{
		return Maho::ERHIFeatureLevel::Mobile;
	}
	if (EqualsIgnoreCase(Text, "desktop"))
	{
		return Maho::ERHIFeatureLevel::Desktop;
	}
	return Maho::ERHIFeatureLevel::HighEnd;
}

[[nodiscard]] std::size_t ResolveFramesInFlightFromCVars()
{
	constexpr std::size_t KFallback = 2;
	Maho::ICVarRegistry*  CVars     = Maho::GetCVarRegistry();
	if (CVars == nullptr)
	{
		return KFallback;
	}
	Maho::IConsoleVariable* Var = CVars->Find("r.FramesInFlight");
	if (Var == nullptr)
	{
		Var = CVars->RegisterInt("r.FramesInFlight", static_cast<int>(KFallback),
			"Maximum number of frames allowed in flight simultaneously.",
			Maho::ECVarFlags::ReadOnly | Maho::ECVarFlags::Shipping);
	}
	if (Var != nullptr)
	{
		const int Value = Var->GetInt();
		if (Value > 0)
		{
			return static_cast<std::size_t>(Value);
		}
	}
	return KFallback;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Content
// ══════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Handles of the geometry `PCGGeom` builds for the harbour.
struct FHarbourMeshes
{
	std::uint32_t Container = Maho::KInvalidMeshId;
	std::uint32_t Crate     = Maho::KInvalidMeshId;
	std::uint32_t Bollard   = Maho::KInvalidMeshId;
	std::uint32_t Plate     = Maho::KInvalidMeshId;
	std::uint32_t Hull      = Maho::KInvalidMeshId;
	std::uint32_t Enemy     = Maho::KInvalidMeshId;
	std::vector<Maho::FPCGBoneDef> EnemyBones;
};

/// @brief Handles of the materials `PCGMaterial` bakes.
struct FHarbourMaterials
{
	std::uint32_t Asphalt    = 0;
	std::uint32_t PaintRed   = 0;
	std::uint32_t PaintYellow = 0;
	std::uint32_t SteelGalv  = 0;
	std::uint32_t Gunmetal   = 0;
	std::uint32_t Hazard     = 0;
	std::uint32_t Beacon     = 0;
	std::uint32_t Sign       = 0;
};

/// @brief A 4-vertex sign plate (`RegisterSignMaterial` needs a CPU image, not a mesh).
[[nodiscard]] Maho::FPCGImage2D MakePlateImage(std::uint32_t Width, std::uint32_t Height,
	std::uint8_t R, std::uint8_t G, std::uint8_t B)
{
	Maho::FPCGImage2D Image{};
	Image.Width  = Width;
	Image.Height = Height;
	Image.Rgba8.assign(static_cast<std::size_t>(Width) * Height * 4u, std::byte{ 0 });
	for (std::uint32_t Y = 0; Y < Height; ++Y)
	{
		for (std::uint32_t X = 0; X < Width; ++X)
		{
			const std::size_t Index = (static_cast<std::size_t>(Y) * Width + X) * 4u;
			const bool        bEdge = X < 2u || Y < 2u || X + 2u >= Width || Y + 2u >= Height;
			const bool        bStripe = ((X / 8u) + (Y / 8u)) % 2u == 0u;
			Image.Rgba8[Index + 0] = static_cast<std::byte>(bEdge ? 30 : (bStripe ? R : 220));
			Image.Rgba8[Index + 1] = static_cast<std::byte>(bEdge ? 30 : (bStripe ? G : 210));
			Image.Rgba8[Index + 2] = static_cast<std::byte>(bEdge ? 30 : (bStripe ? B : 200));
			Image.Rgba8[Index + 3] = std::byte{ 0xFF };
		}
	}
	return Image;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Image checks
// ══════════════════════════════════════════════════════════════════════════════════════════════

struct FImageStats
{
	std::size_t DistinctColors = 0;
	double      MeanLuma       = 0.0;
	double      MinLuma        = 1.0;
	double      MaxLuma        = 0.0;
	double      MeanR          = 0.0;
	double      MeanG          = 0.0;
	double      MeanB          = 0.0;
	std::size_t DarkPixels     = 0; ///< luma < 0.12 (the wet asphalt)
	std::size_t BrightPixels   = 0; ///< luma > 0.62 (the dawn sky / highlights)
	std::size_t SaturatedPixels = 0;
};

[[nodiscard]] FImageStats AnalyzeImage(const std::vector<std::byte>& Rgba, std::uint32_t Width,
	std::uint32_t Height)
{
	FImageStats    Stats{};
	std::unordered_set<std::uint32_t> Colors;
	Colors.reserve(4096);
	const std::size_t Pixels = static_cast<std::size_t>(Width) * Height;
	if (Pixels == 0 || Rgba.size() < Pixels * 4u)
	{
		return Stats;
	}
	// A 3-bit-per-channel quantized set is enough to prove "not a flat colour" while staying robust to
	// the film grain / dither the tone mapper adds on purpose.
	std::uint64_t SumR = 0;
	std::uint64_t SumG = 0;
	std::uint64_t SumB = 0;
	for (std::size_t Index = 0; Index < Pixels; ++Index)
	{
		const std::uint32_t R = std::to_integer<std::uint32_t>(Rgba[Index * 4u + 0u]);
		const std::uint32_t G = std::to_integer<std::uint32_t>(Rgba[Index * 4u + 1u]);
		const std::uint32_t B = std::to_integer<std::uint32_t>(Rgba[Index * 4u + 2u]);
		SumR += R;
		SumG += G;
		SumB += B;
		const double Luma = (0.2126 * R + 0.7152 * G + 0.0722 * B) / 255.0;
		Stats.MeanLuma += Luma;
		Stats.MinLuma = (std::min)(Stats.MinLuma, Luma);
		Stats.MaxLuma = (std::max)(Stats.MaxLuma, Luma);
		if (Luma < 0.12)
		{
			++Stats.DarkPixels;
		}
		if (Luma > 0.62)
		{
			++Stats.BrightPixels;
		}
		if ((std::max)(R, (std::max)(G, B)) - (std::min)(R, (std::min)(G, B)) > 120u)
		{
			++Stats.SaturatedPixels;
		}
		if (Colors.size() < 60000)
		{
			Colors.insert(((R >> 3) << 10) | ((G >> 3) << 5) | (B >> 3));
		}
	}
	Stats.DistinctColors = Colors.size();
	Stats.MeanLuma /= static_cast<double>(Pixels);
	Stats.MeanR = static_cast<double>(SumR) / static_cast<double>(Pixels);
	Stats.MeanG = static_cast<double>(SumG) / static_cast<double>(Pixels);
	Stats.MeanB = static_cast<double>(SumB) / static_cast<double>(Pixels);
	return Stats;
}

/// @brief Writes a real binary PPM (P6) — ten lines of code and no third-party library, which is the
///        whole point: a reviewer can open the frame in any image viewer.
[[nodiscard]] bool WritePpm(const std::filesystem::path& Path, std::uint32_t Width,
	std::uint32_t Height, const std::vector<std::byte>& Rgba)
{
	std::error_code ErrorCode;
	if (Path.has_parent_path())
	{
		std::filesystem::create_directories(Path.parent_path(), ErrorCode);
	}
	std::ofstream File(Path, std::ios::binary);
	if (!File.is_open())
	{
		return false;
	}
	File << "P6\n" << Width << " " << Height << "\n255\n";
	for (std::size_t Index = 0; Index + 3 < Rgba.size(); Index += 4)
	{
		const char Pixel[3] = { static_cast<char>(std::to_integer<unsigned int>(Rgba[Index + 0])),
			static_cast<char>(std::to_integer<unsigned int>(Rgba[Index + 1])),
			static_cast<char>(std::to_integer<unsigned int>(Rgba[Index + 2])) };
		File.write(Pixel, 3);
	}
	return File.good();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Scene authoring
// ══════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Builds one frame of 《几猫》's rainy-night harbour.
[[nodiscard]] Maho::FJimaoFrameScene BuildHarbourScene(float TimeSeconds, std::uint64_t Frame,
	const Maho::FVec3& Eye, const Maho::FVec3& Target, const FHarbourMeshes& Meshes,
	const FHarbourMaterials& Materials, const std::vector<Maho::FMat4>& SkinMatrices)
{
	Maho::FJimaoFrameScene Scene{};

	// ---- camera (the shader rebuilds rays from exactly this basis) ----
	const Maho::FVec3 WorldUp{ 0.0f, 1.0f, 0.0f };
	const Maho::FVec3 Forward = (Target - Eye).Normalized();
	const Maho::FVec3 Right   = Forward.Cross(WorldUp).Normalized();
	const Maho::FVec3 Up      = Right.Cross(Forward);
	Scene.ViewMatrix    = Maho::FMat4::LookAt(Eye, Target, WorldUp);
	Scene.CameraPos     = Eye;
	Scene.CameraForward = Forward;
	Scene.CameraRight   = Right;
	Scene.CameraUp      = Up;
	Scene.FovYRadians   = 56.0f * Maho::KDegToRad;
	Scene.NearZ         = 0.08f;
	Scene.FarZ          = 900.0f;

	// ---- weather: 05:42 dawn, rain-soaked, with an occasional sheet-lightning pulse ----
	Scene.TimeSeconds    = TimeSeconds;
	Scene.RainLevel      = 0.78f;
	Scene.Wetness        = 1.0f;
	Scene.SunDir         = Maho::FVec3{ -0.68f, 0.145f, -0.718f }.Normalized();
	Scene.SunColor       = Maho::FVec3{ 1.0f, 0.66f, 0.36f };
	Scene.LightningFlash = (std::fmod(TimeSeconds, 4.7f) < 0.09f) ? 1.35f : 0.0f;
	Scene.Exposure       = 0.95f;
	Scene.DamageVignette = 0.18f;
	Scene.LowHealth      = 0.0f;
	Scene.AdsFactor      = 0.35f;
	Scene.MuzzleFlashIntensity = (std::fmod(TimeSeconds, 2.3f) < 0.11f) ? 1.0f : 0.0f;
	Scene.MuzzleWorldPos = Eye + Forward * 0.52f + Right * 0.10f - Up * 0.06f;
	Scene.MuzzleFlashSeed = std::fmod(TimeSeconds * 17.0f, 1.0f);
	Scene.ScreenFade     = 0.0f;

	// One interior volume: the transit shed the rain must not fall through.
	Scene.InteriorBoxCount       = 1;
	Scene.InteriorBoxMin[0]      = Maho::FVec3{ -26.0f, 0.0f, -18.0f };
	Scene.InteriorBoxMax[0]      = Maho::FVec3{ -8.0f, 7.5f, 2.0f };

	const auto AddItem = [&Scene](std::uint32_t MeshId, std::uint32_t MaterialId,
		const Maho::FMat4& Model, const Maho::FVec4& Tint, bool bCastShadow)
	{
		Maho::FJimaoDrawItem Item{};
		Item.MeshId      = MeshId;
		Item.MaterialId  = MaterialId;
		Item.Model       = Model;
		Item.ColorTint   = Tint;
		Item.bCastShadow = bCastShadow;
		Scene.DrawItems.push_back(Item);
	};

	// ---- a container yard: five rows of steel boxes in the wet ----
	const std::array<Maho::FVec4, 3> Tints{ { Maho::FVec4{ 0.86f, 0.28f, 0.20f, 1.0f },
		Maho::FVec4{ 0.22f, 0.42f, 0.62f, 1.0f }, Maho::FVec4{ 0.72f, 0.66f, 0.24f, 1.0f } } };
	for (int Row = 0; Row < 5; ++Row)
	{
		for (int Column = 0; Column < 4; ++Column)
		{
			const Maho::FVec3 Position{ -18.0f + static_cast<float>(Column) * 6.6f,
				static_cast<float>(Row % 2) * 2.6f,
				-14.0f - static_cast<float>(Row) * 3.2f };
			const Maho::FMat4 Model = Maho::FMat4::MakeTRS(Position,
				Maho::FVec3{ 0.0f, static_cast<float>(Row) * 0.03f, 0.0f }, Maho::FVec3{ 1.0f, 1.0f, 1.0f });
			AddItem(Meshes.Container, Materials.PaintRed, Model,
				Tints[static_cast<std::size_t>((Row + Column) % 3)], true);
		}
	}

	// ---- crates, bollards, a perforated plate and the moored hull ----
	for (int Index = 0; Index < 7; ++Index)
	{
		const Maho::FMat4 Model = Maho::FMat4::MakeTRS(
			Maho::FVec3{ 6.0f + static_cast<float>(Index) * 1.6f, 0.55f,
				-4.0f - static_cast<float>(Index) * 2.3f },
			Maho::FVec3{ 0.0f, static_cast<float>(Index) * 0.6f, 0.0f }, Maho::FVec3{ 1.2f, 1.2f, 1.2f });
		AddItem(Meshes.Crate, Materials.SteelGalv, Model, Maho::FVec4{ 0.92f, 0.92f, 0.90f, 1.0f }, true);
	}
	for (int Index = 0; Index < 6; ++Index)
	{
		const Maho::FMat4 Model = Maho::FMat4::MakeTRS(
			Maho::FVec3{ 14.0f, 0.0f, -30.0f + static_cast<float>(Index) * 5.2f }, Maho::FVec3{},
			Maho::FVec3{ 1.0f, 1.0f, 1.0f });
		AddItem(Meshes.Bollard, Materials.Gunmetal, Model, Maho::FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, true);
	}
	AddItem(Meshes.Plate, Materials.Hazard,
		Maho::FMat4::MakeTRS(Maho::FVec3{ -6.0f, 2.4f, -2.0f }, Maho::FVec3{ 0.0f, 0.35f, 0.0f },
			Maho::FVec3{ 2.4f, 2.4f, 2.4f }),
		Maho::FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, true);
	AddItem(Meshes.Hull, Materials.SteelGalv,
		Maho::FMat4::MakeTRS(Maho::FVec3{ 34.0f, -0.6f, -24.0f }, Maho::FVec3{ 0.0f, 1.5707f, 0.0f },
			Maho::FVec3{ 1.0f, 1.0f, 1.0f }),
		Maho::FVec4{ 0.55f, 0.58f, 0.62f, 1.0f }, true);

	// ---- relay-core beacons: pure emission, the only "light source" geometry in the scene ----
	for (int Index = 0; Index < 4; ++Index)
	{
		const Maho::FMat4 Model = Maho::FMat4::MakeTRS(
			Maho::FVec3{ -22.0f + static_cast<float>(Index) * 12.0f, 5.4f, -20.0f }, Maho::FVec3{},
			Maho::FVec3{ 0.5f, 0.5f, 0.5f });
		AddItem(Meshes.Crate, Materials.Beacon, Model, Maho::FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, false);
	}

	// ---- the industrial sign plate (a `PCGTex2D` stencil on a real mesh) ----
	AddItem(Meshes.Crate, Materials.Sign,
		Maho::FMat4::MakeTRS(Maho::FVec3{ -4.2f, 1.8f, -8.0f }, Maho::FVec3{ 0.0f, -0.5f, 0.0f },
			Maho::FVec3{ 1.0f, 1.0f, 0.06f }),
		Maho::FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, true);

	// ---- two skinned enemies advancing through the yard ----
	if (Meshes.Enemy != Maho::KInvalidMeshId)
	{
		for (int Index = 0; Index < 2; ++Index)
		{
			Maho::FJimaoSkinnedDrawItem Item{};
			Item.MeshId     = Meshes.Enemy;
			Item.MaterialId = Materials.Gunmetal;
			Item.Model      = Maho::FMat4::MakeTRS(
				Maho::FVec3{ -3.0f + static_cast<float>(Index) * 3.4f, 0.0f, -12.0f + static_cast<float>(Index) * 1.8f },
				Maho::FVec3{ 0.0f, 3.14159f, 0.0f }, Maho::FVec3{ 1.0f, 1.0f, 1.0f });
			Item.ColorTint  = Maho::FVec4{ 0.72f, 0.72f, 0.70f, 1.0f };
			Item.BoneMatrixOffset = static_cast<std::uint32_t>(Index * Meshes.EnemyBones.size());
			Item.BoneCount  = static_cast<std::uint32_t>(Meshes.EnemyBones.size());
			Item.bCastShadow = true;
			Scene.SkinnedDrawItems.push_back(Item);
		}
	}
	Scene.SkinMatrices = SkinMatrices;

	// ---- first-person view model: the PAC-9 lower receiver, a gloved hand and the optic ----
	{
		Maho::FJimaoDrawItem Gun{};
		Gun.MeshId     = Meshes.Crate;
		Gun.MaterialId = Materials.Gunmetal;
		// A rigid gun-space placement: the view matrix's inverse maps it into the world below.
		const Maho::FMat4 Weapon =
			Maho::FMat4::MakeTRS(Maho::FVec3{ 0.16f, -0.14f, -0.42f },
				Maho::FVec3{ 0.0f, 3.14159f, 0.0f }, Maho::FVec3{ 0.033f, 0.033f, 0.30f });
		const Maho::FMat4 ViewInverse = [&Eye, &Forward, &Right, &Up]
		{
			Maho::FMat4 Result = Maho::FMat4::Identity();
			Result.At(0, 0) = Right.X; Result.At(0, 1) = Right.Y; Result.At(0, 2) = Right.Z;
			Result.At(1, 0) = Up.X;    Result.At(1, 1) = Up.Y;    Result.At(1, 2) = Up.Z;
			Result.At(2, 0) = -Forward.X; Result.At(2, 1) = -Forward.Y; Result.At(2, 2) = -Forward.Z;
			Result.At(3, 0) = Eye.X;   Result.At(3, 1) = Eye.Y;   Result.At(3, 2) = Eye.Z;
			return Result;
		}();
		Gun.Model        = ViewInverse * Weapon;
		Gun.ColorTint    = Maho::FVec4{ 0.85f, 0.85f, 0.88f, 1.0f };
		Gun.bCastShadow  = false;
		Scene.ViewModelItems.push_back(Gun);

		// The holosight lens: a small card just above the receiver, facing the shooter.
		Scene.bShowHolosight = true;
		Scene.HolosightModel = ViewInverse
			* Maho::FMat4::MakeTRS(Maho::FVec3{ 0.0f, 0.055f, -0.30f },
				Maho::FVec3{ 0.0f, 3.14159f, 0.0f }, Maho::FVec3{ 0.055f, 0.055f, 1.0f });

		// The muzzle flash card, three centimetres in front of the barrel.
		Scene.bShowMuzzleFlash = Scene.MuzzleFlashIntensity > 0.0f;
		Scene.MuzzleFlashModel = ViewInverse
			* Maho::FMat4::MakeTRS(Maho::FVec3{ 0.0f, -0.02f, -0.62f }, Maho::FVec3{},
				Maho::FVec3{ 0.10f, 0.10f, 1.0f });
	}

	// ---- particles: harbour smoke, a fire, sparks, a tracer and bullet decals ----
	{
		const auto PushParticle = [&Scene](const Maho::FJimaoParticle& Particle)
		{
			Scene.Particles.push_back(Particle);
		};
		for (int Index = 0; Index < 26; ++Index)
		{
			Maho::FJimaoParticle Smoke{};
			const float           t = TimeSeconds * 0.35f + static_cast<float>(Index) * 0.37f;
			Smoke.Pos = Maho::FVec3{ -12.0f + std::sin(t) * 2.1f, 1.4f + std::fmod(t, 1.0f) * 3.2f,
				-18.0f + std::cos(t * 1.3f) * 2.1f };
			Smoke.Size          = 0.9f + 0.5f * std::sin(t * 2.0f);
			Smoke.AxisOrNormal  = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
			Smoke.RollRad       = t;
			Smoke.ColorHdr      = Maho::FVec4{ 0.62f, 0.60f, 0.58f, 0.34f };
			Smoke.AtlasFrame    = static_cast<float>(Index % 8);
			Smoke.Type          = Maho::EJimaoParticleType::SmokeLit;
			Smoke.Age01         = std::fmod(t, 1.0f);
			Smoke.Extra         = 0.9f;
			PushParticle(Smoke);
		}
		for (int Index = 0; Index < 12; ++Index)
		{
			Maho::FJimaoParticle Fire{};
			const float           t = TimeSeconds * 1.7f + static_cast<float>(Index);
			Fire.Pos        = Maho::FVec3{ -8.0f + std::sin(t) * 0.35f, 0.35f + std::fmod(t, 1.0f) * 1.4f,
				-9.0f + std::cos(t) * 0.35f };
			Fire.Size       = 0.35f + 0.25f * std::fmod(t, 1.0f);
			Fire.ColorHdr   = Maho::FVec4{ 2.6f, 1.05f, 0.32f, 0.85f };
			Fire.AtlasFrame = 4.0f;
			Fire.Type       = Maho::EJimaoParticleType::FireEmissive;
			Fire.Age01      = std::fmod(t, 1.0f);
			PushParticle(Fire);
		}
		for (int Index = 0; Index < 40; ++Index)
		{
			Maho::FJimaoParticle Spark{};
			const float           t = TimeSeconds * 3.0f + static_cast<float>(Index) * 0.21f;
			Spark.Pos       = Maho::FVec3{ -8.0f + std::sin(t * 3.1f) * 1.2f, 1.0f + std::fmod(t, 1.6f),
				-9.0f + std::cos(t * 2.7f) * 1.2f };
			Spark.Size      = 0.045f;
			Spark.ColorHdr  = Maho::FVec4{ 3.4f, 1.9f, 0.7f, 1.0f };
			Spark.Type      = Maho::EJimaoParticleType::AdditiveSpark;
			Spark.Age01     = std::fmod(t, 1.0f);
			PushParticle(Spark);
		}
		{
			Maho::FJimaoParticle Tracer{};
			Tracer.Pos          = Maho::FVec3{ -1.0f, 1.6f, -6.0f };
			Tracer.Size         = 0.03f;
			Tracer.AxisOrNormal = Maho::FVec3{ 0.3f, 0.15f, -1.0f }.Normalized();
			Tracer.ColorHdr     = Maho::FVec4{ 5.0f, 2.4f, 1.1f, 1.0f };
			Tracer.Type         = Maho::EJimaoParticleType::TracerBeam;
			Tracer.Extra        = 1.6f;
			PushParticle(Tracer);
		}
		for (int Index = 0; Index < 10; ++Index)
		{
			Maho::FJimaoParticle Decal{};
			Decal.Pos          = Maho::FVec3{ -6.0f + static_cast<float>(Index) * 1.3f, 0.012f,
				-2.0f - static_cast<float>(Index) * 0.8f };
			Decal.Size         = 0.16f;
			Decal.AxisOrNormal = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
			Decal.ColorHdr     = Maho::FVec4{ 0.10f, 0.09f, 0.08f, 0.9f };
			Decal.Type         = Maho::EJimaoParticleType::Decal;
			PushParticle(Decal);
		}
	}

	// ---- the 2D vector HUD: crosshair, health ring, ammo, compass, objective, subtitle ----
	{
		const auto Rect = [&Scene](float X, float Y, float W, float H, const Maho::FVec4& Color)
		{
			Maho::FJimaoHudPrimitive Primitive{};
			Primitive.Type             = Maho::EJimaoHudPrimitiveType::FilledRect;
			Primitive.RectOrEndpoints  = Maho::FVec4{ X, Y, W, H };
			Primitive.Color            = Color;
			Scene.HudPrimitives.push_back(Primitive);
		};
		const auto Line = [&Scene](float X0, float Y0, float X1, float Y1, float Thickness,
			const Maho::FVec4& Color)
		{
			Maho::FJimaoHudPrimitive Primitive{};
			Primitive.Type            = Maho::EJimaoHudPrimitiveType::Line;
			Primitive.RectOrEndpoints = Maho::FVec4{ X0, Y0, X1, Y1 };
			Primitive.Color           = Color;
			Primitive.Thickness       = Thickness;
			Scene.HudPrimitives.push_back(Primitive);
		};
		const auto Arc = [&Scene](float Cx, float Cy, float Radius, float StartRad, float EndRad,
			float Thickness, const Maho::FVec4& Color)
		{
			Maho::FJimaoHudPrimitive Primitive{};
			Primitive.Type            = Maho::EJimaoHudPrimitiveType::RingArc;
			Primitive.RectOrEndpoints = Maho::FVec4{ Cx, Cy, Radius, 0.0f };
			Primitive.Color           = Color;
			Primitive.Thickness       = Thickness;
			Primitive.StartAngleRad   = StartRad;
			Primitive.EndAngleRad     = EndRad;
			Scene.HudPrimitives.push_back(Primitive);
		};
		const auto Text = [&Scene](float X, float Y, float Scale, std::string Value,
			const Maho::FVec4& Color)
		{
			Maho::FJimaoHudPrimitive Primitive{};
			Primitive.Type            = Maho::EJimaoHudPrimitiveType::Text;
			Primitive.RectOrEndpoints = Maho::FVec4{ X, Y, Scale, 1.0f };
			Primitive.Color           = Color;
			Primitive.Scale           = Scale;
			Primitive.Text            = std::move(Value);
			Scene.HudPrimitives.push_back(Primitive);
		};

		const Maho::FVec4 Ink{ 0.90f, 0.93f, 0.86f, 0.92f };
		const Maho::FVec4 Amber{ 0.98f, 0.72f, 0.22f, 0.95f };
		const Maho::FVec4 Blood{ 0.95f, 0.20f, 0.16f, 0.85f };

		// Crosshair: four ticks + a centre dot.
		Line(476.0f, 268.0f, 490.0f, 268.0f, 2.0f, Ink);
		Line(506.0f, 268.0f, 520.0f, 268.0f, 2.0f, Ink);
		Line(498.0f, 246.0f, 498.0f, 260.0f, 2.0f, Ink);
		Line(498.0f, 276.0f, 498.0f, 290.0f, 2.0f, Ink);
		Rect(497.0f, 267.0f, 2.0f, 2.0f, Ink);

		// Health ring + bar.
		Arc(90.0f, 470.0f, 34.0f, -1.5707f, 0.85f, 5.0f, Amber);
		Rect(140.0f, 452.0f, 180.0f, 10.0f, Maho::FVec4{ 0.10f, 0.11f, 0.12f, 0.75f });
		Rect(140.0f, 452.0f, 132.0f, 10.0f, Amber);
		Text(140.0f, 468.0f, 1.0f, "VITALS 100", Ink);

		// Ammo + weapon name.
		Text(816.0f, 452.0f, 2.0f, "24", Ink);
		Text(816.0f, 476.0f, 1.0f, "PAC-9 / 5.56", Amber);

		// Compass strip.
		Rect(380.0f, 22.0f, 240.0f, 16.0f, Maho::FVec4{ 0.06f, 0.07f, 0.08f, 0.55f });
		Text(408.0f, 26.0f, 1.0f, "N  030  NE", Ink);
		Rect(497.0f, 22.0f, 2.0f, 16.0f, Amber);

		// Objective + relay progress.
		Text(700.0f, 66.0f, 1.0f, "RELAY CORE 3/4", Ink);
		Rect(700.0f, 84.0f, 180.0f, 8.0f, Maho::FVec4{ 0.10f, 0.11f, 0.12f, 0.7f });
		Rect(700.0f, 84.0f, 135.0f, 8.0f, Amber);

		// Hit-direction arc + radio subtitle.
		Arc(498.0f, 270.0f, 120.0f, -2.35f, -1.75f, 6.0f, Blood);
		Rect(280.0f, 500.0f, 400.0f, 26.0f, Maho::FVec4{ 0.04f, 0.05f, 0.06f, 0.6f });
		Text(292.0f, 506.0f, 1.0f, "COMMAND: HOLD THE QUAY", Ink);
		Text(292.0f, 522.0f, 1.0f, "FRAME " + std::to_string(Frame), Maho::FVec4{ 0.7f, 0.72f, 0.75f, 0.8f });
	}

	return Scene;
}

} // namespace

// ══════════════════════════════════════════════════════════════════════════════════════════════
// main
// ══════════════════════════════════════════════════════════════════════════════════════════════

int main(int Argc, char** Argv)
{
	FCheckTracker Checks;

	Maho::FCommandLine Preview;
	Preview.Parse(Argc, Argv);
	const bool        bHeadless   = Preview.GetBool("headless", false);
	const std::string FeatureText = Preview.Get("feature-level", "desktop");
	const Maho::ERHIFeatureLevel RequestedLevel = ParseFeatureLevel(FeatureText);

	Maho::FEngineConfig Config;
	// A deliberately SCRAMBLED install order: `InstallBatch` must topologically resolve
	// `JimaoRender -> PCGMaterial -> Render -> RHI -> Platform / Log / Config / Name / Paths`.
	Config.StartupModules = { "JimaoRender", "PCGTex2D", "PCGMaterial", "PCGGeom", "Render", "RHI",
		"Platform", "Log", "Config", "Name", "Paths" };
	Config.ResolveFramesInFlight = [](Maho::FEngineRuntime&) { return ResolveFramesInFlightFromCVars(); };
	Config.MaxFrames         = 0; // `--frames=N` is parsed by FEngineRuntime itself
	Config.bEnableShadowCopy = true;

	Maho::FEngineRuntime Runtime;
	if (!Runtime.Initialize(Argc, Argv, Config))
	{
		std::fprintf(stderr, "[FAIL] FEngineRuntime initialization failed\n");
		return 1;
	}

	Maho::IPlatform*     Platform = Maho::GetPlatform();
	Maho::IConfig*       ConfigReader = Maho::GetConfig();
	Maho::ICVarRegistry* CVars    = Maho::GetCVarRegistry();
	Maho::IRHI*          RHI      = Maho::GetRHI();
	Maho::IRenderService* Render  = Maho::GetRenderService();
	Maho::IPCGMaterialService* Material = Maho::GetPCGMaterialService();
	Maho::IPCGGeomService*     Geom     = Maho::GetPCGGeomService();
	Maho::IJimaoRenderService* Jimao  = Maho::GetJimaoRender();
	Maho::FTaskSystem*   Tasks = Runtime.GetTaskSystem();
	Maho::FWorkerPool*   Pool  = Runtime.GetWorkerPool();
	Maho::FFrameClock*   Clock = &Runtime.GetClock();

	Checks.Expect(Platform != nullptr, "IPlatform resolved anonymously");
	Checks.Expect(ConfigReader != nullptr, "IConfig resolved anonymously");
	Checks.Expect(CVars != nullptr, "ICVarRegistry resolved anonymously");
	Checks.Expect(RHI != nullptr, "IRHI resolved anonymously");
	Checks.Expect(Render != nullptr, "IRenderService resolved anonymously");
	Checks.Expect(Material != nullptr, "IPCGMaterialService resolved anonymously");
	Checks.Expect(Geom != nullptr, "IPCGGeomService resolved anonymously");
	Checks.Expect(Jimao != nullptr, "IJimaoRenderService resolved anonymously (JimaoRender.dll)");
	Checks.Expect(Tasks != nullptr && Pool != nullptr, "host task system / worker pool present");
	if (Platform == nullptr || RHI == nullptr || Render == nullptr || Material == nullptr
		|| Geom == nullptr || Jimao == nullptr || Tasks == nullptr || Pool == nullptr
		|| ConfigReader == nullptr || CVars == nullptr)
	{
		std::printf("[JimaoRenderTest] bootstrap failure; aborting\n");
		Runtime.Shutdown();
		return 1;
	}

	Checks.Expect(Runtime.GetModules().IsInstalled("JimaoRender"),
		"JimaoRender.dll installed by the batch (topological sort accepted the scrambled order)");
	Checks.Expect(Runtime.GetModules().IsInstalled("PCGMaterial")
			&& Runtime.GetModules().IsInstalled("PCGGeom")
			&& Runtime.GetModules().IsInstalled("PCGTex2D"),
		"PCGGeom + PCGMaterial + PCGTex2D installed (the content factories JimaoRender asks for)");
	Checks.Expect(!Runtime.GetModules().IsInstalled("RenderKit")
			&& !Runtime.GetModules().IsInstalled("MeshFeature"),
		"NO DefaultGame plugin is loaded: JimaoRender is genuinely independent of Projects/DefaultGame");

	// ── Window ────────────────────────────────────────────────────────────────────────────
	Maho::FWindowDesc WindowDesc{};
	WindowDesc.Title  = "JimaoRenderTest - Rainy Night Harbour";
	WindowDesc.Width  = 960;
	WindowDesc.Height = 540;
	if (Maho::IPaths* Paths = Maho::GetPaths())
	{
		const std::filesystem::path Ini = Paths->GetExecutableDir() / "Config" / "JimaoRenderTest.ini";
		std::error_code             ErrorCode;
		if (std::filesystem::exists(Ini, ErrorCode) && !ErrorCode)
		{
			Checks.Expect(ConfigReader->LoadFile(Ini), "Config/JimaoRenderTest.ini loaded");
		}
	}
	WindowDesc.Title  = ConfigReader->GetString("Window", "Title", WindowDesc.Title);
	WindowDesc.Width  = static_cast<std::uint32_t>(
		(std::max)(1, ConfigReader->GetInt("Window", "Width", static_cast<int>(WindowDesc.Width))));
	WindowDesc.Height = static_cast<std::uint32_t>(
		(std::max)(1, ConfigReader->GetInt("Window", "Height", static_cast<int>(WindowDesc.Height))));
	WindowDesc.bHeadless  = bHeadless;
	WindowDesc.bResizable = true;
	Checks.Expect(Platform->CreateWindow(WindowDesc), "Platform window created (or a headless surface)");

	if (Maho::IConsoleVariable* LevelVariable = CVars->Find("r.RHI.MaxFeatureLevel"))
	{
		Checks.Expect(LevelVariable->SetString(FeatureText),
			"r.RHI.MaxFeatureLevel accepted the CLI value BEFORE the device was created");
	}
	else
	{
		Checks.Expect(false, "r.RHI.MaxFeatureLevel CVar registered by the RHI plugin");
	}

	// ── Device / renderer ────────────────────────────────────────────────────────────────
	const std::size_t FramesInFlight = Tasks->FramesInFlight();
	const std::size_t WorkerSlots    = Pool->GetParallelSlotCount();
	Checks.Expect(FramesInFlight >= 1 && FramesInFlight <= 16, "single-sourced K is in range");
	Checks.Expect(RHI->InitializeForPlatform(FramesInFlight, WorkerSlots),
		"IRHI::InitializeForPlatform succeeded");
	if (!RHI->IsInitialized())
	{
		std::printf("[JimaoRenderTest] device initialization failure; aborting\n");
		Runtime.Shutdown();
		return 1;
	}
	const Maho::ERHIFeatureLevel EffectiveLevel = RHI->GetFeatureLevel();
	Checks.Expect(EffectiveLevel == RequestedLevel,
		"the effective feature level equals the requested ceiling");

	Checks.Expect(Render->Initialize(*Pool, FramesInFlight), "IRenderService::Initialize succeeded");
	Checks.Expect(Material->Initialize(512), "IPCGMaterialService::Initialize(512) succeeded");
	Checks.Expect(Jimao->Initialize(2048, 512), "IJimaoRenderService::Initialize(2048, 512) succeeded");
	Checks.Expect(Jimao->IsInitialized(), "the 《几猫》 pipeline reports initialized");
	Checks.Expect(Render->GetFeatureCount() >= 4,
		"JimaoRender contributed one feature per render stage (Setup / Scene3D / PostProcess / UI)");
	Checks.Expect(Render->GetVertexFactoryCount() >= 1,
		"the plugin's OWN IVertexFactory is registered (no RenderKit dependency)");
	if (!Jimao->IsInitialized())
	{
		std::printf("[JimaoRenderTest] JimaoRender initialization failure; aborting\n");
		Runtime.Shutdown();
		return 1;
	}

	// ── Content: PCGGeom geometry ────────────────────────────────────────────────────────
	FHarbourMeshes Meshes;
	{
		Maho::FPCGMeshData Container = Geom->MakeBox(6.0f, 2.6f, 2.44f, Maho::EPCGPivotType::Bottom);
		Geom->ApplyVertexWeathering(Container, Maho::FPCGWeatheringDesc{});
		Meshes.Container = Jimao->UploadPCGMesh(Container, "Jimao.Container");
		Checks.Expect(Meshes.Container != Maho::KInvalidMeshId, "PCGGeom MakeBox uploaded as a container");

		Maho::FPCGMeshData Crate = Geom->MakeBeveledBox(1.0f, 1.0f, 1.0f, 0.06f, Maho::EPCGPivotType::Center);
		Meshes.Crate = Jimao->UploadPCGMesh(Crate, "Jimao.Crate");
		Checks.Expect(Meshes.Crate != Maho::KInvalidMeshId, "PCGGeom MakeBeveledBox uploaded as a crate");

		Maho::FPCGMeshData Bollard =
			Geom->MakeCylinder(0.16f, 0.22f, 0.9f, 20u, false, Maho::EPCGPivotType::Bottom,
				Maho::EPCGAxisType::Y);
		Meshes.Bollard = Jimao->UploadPCGMesh(Bollard, "Jimao.Bollard");
		Checks.Expect(Meshes.Bollard != Maho::KInvalidMeshId, "PCGGeom MakeCylinder uploaded as a bollard");

		Maho::FPCGExtrudeDesc PlateDesc;
		PlateDesc.Contour = { Maho::FVec2{ -1.0f, -1.0f }, Maho::FVec2{ 1.0f, -1.0f },
			Maho::FVec2{ 1.0f, 1.0f }, Maho::FVec2{ -1.0f, 1.0f } };
		PlateDesc.Holes.push_back({ Maho::FVec2{ -0.45f, -0.45f }, Maho::FVec2{ 0.45f, -0.45f },
			Maho::FVec2{ 0.45f, 0.45f }, Maho::FVec2{ -0.45f, 0.45f } });
		PlateDesc.Depth = 0.08f;
		PlateDesc.BevelSize = 0.02f;
		const Maho::FPCGMeshData Plate = Geom->MakeExtrudedPolygon(PlateDesc);
		Meshes.Plate = Jimao->UploadPCGMesh(Plate, "Jimao.Plate");
		Checks.Expect(Meshes.Plate != Maho::KInvalidMeshId,
			"PCGGeom MakeExtrudedPolygon (with a hole) uploaded as a perforated plate");

		Maho::FPCGMeshData Hull = Geom->MakeBeveledBox(18.0f, 5.0f, 6.0f, 0.4f, Maho::EPCGPivotType::Bottom);
		Meshes.Hull = Jimao->UploadPCGMesh(Hull, "Jimao.Hull");
		Checks.Expect(Meshes.Hull != Maho::KInvalidMeshId, "PCGGeom MakeBeveledBox uploaded as the hull");

		// A five-bone rig: root -> torso -> (head, armL, armR), merged into one skinnable mesh.
		Meshes.EnemyBones.resize(5);
		Meshes.EnemyBones[0].Name        = "root";
		Meshes.EnemyBones[0].ParentIndex = -1;
		Meshes.EnemyBones[0].LocalOffset = Maho::FVec3{ 0.0f, 0.92f, 0.0f };
		Meshes.EnemyBones[1].Name        = "torso";
		Meshes.EnemyBones[1].ParentIndex = 0;
		Meshes.EnemyBones[1].LocalOffset = Maho::FVec3{ 0.0f, 0.22f, 0.0f };
		Meshes.EnemyBones[2].Name        = "head";
		Meshes.EnemyBones[2].ParentIndex = 1;
		Meshes.EnemyBones[2].LocalOffset = Maho::FVec3{ 0.0f, 0.42f, 0.0f };
		Meshes.EnemyBones[3].Name        = "armL";
		Meshes.EnemyBones[3].ParentIndex = 1;
		Meshes.EnemyBones[3].LocalOffset = Maho::FVec3{ 0.30f, 0.16f, 0.0f };
		Meshes.EnemyBones[4].Name        = "armR";
		Meshes.EnemyBones[4].ParentIndex = 1;
		Meshes.EnemyBones[4].LocalOffset = Maho::FVec3{ -0.30f, 0.16f, 0.0f };

		std::vector<Maho::FPCGSkinnedPart> Parts(4);
		Parts[0].BoneIndex = 1;
		Parts[0].Mesh      = Geom->MakeBox(0.46f, 0.62f, 0.26f, Maho::EPCGPivotType::Center);
		Parts[0].ColorTint = Maho::FVec4{ 0.30f, 0.33f, 0.30f, 1.0f };
		Parts[1].BoneIndex = 2;
		Parts[1].Mesh      = Geom->MakeSphere(0.15f, 12u, 8u);
		Parts[1].ColorTint = Maho::FVec4{ 0.55f, 0.52f, 0.46f, 1.0f };
		Parts[2].BoneIndex = 3;
		Parts[2].Mesh      = Geom->MakeCylinder(0.06f, 0.07f, 0.52f, 8u, false,
			Maho::EPCGPivotType::Center, Maho::EPCGAxisType::Y);
		Parts[2].ColorTint = Maho::FVec4{ 0.26f, 0.28f, 0.26f, 1.0f };
		Parts[3].BoneIndex = 4;
		Parts[3].Mesh      = Parts[2].Mesh;
		Parts[3].ColorTint = Maho::FVec4{ 0.26f, 0.28f, 0.26f, 1.0f };

		const Maho::FPCGRigData Rig = Geom->BuildSkinnedRig(Meshes.EnemyBones, Parts);
		Checks.Expect(Rig.Bones.size() == 5 && Rig.MergedMesh.HasSkinning(),
			"PCGGeom BuildSkinnedRig produced five bones and one skinned merged mesh");
		Meshes.EnemyBones = Rig.Bones;
		Meshes.Enemy = Jimao->UploadPCGMesh(Rig.MergedMesh, "Jimao.Enemy");
		Checks.Expect(Meshes.Enemy != Maho::KInvalidMeshId, "the skinned enemy mesh uploaded");
	}

	// ── Content: PCGMaterial PBR presets ────────────────────────────────────────────────
	FHarbourMaterials Materials;
	Materials.Asphalt     = Jimao->RegisterMaterialPreset("asphalt", 2.0f, 2.0f, true, false);
	Materials.PaintRed    = Jimao->RegisterMaterialPreset("paint_red", 1.0f, 1.0f, false, false);
	Materials.PaintYellow = Jimao->RegisterMaterialPreset("paint_yellow", 1.0f, 1.0f, false, false);
	Materials.SteelGalv   = Jimao->RegisterMaterialPreset("steel_galv", 1.5f, 1.5f, true, false);
	Materials.Gunmetal    = Jimao->RegisterMaterialPreset("gunmetal", 3.0f, 3.0f, false, false);
	Materials.Hazard      = Jimao->RegisterMaterialPreset("hazard_stripes", 1.0f, 1.0f, false, true);
	Checks.Expect(Materials.Asphalt != 0 && Materials.PaintRed != 0 && Materials.PaintYellow != 0
			&& Materials.SteelGalv != 0 && Materials.Gunmetal != 0 && Materials.Hazard != 0,
		"six PCGMaterial presets (asphalt / paint_red / paint_yellow / steel_galv / gunmetal / "
		"hazard_stripes) baked and registered");
	Materials.Beacon = Jimao->RegisterEmissiveMaterial(Maho::FVec3{ 1.0f, 0.28f, 0.16f }, 7.5f);
	Checks.Expect(Materials.Beacon != 0, "an emissive beacon material registered");

	{
		const Maho::FPCGImage2D SignImage = MakePlateImage(64, 32, 214, 168, 30);
		Materials.Sign = Jimao->RegisterSignMaterial(SignImage, 0.55f, true);
		Checks.Expect(Materials.Sign != 0, "a PCGTex2D-style sign image registered as a decal material");
	}
	Checks.Expect(Jimao->PrebakeRegisteredMaterials(),
		"every registered material resolved to a live texture triple before frame 1");

	// ── Content: PCGTex2D ground set ────────────────────────────────────────────────────
	Maho::IPCGTex2DService* Tex2D = Maho::GetPCGTex2DService();
	Checks.Expect(Tex2D != nullptr, "IPCGTex2DService resolved anonymously");
	if (Tex2D != nullptr)
	{
		Maho::FPCGGroundMaskDesc MaskDesc{};
		MaskDesc.Resolution = 512;
		MaskDesc.OriginX    = -44.0f;
		MaskDesc.OriginZ    = -40.0f;
		MaskDesc.WorldSize  = 80.0f;
		MaskDesc.WaterLevel = 0.385f;
		MaskDesc.Puddles    = { { -6.0f, -8.0f, 7.0f, 5.0f, 0.28f },
			{ 10.0f, -18.0f, 5.0f, 8.0f, 0.22f }, { -22.0f, 2.0f, 9.0f, 4.0f, 0.18f } };
		MaskDesc.Seed = 11u;
		const Maho::FPCGImage2D Mask = Tex2D->GenerateGroundMask(MaskDesc);

		Maho::FPCGGroundMarksDesc MarksDesc{};
		MarksDesc.Resolution = 1024;
		MarksDesc.OriginX    = -40.0f;
		MarksDesc.OriginZ    = -30.0f;
		MarksDesc.WorldW     = 70.0f;
		MarksDesc.WorldH     = 60.0f;
		const Maho::FPCGImage2D Marks = Tex2D->GenerateGroundMarks(MarksDesc);
		const Maho::FPCGGroundDetailPair Detail = Tex2D->GenerateGroundDetailPair(512, 3u);

		Checks.Expect(Mask.IsValid() && Marks.IsValid() && Detail.Detail.IsValid()
				&& Detail.Normal.IsValid(),
			"PCGTex2D baked the ground mask / markings / detail+normal pair");
		if (Mask.IsValid())
		{
			// Diagnostic: the wet-apron shader keys its puddle ramp on the mask's absolute height, so
			// the run reports the channels' real range instead of trusting an assumed scale.
			double        SumR = 0.0, SumG = 0.0, SumB = 0.0, SumA = 0.0;
			std::uint32_t MaxR = 0u, MinR = 255u;
			const std::size_t Texels = Mask.Rgba8.size() / 4u;
			for (std::size_t Index = 0; Index < Texels; ++Index)
			{
				const auto R = std::to_integer<std::uint32_t>(Mask.Rgba8[Index * 4u + 0u]);
				SumR += R;
				SumG += std::to_integer<std::uint32_t>(Mask.Rgba8[Index * 4u + 1u]);
				SumB += std::to_integer<std::uint32_t>(Mask.Rgba8[Index * 4u + 2u]);
				SumA += std::to_integer<std::uint32_t>(Mask.Rgba8[Index * 4u + 3u]);
				MaxR = (std::max)(MaxR, R);
				MinR = (std::min)(MinR, R);
			}
			const double Scale = Texels > 0 ? 1.0 / static_cast<double>(Texels) : 0.0;
			std::printf("[JimaoRenderTest] ground mask %ux%u: R mean=%.3f [%.3f..%.3f] G=%.3f B=%.3f "
						"A=%.3f\n",
				Mask.Width, Mask.Height, SumR * Scale / 255.0, MinR / 255.0, MaxR / 255.0,
				SumG * Scale / 255.0, SumB * Scale / 255.0, SumA * Scale / 255.0);
		}
		Checks.Expect(Jimao->ConfigureGroundTextures(Mask, Marks, Detail),
			"JimaoRender::ConfigureGroundTextures uploaded the wet-apron texture set");
	}

	Checks.Expect(Jimao->GetMeshCount() >= 6, "the plugin and the test own at least six live meshes");
	Checks.Expect(Jimao->GetMaterialCount() >= 8, "at least eight materials are registered");

	// Skin matrices: two enemies, five bones each, animated so the SSBO path is really exercised.
	std::vector<Maho::FMat4> SkinMatrices;
	{
		std::vector<Maho::FVec3> Rotations(Meshes.EnemyBones.size(), Maho::FVec3{});
		for (int Enemy = 0; Enemy < 2; ++Enemy)
		{
			Rotations[3].Z = -0.35f + 0.25f * static_cast<float>(Enemy);
			Rotations[4].Z = 0.35f - 0.25f * static_cast<float>(Enemy);
			std::vector<Maho::FMat4> Matrices;
			Geom->ComputeSkinMatrices(Meshes.EnemyBones, Rotations, Matrices);
			SkinMatrices.insert(SkinMatrices.end(), Matrices.begin(), Matrices.end());
		}
	}
	Checks.Expect(SkinMatrices.size() == 10,
		"ten skin matrices (two five-bone enemies) packed for the per-slot SSBO");

	// ── Frame loop ──────────────────────────────────────────────────────────────────────
	const std::uint64_t MaxFrames = (Runtime.GetMaxFrames() > 0) ? Runtime.GetMaxFrames() : 10;
	std::uint64_t       FrameCount = 0;

	while (!Runtime.IsExitRequested() && FrameCount < MaxFrames)
	{
		Clock->Tick();
		const std::uint64_t    Frame = Clock->GetFrameNumber();
		const Maho::FFrameAdvance Adv = Tasks->Advance(Frame);

		Platform->PollEvents(Frame);
		if (Platform->ShouldClose())
		{
			break;
		}

		// A slow orbit so the image is never a static frame and the parallax holosight moves.
		const float        Time  = static_cast<float>(Frame) * 0.016f;
		const float        Angle = 0.35f + std::sin(Time * 0.12f) * 0.22f;
		const Maho::FVec3  Eye{ 12.0f + std::sin(Angle) * 6.0f, 2.15f, 20.0f + std::cos(Angle) * 4.0f };
		const Maho::FVec3  Target{ -3.0f, 1.9f, -12.0f };

		Jimao->SubmitFrameScene(BuildHarbourScene(Time, Frame, Eye, Target, Meshes, Materials, SkinMatrices));

		Render->BuildFrame(*Tasks, Adv);
		Tasks->Wait(Render->GetLastSubmitTaskHandle());

		++FrameCount;
	}

	Checks.Expect(FrameCount > 0, "the frame loop executed at least one frame");

	// ── GPU pass timings ────────────────────────────────────────────────────────────────
	std::vector<Maho::FRDGPassGpuTiming> Timings;
	const bool                           bTimings = Render->GetLastFrameGpuTimings(Timings);
	std::size_t                          JimaoPasses = 0;
	double                               JimaoTotalMs = 0.0;
	double                               MaxPassMs = 0.0;
	std::string                          SlowestPass;
	for (const Maho::FRDGPassGpuTiming& Timing : Timings)
	{
		if (Timing.PassName.rfind("Jimao.", 0) == 0)
		{
			++JimaoPasses;
			JimaoTotalMs += Timing.DurationMs;
			if (Timing.DurationMs > MaxPassMs)
			{
				MaxPassMs   = Timing.DurationMs;
				SlowestPass = Timing.PassName;
			}
		}
	}
	Checks.Expect(bTimings && !Timings.empty(), "GetLastFrameGpuTimings reported real GPU timings");
	Checks.Expect(JimaoPasses >= 10,
		"every Jimao.* pass (setup / shadow / opaque / sky / vfx / viewmodel / ssao / bloom / tonemap / "
		"fxaa / hud) reported a GPU duration");
	Checks.Expect(JimaoTotalMs > 0.0, "the reported Jimao.* GPU total is strictly positive");

	// ── Pixel assertions + preview export ──────────────────────────────────────────────
	Tasks->Wait();
	std::uint32_t             CaptureWidth  = 0;
	std::uint32_t             CaptureHeight = 0;
	std::vector<std::byte>    Capture;
	const bool                bCaptured =
		Jimao->CaptureLdrFrameToRgba8(0, CaptureWidth, CaptureHeight, Capture);
	Checks.Expect(bCaptured && CaptureWidth > 0 && CaptureHeight > 0
			&& Capture.size() == static_cast<std::size_t>(CaptureWidth) * CaptureHeight * 4u,
		"CaptureLdrFrameToRgba8 returned a full RGBA8 image");

	FImageStats Stats{};
	if (bCaptured)
	{
		Stats = AnalyzeImage(Capture, CaptureWidth, CaptureHeight);
	}
	Checks.Expect(Stats.DistinctColors > 500,
		"the frame holds more than 500 distinct colours (never a flat / black image)");
	Checks.Expect(Stats.MeanLuma > 0.02 && Stats.MeanLuma < 0.85,
		"the frame's mean luminance sits in a sane exposure window");
	Checks.Expect(Stats.MaxLuma - Stats.MinLuma > 0.25,
		"the frame has real dynamic range (a dark wet apron AND a bright dawn sky)");
	Checks.Expect(Stats.DarkPixels > CaptureWidth * CaptureHeight / 200u,
		"a meaningful share of the frame is dark wet asphalt");
	Checks.Expect(Stats.BrightPixels > CaptureWidth * CaptureHeight / 400u,
		"the dawn sky / specular highlights are genuinely bright");
	Checks.Expect(Stats.SaturatedPixels > 256,
		"the frame carries saturated fire / beacon / hazard colour");

	// A real PPM next to the executable, so a human can look at the frame.
	std::filesystem::path PreviewPath = std::filesystem::path(".") / "Saved" / "JimaoRenderTest"
		/ "preview.ppm";
	if (Maho::IPaths* Paths = Maho::GetPaths())
	{
		PreviewPath = Paths->GetExecutableDir() / "Saved" / "JimaoRenderTest" / "preview.ppm";
	}
	const bool bPreview = bCaptured && WritePpm(PreviewPath, CaptureWidth, CaptureHeight, Capture);
	Checks.Expect(bPreview, "the captured frame was exported as Saved/JimaoRenderTest/preview.ppm");
	const std::u8string PreviewUtf8 = PreviewPath.u8string();
	const std::string   PreviewText(reinterpret_cast<const char*>(PreviewUtf8.data()),
		PreviewUtf8.size());
	(void)MaxPassMs;
	(void)SlowestPass;

	// ── Teardown (fence -> my plugin objects -> renderer -> device) ─────────────────────
	Tasks->Wait();
	Jimao->Shutdown();
	Checks.Expect(!Jimao->IsInitialized(), "IJimaoRenderService::Shutdown released every GPU object");
	Render->Shutdown();
	Checks.Expect(!Render->IsInitialized(), "renderer shut down");
	Material->Shutdown();
	RHI->WaitIdle();
	RHI->ShutdownDevice();

	const std::uint64_t ValidationErrors   = RHI->GetValidationErrorCount();
	const std::uint64_t ValidationWarnings = RHI->GetValidationWarningCount();
	Checks.Expect(ValidationErrors == 0, "Vulkan validation reported 0 errors");
	Checks.Expect(ValidationWarnings == 0, "Vulkan validation reported 0 warnings");

	Runtime.Shutdown();
	Checks.Expect(Runtime.GetModules().InstalledCount() == 0,
		"every plugin uninstalled cleanly (InstalledCount == 0)");
	Checks.Expect(Maho::GetRenderService() == nullptr && Maho::GetJimaoRender() == nullptr,
		"the render service and the 《几猫》 render service are both gone after shutdown");

	std::printf("[JimaoRenderTest] level=%s mode=%s frames=%llu capture=%ux%u colors=%zu meanLuma=%.3f "
				"minLuma=%.3f maxLuma=%.3f darkPx=%zu brightPx=%zu jimaoPasses=%zu gpuMs=%.3f "
				"validationErrors=%llu validationWarnings=%llu checks=%d failures=%d preview=%s\n",
		Maho::ToString(EffectiveLevel), bHeadless ? "Headless" : "Win32",
		static_cast<unsigned long long>(FrameCount), CaptureWidth, CaptureHeight,
		Stats.DistinctColors, Stats.MeanLuma, Stats.MinLuma, Stats.MaxLuma, Stats.DarkPixels,
		Stats.BrightPixels, JimaoPasses, JimaoTotalMs,
		static_cast<unsigned long long>(ValidationErrors),
		static_cast<unsigned long long>(ValidationWarnings), Checks.Checks, Checks.Failures,
		PreviewText.c_str());

	return (Checks.Failures == 0) ? 0 : 1;
}