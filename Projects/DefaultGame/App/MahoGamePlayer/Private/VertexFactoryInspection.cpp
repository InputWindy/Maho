/// Installed-cut reference, view traversal and streaming from submitted
/// views. Only the first two modes accept explicit installation controls.
/// See docs/ue_distill/{GeometryGpuInstall,RenderViewCulling,RenderViewStreaming,RenderWorkCapacity}.md.
#include "VertexFactoryInspection.h"
#include "GeometryDemandOptions.h"
#include "LightInspection.h"
#include "QualityPreset.h"

#include <PostProcess/IPostProcess.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <span>
#include <string>
#include <vector>

namespace Maho::Inspection
{
namespace
{
using namespace Published;
namespace VF = GpuScene;
using FDemand = GeometryGpu::FDemand;
using FClosure = GeometryGpu::FClosure;
constexpr U32 KReferenceView = 1; // Installed-cut inspection without a camera.

// ── Minimal, dependency-free PNG writer for the full-resolution TAA/TSR LDR readback ─────────────
//
// The inspection host has raw RGBA8 bytes and needs a standard PNG a human can open; the repository's
// only PNG writer lives inside RenderKit's swapchain capture and is not reachable from this host. A
// stored (uncompressed) zlib stream is a valid PNG and keeps this writer tiny and exact.
[[nodiscard]] std::uint32_t PngCrc32(const std::uint8_t* Data, std::size_t Size) noexcept
{
	std::uint32_t Crc = 0xFFFFFFFFu;
	for (std::size_t Index = 0; Index < Size; ++Index)
	{
		Crc ^= static_cast<std::uint32_t>(Data[Index]);
		for (int Bit = 0; Bit < 8; ++Bit)
		{
			Crc = (Crc & 1u) ? (0xEDB88320u ^ (Crc >> 1u)) : (Crc >> 1u);
		}
	}
	return Crc ^ 0xFFFFFFFFu;
}

[[nodiscard]] std::uint32_t PngAdler32(const std::uint8_t* Data, std::size_t Size) noexcept
{
	std::uint32_t A = 1u;
	std::uint32_t B = 0u;
	for (std::size_t Index = 0; Index < Size; ++Index)
	{
		A = (A + Data[Index]) % 65521u;
		B = (B + A) % 65521u;
	}
	return (B << 16u) | A;
}

void AppendU32BigEndian(std::vector<std::uint8_t>& Out, std::uint32_t Value)
{
	Out.push_back(static_cast<std::uint8_t>((Value >> 24u) & 0xFFu));
	Out.push_back(static_cast<std::uint8_t>((Value >> 16u) & 0xFFu));
	Out.push_back(static_cast<std::uint8_t>((Value >> 8u) & 0xFFu));
	Out.push_back(static_cast<std::uint8_t>(Value & 0xFFu));
}

void AppendPngChunk(std::vector<std::uint8_t>& Out, const char* Type,
	std::span<const std::uint8_t> Data)
{
	AppendU32BigEndian(Out, static_cast<std::uint32_t>(Data.size()));
	const std::size_t TypeOffset = Out.size();
	for (int Index = 0; Index < 4; ++Index)
	{
		Out.push_back(static_cast<std::uint8_t>(Type[Index]));
	}
	Out.insert(Out.end(), Data.begin(), Data.end());
	const std::uint32_t Crc = PngCrc32(Out.data() + TypeOffset, 4u + Data.size());
	AppendU32BigEndian(Out, Crc);
}

[[nodiscard]] std::vector<std::uint8_t> EncodeRgba8Png(std::uint32_t Width, std::uint32_t Height,
	std::span<const std::byte> Rgba)
{
	std::vector<std::uint8_t> Png;
	if (Width == 0u || Height == 0u
		|| Rgba.size() < static_cast<std::size_t>(Width) * static_cast<std::size_t>(Height) * 4u)
	{
		return Png;
	}
	const std::uint8_t* Pixels = reinterpret_cast<const std::uint8_t*>(Rgba.data());
	const std::size_t RowBytes = static_cast<std::size_t>(Width) * 4u;
	std::vector<std::uint8_t> Raw;
	Raw.reserve((RowBytes + 1u) * static_cast<std::size_t>(Height));
	for (std::uint32_t Row = 0; Row < Height; ++Row)
	{
		Raw.push_back(0u); // filter type 0 (None)
		const std::uint8_t* Source = Pixels + (static_cast<std::size_t>(Row) * RowBytes);
		Raw.insert(Raw.end(), Source, Source + RowBytes);
	}

	std::vector<std::uint8_t> Zlib;
	Zlib.push_back(0x78u);
	Zlib.push_back(0x01u); // deflate, 32 KiB window, no preset dictionary
	std::size_t Offset = 0;
	do
	{
		const std::size_t Remaining = Raw.size() - Offset;
		const std::size_t Chunk = (std::min<std::size_t>)(Remaining, 65535u);
		const bool bFinal = Offset + Chunk >= Raw.size();
		Zlib.push_back(bFinal ? 1u : 0u);
		Zlib.push_back(static_cast<std::uint8_t>(Chunk & 0xFFu));
		Zlib.push_back(static_cast<std::uint8_t>((Chunk >> 8u) & 0xFFu));
		const std::size_t Inverse = (~Chunk) & 0xFFFFu;
		Zlib.push_back(static_cast<std::uint8_t>(Inverse & 0xFFu));
		Zlib.push_back(static_cast<std::uint8_t>((Inverse >> 8u) & 0xFFu));
		Zlib.insert(Zlib.end(), Raw.begin() + static_cast<std::ptrdiff_t>(Offset),
			Raw.begin() + static_cast<std::ptrdiff_t>(Offset + Chunk));
		Offset += Chunk;
	} while (Offset < Raw.size());
	AppendU32BigEndian(Zlib, PngAdler32(Raw.data(), Raw.size()));

	static constexpr std::uint8_t KSignature[8] = { 0x89u, 0x50u, 0x4Eu, 0x47u, 0x0Du, 0x0Au,
		0x1Au, 0x0Au };
	Png.insert(Png.end(), KSignature, KSignature + 8);

	std::vector<std::uint8_t> Header;
	AppendU32BigEndian(Header, Width);
	AppendU32BigEndian(Header, Height);
	Header.push_back(8u); // bit depth
	Header.push_back(6u); // colour type RGBA
	Header.push_back(0u); // compression
	Header.push_back(0u); // filter
	Header.push_back(0u); // interlace
	AppendPngChunk(Png, "IHDR", Header);
	AppendPngChunk(Png, "IDAT", Zlib);
	AppendPngChunk(Png, "IEND", {});
	return Png;
}

// Apply caller-provided changes to the isolated ECS and the last camera
// batch after convergence. Retain camera IDs across movement and resize.
struct FDepthMotion
{
	std::string InstanceId, MovingLight, CyclingLight;
	FVec3 LightOffset{};
	U32 Instance = VF::KInvalid, Width{}, Height{};
	FVec3 InstanceOffset{}, CameraOffset{};
	bool MoveCamera{}, CameraCut{}, CycleSky{};

	bool Enabled() const { return !InstanceId.empty() || MoveCamera || CameraCut || Width ||
		!MovingLight.empty() || !CyclingLight.empty() || CycleSky; }

	// Split from the right so an instance ID containing a comma still works.
	static bool Offset(std::string_view Text,FVec3& Value,std::string* Id=nullptr)
	{
		for (auto* Component : {&Value.Z,&Value.Y,&Value.X})
		{
			const auto Sep = Text.rfind(',');
			if ((Sep==Text.npos)!=(Component==&Value.X && !Id)) return false;
			const auto Field = Sep==Text.npos ? Text : Text.substr(Sep+1);
			const auto* End = Field.data()+Field.size();
			const auto [Ptr,Ec] = std::from_chars(Field.data(),End,*Component);
			if (Ec!=std::errc{} || Ptr!=End || !std::isfinite(*Component)) return false;
			Text = Text.substr(0,Sep);
		}
		if (Id) *Id = Text;
		return !Text.empty();
	}

	bool Parse(const FCommandLine& Line,int& Extras)
	{
		if (Line.Has("move-instance"))
		{
			++Extras;
			if (!Offset(Line.Get("move-instance"),InstanceOffset,&InstanceId)) return false;
		}
		MoveCamera = Line.Has("move-camera");
		if (MoveCamera)
		{
			++Extras;
			if (!Offset(Line.Get("move-camera"),CameraOffset)) return false;
		}
		if (Line.Has("resize"))
		{
			++Extras;
			const auto Value = Line.Get("resize");
			const auto At = Value.find('x');
			if (At==Value.npos || !GeometryOptions::Number(Value.substr(0,At),Width) ||
				!GeometryOptions::Number(Value.substr(At+1),Height) || !Width || !Height ||
				U64(Width)*Height>UINT32_MAX) return false;
		}
		return true;
	}
};

struct FOptions : GeometryOptions::FGeometryDemandOptions
{
	U32 TexturePages{}, Capacity{}, SwitchAfter{}, MaskSamples{};
	bool StreamOnly{}, StreamViews{}, Trim{}, RasterDepth{}, Occlusion{};
	VF::ERasterType RasterType = VF::ERasterType::Hardware;
	bool LightGrid{}, ExplicitTileLimit{}, SurfaceResolve{}, DirectLighting{}, ShadowVisibility{}, IndirectLighting{};
	// Compact PBR material GBuffer shading for the GpuScene view path. The
	// second flag disables the Kulla-Conty energy compensation switch.
	bool PbrMaterial{}, PbrNoEnergyConservation{};
	U32 SurfaceSamples{}, SurfaceFirst{};
	U32 LightSlots{}, LightsPerTile{};
	VF::FVsmBudget Vsm;
	// Temporal AA: jittered production accumulation after convergence and an
	// optional diagnostic readback of the last selected frame.
	bool Taa{};
	U32 TaaFrames = KPostProcessDefaultJitterPhases;
	U32 TaaPhases = KPostProcessDefaultJitterPhases;
	float TaaExposureScale = 1.0f;
	std::string TaaDump;
	// WAVE 2C: quality preset + true low-resolution TSR. Default = the exact pre-2C baseline.
	EQualityPresetType QualityPreset = EQualityPresetType::Default;
	bool bQualityPresetGiven = false;
	float TsrRenderScale = 1.0f;
	bool bRenderScaleGiven = false;
	float ExplicitRenderScale = 1.0f;
	std::string TaaLdrDump;
	std::string SceneDir;
	FViewSweep Sweep;
	FDepthMotion Motion;

	U32 Pixels() const { return RasterDepth ? (std::max)(Sweep.Width*Sweep.Height,Motion.Width*Motion.Height) : 0; }
	U32 ProductWords() const { return Sweep.Enabled ? VF::KVertexBoundsWords : VF::KVertexInspectionWords; }
	U32 CapacityLimit() const { return Sweep.Enabled ? VF::KVertexCapacity : VF::KVertexInspectionCapacity; }

