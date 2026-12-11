/// @file
/// @brief Anonymous project-side `StandardAssets.dll`: the `IStandardAssetCodecService` implementation
///        (PNG / JPG / TGA / BMP / GIF / PSD / HDR decode, PNG encode, Wavefront `.obj` both ways).
///
/// Layering:
///   - This plugin is the FORMAT half of the asset chain. `Asset.dll` is pure mechanism (bytes in, a
///     caller-supplied codec, an owned payload out); every concrete image / mesh byte format lives
///     HERE, and the standard asset TYPES (`FTexture2DAsset`, `FStaticMeshAsset`, `FMaterialAsset`,
///     `FPrefabAsset` in `<StandardAssets/StandardAssets.h>`, plus the P0 skeletal trio
///     `FSkeletonAsset` / `FSkeletalMeshAsset` / `FAnimSequenceAsset` in
///     `<StandardAssets/SkeletalAssets.h>`) are header-only values.
///   - `stb_image.h` / `stb_image_write.h` are compiled into exactly TWO translation units of this
///     DLL (`Private/ImageDecoder.cpp` for the implementation, `Private/ImageDecoder.h` stays a
///     third-party-free declaration). No other target has that include path, so no other plugin can
///     even accidentally see `<stb_image.h>`.
///   - The service is reached through `GetStandardAssetCodecs()` (a `GetService<T>()` lookup), so a
///     consumer imports NO `.lib` of this plugin: `dumpbin /DEPENDENTS StandardAssets.dll` is
///     `MahoCore.dll + CRT + KERNEL32.dll` only.
///   - `Asset` / `Log` are declared module dependencies: the codecs are meaningless without the asset
///     service that drives them, and a failed decode is logged through the shared log.
///   - **The Hub registration (Step 4.4).** `Startup` publishes the seven standard types into
///     `IAssetService`'s runtime codec registry and `Shutdown` withdraws them in reverse order. That is
///     what makes a `.masset` loadable by TYPE NAME (the only thing a dependency-closure request has),
///     and the reverse order is what keeps the hosted closures from outliving this DLL's code. The three
///     skeletal value types (`FSkeletonAsset`, `FSkeletalMeshAsset`, `FAnimSequenceAsset`, P0 Wave A)
///     join the original four so that a streaming request can pull a skinned character by guid only.

#include <Asset/IAsset.h>

#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Reflect/IReflect.h>
#include <StandardAssets/SkeletalAssets.h>
#include <StandardAssets/StandardAssets.h>