	bool Parse(int Argc,char** Argv,const FCommandLine& Line,FContentHash256& Revision)
	{
		int Extras = static_cast<int>(Line.Has("gpu-dump"));
		SceneDir = Line.Get("scene-dir");
		const auto Limit = [&](const char* Key, U32& Value)
		{
			if (!Line.Has(Key)) return true;
			++Extras;
			return GeometryOptions::Number(Line.Get(Key),Value) && Value;
		};
		const auto Flag = [&](std::string_view Key,bool& Value)
		{
			Value = Line.Has(Key);
			if (!Value) return true;
			++Extras;
			const std::string Full = std::format("--{}",Key);
			return std::any_of(Argv+1,Argv+Argc,[&](const char* Arg){ return Arg && Arg==Full; });
		};
		if (!Flag("stream-only",StreamOnly)) return false;
		Sweep.Enabled = Line.Has("inspect-view-culling");
		if (Sweep.Enabled)
		{
			// WAVE 2C: parse the quality preset BEFORE the flag validations below, so `--quality-preset=aaa`
			// acts exactly as if the caller had passed every mechanism flag it enables (raster depth,
			// occlusion, light grid, surface resolve, direct / indirect lighting, shadow visibility, TAA).
			if (Line.Has("quality-preset"))
			{
				++Extras;
				if (!ParseQualityPreset(Line.Get("quality-preset"),QualityPreset)) return false;
				bQualityPresetGiven = true;
			}
			if (Line.Has("render-scale"))
			{
				++Extras;
				const auto Text = Line.Get("render-scale");
				const auto* End = Text.data()+Text.size();
				const auto [Ptr,Ec] = std::from_chars(Text.data(),End,ExplicitRenderScale);
				if (Ec!=std::errc{} || Ptr!=End || !std::isfinite(ExplicitRenderScale) ||
					ExplicitRenderScale<KPostProcessTsrMinRenderScale ||
					ExplicitRenderScale>KPostProcessTsrMaxRenderScale) return false;
				bRenderScaleGiven = true;
			}
			const bool AaaPreset = QualityPreset == EQualityPresetType::Aaa;
			const auto FlagAuto = [&](std::string_view Key,bool& Value)
			{
				const bool Present = Flag(Key,Value);
				Value = Value || AaaPreset;
				return Present || AaaPreset;
			};
			if (!Flag("stream-views",StreamViews) || !Flag("sweep-only",Sweep.SweepOnly) || !Limit("width",Sweep.Width) ||
				!Limit("height",Sweep.Height) || !Limit("views-per-frame",Sweep.PerFrame) ||
				!Limit("instance-capacity",Sweep.Limits.Instances) || !Limit("part-capacity",Sweep.Limits.Parts) ||
				!Limit("scratch-words",Sweep.Limits.ScratchWords)) return false;
			if (Sweep.SweepOnly) StreamOnly = true;
			if (StreamViews && (StreamOnly || Line.Has("demands") || Line.Has("hold-page") ||
				!Flag("trim",Trim) || !Limit("switch-after",SwitchAfter) || !FlagAuto("raster-depth",RasterDepth))) return false;
			if (RasterDepth && (U64(Sweep.Width)*Sweep.Height>UINT32_MAX || !Limit("mask-samples",MaskSamples) ||
				!FlagAuto("occlusion",Occlusion) || !FlagAuto("light-grid",LightGrid) ||
				!FlagAuto("resolve-surface",SurfaceResolve) || !FlagAuto("direct-light",DirectLighting) ||
				!FlagAuto("shadow-visibility",ShadowVisibility) || !FlagAuto("indirect-light",IndirectLighting) ||
				!Flag("cycle-sky",Motion.CycleSky))) return false;
			if ((Motion.CycleSky && !IndirectLighting) || (IndirectLighting && !ShadowVisibility)) return false;
			if (ShadowVisibility && !DirectLighting) return false;
			if (ShadowVisibility && !Limit("vsm-pages",Vsm.Pages)) return false;
			if (Line.Has("vsm-cache"))
			{
				if (!Vsm.Pages) return false;
				++Extras;
				const auto Cache = Line.Get("vsm-cache");
				if (Cache=="off" || Cache=="0") Vsm.StaticCache = false;
				else if (Cache=="on" || Cache=="1") Vsm.StaticCache = true;
				else return false;
			}
			if (Line.Has("vsm-bias"))
			{
				if (!Vsm.Pages) return false;
				++Extras;
				const auto Bias = Line.Get("vsm-bias");
				const auto* End = Bias.data()+Bias.size();
				const auto [Ptr,Ec] = std::from_chars(Bias.data(),End,Vsm.ResolutionLodBias);
				if (Ec!=std::errc{} || Ptr!=End || !std::isfinite(Vsm.ResolutionLodBias)) return false;
			}
			if (Line.Has("vsm-normal-bias"))
			{
				if (!Vsm.Pages) return false;
				++Extras;
				const auto Bias = Line.Get("vsm-normal-bias");
				const auto* End = Bias.data()+Bias.size();
				const auto [Ptr,Ec] = std::from_chars(Bias.data(),End,Vsm.NormalBias);
				if (Ec!=std::errc{} || Ptr!=End || !std::isfinite(Vsm.NormalBias) || Vsm.NormalBias<0)
					return false;
			}
			if (Line.Has("vsm-filter"))
			{
				if (!Vsm.Pages) return false;
				++Extras;
				const auto Type = Line.Get("vsm-filter");
				if (Type=="point") Vsm.FilterType = VF::EVsmFilterType::Point;
				else if (Type=="smrt") Vsm.FilterType = VF::EVsmFilterType::Smrt;
				else return false;
			}
			if (Line.Has("vsm-smrt-rays"))
			{
				if (!Vsm.Pages) return false;
				++Extras;
				if (!GeometryOptions::Number(Line.Get("vsm-smrt-rays"),Vsm.SmrtRayCount) ||
					Vsm.SmrtRayCount<1 || Vsm.SmrtRayCount>64) return false;
			}
			if (Line.Has("vsm-smrt-samples"))
			{
				if (!Vsm.Pages) return false;
				++Extras;
				if (!GeometryOptions::Number(Line.Get("vsm-smrt-samples"),Vsm.SmrtSamplesPerRay) ||
					Vsm.SmrtSamplesPerRay<1 || Vsm.SmrtSamplesPerRay>64) return false;
			}
			const auto SmrtFloat = [&](const char* Key,float& Value,float Lower,bool Inclusive)
			{
				if (!Line.Has(Key)) return true;
				if (!Vsm.Pages) return false;
				++Extras;
				const auto Text = Line.Get(Key);
				const auto* End = Text.data()+Text.size();
				const auto [Ptr,Ec] = std::from_chars(Text.data(),End,Value);
				if (Ec!=std::errc{} || Ptr!=End || !std::isfinite(Value)) return false;
				return Inclusive?Value>=Lower:Value>Lower;
			};
			if (!SmrtFloat("vsm-smrt-ray-length-scale",Vsm.SmrtRayLengthScale,0.0f,false) ||
				!SmrtFloat("vsm-smrt-extrapolate-slope",Vsm.SmrtExtrapolateMaxSlope,0.0f,true) ||
				!SmrtFloat("vsm-smrt-texel-dither",Vsm.SmrtTexelDitherScale,0.0f,true) ||
				!SmrtFloat("vsm-smrt-source-angle",Vsm.SmrtSourceAngleDegrees,0.0f,true) ||
				Vsm.SmrtSourceAngleDegrees<0.0f || Vsm.SmrtSourceAngleDegrees>60.0f) return false;
			if (DirectLighting && (!LightGrid || !SurfaceResolve)) return false;
			if (SurfaceResolve)
			{
				if (!Limit("surface-samples",SurfaceSamples) || SurfaceSamples>VF::KSurfaceMaxSamples) return false;
				if (Line.Has("surface-first"))
				{
					++Extras;
					if (!SurfaceSamples || !GeometryOptions::Number(Line.Get("surface-first"),SurfaceFirst))
						return false;
				}
			}
			if (RasterDepth && Line.Has("raster-type"))
			{
				++Extras;
				const auto Type = Line.Get("raster-type");
				if (Type=="hybrid") RasterType = VF::ERasterType::Hybrid;
				else if (Type=="software") RasterType = VF::ERasterType::Software;
				else if (Type!="hardware") return false;
			}
			if (LightGrid)
			{
				if (!Limit("light-slots",LightSlots)) return false;
				if (Line.Has("lights-per-tile"))
				{
					++Extras;
					ExplicitTileLimit = true;
					if (!GeometryOptions::Number(Line.Get("lights-per-tile"),LightsPerTile)) return false;
				}
				if (Line.Has("move-light"))
				{
					++Extras;
					if (!FDepthMotion::Offset(Line.Get("move-light"),Motion.LightOffset,&Motion.MovingLight))
						return false;
				}
				if (Line.Has("cycle-light"))
				{
					++Extras;
					Motion.CyclingLight = Line.Get("cycle-light");
					if (Motion.CyclingLight.empty()) return false;
				}
			}
			if (Occlusion)
			{
				const bool CameraCut = Flag("camera-cut",Motion.CameraCut);
				// The AAA preset auto-enables occlusion; a camera cut is an inspection option, not a
				// prerequisite for AAA.
				if (!AaaPreset && !CameraCut) return false;
				if (!Motion.Parse(Line,Extras)) return false;
			}
			if (Line.Has("demand-capacity"))
			{
				++Extras;
				Sweep.ExplicitDemandLimit = true;
				if (!GeometryOptions::Number(Line.Get("demand-capacity"),Sweep.Limits.Demands)) return false;
			}
			if (Line.Has("cameras"))
			{
				++Extras;
				Sweep.Selection = Line.Get("cameras");
				if (Sweep.Selection.empty()) return false;
			}
			if (Line.Has("pixel-error"))
			{
				++Extras;
				const auto Text = Line.Get("pixel-error");
				const auto* End = Text.data()+Text.size();
				const auto [Ptr,Ec] = std::from_chars(Text.data(),End,Sweep.PixelError);
				if (Ec!=std::errc{} || Ptr!=End || !std::isfinite(Sweep.PixelError) || Sweep.PixelError<0)
					return false;
			}
			const bool TaaDependent = Line.Has("taa-frames") || Line.Has("taa-phases") ||
				Line.Has("taa-exposure-scale") || Line.Has("taa-dump") || Line.Has("taa-ldr-dump");
			if (!FlagAuto("taa",Taa)) return false;
			if (Line.Has("taa-frames"))
			{
				++Extras;
				if (!GeometryOptions::Number(Line.Get("taa-frames"),TaaFrames) || !TaaFrames) return false;
			}
			if (Line.Has("taa-phases"))
			{
				++Extras;
				if (!GeometryOptions::Number(Line.Get("taa-phases"),TaaPhases) || !TaaPhases ||
					TaaPhases>KPostProcessMaxJitterPhases) return false;
			}
			if (Line.Has("taa-exposure-scale"))
			{
				++Extras;
				const auto Text = Line.Get("taa-exposure-scale");
				const auto* End = Text.data()+Text.size();
				const auto [Ptr,Ec] = std::from_chars(Text.data(),End,TaaExposureScale);
				if (Ec!=std::errc{} || Ptr!=End || !std::isfinite(TaaExposureScale) ||
					TaaExposureScale<0.0f) return false;
			}
			if (Line.Has("taa-dump"))
			{
				++Extras;
				TaaDump = Line.Get("taa-dump");
				if (TaaDump.empty()) return false;
			}
			if (Line.Has("taa-ldr-dump"))
			{
				++Extras;
				TaaLdrDump = Line.Get("taa-ldr-dump");
				if (TaaLdrDump.empty()) return false;
			}
			// The accumulation loop lives on the converged view-streaming
			// path; the raster depth frame is what FrameExport publishes.
			if ((TaaDependent && !Taa) ||
				(Taa && (!IndirectLighting || !RasterDepth || !StreamViews))) return false;
			// `pbr-material` is auto-enabled by `--quality-preset=aaa` (the preset opens the
			// PbrMaterial budget), so the inspection's own `O.PbrMaterial` must match; otherwise the
			// material texture requests would not be counted and the feedback check would fail.
			if (!FlagAuto("pbr-material",PbrMaterial) ||
				!Flag("pbr-no-energy-conservation",PbrNoEnergyConservation)) return false;
			if ((PbrNoEnergyConservation && !PbrMaterial) ||
				(PbrMaterial && (!SurfaceResolve || !DirectLighting || !IndirectLighting))) return false;
		}
		// WAVE 2C: resolve the TSR render scale and (for AAA) the UE 5.6 prime jitter period. The
		// baseline path never reaches the AAA branch and keeps the historical phase count.
		if (QualityPreset == EQualityPresetType::Aaa)
		{
			TsrRenderScale = ResolveTsrRenderScale(QualityPreset,
				bRenderScaleGiven ? std::optional<float>(ExplicitRenderScale) : std::nullopt);
			TaaPhases = PostProcessTsrJitterPhases(TsrRenderScale);
		}
		else if (bRenderScaleGiven)
		{
			TsrRenderScale = ResolveTsrRenderScale(QualityPreset, ExplicitRenderScale);
		}
		const auto* Command = Sweep.Enabled ? "--inspect-view-culling" : "--inspect-vertex-factory";
		if (!Limit("texture-pages",TexturePages) || !Limit("cluster-capacity",Capacity) ||
			Capacity>CapacityLimit() || !GeometryOptions::ParseGeometryOptions(Command,Extras,Argc,Argv,Line,*this,Revision))
			return false;
		if (StreamViews) All = false;
		return true;
	}
};

enum class EFetchType { None, Production, Inspection };

template<class T>
std::string Trace(std::span<const T> Changes)
{
	std::ostringstream Out;
	Array(Out,Changes,[&](const auto& C)
	{
		// Initial pin ranges were read at open. Only async stream tickets
		// carry a new on-disk range; withdrawals have zero payload bytes.
		Out << std::format(
			R"({{"resource":{},"page":{},"slot":{},"slotGeneration":{},"bytes":{},)"
			R"("offset":{},"storedBytes":{},"lastUse":{},"retiredAt":{}}})",
			C.Resource,C.Page,C.Slot,C.SlotGeneration,C.Data.size(),
			C.Range.Offset,C.Range.Bytes,C.LastUse,C.RetiredAt);
	});
	return std::move(Out).str();
}

struct FAttempt : FSceneAttempt
{
	EFetchType Type{};
	U64 Generation{}, Station{};
	U32 TextureView{};
	std::span<const FCamera> Cameras;
	std::vector<VF::FVertexFrame> Vertices;
	std::span<const FDemand> Demands;
	std::string GeometryChanges, TextureChanges;
};

struct FReport : FSceneReport
{
	FOptions Options;
	std::vector<std::unique_ptr<VF::IVertexFactory>> Factories;
	std::ostringstream Decisions;
	std::vector<FClosure> Closures;
	std::vector<TextureGpu::FFeedback> Requested;
	U64 FeedbackEpoch{}, DumpBytes{};
	U32 PeakViewHighWater{}, PeakViewAttempts{}, PeakViewClusters{};
	U64 PeakViewBatchBytes{};
	FRHIBufferHandle TaaReadBuffer;
	FRHIBufferHandle TaaLdrReadBuffer;
	U32 TaaCapturedView{}, TaaCapturedWidth{}, TaaCapturedHeight{};
	bool TaaCaptured{};
	bool TaaLdrCaptured{};

	bool WriteTaaDump(IRHI& Rhi)
	{
		if (!Options.Taa || Options.TaaDump.empty()) return true;
		if (!TaaCaptured || !TaaReadBuffer.IsValid() || !TaaCapturedWidth || !TaaCapturedHeight)
			return Fail("TAA dump was not captured by the selected frame");
		if (TaaCapturedWidth!=Options.Sweep.Width || TaaCapturedHeight!=Options.Sweep.Height)
			return Fail("TAA capture extent differs from the configured view");
		std::vector<std::byte> Bytes(static_cast<std::size_t>(
			U64(TaaCapturedWidth)*TaaCapturedHeight*8ull));
		if (!Rhi.ReadbackBuffer(TaaReadBuffer,std::as_writable_bytes(std::span(Bytes))))
			return Fail("TAA dump readback failed");
		std::filesystem::path Path(Options.TaaDump);
		std::FILE* File = nullptr;
		if (!OpenSceneDump(std::filesystem::path(Options.SceneDir),Path,File))
			return Fail("TaaDumpRequiresNewFileOutsideScene");
		const bool Written = std::fwrite(Bytes.data(),1,Bytes.size(),File)==Bytes.size();
		const bool Closed = std::fclose(File)==0;
		if (!Written || !Closed) return Fail("TAA dump write failed");
		return true;
	}

	bool WriteTaaLdrDump(IRHI& Rhi)
	{
		if (!Options.Taa || Options.TaaLdrDump.empty()) return true;
		if (!TaaLdrCaptured || !TaaLdrReadBuffer.IsValid() || !TaaCapturedWidth || !TaaCapturedHeight)
			return Fail("TAA LDR dump was not captured by the selected frame");
		if (TaaCapturedWidth!=Options.Sweep.Width || TaaCapturedHeight!=Options.Sweep.Height)
			return Fail("TAA LDR capture extent differs from the configured view");
		std::vector<std::byte> Bytes(static_cast<std::size_t>(
			U64(TaaCapturedWidth)*TaaCapturedHeight*4ull));
		if (!Rhi.ReadbackBuffer(TaaLdrReadBuffer,std::as_writable_bytes(std::span(Bytes))))
			return Fail("TAA LDR dump readback failed");
		const std::vector<std::uint8_t> Png = EncodeRgba8Png(TaaCapturedWidth,TaaCapturedHeight,Bytes);
		if (Png.empty()) return Fail("TAA LDR PNG encode failed");
		std::filesystem::path Path(Options.TaaLdrDump);
		std::FILE* File = nullptr;
		if (!OpenSceneDump(std::filesystem::path(Options.SceneDir),Path,File))
			return Fail("TaaLdrDumpRequiresNewFileOutsideScene");
		const bool Written = std::fwrite(Png.data(),1,Png.size(),File)==Png.size();
		const bool Closed = std::fclose(File)==0;
		if (!Written || !Closed) return Fail("TAA LDR dump write failed");
		return true;
	}

	void Decision(const FSceneSubmission& Frame,U64 Completed,const VF::FViewStreaming::FDecision& D)
	{
		const auto& S = D.Stats;
		if (!Decisions.view().empty()) Decisions << ',';
		Decisions << std::format(
			R"({{"producerType":"GPAG","generation":{},"frame":{},"epoch":{},"completed":{},)"
			R"("raw":{},"cached":{},"batches":{},"trim":{},"selectedPages":{},"accepted":{},)"
			R"("deferred":{},"minRequiredSlots":{},"cancelled":{},"groups":)",
			D.Source,Frame.Frame,Frame.Receipt.Epoch,Completed,D.Raw,D.Cached,D.Batches,D.Trim,S.SelectedPages,
			S.Accepted,S.Deferred,S.MinRequiredSlots,S.Cancelled);
		std::size_t I{};
		Array(Decisions,D.Closures,[&](const auto& C)
		{
			const auto& Q = C.Demand;
			Decisions << std::format("[{},{},{},{},{},{},{}]",Q.Resource,Q.Generation,Q.Group,
				Q.Priority,D.Hits[I],C.Pages.size(),D.Admitted[I]);
			++I;
		});
		Decisions << '}';
	}

	bool Write(std::span<const U32> Data)
	{
		if (!Dump || Data.empty()) return true;
		if (std::fwrite(Data.data(),1,Data.size_bytes(),Dump)!=Data.size_bytes())
			return Fail("Vertex dump write failed");
		DumpBytes += Data.size_bytes();
		return true;
	}

	bool Fetch(std::ostream& Out,const FAttempt& Frame,const FSceneFeedback& Result,std::size_t Index,U64& TotalSamples)
	{
		const auto& B = Frame.Work;
		const auto& V = Options.StreamViews ? B.Vertices[Index] : Frame.Vertices[Index];
		VF::FVertexResult Local;
		std::string Reason;
		bool Decoded = Error.empty();
		if (!Options.StreamViews)
		{
			auto& Factory = *Factories[Index];
			if (!Factory.Ready(V)) return Fail("Vertex ticket not ready after frame completion");
			Decoded = Factory.Consume(V,Local,Reason);
		}
		const auto& R = Options.StreamViews ? Result.Vertices[Index] : Local;
		ReadbackBytes += V.ReadbackBytes;
		Out << std::format(
			R"(,"version":{},"view":{},"capacity":{},"visible":{},"attempted":{},"valid":{},"overflow":{},)"
			R"("fault":{},"positionClusters":{},"positionFaces":{},"fullClusters":{},"fullFaces":{},)"
			R"("textureSamples":{},"maskedCorners":{},"rejectedCorners":{},"readbackBytes":{},"arguments":)",
			R.Version,R.View,R.Capacity,R.Visible,R.Attempted,R.Valid,R.Overflow,R.Fault,
			R.PositionClusters,R.PositionFaces,R.FullClusters,R.FullFaces,
			R.TextureSamples,R.MaskedCorners,R.RejectedCorners,V.ReadbackBytes);
		Words(Out,R.Arguments);
		Out << R"(,"queueHeader":)";
		Words(Out,R.QueueHeader);
		Out << R"(,"outputHeader":)";
		Words(Out,R.OutputHeader);
		if (Options.Sweep.Enabled)
		{
			PeakViewAttempts = (std::max)(PeakViewAttempts,R.Attempted);
			PeakViewClusters = (std::max)(PeakViewClusters,R.Valid);
			Out << R"(,"viewWorkBytes":)" << Options.Sweep.WorkBytes(B.Scene.HighWater);
			EmitCulling(Out,R.Culling);
		}
		if (!Decoded) return Fail(Reason.empty() ? "Vertex factory rejected work" : std::move(Reason));
		const U32 View = Options.Sweep.Enabled ? Frame.Cameras[Index].View.View : KReferenceView;
		const U64 Records = V.Inspect ? R.Valid : 0;
		if (R.Version!=VF::KVertexVersion || R.View!=View || R.Capacity!=Options.Capacity ||
			R.SceneSnapshot!=B.Scene.Snapshot || R.GeometrySnapshot!=B.Geometry.Snapshot ||
			R.TextureSnapshot!=B.Texture.Snapshot || R.Visible!=B.Scene.Visible ||
			R.Overflow || R.Fault || R.Attempted!=R.Valid || R.Valid!=R.PositionClusters ||
			R.Valid!=R.FullClusters || R.FullFaces!=R.PositionFaces ||
			R.Tasks.size()!=Records*VF::KVertexTaskWords || R.Products.size()!=Records*Options.ProductWords())
			return Fail("Vertex frame or dispatch mismatch");
		// A main-view inspection frame samples vertices read-only; those
		// samples do not produce entries in the texture feedback stream.
		if (!(V.Inspect && V.Recording)) TotalSamples += R.TextureSamples;
		if (Dump && V.Inspect)
		{
			Out << R"(,"taskOffset":)" << DumpBytes;
			if (!Write(R.Tasks)) return false;
			Out << R"(,"outputOffset":)" << DumpBytes;
			if (!Write(R.Products)) return false;
		}
		Samples += Records;
		return true;
	}