#include "ImageDecoder.h"
#include "ObjLoader.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace Maho
{

/// @brief The anonymous `StandardAssets` module: `IModule` + `IStandardAssetCodecService`.
class FStandardAssetsModule final : public IModule, public IStandardAssetCodecService
{
public:
	// ── IModule ────────────────────────────────────────────────────────────────────────────

	bool Startup(FModuleContext& ModuleContext) override
	{
		if (!ModuleContext.Services.Register<IStandardAssetCodecService>(
				static_cast<IStandardAssetCodecService*>(this)))
		{
			MAHO_LOG_ERROR("StandardAssets", "IStandardAssetCodecService registration failed");
			return false;
		}

		// ── The Hub registration (Step 4.4) ─────────────────────────────────────────────────
		//
		// Until this call the asset service could only load a `.masset` through a call site that NAMED
		// the C++ type (`ImportByGuidAsync<T>`). A streaming request only has a guid and the header's
		// type NAME, so the seven standard types are published into the runtime codec registry here --
		// that single act is what lets `IAssetService::RequestLoadAsync` pull a whole
		// prefab -> mesh -> material -> texture (or skeleton -> skinned mesh -> clip) closure without
		// knowing a single concrete type.
		//
		// The lambdas are built INSIDE this module (that is the whole point of the extension point), so
		// `Shutdown` must unregister them before this DLL unloads: a leftover registration would be a
		// callable whose code lives in an unmapped image, not a leak.
		RegisteredTypeCount = 0;
		if (IAssetService* Asset = GetAssetService())
		{
			RegisteredTypeCount += Asset->RegisterAssetType<FTexture2DAsset>() ? 1u : 0u;
			RegisteredTypeCount += Asset->RegisterAssetType<FStaticMeshAsset>() ? 1u : 0u;
			RegisteredTypeCount += Asset->RegisterAssetType<FLegacyMaterialAsset>() ? 1u : 0u;
			RegisteredTypeCount += Asset->RegisterAssetType<FPrefabAsset>() ? 1u : 0u;
			// P0 character pipeline: the three skeletal value types (Wave A). They are registered after
			// the container types so `Shutdown` can withdraw them first, in strict reverse order.
			RegisteredTypeCount += Asset->RegisterAssetType<FSkeletonAsset>() ? 1u : 0u;
			RegisteredTypeCount += Asset->RegisterAssetType<FSkeletalMeshAsset>() ? 1u : 0u;
			RegisteredTypeCount += Asset->RegisterAssetType<FAnimSequenceAsset>() ? 1u : 0u;
		}

		// ── B2: the reflection metadata (an OPTIONAL plugin, probed at run time) ──────────
		//
		// `GetReflectRegistry()` answers `nullptr` when `Reflect.dll` is not installed, and this plugin
		// never declares it as a module dependency: the standard assets still install and run in a
		// process that has no reflection at all (the pure-CLI asset tests do exactly that). The
		// descriptors are built HERE because `FPrefabAsset::Nodes` needs `ArrayOps` function pointers
		// whose code lives in this DLL -- which is also why `Shutdown` withdraws them first.
		RegisteredReflectTypeCount = RegisterReflectTypes();

		MAHO_LOG_INFO("StandardAssets",
			"standard codecs ready (stb_image: png/jpg/tga/bmp/gif/psd/hdr, stb_image_write: png, "
			"wavefront obj, skeletal: skeleton/skinned mesh/anim sequence); {} of 7 types registered "
			"with the asset hub, {} of 3 with the reflection registry",
			RegisteredTypeCount, RegisteredReflectTypeCount);
		return true;
	}

	void Shutdown(FModuleContext& ModuleContext) override
	{
		// Reverse order, reflection entries FIRST: their `ArrayOps` pointers reach back into this
		// module's code, so they must be gone while this DLL is still fully mapped.
		UnregisterReflectTypes();
		RegisteredReflectTypeCount = 0;

		// Reverse registration order, and BEFORE the codec service below: a registered closure reaches
		// `GetStandardAssetCodecs()`, so it must be gone while this module is still fully alive.
		if (IAssetService* Asset = GetAssetService())
		{
			// The three skeletal types registered last are withdrawn first (strict reverse order).
			(void)Asset->UnregisterAssetType(TAssetCodec<FAnimSequenceAsset>::KTypeName);
			(void)Asset->UnregisterAssetType(TAssetCodec<FSkeletalMeshAsset>::KTypeName);
			(void)Asset->UnregisterAssetType(TAssetCodec<FSkeletonAsset>::KTypeName);
			(void)Asset->UnregisterAssetType(TAssetCodec<FPrefabAsset>::KTypeName);
			(void)Asset->UnregisterAssetType(TAssetCodec<FLegacyMaterialAsset>::KTypeName);
			(void)Asset->UnregisterAssetType(TAssetCodec<FStaticMeshAsset>::KTypeName);
			(void)Asset->UnregisterAssetType(TAssetCodec<FTexture2DAsset>::KTypeName);
		}
		RegisteredTypeCount = 0;

		ModuleContext.Services.Unregister<IStandardAssetCodecService>(
			static_cast<IStandardAssetCodecService*>(this));
		MAHO_LOG_INFO("StandardAssets", "standard codecs shut down (hub registrations withdrawn)");
	}

	// ── IStandardAssetCodecService ──────────────────────────────────────────────────────────

	bool DecodeImageBytes(std::span<const std::byte> Bytes, std::uint32_t& OutWidth,
		std::uint32_t& OutHeight, std::vector<std::byte>& OutRgba8) const override
	{
		OutWidth  = 0;
		OutHeight = 0;
		OutRgba8.clear();

		Maho::Asset::FDecodedImage Image;
		if (!Maho::Asset::DecodeImageBytes(Bytes, Image))
		{
			return false;
		}
		OutWidth  = Image.Width;
		OutHeight = Image.Height;
		OutRgba8  = std::move(Image.Pixels);
		return true;
	}

	bool EncodePngBytes(std::uint32_t Width, std::uint32_t Height,
		std::span<const std::byte> Rgba8, std::vector<std::byte>& OutPng) const override
	{
		return Maho::Asset::EncodePngBytes(Width, Height, Rgba8, OutPng);
	}

	bool DecodeObjBytes(std::span<const std::byte> Bytes,
		std::vector<float>& OutInterleavedPosNormUv, std::vector<std::uint32_t>& OutIndices) const override
	{
		return Maho::Asset::DecodeObjBytes(Bytes, OutInterleavedPosNormUv, OutIndices);
	}

	bool EncodeObjBytes(std::span<const float> InterleavedPosNormUv,
		std::span<const std::uint32_t> Indices, std::vector<std::byte>& OutObj) const override
	{
		return Maho::Asset::EncodeObjMesh(InterleavedPosNormUv, Indices, OutObj);
	}

private:
	/// @brief Publishes this module's three reflected types into the OPTIONAL reflection table (B2).
	///
	/// The field tables are declared here, inside the module that owns the types, so the
	/// `FPrefabAsset::Nodes` array operations are function pointers into THIS image (which is exactly
	/// why they must be withdrawn before the image is unmapped). Registered in dependency order:
	/// `FPrefabNode` first, because `FPrefabAsset` refers to it as its array's element type.
	/// @return How many types were registered (0 when `Reflect.dll` is not installed).
	std::size_t RegisterReflectTypes()
	{
		IReflectRegistry* Reflect = GetReflectRegistry();
		if (Reflect == nullptr)
		{
			return 0;
		}

		std::size_t Registered = 0;

		const bool bNode = TReflectTypeBuilder<FPrefabNode>("FPrefabNode", 1)
							   .Field("Name", &FPrefabNode::Name)
							   .Field("ParentIndex", &FPrefabNode::ParentIndex)
							   .FieldVec3("LocalPosition", &FPrefabNode::LocalPosition)
							   .FieldVec3("LocalRotationEuler", &FPrefabNode::LocalRotationEuler)
							   .FieldVec3("LocalScale", &FPrefabNode::LocalScale)
							   .FieldGuid("MeshGuid", &FPrefabNode::MeshGuid)
							   .FieldGuid("MaterialGuid", &FPrefabNode::MaterialGuid)
							   .Register(*Reflect);
		Registered += bNode ? 1u : 0u;

		const bool bPrefab = TReflectTypeBuilder<FPrefabAsset>("FPrefabAsset", 1)
								 .Field("Name", &FPrefabAsset::Name)
								 .FieldArray("Nodes", &FPrefabAsset::Nodes)
								 .Register(*Reflect);
		Registered += bPrefab ? 1u : 0u;

		const bool bMaterial =
			TReflectTypeBuilder<FLegacyMaterialAsset>("FMaterialAsset", 1)
				.Field("Name", &FLegacyMaterialAsset::Name)
				.FieldVec4("BaseColor", &FLegacyMaterialAsset::BaseColor)
				.FieldVec3("EmissiveColor", &FLegacyMaterialAsset::EmissiveColor)
				.Field("Metallic", &FLegacyMaterialAsset::Metallic,
					{ .MinValue = 0.0f, .MaxValue = 1.0f, .DragSpeed = 0.01f, .bHasRange = true })
				.Field("Roughness", &FLegacyMaterialAsset::Roughness,
					{ .MinValue = 0.0f, .MaxValue = 1.0f, .DragSpeed = 0.01f, .bHasRange = true })
				.Field("bDoubleSided", &FLegacyMaterialAsset::bDoubleSided)
				.Field("bAlphaBlend", &FLegacyMaterialAsset::bAlphaBlend)
				.FieldGuid("AlbedoTextureGuid", &FLegacyMaterialAsset::AlbedoTextureGuid)
				.FieldGuid("NormalTextureGuid", &FLegacyMaterialAsset::NormalTextureGuid)
				.FieldGuid("OrmTextureGuid", &FLegacyMaterialAsset::OrmTextureGuid)
				.Register(*Reflect);
		Registered += bMaterial ? 1u : 0u;

		return Registered;
	}

	/// @brief Withdraws the three reflection entries in REVERSE registration order.
	void UnregisterReflectTypes()
	{
		IReflectRegistry* Reflect = GetReflectRegistry();
		if (Reflect == nullptr)
		{
			return;
		}
		(void)Reflect->UnregisterType(TypeToken<FLegacyMaterialAsset>());
		(void)Reflect->UnregisterType(TypeToken<FPrefabAsset>());
		(void)Reflect->UnregisterType(TypeToken<FPrefabNode>());
	}

	/// @brief How many of the seven standard types THIS module registered with the asset hub.
	std::size_t RegisteredTypeCount = 0;

	/// @brief How many of the three standard types it registered with the reflection table (B2).
	std::size_t RegisteredReflectTypeCount = 0;
};

} // namespace Maho

static constexpr const char* KStandardAssetsDependencies[] = { "Asset", "Log", nullptr };

MAHO_IMPLEMENT_MODULE(::Maho::FStandardAssetsModule, "StandardAssets", KStandardAssetsDependencies)