	bool Depth(std::ostream& Out,const VF::FDepthFrame& F,const VF::FDepthResult& D,U32 Lane,U64& TotalSamples)
	{
		ReadbackBytes += F.ReadbackBytes;
		TotalSamples += D.TextureRequests;
		const VF::FDepthLayout Layout(F.Width,F.Height);
		const auto SampleCount = D.Samples.size()/VF::KDepthSampleWords;
		Out << std::format(
			R"(,"depth":{{"version":{},"view":{},"width":{},"height":{},"sceneSnapshot":{},)"
			R"("geometrySnapshot":{},"textureSnapshot":{},"readbackBytes":{},"fault":{},"clusters":{},"faces":{},)"
			R"("fragments":{},"backRejected":{},"transparent":{},"masked":{},"maskRejected":{},"accepted":{},)"
			R"("textureSamples":{},"textureRequests":{},"sampleLimit":{},"sampleCount":{},"pyramidWords":{},"arguments":)",
			D.Version,D.View,D.Width,D.Height,D.SceneSnapshot,D.GeometrySnapshot,D.TextureSnapshot,F.ReadbackBytes,
			D.Fault,D.Clusters,D.Faces,D.Fragments,D.BackRejected,D.Transparent,D.Masked,D.MaskRejected,D.Accepted,
			D.TextureSamples,D.TextureRequests,D.SampleLimit,SampleCount,Layout.Words);
		Words(Out,D.Arguments);
		Out << R"(,"header":)";
		Words(Out,D.Header);
		Out << R"(,"rasterType":)" << static_cast<U32>(D.RasterType);
		if (Options.Occlusion)
		{
			Out << std::format(
				R"(,"sequence":{},"historyEpoch":{},"historySnapshot":{},"historySlot":{},"outputSlot":{},)"
				R"("rasterLane":{},"taskOffsetWords":{},"capacity":{},"deferred":{},"retested":{},"culled":{},)"
				R"("matched":{},"mainFaces":{},"postFaces":{},"culledFaces":{},"witnessWords":{},"mainArguments":)",
				F.Sequence,F.HistoryEpoch,F.HistorySnapshot,F.HistorySlot,F.OutputSlot,Lane,F.TaskOffset,F.Capacity,
				D.Deferred,D.Retested,D.Culled,D.Matched,D.MainFaces,D.PostFaces,D.CulledFaces,VF::KDepthWitnessWords);
			Words(Out,D.MainArguments);
			Out << R"(,"postArguments":)";
			Words(Out,D.PostArguments);
			if (F.Inspect)
			{
				Out << R"(,"referenceHeader":)";
				Words(Out,D.ReferenceHeader);
			}
		}
		if (F.Inspect)
		{
			Out << R"(,"levels":)";
			Array(Out,std::span(Layout.Levels).first(Layout.Count),[&](const VF::FDepthLevel& L)
			{
				Out << std::format(R"({{"width":{},"height":{},"firstWord":{}}})",L.Width,L.Height,L.Offset);
			});
		}
		if (Error.empty())
		{
			const U64 Pixels = F.Inspect ? U64(F.Width)*F.Height : 0;
			if (D.Version!=VF::KDepthVersion || D.Width!=F.Width || D.Height!=F.Height || D.Fault ||
				D.Depth.size()!=Pixels || D.BackDepth.size()!=Pixels || D.MaskDepth.size()!=Pixels ||
				D.Visibility.size()!=2*Pixels || D.MainVisibility.size()!=(Options.Occlusion?2*Pixels:0) ||
				D.ReferenceVisibility.size()!=D.MainVisibility.size() ||
				D.RankToTask.size()!=(F.Inspect?D.Clusters:0) || D.TaskToRank.size()!=D.RankToTask.size() ||
				D.Pyramid.size()!=(F.Inspect?Layout.Words:0) ||
				D.Samples.size()!=U64(VF::KDepthSampleWords)*(F.Inspect?(std::min)(D.Masked,Options.MaskSamples):0))
				Fail("Depth inspection layout mismatch");
			if (Options.Occlusion && (F.Capacity!=Options.Capacity || !F.Sequence ||
				D.MainDepth.size()!=Pixels || D.ReferenceDepth.size()!=Pixels ||
				D.MainPyramid.size()!=D.Pyramid.size() || D.HistoryPyramid.size()!=(F.HistoryEpoch?D.Pyramid.size():0) ||
				D.MainTasks.size()!=(F.Inspect?D.MainArguments[1]:0) ||
				D.PostTasks.size()!=(F.Inspect?D.PostArguments[1]:0) ||
				D.DeferredTasks.size()!=(F.Inspect?D.Deferred:0) ||
				D.Witnesses.size()!=(F.Inspect?U64(D.Clusters)*VF::KDepthWitnessWords:0)))
				Fail("Temporal depth inspection layout mismatch");
		}
		const auto Block = [&](std::string_view Name,const auto& Data)
		{
			if (!F.Inspect || !Dump || !Error.empty()) return;
			Out << ",\"" << Name << "Offset\":" << DumpBytes;
			(void)Write(Data);
		};
		Block("depth",D.Depth);
		Block("backDepth",D.BackDepth);
		Block("maskDepth",D.MaskDepth);
		Block("pyramid",D.Pyramid);
		Block("sample",D.Samples);
		if (Options.Occlusion)
		{
			Block("mainDepth",D.MainDepth);
			Block("mainPyramid",D.MainPyramid);
			Block("referenceDepth",D.ReferenceDepth);
			Block("mainTasks",D.MainTasks);
			Block("deferredTasks",D.DeferredTasks);
			Block("postTasks",D.PostTasks);
			Block("witnesses",D.Witnesses);
			Block("historyPyramid",D.HistoryPyramid);
		}
		if (F.RasterType!=VF::ERasterType::Hardware)
		{
			// The original cluster counts remain available above. These
			// are the indirect commands consumed by the two face paths.
			Out << R"(,"bins":)";
			Array(Out,D.Bins,[&](const VF::FRasterBin& B)
			{
				Out << R"({"header":)";
				Words(Out,B.Header);
				Out << R"(,"draw":)";
				Words(Out,B.Draw);
				Out << R"(,"dispatch":)";
				Words(Out,B.Dispatch);
				Block("hardware",B.Hardware);
				Block("software",B.Software);
				Out << '}';
			});
		}
		Block("visibility",D.Visibility);
		if (Options.Occlusion)
		{
			Block("mainVisibility",D.MainVisibility);
			Block("referenceVisibility",D.ReferenceVisibility);
		}
		Block("rankToTask",D.RankToTask);
		Block("taskToRank",D.TaskToRank);
		Out << '}';
		return Error.empty();
	}

	bool Surface(std::ostream& Out,const VF::FSurfaceFrame& Frame,const VF::FSurfaceResult& S,U64& Requests)
	{
		ReadbackBytes += Frame.ReadbackBytes;
		Requests += S.TextureRequests;
		Out << std::format(
			R"(,"surface":{{"version":{},"view":{},"width":{},"height":{},"sceneSnapshot":{},"geometrySnapshot":{},)"
			R"("textureSnapshot":{},"fault":{},"firstPixel":{},"sampleCount":{},"covered":{},"background":{},)"
			R"("masked":{},"backFacing":{},"mirrored":{},"withUv":{},"withNormal":{},"withTangent":{},)"
			R"("textureSamples":{},"textureRequests":{},"textureMisses":{},"readbackBytes":{},)"
			R"("pixelsWords":{},"samplesWords":{},"roleSamples":)",
			S.Version,S.View,S.Width,S.Height,S.SceneSnapshot,S.GeometrySnapshot,S.TextureSnapshot,S.Fault,
			S.FirstPixel,S.SampleCount,S.Covered,S.Background,S.Masked,S.BackFacing,S.Mirrored,
			S.WithUv,S.WithNormal,S.WithTangent,S.TextureSamples,S.TextureRequests,S.TextureMisses,
			Frame.ReadbackBytes,S.Pixels.size(),S.Samples.size());
		Words(Out,S.RoleSamples);
		Out << R"(,"header":)";
		Words(Out,S.Header);
		if (Frame.Inspect && Dump && Error.empty())
		{
			Out << R"(,"pixelsOffset":)" << DumpBytes;
			if (Write(S.Pixels))
			{
				Out << R"(,"samplesOffset":)" << DumpBytes;
				(void)Write(S.Samples);
			}
		}
		Out << '}';
		return Error.empty();
	}

	// Compact PBR material publication. Material.ShadeTextures is an
	// additional virtual-texture consumer writing the same feedback as the
	// legacy surface, so its requests join this view's request balance.
	bool Material(std::ostream& Out,const VF::FMaterialGBufferFrame& Frame,
		const VF::FMaterialGBufferResult& M,U64& Requests)
	{
		ReadbackBytes += Frame.ReadbackBytes;
		Requests += M.TextureRequests;
		Out << std::format(
			R"(,"material":{{"version":{},"view":{},"width":{},"height":{},"sceneSnapshot":{},"geometrySnapshot":{},)"
			R"("textureSnapshot":{},"fault":{},"covered":{},"background":{},"normalMapped":{},"ormSampled":{},)"
			R"("emissiveLit":{},"foliagePixels":{},"clearCoatPixels":{},"textureSamples":{},"textureRequests":{},)"
			R"("textureMisses":{},"readbackBytes":{},"gbufferWords":{},"roleSamples":)",
			M.Version,M.View,M.Width,M.Height,M.SceneSnapshot,M.GeometrySnapshot,M.TextureSnapshot,M.Fault,
			M.Covered,M.Background,M.NormalMapped,M.OrmSampled,M.EmissiveLit,M.FoliagePixels,M.ClearCoatPixels,
			M.TextureSamples,M.TextureRequests,M.TextureMisses,Frame.ReadbackBytes,M.GBuffer.size());
		Words(Out,M.RoleSamples);
		Out << R"(,"header":)";
		Words(Out,M.Header);
		Out << '}';
		return Error.empty();
	}

	bool Views(std::ostream& Out,const FAttempt& Frame,const FSceneFeedback& Result)
	{
		const bool Accepted = Frame.Work.Receipt.Epoch!=0;
		const auto Mode = Frame.Type;
		const bool Culling = Options.Sweep.Enabled;
		if (Culling)
		{
			U64 BatchBytes{};
			if (Accepted && Mode!=EFetchType::None)
			{
				const auto Water = Frame.Work.Scene.HighWater;
				BatchBytes = Options.Sweep.WorkBytes(Water)*Frame.Cameras.size();
				PeakViewHighWater = (std::max)(PeakViewHighWater,Water);
				PeakViewBatchBytes = (std::max)(PeakViewBatchBytes,BatchBytes);
			}
			Out << R"(,"viewBatchWorkBytes":)" << BatchBytes
				<< R"(,"textureView":)" << Frame.Work.Texture.View << R"(,"views":[)";
		}
		else Out << R"(,"vertex":)";
		const auto Count = Culling ? Frame.Cameras.size() : std::size_t{1};
		bool OK = true;
		U64 TotalSamples{};
		for (std::size_t I=0; I<Count; ++I)
		{
			if (I) Out << ',';
			Out << R"({"mode":")" << (Mode==EFetchType::None ? "none" :
				Mode==EFetchType::Inspection ? "inspection" : "production") << '"';
			if (Culling) Out << R"(,"cameraId":)" << JsonQuoted(Frame.Cameras[I].Id);
			if (Options.Occlusion || Options.LightGrid || Options.SurfaceResolve)
			{
				Out << R"(,"camera":)";
				Frame.Cameras[I].Describe(Out);
			}
			// Retire every lane even if an earlier view rejected its work.
			if (Accepted && Mode!=EFetchType::None && !Fetch(Out,Frame,Result,I,TotalSamples)) OK = false;
			if (Accepted && Options.RasterDepth &&
				!Depth(Out,Frame.Work.Depths[I],Result.Depths[I],Frame.Work.RasterLanes[I],TotalSamples))
				OK = false;
			if (Accepted && Options.LightGrid &&
				!EmitLightGrid(Out,Frame.Work.LightGrids[I],Result.LightGrids[I],*this)) OK = false;
			if (Accepted && Options.SurfaceResolve &&
				!Surface(Out,Frame.Work.Surfaces[I],Result.Surfaces[I],TotalSamples)) OK = false;
			if (Accepted && Options.PbrMaterial &&
				!Material(Out,Frame.Work.Materials[I],Result.MaterialResults[I],TotalSamples)) OK = false;
			if (Accepted && Options.DirectLighting &&
				!EmitDirectLight(Out,Frame.Work.DirectLights[I],Result.DirectLights[I],*this)) OK = false;
			if (Accepted && Options.ShadowVisibility &&
				!EmitShadow(Out,Frame.Work.DirectLights[I],Result.DirectLights[I],*this,TotalSamples)) OK = false;
			if (Accepted && Options.IndirectLighting &&
				!EmitIndirectLight(Out,Frame.Work.IndirectLights[I],Result.IndirectLights[I],*this)) OK = false;
			Out << '}';
		}
		if (Culling) Out << ']';
		// One shared texture snapshot is compacted only after every view.
		// A fault in any view invalidates the entire feedback generation.
		U64 Requests{}, Hits{};
		for (const auto& F : Result.Texture.Feedback)
		{
			Requests += F.Requests;
			Hits += F.Hits;
		}
		return OK && ((Requests==TotalSamples && Hits==Requests) || Fail("Vertex texture feedback mismatch"));
	}

	bool Emit(const FAttempt& Frame,U64 Completed,FSceneFeedback& Result)
	{
		const auto& B = Frame.Work;
		const bool Accepted = B.Receipt.Epoch!=0;
		const auto Mode = Frame.Type;
		FSubmissionRow Out;
		const bool Invalid = Options.StreamViews && !Error.empty();
		if (!Begin(Out,Frame,Completed,Result,Accepted && Mode==EFetchType::Inspection,Invalid)) return false;
		if (Options.StreamViews)
		{
			if (!Decisions.good() || Decisions.view().size()>KSceneReportLimit)
				return Fail("View stream output over budget");
			Out << std::format(R"(,"station":{},"batchIndex":{},"feedbackFailed":{},"geometryFault":{},)"
				R"("geometryOverflow":{},"geometryValid":{},"batchDemands":)",Frame.Station,B.Batch.Index,Invalid,
				Result.Geometry.Fault,Result.Geometry.Overflow,Result.Geometry.Valid);
			Array(Out,B.Batch.Demands,[&](const auto& Q)
			{
				Out << std::format("[{},{},{},{}]",Q.Resource,Q.Generation,Q.Group,Q.Priority);
			});
			const auto& T = Result.TextureSelection;
			Out << std::format(
				R"(,"requestedPages":{},"requestedGroups":{},"pageLimit":{},"textureSelection":)"
				R"({{"requests":{},"hits":{},"misses":{},"accepted":{},"deferred":{},"selectedPages":{},)"
				R"("requiredSlots":{},"cancelled":{}}})",
				Result.Geometry.RequestedPages,Result.Geometry.RequestedGroups,Result.Geometry.PageLimit,
				T.Requests,T.Hits,T.Misses,T.Accepted,T.Deferred,T.SelectedPages,T.RequiredSlots,T.Cancelled);
		}
		Out << R"(,"geometryChanges":)" << Frame.GeometryChanges
			<< R"(,"textureChanges":)" << Frame.TextureChanges
			<< R"(,"demandGeneration":)" << (Options.StreamViews?B.Batch.Source:Frame.Generation) << R"(,"closures":)";
		Array(Out,Result.Geometry.Closures,[&](const auto& C)
		{
			const auto& D = C.Demand;
			Out << std::format(R"({{"resource":{},"group":{},"priority":{},"generation":{},"pages":)",
				D.Resource,D.Group,D.Priority,D.Generation);
			Words(Out,C.Pages);
			Out << '}';
		});
		if (Options.LightGrid)
		{
			EmitLights(Out,B.Lights);
			if (Accepted) UploadedBytes += B.Lights.UploadedBytes;
		}
		if (Options.IndirectLighting)
			Out << std::format(R"(,"skySource":{{"revision":{},"present":{}}})",B.Sky.Revision,B.Sky.Present);
		const bool OK = Views(Out,Frame,Result);
		if (!Finish(Out,B,Result) || !OK) return false;
		if (!Accepted) return true;
		if (Options.StreamViews) return true; // Already consumed by the production owner.
		if (Result.Geometry.Closures.size()!=Frame.Demands.size() ||
			(B.Texture.Snapshot && Result.Texture.View!=Frame.TextureView) ||
			(Mode==EFetchType::None && !Result.Texture.Feedback.empty())) return Fail("Stale scene feedback");
		for (std::size_t I=0; I<Frame.Demands.size(); ++I)
		{
			auto& C = Result.Geometry.Closures[I];
			if (Frame.Demands[I]!=C.Demand) return Fail("Stale geometry demand");
			Closures.push_back(std::move(C));
		}
		if (Mode==EFetchType::Production)
		{
			FeedbackEpoch = B.Receipt.Epoch;
			Requested = std::move(Result.Texture.Feedback);
		}
		return true;
	}
};

bool Prepare(const FLoadedRenderScene& Scene,const IRHI& Rhi,FReport& R,FScenePipelineBudget& Budget)
{
	if (!Plan(Scene,R,Budget)) return false;
	// Do not include the separate A11 center-point texture consumer.
	Budget.InspectionSections = 0;
	auto& O = R.Options;
	Budget.GeometryFeedbackPages = O.FeedbackLimit;
	if (O.Sweep.Enabled && !O.Sweep.Select(Scene.Index,R)) return false;
	if (O.LightGrid)
	{
		const auto& Lights = Scene.Index.Environment.Lights;
		if (Lights.size()>UINT32_MAX) return R.Fail("Unaddressable light count");
		const auto Count = static_cast<U32>(Lights.size());
		if (!O.LightSlots) O.LightSlots = (std::max)(1u,Count);
		if (O.LightSlots<Count) return R.Fail(std::format("Light scene requires at least {} slots",Count));
		if (!O.ExplicitTileLimit) O.LightsPerTile = Count;
	}
	if (O.Motion.CycleSky && !Scene.Index.Environment.bHasSkyLight)
		return R.Fail("Cannot cycle a missing sky source");
	if (!O.Motion.InstanceId.empty())
	{
		const auto& Instances = Scene.Index.Instances;
		const auto It = std::ranges::find_if(Instances,
			[&](const auto& I){ return I.Desc.InstanceId==O.Motion.InstanceId; });
		if (It==Instances.end()) return R.Fail("Unknown moving instance");
		O.Motion.Instance = static_cast<U32>(It-Instances.begin());
	}
	using FLayout = GeometryBuilder::Pages::FDirectory;
	std::vector<const FLayout*> Meshes;
	U64 Pages{}, Roots{}, Tiles{};
	for (const auto& Resource : Scene.Resources)
	{
		if (const auto* M = std::get_if<FLayout>(&Resource.Directory))
		{
			const auto Id = static_cast<U32>(Meshes.size());
			Meshes.push_back(M);
			Pages += M->Pages.size();
			Roots += M->RootPageCount;
			if (O.All)
				for (U32 I=0; I<M->Groups.size(); ++I) O.Demands.push_back({Id,I,1,0});
		}
		else Tiles += Resource.Reader.GetDirectory()->Pages.size();
	}
	if (!Pages || Tiles>UINT32_MAX) return R.Fail("Unsupported residency shard");
	if (O.HeldResource!=UINT32_MAX)
	{
		if (O.HeldResource>=Meshes.size()) return R.Fail("Invalid hold resource");
		const auto& Mesh = *Meshes[O.HeldResource];
		if (O.HeldPage<Mesh.RootPageCount || O.HeldPage>=Mesh.Pages.size()) return R.Fail("Invalid hold page");
	}
	for (const auto& D : O.Demands)
		if (D.Resource>=Meshes.size() || D.Group>=Meshes[D.Resource]->Groups.size())
			return R.Fail("Invalid refinement request");
	if (!O.PlanPool(Pages,Roots,Rhi,R.Error)) return false;
	if (!O.TexturePages || O.TexturePages>Tiles) O.TexturePages = static_cast<U32>(Tiles);
	for (auto* B : {&Budget.Geometry,&Budget.Texture})
	{
		B->Slots = B==&Budget.Geometry ? O.Pool : O.TexturePages;
		if (!B->Slots) continue;
		B->Batch = (std::min)(O.Batch,B->Slots);
		auto& Q = B->Reads;
		if ((std::max)(Q.StoredBytes,Q.DecodedBytes)>(256ull<<20)/O.IoPages)
			return R.Fail("Page read budget exceeded");
		Q.Requests = O.IoPages;
		Q.Workers = O.Workers;
		Q.StoredBytes *= Q.Requests;
		Q.DecodedBytes *= Q.Requests;
	}
	return true;
}

// A registration bound, never a task list. No per-frame scene iteration.
// Production capacity is independent of the diagnostic export limit.
bool Bind(const FLoadedRenderScene& Scene,FRenderGpuSceneWorld& World,U32 SlotCapacity,FReport& Report)
{
	const auto Generation = World.GetRegistrationGeneration();
	Describe(Scene,Generation,Report);
	auto& O = Report.Options;
	for (auto& D : O.Demands) D.Generation = Generation;
	const auto& Catalog = World.GetCatalog();
	std::vector<const GeometryBuilder::Pages::FDirectory*> Layouts;
	for (const auto& Resource : Scene.Resources)
		if (const auto* M = std::get_if<GeometryBuilder::Pages::FDirectory>(&Resource.Directory))
			Layouts.push_back(M);
	U64 Bound{}, CutBound{}, Parts{}, Groups{}, Scratch{};
	for (std::size_t I=0; I<Catalog.Instances.size(); ++I)
	{
		const auto& M = *Layouts[Catalog.BindingSets[I].Geometry];
		Bound += M.Clusters.size();
		// Pages::Index::Link checks FitsBudget for each group:
		// folding replaces every child exactly once with at most as
		// many parents. The full leaf cut bounds every legal cut of
		// this instance, even when other instances share the resource.
		CutBound += M.Layout.ClusterCount;
		Parts += M.Parts.size();
		Groups += M.Groups.size();
		Scratch += M.Nodes.size()+M.Groups.size();
	}
	if (!O.Capacity) O.Capacity = static_cast<U32>((std::min<U64>)(CutBound,O.CapacityLimit()));
	auto& Out = Report.Registry;
	if (O.Sweep.Enabled)
	{
		auto& L = O.Sweep.Limits;
		if ((!L.Parts && Parts>UINT32_MAX) || (!O.Sweep.ExplicitDemandLimit && Groups>UINT32_MAX) ||
			(!L.ScratchWords && Scratch>UINT32_MAX))
			return Report.Fail("View traversal budget exceeds addressable range");
		if (!L.Instances) L.Instances = static_cast<U32>(Catalog.Instances.size());
		if (!L.Parts) L.Parts = static_cast<U32>(Parts);
		if (!O.Sweep.ExplicitDemandLimit) L.Demands = static_cast<U32>(Groups);
		if (!L.ScratchWords) L.ScratchWords = static_cast<U32>(Scratch);
		// All views can address the same texture page. Its two uint counts
		// must each accommodate every corner and texture role in the batch.
		if (Report.Pinned && O.Capacity>VF::KVertexCapacity/O.Sweep.PerFrame)
			return Report.Fail("Shared texture feedback budget exceeded");
		L.ShadowCasters = O.ShadowVisibility;
		L.VirtualShadowMap = O.Vsm.Pages!=0;
		if (O.Vsm.Pages) O.Vsm.Clusters = O.Capacity;
		O.Sweep.Describe(Out,O.StreamViews ? "views" : O.All ? "all" : O.Demands.empty() ? "roots" : "explicit",
			static_cast<U32>(Catalog.Instances.size()),SlotCapacity);
	}
	Out << R"("clusterUpperBound":)" << Bound << R"(,"cutUpperBound":)" << CutBound << R"(,"bindingSets":)";
	Array(Out,Catalog.BindingSets,[&](const auto& S)
	{
		Out << R"({"geometry":)" << S.Geometry << R"(,"bindings":)";
		Array(Out,S.Bindings,[&](const auto& B)
		{
			Out << std::format(R"({{"slot":{},"material":{},"slotGuid":"{:016x}{:016x}"}})",
				B.MaterialSlotIndex,B.Material,B.SlotGuid.High,B.SlotGuid.Low);
		});
		Out << '}';
	});
	Out << ',';
	return true;
}

class FExercise final : public TScenePump<FAttempt,FReport>
{
public:
	using TScenePump::TScenePump;

	bool Run()
	{
		if (Report.Options.StreamViews) return Stream();
		using enum EFetchType;
		auto& World = Pipeline.World();
		auto& G = Pipeline.Geometry();
		if (!Issue("bootstrapReject",Inspection,true) || !Issue("root") || !Demand(1)) return false;
		if (Report.Options.HeldResource!=UINT32_MAX)
		{
			if (!G.Stats().Held) return Report.Fail("Held page outside selected budget");
			if (!Apply("install") || !Issue("incomplete")) return false;
			G.Hold();
		}
		// Sweep the selected installation. The other checkpoints use the
		// first batch. Only completed production feedback seeds texture I/O.
		if (!Apply("install") || !Selected() || !Issue("production",Production) || !Drain() ||
			!SelectTexture(1) || !Apply("textureInstall") || !Issue("hot") || !Issue("productionHot",Production) ||
			!Drain()) return false;
		if (Report.Options.Sweep.SweepOnly) return true;
		if (!Demand(2,true) || !SelectTexture(2,true) || !Apply("evict") || !Issue("evicted") ||
			!Demand(3) || !Apply("reinstall") || !Issue("productionReinstall",Production) || !Drain() ||
			!SelectTexture(3) || !Apply("textureReinstall") || !Issue("reinstalled")) return false;
		if (!Report.Options.StreamOnly)
		{
			const auto E = World.GetEntity(0);
			auto& Registry = World.GetRegistry();
			if (!ExerciseTransforms([this](std::string_view Stage,bool Reject=false)
				{ return Issue(Stage,EFetchType::Inspection,Reject); }) ||
				!World.Remove(0) || !Registry.PublishChanges() || !Issue("removed") || !Drain() ||
				!World.Spawn(0) || !Registry.PublishChanges() || !Issue("reused") ||
				!World.GetEntity(0).IsValid() || World.GetEntity(0)==E) return false;
		}
		return Drain();
	}

private:
	std::optional<std::vector<VF::FLight>> ActiveLights;
	std::optional<VF::FSkySource> ActiveSky;

	bool Stream()
	{
		const auto& O = Report.Options;
		const auto& Sweep = O.Sweep;
		if (!Issue("bootstrapReject",EFetchType::Production,true)) return false;
		bool RejectedBatch{};
		for (std::size_t First=0; First<Sweep.Cameras.size(); First+=Sweep.PerFrame)
		{
			const bool Last = Sweep.Cameras.size()-First<=Sweep.PerFrame;
			if (First && O.Occlusion && !O.SwitchAfter &&
				(!Issue("arrival",EFetchType::Inspection,false,0,{},First) || !Drain())) return false;
			if (!Station(First,!Last && O.SwitchAfter,RejectedBatch)) return false;
			if (Last && O.Motion.Enabled() &&
				(!Motion(First) || !Station(First,false,RejectedBatch))) return false;
		}
		const U64 Rejections = 1u+U64(RejectedBatch)+U64(!O.Motion.InstanceId.empty())+
			U64(!O.Motion.MovingLight.empty())+U64(O.Motion.CycleSky);
		return Report.Rejected==Rejections && (!Pipeline.ViewStreaming().Stats().Batches || RejectedBatch);
	}

	bool Station(std::size_t First,bool Moving,bool& RejectedBatch)
	{
		using enum EFetchType;
		const auto& O = Report.Options;
		const auto& Flow = Pipeline.ViewStreaming();
		const auto Step = [&]{ return Issue("production",Production,false,0,{},First); };
		U64 FirstEpoch{}, Issued{};
		const auto Settled = [&]
		{
			return FirstEpoch && Flow.Idle() && Flow.Stats().Selected>=FirstEpoch &&
				Pipeline.Geometry().Settled() && (!Report.Pinned || Pipeline.Textures().Settled());
		};
		auto Progress = FClock::now();
		for (;;)
		{
			// Isolate the first closure rejection before another view can
			// replace an unstarted generation. No other change of camera
			// forces a drain when running a moving sequence.
			if (!RejectedBatch && !Pending.empty() && !Drain()) return false;
			if (Pending.size()>=Report.RingSize && !Consume()) return false;
			if (!RejectedBatch && !Flow.Idle())
			{
				if (!Issue("feedbackReject",Production,true,0,{},First)) return false;
				RejectedBatch = true;
			}
			if (!Moving && Settled())
			{
				if (!Drain()) return false;
				// Close over feedback from the last installs. Both admission
				// policies use current and previous heat. Two complete,
				// unchanged production frames remove earlier camera/cut
				// influence, including the VT requests of a coarse cut.
				for (unsigned I=0; I<2 && Settled(); ++I)
					if (!Step() || !Drain()) return false;
				if (Settled()) break;
			}
			const auto G = Pipeline.Geometry().Stats();
			const auto T = Pipeline.Textures().Stats();
			const auto Batches = Flow.Stats().Batches;
			if (!Step()) return false;
			if (!FirstEpoch) FirstEpoch = Pending.back().Work.Receipt.Epoch;
			if (Moving && ++Issued==O.SwitchAfter) break;
			const auto NowG = Pipeline.Geometry().Stats();
			const auto NowT = Pipeline.Textures().Stats();
			if (G.Installed!=NowG.Installed || G.Evicted!=NowG.Evicted || T.Installed!=NowT.Installed ||
				T.Evicted!=NowT.Evicted || Batches!=Flow.Stats().Batches) Progress = FClock::now();
			else if (FClock::now()-Progress>std::chrono::seconds(30)) return Report.Fail("View streaming stalled");
		}
		if (Moving) return true; // Do not drain on a moving camera.
		// Temporal accumulation starts only after geometry and texture pages
		// have converged, so the history never integrates a coarse cut.
		if (O.Taa)
		{
			for (U32 Frame=0; Frame<O.TaaFrames; ++Frame)
			{
				if (!SetTaaJitter(First,Frame)) return false;
				if (!Issue("taa",Production,false,0,{},First,false,Frame==0) || !Drain()) return false;
			}
			if (!SetTaaJitter(First,O.TaaFrames)) return false;
		}
		if (!Issue("selected",Inspection,false,0,{},First) || !Drain()) return false;
		if (!Settled()) return Report.Fail("View streaming changed after convergence");
		return true;
	}

	bool SetTaaJitter(std::size_t First,std::uint32_t Frame)
	{
		auto& Sweep = Report.Options.Sweep;
		const auto Count = (std::min<std::size_t>)(Sweep.PerFrame,Sweep.Cameras.size()-First);
		for (std::size_t I=0; I<Count; ++I)
		{
			auto& Camera = Sweep.Cameras[First+I];
			// True low-resolution TSR: the projection jitter is applied at the INPUT resolution, so the
			// Halton sequence is generated in the internal-extent pixel domain (67% -> ceil(W*0.67) x
			// ceil(H*0.67)). The 100% baseline keeps the camera extent byte for byte.
			U32 JitterWidth = Camera.View.Width, JitterHeight = Camera.View.Height;
			if (Report.Options.QualityPreset == EQualityPresetType::Aaa
				&& Report.Options.TsrRenderScale < 0.9999f)
			{
				const FPostProcessExtent Internal = PostProcessTsrInternalExtent(Camera.View.Width,
					Camera.View.Height, Report.Options.TsrRenderScale);
				JitterWidth = Internal.Width;
				JitterHeight = Internal.Height;
			}
			Camera.View.JitterPixels = PostProcessHaltonJitter(Frame,Report.Options.TaaPhases,
				JitterWidth,JitterHeight);
			if (!Camera.View.Matrices(Camera.Rotation,Camera.Projection))
				return Report.Fail("Invalid camera after temporal jitter");
		}
		return true;
	}

	// Changes use the same published world, views and stream selection as
	// every other frame. Transitions that modify camera or world state are
	// drained before the next edit. Sky data is captured by value.
	bool Motion(std::size_t First)
	{
		const auto& M = Report.Options.Motion;
		const auto Pair = [&](std::string_view Stage,std::string_view Stable,bool CameraCut=false)
		{
			return Issue(Stage,EFetchType::Inspection,false,0,{},First,CameraCut) && Drain() &&
				Issue(Stable,EFetchType::Inspection,false,0,{},First) && Drain();
		};
		if (M.CycleSky)
		{
			// Exercise rejection and retry, then restore the deployment while
			// a receipt for the removed sky is still pending on multi-slot devices.
			const auto SkyStep = [&](std::string_view Stage,bool Reject=false)
			{
				return Issue(Stage,EFetchType::Inspection,Reject,0,{},First);
			};
			ActiveSky.emplace();
			if (!SkyStep("skyRemoveReject",true) || !SkyStep("skyRemoved") || !SkyStep("skyRemovedStill")) return false;
			ActiveSky.reset();
			if (!SkyStep("skyRestored") || !SkyStep("skyRestoredStill") || !Drain()) return false;
		}
		if (!M.MovingLight.empty() || !M.CyclingLight.empty())
		{
			// The override is a complete set. Move one source without
			// changing its key. Then test lifetime across an absence and
			// a restore in different source order, after removal retires.
			const auto& Catalog = Pipeline.Lights();
			const auto Defaults = Catalog.Defaults();
			auto& Lights = ActiveLights.emplace(Defaults.begin(),Defaults.end());
			if (!M.MovingLight.empty())
			{
				const auto It = std::ranges::find(Lights,Catalog.Find(M.MovingLight),&VF::FLight::Id);
				if (It==Lights.end()) return Report.Fail("Unknown moving light");
				It->Position = It->Position+M.LightOffset;
				if (!Issue("lightMoveReject",EFetchType::Inspection,true,0,{},First) ||
					!Pair("lightMoved","lightMovedStill")) return false;
			}
			if (!M.CyclingLight.empty())
			{
				const auto It = std::ranges::find(Lights,Catalog.Find(M.CyclingLight),&VF::FLight::Id);
				if (It==Lights.end()) return Report.Fail("Unknown cycling light");
				const auto Saved = *It;
				Lights.erase(It);
				if (!Pair("lightRemoved","lightRemovedStill")) return false;
				Lights.push_back(Saved);
				if (!Pair("lightReused","lightReusedStill")) return false;
			}
		}
		if (M.Instance!=VF::KInvalid)
		{
			auto& World = Pipeline.World();
			auto& Registry = World.GetRegistry();
			{
				auto* Transform = Registry.GetComponent<FTransformComponent>(World.GetEntity(M.Instance));
				if (!Transform) return Report.Fail("Missing moving transform");
				Transform->Position = Transform->Position+M.InstanceOffset;
			}
			if (!Registry.PublishChanges() || !Issue("moveReject",EFetchType::Inspection,true,0,{},First) ||
				!Pair("moved","movedStill")) return false;
		}
		auto Cameras = std::span(Report.Options.Sweep.Cameras).subspan(First);
		if (M.MoveCamera)
		{
			for (auto& C : Cameras)
			{
				C.View.Position = C.View.Position+M.CameraOffset;
				C.View.Target = C.View.Target+M.CameraOffset;
				if (!C.View.Matrices(C.Rotation,C.Projection)) return Report.Fail("Invalid camera after move");
			}
			if (!Pair("cameraMoved","cameraStill")) return false;
		}
		if (M.CameraCut && !Pair("cameraCut","cameraCutStill",true)) return false;
		if (M.Width)
		{
			for (auto& C : Cameras)
			{
				C.View.Width = M.Width;
				C.View.Height = M.Height;
				if (!C.View.Matrices(C.Rotation,C.Projection)) return Report.Fail("Invalid camera after resize");
			}
			if (!Pair("resized","resizedStill")) return false;
		}
		return true;
	}

	bool Selected()
	{
		const auto& Sweep = Report.Options.Sweep;
		if (!Sweep.Enabled) return Issue("selected");
		for (std::size_t First=0; First<Sweep.Cameras.size(); First+=Sweep.PerFrame)
			if (!Issue("selected",EFetchType::Inspection,false,0,{},First)) return false;
		return true;
	}

	bool Issue(std::string_view Stage,EFetchType Type=EFetchType::Inspection,bool Reject=false,
		U64 Generation=0,std::span<const FDemand> Requests={},std::size_t First=0,bool CameraCut=false,
		bool ResetTaaHistory=false)
	{
		FAttempt Frame;
		Frame.Stage = Stage;
		Frame.Type = Type;
		Frame.Generation = Generation;
		Frame.Demands = Requests;
		FSceneRequest Request;
		Frame.TextureView = KReferenceView;
		Request.Demands = Requests;
		Request.ObserveTransfers = [&](auto Mesh, auto Texture, const FRHIFrameReceipt&)
		{
			Frame.GeometryChanges = Trace(Mesh);
			Frame.TextureChanges = Trace(Texture);
		};
		if (Type!=EFetchType::None)
		{
			const auto& Sweep = Report.Options.Sweep;
			if (Sweep.Enabled)
			{
				const auto Remaining = std::span(Sweep.Cameras).subspan(First);
				Frame.Cameras = Remaining.first((std::min<std::size_t>)(Remaining.size(),Sweep.PerFrame));
				// The first camera identifies this batch in the shared VT
				// stream. Geometry demands retain each actual view identity.
				Frame.TextureView = Frame.Cameras.front().View.View;
			}
			if (Report.Options.StreamViews)
			{
				Frame.Station = First/Sweep.PerFrame;
				std::vector<VF::FView> Cameras;
				std::vector<U32> Cuts;
				for (const auto& C : Frame.Cameras)
				{
					Cameras.push_back(C.View);
					if (CameraCut) Cuts.push_back(C.View.View);
				}
				Request.Cameras = Cameras;
				Request.CameraCuts = Cuts;
				Request.ResetTaaHistory = ResetTaaHistory;
				if (ActiveLights) Request.Lights = std::span<const VF::FLight>(*ActiveLights);
				Request.Sky = ActiveSky;
				Request.InspectViews = Type==EFetchType::Inspection;
				if (Request.InspectViews) Request.SurfaceFirstPixel = Report.Options.SurfaceFirst;
				// Capture only the final selected frame. Production frames
				// record no transfer and never block on a readback.
				if (Report.Options.Taa &&
					(!Report.Options.TaaDump.empty() || !Report.Options.TaaLdrDump.empty()) &&
					Type==EFetchType::Inspection && Stage=="selected")
				{
					const auto Buffer = Report.TaaReadBuffer;
					const auto LdrBuffer = Report.TaaLdrReadBuffer;
					Request.TaaCapture = [this,Buffer,LdrBuffer](IRHICommandList& List,const FTaaCapture& C)->bool
					{
						if (Buffer.IsValid())
						{
							if (!C.Color.IsValid()) return false;
							List.TransitionTexture(C.Color,ERHITextureState::ShaderRead,
								ERHITextureState::TransferSrc);
							List.CopyTextureToBuffer(C.Color,Buffer);
							List.TransitionTexture(C.Color,ERHITextureState::TransferSrc,
								ERHITextureState::ShaderRead);
						}
						if (LdrBuffer.IsValid())
						{
							if (!C.Ldr.IsValid()) return false;
							List.TransitionTexture(C.Ldr,ERHITextureState::ColorAttachment,
								ERHITextureState::TransferSrc);
							List.CopyTextureToBuffer(C.Ldr,LdrBuffer);
							List.TransitionTexture(C.Ldr,ERHITextureState::TransferSrc,
								ERHITextureState::ColorAttachment);
							Report.TaaLdrCaptured = true;
						}
						Report.TaaCapturedView = C.View;
						Report.TaaCapturedWidth = C.Width;
						Report.TaaCapturedHeight = C.Height;
						Report.TaaCaptured = true;
						return true;
					};
				}
				return Submit(Frame,Request,Reject);
			}
			Frame.Vertices.resize(Sweep.Enabled ? Frame.Cameras.size() : 1);
			if (!AccumulateScenePlan(Request.ConsumerPlan,Sweep.Enabled ? VF::KVertexViewPlan : VF::KVertexPlan,
				Frame.Vertices.size())) return Report.Fail("Vertex declaration count overflow");
			Request.Consumers = [&](IRDGBuilder& Graph,std::size_t Slot,const auto& S,
				const auto& G,const auto& T,std::string& Error)
			{
				const bool Inspect = Type==EFetchType::Inspection;
				if (Frame.Cameras.empty())
					return Report.Factories.front()->Record(Graph,Slot,S,G,T,KReferenceView,
						Inspect,Frame.Vertices.front(),Error);
				for (std::size_t I=0; I<Frame.Cameras.size(); ++I)
				{
					auto Camera = Frame.Cameras[I].View;
					Camera.TextureView = T.View;
					const FSceneViewTiming Timing(Graph,Camera.View);
					if (!Report.Factories[I]->RecordView(Graph,Slot,S,G,T,Camera,Inspect,Frame.Vertices[I],Error))
						return false;
				}
				return true;
			};
		}
		Request.View = Frame.TextureView;
		return Submit(Frame,Request,Reject);
	}

	bool Apply(std::string_view Stage)
	{
		auto Progress = FClock::now();
		while (!Pipeline.Geometry().Settled() || (Report.Pinned && !Pipeline.Textures().Settled()))
		{
			const auto G = Pipeline.Geometry().Stats();
			const auto T = Pipeline.Textures().Stats();
			if (!Issue(Stage,EFetchType::None)) return false;
			const auto NowG = Pipeline.Geometry().Stats();
			const auto NowT = Pipeline.Textures().Stats();
			if (G.Installed!=NowG.Installed || G.Evicted!=NowG.Evicted ||
				T.Installed!=NowT.Installed || T.Evicted!=NowT.Evicted) Progress = FClock::now();
			else if (FClock::now()-Progress>std::chrono::seconds(30)) return Report.Fail("Stream stalled");
		}
		return true;
	}

	bool Demand(U64 Generation,bool Trim=false)
	{
		auto& G = Pipeline.Geometry();
		Report.Closures.clear();
		if (!Trim)
		{
			auto Remaining = std::span(Report.Options.Demands);
			while (!Remaining.empty())
			{
				const auto N = (std::min<std::size_t>)(32,Remaining.size());
				if (!Issue("feedback",EFetchType::None,false,Generation,Remaining.first(N))) return false;
				Remaining = Remaining.subspan(N);
			}
		}
		if (!Drain() || (!Trim && Report.Closures.size()!=Report.Options.Demands.size()))
			return Report.Fail("Incomplete geometry feedback");
		if (Generation==1 && Report.Options.HeldResource!=UINT32_MAX)
			G.Hold(Report.Options.HeldResource,Report.Options.HeldPage);
		if (!G.Select(Generation,Report.Closures,Report.Error,Trim)) return false;
		const auto S = G.Stats();
		Report.Decisions << std::format(
			R"({}{{"producerType":"GPAG","generation":{},"trim":{},"selectedPages":{},)"
			R"("accepted":{},"deferred":{},"minRequiredSlots":{}}})",
			Report.Decisions.view().empty() ? "" : ",",Generation,Trim,
			S.SelectedPages,S.Accepted,S.Deferred,S.MinRequiredSlots);
		return true;
	}

	bool SelectTexture(U64 Generation,bool Trim=false)
	{
		if (!Report.Pinned) return true;
		if (Trim) Report.Requested.clear();
		else if (!Report.FeedbackEpoch) return Report.Fail("No production texture feedback");
		auto& T = Pipeline.Textures();
		if (!T.Select(Generation,Report.Requested,Report.Error,Trim)) return false;
		const auto S = T.Stats();
		Report.Decisions << std::format(
			R"(,{{"producerType":"TEX8","generation":{},"trim":{},"feedbackEpoch":{},"selectedPages":{},)"
			R"("requests":{},"misses":{},"hits":{},"accepted":{},"deferred":{},"requiredSlots":{}}})",
			Generation,Trim,Trim ? 0ull : Report.FeedbackEpoch,S.SelectedPages,S.Requests,S.Misses,
			S.Hits,S.Accepted,S.Deferred,S.RequiredSlots);
		Report.FeedbackEpoch = 0;
		return true;
	}
};

template<class TStream>
std::string Stats(const TStream& Stream)
{
	const auto S = Stream.Stats();
	const auto IO = Stream.IO();
	return std::format(
		R"({{"readRanges":{},"readBytes":{},"decodedBytes":{},"readFailures":{},"peakRequests":{},)"
		R"("peakStoredBytes":{},"peakDecodedBytes":{},"peakMapped":{},"peakReserved":{},"mapped":{},)"
		R"("installed":{},"evicted":{},"reused":{},"uploadedBytes":{},"cancelled":{},"stale":{},)"
		R"("readRequests":{},"readDeferred":{},"readCancelled":{},"readDiscarded":{}}})",
		IO.ReadRanges,IO.ReadBytes,IO.DecodedBytes,IO.Failed,IO.PeakRequests,IO.PeakStored,
		IO.PeakDecoded,S.PeakMapped,S.PeakReserved,S.Mapped,S.Installed,S.Evicted,S.Reused,S.UploadedBytes,
		S.Cancelled,S.Stale,IO.Requests,IO.Deferred,IO.Cancelled,IO.Discarded);
}

bool Inspect(IRHI& Rhi,IRenderService& Render,FTaskSystem& Tasks,FReport& Report,
	const std::shared_ptr<const FLoadedRenderScene>& Scene)
{
	FScenePipelineBudget Budget;
	if (!Prepare(*Scene,Rhi,Report,Budget)) return false;
	Report.RingSize = Tasks.FramesInFlight();
	Report.DeviceGeneration = Rhi.GetDeviceGeneration();
	auto* Service = GetService<VF::IGpuScene>();
	auto* World = GetGameWorld();
	if (!Service || !World) return Report.Fail("Vertex scene service missing");
	const auto* Original = World->GetRegistry();
	FRenderScenePipeline Pipeline(Rhi,Render,Tasks);
	if (!Pipeline.Open(Scene,Budget,Report.Error,Report.Extra)) return false;
	const auto& O = Report.Options;
	bool Ready = Bind(*Scene,Pipeline.World(),Budget.InstanceSlots,Report);
	if (O.RasterDepth)
	{
		const auto C = GetRHIRasterCapabilities(&Rhi);
		const auto& Device = Rhi.GetCapabilities();
		Report.Registry << std::format(
			R"("rasterDepth":{{"maxPixels":{},"maskSamples":{},"sampleWords":{},"vertexStoresAndAtomics":{},)"
			R"("fragmentStoresAndAtomics":{},"singleSampleNoAttachments":{},"subPixelPrecisionBits":{},)"
			R"("maxRasterWidth":{},"maxRasterHeight":{},"bufferInt64Atomics":{},"imageInt64Atomics":{},)"
			R"("occlusion":{},"rasterType":{}}},)",
			O.Pixels(),O.MaskSamples,VF::KDepthSampleWords,C.bVertexPipelineStoresAndAtomics,C.bFragmentStoresAndAtomics,
			C.bSingleSampleNoAttachments,C.SubPixelPrecisionBits,C.MaxRasterWidth,C.MaxRasterHeight,
			Device.bShaderBufferInt64Atomics,Device.bShaderImageInt64Atomics,O.Occlusion,static_cast<U32>(O.RasterType));
	}
	if (Ready && O.StreamViews)
	{
		// Named-field construction: the quality preset appends fields after `TemporalAAType`, so a
		// positional aggregate initialiser would silently leave `TemporalAAType`, `RenderScale` and the
		// post-process override at their defaults.
		FSceneViewBudget Views;
		Views.MaxViews = O.Sweep.PerFrame;
		Views.Clusters = O.Capacity;
		Views.Limits = O.Sweep.Limits;
		Views.Trim = O.Trim;
		Views.AllowInspection = true;
		Views.MaxPixels = O.Pixels();
		Views.MaskSamples = O.MaskSamples;
		Views.Occlusion = O.Occlusion;
		Views.LightSlots = O.LightSlots;
		Views.LightsPerTile = O.LightsPerTile;
		Views.RasterType = O.RasterType;
		Views.SurfaceResolve = O.SurfaceResolve;
		Views.SurfaceSamples = O.SurfaceSamples;
		Views.DirectLighting = O.DirectLighting;
		Views.ShadowVisibility = O.ShadowVisibility;
		Views.IndirectLighting = O.IndirectLighting;
		Views.Vsm = O.Vsm;
		Views.TemporalAA = O.Taa;
		Views.ExposureScale = O.TaaExposureScale;
		Views.TaaJitterPhases = O.TaaPhases;
		Views.PbrMaterial.Enabled = O.PbrMaterial;
		Views.PbrMaterial.EnergyConservation = !O.PbrNoEnergyConservation;
		if (O.QualityPreset == EQualityPresetType::Aaa)
		{
			// The one-click AAA linkage: sky/aerial perspective + froxel fog + GTAO + contact shadows
			// + low-resolution TSR (19 phases at 67%) + the complete AAA post-process override.
			ApplyQualityPresetToSceneBudget(O.QualityPreset, O.TsrRenderScale, Views);
		}
		// The AAA preset resets EnergyConservation to true, so the explicit diagnostic opt-out must
		// be re-applied after it; the default path keeps the value assigned above.
		if (O.PbrNoEnergyConservation) Views.PbrMaterial.EnergyConservation = false;
		Ready = Pipeline.EnableViews(Views,
			Report.Error,
			[&](const auto& Frame,U64 Completed,const auto& D){ Report.Decision(Frame,Completed,D); });
	}
	if (Ready && O.SurfaceResolve)
		Report.Registry << std::format(
			R"("surfaceResolve":{{"version":{},"headerWords":{},"pixelWords":{},"sampleWords":{},)"
			R"("scratchWords":{},"batchPixels":{},"firstPixel":{},"sampleLimit":{}}},)",
			VF::KSurfaceVersion,VF::KSurfaceHeaderWords,VF::KSurfacePixelWords,VF::KSurfaceSampleWords,
			VF::KSurfaceScratchWords,VF::KSurfaceBatchPixels,O.SurfaceFirst,O.SurfaceSamples);
	if (Ready && O.DirectLighting)
		Report.Registry << std::format(
			R"("directLight":{{"version":{},"headerWords":{},"termWords":{},"pixelWords":{}}},)",
			VF::KDirectVersion,VF::KDirectHeaderWords,VF::KDirectTermWords,VF::KDirectPixelWords);
	if (Ready && O.ShadowVisibility)
		Report.Registry << std::format(
			R"("shadow":{{"headerWords":{},"witnessWords":{},"maxWitnesses":{},"lightWords":{},)"
			R"("pixelWords":{},"termWords":{},"resultWords":{}}},)",
			VF::KShadowHeaderWords,VF::KShadowWitnessWords,VF::KShadowMaxWitnesses,VF::KShadowLightWords,
			VF::KShadowPixelWords,VF::KDirectTermWords,VF::KDirectPixelWords);
	if (Ready && O.Vsm.Pages)
		Report.Registry << std::format(
			R"("vsm":{{"version":{},"staticCache":{},"pages":{},"clusters":{},"resolutionLodBias":{},"normalBias":{},"filterType":{},"pageSize":{},"levels":{},)"
			R"("levelWords":{},"tableBase":{},"tableEnd":{},"metaBytes":{},"depthBytes":{},"captureBytes":{},)"
			R"("smrtRayCount":{},"smrtSamplesPerRay":{},"smrtRayLengthScale":{},"smrtExtrapolateMaxSlope":{},)"
			R"("smrtTexelDitherScale":{},"smrtSourceAngleDegrees":{}}},)",
			VF::KVsmVersion,O.Vsm.StaticCache,O.Vsm.Pages,O.Vsm.Clusters,O.Vsm.ResolutionLodBias,O.Vsm.NormalBias,
			static_cast<U32>(O.Vsm.FilterType),VF::KVsmPageSize,VF::KVsmLevels,
			VF::KVsmLevelWords,VF::KVsmTableBase,VF::KVsmTableEnd,
			4*O.Vsm.MetaWords(),4*O.Vsm.DepthWords(),O.Vsm.CaptureBytes(true),
			O.Vsm.SmrtRayCount,O.Vsm.SmrtSamplesPerRay,O.Vsm.SmrtRayLengthScale,
			O.Vsm.SmrtExtrapolateMaxSlope,O.Vsm.SmrtTexelDitherScale,O.Vsm.SmrtSourceAngleDegrees);
	if (Ready && O.IndirectLighting) DescribeIndirect(Report.Registry,Pipeline.DefaultSky());
	if (Ready && O.LightGrid)
		DescribeLights(Report.Registry,Pipeline.Lights(),O.LightSlots,O.LightsPerTile);
	for (U32 I=0; Ready && !O.StreamViews && I<O.Sweep.PerFrame; ++I)
	{
		auto& Device = Report.Factories.emplace_back(Service->CreateVertexFactory());
		Ready = Device && (O.Sweep.Enabled ?
			Device->InitializeView(O.Capacity,true,O.Sweep.Limits,Report.Error) :
			Device->Initialize(O.Capacity,true,Report.Error));
	}
	FExercise Check(Rhi,Render,Pipeline,Report);
	if (Ready && O.Taa && !O.TaaDump.empty())
	{
		FRHIBufferDesc Desc;
		Desc.SizeBytes = U64(O.Sweep.Width)*O.Sweep.Height*8ull;
		Desc.Usage = ERHIBufferUsage::TransferDst;
		Desc.Memory = ERHIMemoryUsage::GpuToCpu;
		Desc.DebugName = "Inspection.TaaReadback";
		Report.TaaReadBuffer = Rhi.CreateBuffer(Desc);
		if (!Report.TaaReadBuffer.IsValid()) Ready = Report.Fail("TAA readback buffer creation failed");
	}
	if (Ready && O.Taa && !O.TaaLdrDump.empty())
	{
		FRHIBufferDesc Desc;
		Desc.SizeBytes = U64(O.Sweep.Width)*O.Sweep.Height*4ull;
		Desc.Usage = ERHIBufferUsage::TransferDst;
		Desc.Memory = ERHIMemoryUsage::GpuToCpu;
		Desc.DebugName = "Inspection.TaaLdrReadback";
		Report.TaaLdrReadBuffer = Rhi.CreateBuffer(Desc);
		if (!Report.TaaLdrReadBuffer.IsValid())
			Ready = Report.Fail("TAA LDR readback buffer creation failed");
	}
	bool OK = Ready && Check.Run();
	if (!OK) Rhi.WaitIdle();
	if (OK && O.Taa && !O.TaaDump.empty()) OK = Report.WriteTaaDump(Rhi);
	if (OK && O.Taa && !O.TaaLdrDump.empty()) OK = Report.WriteTaaLdrDump(Rhi);
	if (Report.TaaReadBuffer.IsValid())
	{
		Rhi.DestroyBuffer(Report.TaaReadBuffer);
		Report.TaaReadBuffer = {};
	}
	if (Report.TaaLdrReadBuffer.IsValid())
	{
		Rhi.DestroyBuffer(Report.TaaLdrReadBuffer);
		Report.TaaLdrReadBuffer = {};
	}
	bool Closed = true;
	for (const auto& Device : Report.Factories)
		if (Device && !Device->Close()) Closed = false;
	Report.Factories.clear();
	if (!Pipeline.Close() || !Closed || World->GetRegistry()!=Original) return Report.Fail("Vertex scene teardown failed");
	Report.Details = std::format(
		R"("vertexVersion":{},"taskWords":{},"productWords":{},"boundsWords":{},"faceHeaderWords":{},)"
		R"("cornerWords":{},"faceWords":{},"clusterCapacity":{},"dumpBytes":{},"poolPages":{},"texturePages":{},)"
		R"("ioWorkers":{},"ioPages":{},"batchPages":{},"geometryStream":{},"textureStream":{},"decisions":[{}],)",
		VF::KVertexVersion,VF::KVertexTaskWords,O.ProductWords(),VF::KVertexBoundsWords,
		VF::KVertexFaceHeaderWords,VF::KVertexCornerWords,VF::KVertexFaceWords,O.Capacity,OK ? Report.DumpBytes : 0,
		O.Pool,O.TexturePages,O.Workers,O.IoPages,O.Batch,Stats(Pipeline.Geometry()),Stats(Pipeline.Textures()),
		Report.Decisions.view());
	Report.Details += O.PoolDetails();
	if (O.Sweep.Enabled)
		Report.Details += std::format(
			R"("peakViewHighWater":{},"peakViewWorkBytes":{},"peakViewBatchWorkBytes":{},)"
			R"("peakViewAttempts":{},"peakViewClusters":{},)",
			Report.PeakViewHighWater,Report.PeakViewBatchBytes?O.Sweep.WorkBytes(Report.PeakViewHighWater):0,
			Report.PeakViewBatchBytes,Report.PeakViewAttempts,Report.PeakViewClusters);
	if (O.StreamViews)
	{
		const auto& Flow = Pipeline.ViewStreaming();
		const auto F = Flow.Stats();
		Report.Details += std::format(
			R"("viewStream":{{"version":1,"trim":{},"switchAfter":{},"feedbackPages":{},"idle":{},)"
			R"("latest":{},"selected":{},"coalesced":{},"stale":{},"rejected":{},)"
			R"("decisions":{},"batches":{},"peakCachedPages":{}}},)",
			O.Trim,O.SwitchAfter,O.FeedbackLimit,Flow.Idle(),F.Latest,F.Selected,F.Coalesced,F.Stale,
			F.Rejected,F.Decisions,F.Batches,F.PeakCachedPages);
	}
	if (O.Taa)
	{
		Report.Details += std::format(
			R"("taa":{{"frames":{},"phases":{},"exposureScale":{},"captureView":{},"captureWidth":{},)"
			R"("captureHeight":{},"captured":{})",
			O.TaaFrames,O.TaaPhases,O.TaaExposureScale,Report.TaaCapturedView,Report.TaaCapturedWidth,
			Report.TaaCapturedHeight,Report.TaaCaptured);
		if (O.QualityPreset == EQualityPresetType::Aaa)
		{
			const FPostProcessExtent Internal = PostProcessTsrInternalExtent(O.Sweep.Width,O.Sweep.Height,
				O.TsrRenderScale);
			Report.Details += std::format(
				R"(,"qualityPreset":"aaa","renderScale":{},"internalWidth":{},"internalHeight":{},"ldrCaptured":{})",
				O.TsrRenderScale,Internal.Width,Internal.Height,Report.TaaLdrCaptured);
		}
		Report.Details += "},";
	}
	return (OK && Report.Frames && (O.StreamViews || (Report.Rejected==(O.StreamOnly ? 1u : 2u) &&
		(O.StreamOnly || Report.TotalReused))) && !Pipeline.Geometry().IO().Failed &&
		!Pipeline.Textures().IO().Failed && Report.Submissions.good() && Report.Timings.good() &&
		Report.Decisions.good() && Report.Registry.good()) || Report.Fail("Vertex exercise incomplete");
}
} // namespace

int RunVertexFactoryInspection(int Argc,char** Argv,const FCommandLine& Line,
	const std::filesystem::path& ProgramDirectory)
{
	FContentHash256 Revision;
	FReport Report;
	if (!Report.Options.Parse(Argc,Argv,Line,Revision))
		return Fail(Line.Has("inspect-view-culling") ? "InvalidViewCullingArguments" : "InvalidVertexFactoryArguments");
	if (Report.Options.StreamViews) Report.Stream.emplace(std::cout);
	return Published::RunSceneInspection(Argc,Argv,Line,ProgramDirectory,Revision,Report,Inspect);
}
} // namespace Maho::Inspection
