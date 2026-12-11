// Maho VirtualTexture: standard SVT/RVT sampling (from <VirtualTexture/IVirtualTexture.h>)
// Requires upstream: layout(set = 0, binding = 4) uniform usampler2D uPageTable;
//                    layout(set = 0, binding = 5) uniform sampler2D  uPhysicalAtlas;
const int KVTPageSizeGLSL         = 128;
const int KVTPageBorderGLSL       = 4;
const int KVTPhysicalTileSizeGLSL = 136;

// The `VTFeedbackRing` SSBO is GENERATED from `Private/Shaders/Blocks/VTFeedbackRing.block`: the marker
// line below sits at the EXACT position the hand-written declaration used to occupy, and
// `SpliceVTSampleBlocks` (`VirtualTexture/IVirtualTexture.h`) replaces it when a consumer assembles this
// snippet -- appending the snippet raw would ship a comment where the ring is required. The block is ONE
// runtime-sized `uint` array with a 0-byte fixed header: `uFeedback[0]` is the `atomicAdd` request
// counter and `uFeedback[1 .. 1 + Capacity)` the packed page / mip / vt / generation requests. Binding 12
// is Set 0 storage slot 0 (`KStorageBufferBindingBase`), which is what the streaming probe binds.
//@MAHO_UBO_BLOCK@

// ── Feedback decimation (VT-01) ───────────────────────────────────────────────────────────
// Ported from UE 5.6: Engine/Shaders/Private/VirtualTextureCommon.ush:61-78
// (`FinalizeVirtualTextureFeedback`: `PixelTilePos = SvPosition.xy & Mask`,
//  `PixelTileIndex = (TilePos.y << Shift) + TilePos.x`, write only when `TileIndex == JitterOffset`)
// and Engine/Source/Runtime/Renderer/Private/VT/VirtualTextureFeedbackResource.cpp:1112-1126
// (`SampleVirtualTextureFeedbackSequence`: ReverseBits + ReverseMortonCode2 over the frame index).
const uint KVTFeedbackTileLog2GLSL = 4u;                    // 16 x 16 samples  ==  1/256
const uint KVTFeedbackTileMaskGLSL = (1u << KVTFeedbackTileLog2GLSL) - 1u;

struct FVTAddress
{
	uint PhysTileX;
	uint PhysTileY;
	uint ResidentMip;
	uint bValid;
};

// bits 0..11 = PhysTileX, 12..23 = PhysTileY, 24..30 = ResidentMip, 31 = Valid.
FVTAddress VTDecodePageEntry(uint Entry)
{
	FVTAddress Address;
	Address.PhysTileX   = Entry & 0xFFFu;
	Address.PhysTileY   = (Entry >> 12u) & 0xFFFu;
	Address.ResidentMip = (Entry >> 24u) & 0x7Fu;
	Address.bValid      = (Entry >> 31u) & 1u;
	return Address;
}

// bits 0..9 = PageX, 10..19 = PageY, 20..23 = MipLevel, 24..31 = VtToken.
// `VtToken` is `IVirtualTextureService::GetFeedbackToken(Vt)` (3-bit slot + 5-bit generation) for a modern
// consumer, or a raw 8-bit `VtId` for a legacy one (generation 0 == "unversioned", which the CPU resolves
// the old way). See the bit-budget `static_assert`s in IVirtualTexture.h.
uint VTPackPageRequest(uint VtToken, uint PageX, uint PageY, uint MipLevel)
{
	return (PageX & 0x3FFu) | ((PageY & 0x3FFu) << 10u) | ((MipLevel & 0xFu) << 20u)
		| ((VtToken & 0xFFu) << 24u);
}

// Is this the one sample of its 16x16 tile that writes this frame? `Offset` comes from
// `VTComputeFeedbackJitterOffset(Frame)`, so N^2 frames sample an N x N tile exactly once.
bool VTFeedbackSelected(vec2 SamplePosition, uint Offset)
{
	const uint TileX = uint(ivec2(SamplePosition).x) & KVTFeedbackTileMaskGLSL;
	const uint TileY = uint(ivec2(SamplePosition).y) & KVTFeedbackTileMaskGLSL;
	return (((TileY << KVTFeedbackTileLog2GLSL) + TileX) == (Offset & 255u));
}

// The same selection in virtual-texel space, for a kernel that has no pixel position (a compute streamer
// that walks the page table directly). At the 1:1 shading rate a correct mip request implies, this is
// byte-for-byte the screen-space rule above.
bool VTFeedbackSelectedVirtual(vec2 VirtualTexel, uint Offset)
{
	return VTFeedbackSelected(VirtualTexel, Offset);
}

// JitterMode: 0 = exact (no decimation), 1 = decimate on an explicit sample position, 2 = decimate in
// virtual-texel space.
//
// `VirtualUVdx` / `VirtualUVdy` are the VIRTUAL-UV screen derivatives (fragment: `dFdx`/`dFdy`); they are
// scaled into the RESIDENT page's texel space below and drive the anisotropic tap ladder (W0.4). A caller
// that passes zero derivatives gets exactly ONE tap on the footprint centre, i.e. the single bilinear fetch
// this entry point has always done -- so every pre-W0.4 caller keeps its bytes.
vec4 VTSampleVirtualTextureInternal(vec2 VirtualUV, uint RequestedMip, uint VtToken, uint RequestCapacity,
	uint JitterMode, uint JitterOffset, vec2 SamplePosition, vec2 VirtualUVdx, vec2 VirtualUVdy,
	uint MaxAnisoTaps)
{
	const ivec2 TableSize0 = textureSize(uPageTable, 0);
	const vec2  VirtualSize = vec2(TableSize0) * float(KVTPageSizeGLSL);

	// The page table's own mip chain length is the authoritative coarse-mip count: no caller can ask for
	// a level the texture does not have, and a 1-page texture simply clamps to mip 0.
	const uint MaxMip = uint(max(textureQueryLevels(uPageTable) - 1, 1));
	const uint Mip    = min(RequestedMip, MaxMip);

	const ivec2 TableSize = textureSize(uPageTable, int(Mip));
	const vec2  MipTexels = VirtualSize / exp2(float(Mip));
	const ivec2 PageCoord = clamp(ivec2(floor(VirtualUV * MipTexels / float(KVTPageSizeGLSL))),
		ivec2(0), max(TableSize - ivec2(1), ivec2(0)));

	const FVTAddress Address = VTDecodePageEntry(texelFetch(uPageTable, PageCoord, int(Mip)).r);
	if (Address.bValid == 0u)
	{
		// Only reachable before the first upload of a brand-new texture (the root page arrives in the
		// very first frame): a neutral white is strictly better than a black hole while that happens.
		return vec4(1.0);
	}

	// Re-derive the position inside the RESIDENT mip's texel space: when the entry fell back to a
	// coarser ancestor this is what turns "missing page" into "a blurry but correct sample".
	const vec2  ResidentTexels = VirtualSize / exp2(float(Address.ResidentMip));
	const vec2  ResidentPos    = VirtualUV * ResidentTexels;
	const ivec2 ResidentPage   = clamp(ivec2(floor(ResidentPos / float(KVTPageSizeGLSL))), ivec2(0),
		max(textureSize(uPageTable, int(Address.ResidentMip)) - ivec2(1), ivec2(0)));
	const vec2  LocalTexel     = ResidentPos - vec2(ResidentPage * KVTPageSizeGLSL);

	// The tile's inner 128x128 starts KVTPageBorder texels into the 136x136 slot.
	const vec2 TileOrigin = vec2(float(Address.PhysTileX), float(Address.PhysTileY))
		* float(KVTPhysicalTileSizeGLSL);
	const vec2 AtlasSize = vec2(textureSize(uPhysicalAtlas, 0));
	// W0.4: the anisotropic ladder. The derivatives arrive in VIRTUAL UV space, so they are scaled by the
	// RESIDENT page's texel count -- that is the space `LocalTexel` lives in, and it is the space the clamp
	// below has to stay inside. `TapCount == 1` reproduces the old single bilinear fetch EXACTLY (no clamp
	// either: the legacy path is bit-identical, which is what keeps every pre-W0.4 regression green).
	const vec2 DdxTexels = VirtualUVdx * ResidentTexels;
	const vec2 DdyTexels = VirtualUVdy * ResidentTexels;
	const uint TapCount = VTAnisoTapCount(DdxTexels, DdyTexels, MaxAnisoTaps);
	const vec2 MajorDelta = (length(DdxTexels) >= length(DdyTexels)) ? DdxTexels : DdyTexels;
	const float PageSizeTexels = float(KVTPageSizeGLSL);
	vec4 Color = vec4(0.0);
	for (uint Tap = 0u; Tap < KVTMaxAnisoTapsGLSL; ++Tap)
	{
		if (Tap >= TapCount)
		{
			break;
		}
		const vec2 TapLocal = (TapCount > 1u)
			? VTAnisoTapTexel(LocalTexel, MajorDelta, Tap, TapCount, PageSizeTexels)
			: LocalTexel;
		const vec2 TapTexel = TileOrigin + vec2(float(KVTPageBorderGLSL)) + TapLocal;
		Color += texture(uPhysicalAtlas, (TapTexel + vec2(0.5)) / AtlasSize);
	}
	Color /= float(TapCount);

	// GPU feedback: the shader wanted `Mip` and got something coarser, so ask for the real page -- but
	// only one sample per 16x16 feedback tile does so (VT-01), which is what keeps the single global
	// counter out of the profile.
	if (Address.ResidentMip > Mip)
	{
		bool bSelected = true;
		if (JitterMode == 1u)
		{
			bSelected = VTFeedbackSelected(SamplePosition, JitterOffset);
		}
		else if (JitterMode == 2u)
		{
			bSelected = VTFeedbackSelectedVirtual(VirtualUV * MipTexels, JitterOffset);
		}
		else if (JitterMode == 3u)
		{
			// VT-06: SAMPLE WITHOUT REQUESTING. The manual two-mip trilinear fetches both levels of the
			// pair every pixel; the request must come from exactly ONE of them (chosen by frame parity,
			// UE `VirtualTextureCommon.ush:356-362`), or the ring sees twice the traffic for no reason.
			bSelected = false;
		}
		if (bSelected)
		{
			const uint Slot = atomicAdd(uFeedback[0], 1u);
			if (Slot < RequestCapacity)
			{
				uFeedback[1u + Slot] =
					VTPackPageRequest(VtToken, uint(PageCoord.x), uint(PageCoord.y), Mip);
			}
		}
	}
	return Color;
}

// RECOMMENDED: 1/256 decimation on an explicit sample position (fragment: gl_FragCoord.xy, compute:
// vec2(gl_GlobalInvocationID.xy)) with the per-frame `VTComputeFeedbackJitterOffset(Frame)`.
vec4 VTSampleVirtualTextureJittered(vec2 VirtualUV, uint RequestedMip, uint VtToken, uint RequestCapacity,
	vec2 SamplePosition, uint JitterOffset)
{
	return VTSampleVirtualTextureInternal(VirtualUV, RequestedMip, VtToken, RequestCapacity, 1u,
		JitterOffset, SamplePosition, vec2(0.0), vec2(0.0), 1u);
}

// 1/256 decimation for a kernel that has no pixel position: the tile is taken in the requested mip's
// virtual-texel space (see the doc block above for why that is the same rule at a 1:1 shading rate).
vec4 VTSampleVirtualTextureVirtualTile(vec2 VirtualUV, uint RequestedMip, uint VtToken,
	uint RequestCapacity, uint JitterOffset)
{
	return VTSampleVirtualTextureInternal(VirtualUV, RequestedMip, VtToken, RequestCapacity, 2u,
		JitterOffset, vec2(0.0), vec2(0.0), vec2(0.0), 1u);
}

// EXACT (no decimation): one request per missing-page sample. The compatibility / tiny-probe entry -- the
// plugin's own regressions that sample a sparse texel grid depend on it, and so does a single-pixel unit
// test that would otherwise be decimated away. `VtId` may be a raw `FVirtualTextureId::Id` (legacy, 8-bit)
// or a `GetFeedbackToken(Vt)` value; both travel in the same field.
vec4 VTSampleVirtualTexture(vec2 VirtualUV, uint RequestedMip, uint VtId, uint RequestCapacity)
{
	return VTSampleVirtualTextureInternal(VirtualUV, RequestedMip, VtId, RequestCapacity, 0u, 0u,
		vec2(0.0), vec2(0.0), vec2(0.0), 1u);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// W2-4 (VT-06 / VT-07 / VT-09 / VT-11): automatic anisotropic LOD, manual trilinear, address modes,
// multi-layer page tables and the UE unpack helpers. Appended AFTER every original entry point, so a
// consumer that only calls `VTSampleVirtualTextureJittered` is byte-for-byte unaffected.
// ══════════════════════════════════════════════════════════════════════════════════════════════

// ── Address modes ─────────────────────────────────────────────────────────────────────────────
// Ported from UE 5.6: Engine/Shaders/Private/VirtualTextureCommon.ush:103-129.
// `1 - 1/65536`, never `1.0`: `uint(UV * SizeInPages)` at exactly 1.0 addresses one page PAST the table.
const uint VTADDRESSMODE_CLAMPGLSL  = 0u;
const uint VTADDRESSMODE_WRAPGLSL   = 1u;
const uint VTADDRESSMODE_MIRRORGLSL = 2u;

float VTApplyAddressModeMirror(float v)
{
	const float t = fract(v * 0.5) * 2.0;
	return 1.0 - abs(t - 1.0);
}

float VTApplyAddressMode(float v, uint AddressMode)
{
	const float MaxTextureSize = 65536.0;
	if (AddressMode == VTADDRESSMODE_WRAPGLSL)
	{
		return fract(v);
	}
	if (AddressMode == VTADDRESSMODE_MIRRORGLSL)
	{
		return VTApplyAddressModeMirror(v);
	}
	return clamp(v, 0.0, 1.0 - (1.0 / MaxTextureSize));
}


vec2 VTApplyAddressMode(vec2 UV, uint AddressU, uint AddressV)
{
	return vec2(VTApplyAddressMode(UV.x, AddressU), VTApplyAddressMode(UV.y, AddressV));
}

// ── Mip selection ─────────────────────────────────────────────────────────────────────────────
// Ported from UE 5.6: Engine/Shaders/Private/VirtualTextureCommon.ush:131-156 (`MipLevel2D` /
// `MipLevelAniso2D`). BOTH log2 calls carry the `1e-20` epsilon -- UE's own "Fx VT Sample Nan Error" fix --
// because a degenerate footprint (`px == py == 0`) would otherwise produce -inf and poison every request.
// The DERIVATIVES ARE PARAMETERS, not `dFdx`/`dFdy` calls: this snippet is shared by fragment and compute
// stages, and a derivative builtin does not exist in compute. A fragment consumer passes
// `dFdx(UV), dFdy(UV)`; a compute streamer passes its analytic derivatives.
float VTMipLevel2D(vec2 dUVdx, vec2 dUVdy)
{
	const float px = dot(dUVdx, dUVdx);
	const float py = dot(dUVdy, dUVdy);
	return 0.5 * log2(max(px, py));
}

float VTMipLevelAniso2D(vec2 dUVdx, vec2 dUVdy, float MaxAnisoLog2)
{
	const float px = dot(dUVdx, dUVdx);
	const float py = dot(dUVdy, dUVdy);
	const float Epsilon = 1e-20;
	const float MinLevel = 0.5 * log2(max(min(px, py), Epsilon));
	const float MaxLevel = 0.5 * log2(max(max(px, py), Epsilon));
	const float AnisoBias = min(MaxLevel - MinLevel, MaxAnisoLog2);
	return MaxLevel - AnisoBias;
}

// The longest tap ladder any footprint may ask for (`8`, the Vulkan `maxSampler anisotropy` default).
const uint KVTMaxAnisoTapsGLSL = 8u;

// The tap count an anisotropy ratio implies: `clamp(ceil(ratio), 1, MaxTaps)`. CPU twin:
// `VTAnisotropicTapCount`. `length()` of each derivative is the footprint's extent along that UV axis, and
// their ratio is exactly the "how stretched is this pixel" number an anisotropic sampler exists for.
uint VTAnisoTapCount(vec2 DdxTexels, vec2 DdyTexels, uint MaxTaps)
{
	const float LenX = length(DdxTexels);
	const float LenY = length(DdyTexels);
	const float MaxLen = max(LenX, LenY);
	const float MinLen = min(LenX, LenY);
	float Ratio = 1.0;
	if (MinLen > 1e-6)
	{
		Ratio = MaxLen / MinLen;
	}
	else if (MaxLen > 1e-6)
	{
		Ratio = float(KVTMaxAnisoTapsGLSL); // one degenerate axis: maximally stretched
	}
	if (!(Ratio > 1.0))
	{
		return 1u;
	}
	const uint Ceiling = clamp(MaxTaps, 1u, KVTMaxAnisoTapsGLSL);
	const float Taps = ceil(Ratio);
	return (Taps >= float(Ceiling)) ? Ceiling : uint(Taps);
}

// One tap's PAGE-LOCAL texel position: the footprint's centre offset along the LONG axis, then clamped into
// the half-texel inset `[0.5, PageSize - 0.5]` so a bilinear fetch can never reach the neighbouring physical
// page. CPU twin: `VTPlanAnisotropicTaps` (same ladder, same clamp).
vec2 VTAnisoTapTexel(vec2 LocalTexel, vec2 MajorDelta, uint TapIndex, uint TapCount, float PageSize)
{
	const float T = ((float(TapIndex) + 0.5) / float(TapCount)) - 0.5;
	const vec2 Tapped = LocalTexel + MajorDelta * T;
	const float Upper = max(PageSize - 0.5, 0.5);
	return clamp(Tapped, vec2(0.5), vec2(Upper));
}

// Interleaved-gradient noise (UE `RandomInterleavedGradientNoise.ush:11`): the sub-mip dither that keeps a
// trilinear band boundary from reading as a hard line across a large flat surface.float VTInterleavedGradientNoise(vec2 uv, float FrameId)
{
	uv += FrameId * (vec2(47.0, 17.0) * 0.695);
	const vec3 magic = vec3(0.06711056, 0.00583715, 52.9829189);
	return fract(magic.z * fract(dot(uv, magic.xy)));
}

// ── Multi-layer page tables (VT-07 / VT-09 / VT-R05) ──────────────────────────────────────────
// `LayerCount > 1` pages tables are `R32G32_UInt`: two 15-bit UE-style entries per 32-bit component,
// `r` = layers 0/1 and `g` = layers 2/3, each entry
// `vLevel | (pPageX << 4) | (pPageY << (4 + 5)) | (Valid << 14)`.
// The same `usampler2D` binding reads both formats (`texelFetch(...).r` is the first word of either).
uint VTSelectLayerEntry(uvec4 Entry, uint LayerIndex)
{
	const uint Word  = (LayerIndex < 2u) ? Entry.r : Entry.g;
	const uint Shift = ((LayerIndex & 1u) == 0u) ? 0u : 15u;
	return (Word >> Shift) & 0x7FFFu;
}

FVTAddress VTDecodeUEPageEntry(uint Packed)
{
	FVTAddress Address;
	Address.ResidentMip = Packed & 0xFu;
	Address.PhysTileX   = (Packed >> 4u) & 0x1Fu;
	Address.PhysTileY   = (Packed >> 9u) & 0x1Fu;
	Address.bValid      = (Packed >> 14u) & 1u;
	return Address;
}

uint VTPackUEPageEntry(uint ResidentMip, uint PhysTileX, uint PhysTileY, bool bValid)
{
	return (ResidentMip & 0xFu) | ((PhysTileX & 0x1Fu) << 4u) | ((PhysTileY & 0x1Fu) << 9u)
		| (bValid ? (1u << 14u) : 0u);
}

// The multi-layer sampling entry: identical physics to `VTSampleVirtualTextureInternal`, but the address
// is decoded out of the layer's own 15-bit field. `LayerIndex` is the atlas layer being sampled, and the
// feedback request still carries the PAGE (residency is per page, not per layer).
vec4 VTSampleVirtualTextureLayer(vec2 VirtualUV, uint RequestedMip, uint LayerIndex, uint VtToken,
	uint RequestCapacity, vec2 SamplePosition, uint JitterOffset)
{
	const ivec2 TableSize0 = textureSize(uPageTable, 0);
	const vec2  VirtualSize = vec2(TableSize0) * float(KVTPageSizeGLSL);
	const uint  MaxMip = uint(max(textureQueryLevels(uPageTable) - 1, 1));
	const uint  Mip    = min(RequestedMip, MaxMip);

	const ivec2 TableSize = textureSize(uPageTable, int(Mip));
	const vec2  MipTexels = VirtualSize / exp2(float(Mip));
	const ivec2 PageCoord = clamp(ivec2(floor(VirtualUV * MipTexels / float(KVTPageSizeGLSL))),
		ivec2(0), max(TableSize - ivec2(1), ivec2(0)));

	const uvec4 Entry = texelFetch(uPageTable, PageCoord, int(Mip));
	const FVTAddress Address = VTDecodeUEPageEntry(VTSelectLayerEntry(Entry, min(LayerIndex, 3u)));
	if (Address.bValid == 0u)
	{
		return vec4(1.0);
	}

	const vec2  ResidentTexels = VirtualSize / exp2(float(Address.ResidentMip));
	const vec2  ResidentPos    = VirtualUV * ResidentTexels;
	const ivec2 ResidentPage   = clamp(ivec2(floor(ResidentPos / float(KVTPageSizeGLSL))), ivec2(0),
		max(textureSize(uPageTable, int(Address.ResidentMip)) - ivec2(1), ivec2(0)));
	const vec2  LocalTexel     = ResidentPos - vec2(ResidentPage * KVTPageSizeGLSL);

	const vec2 TileOrigin = vec2(float(Address.PhysTileX), float(Address.PhysTileY))
		* float(KVTPhysicalTileSizeGLSL);
	const vec2 TileTexel = TileOrigin + vec2(float(KVTPageBorderGLSL)) + LocalTexel;
	const vec2 AtlasSize = vec2(textureSize(uPhysicalAtlas, 0));
	const vec4 Color     = texture(uPhysicalAtlas, (TileTexel + vec2(0.5)) / AtlasSize);

	if (Address.ResidentMip > Mip && VTFeedbackSelected(SamplePosition, JitterOffset))
	{
		const uint Slot = atomicAdd(uFeedback[0], 1u);
		if (Slot < RequestCapacity)
		{
			uFeedback[1u + Slot] =
				VTPackPageRequest(VtToken, uint(PageCoord.x), uint(PageCoord.y), Mip);
		}
	}
	return Color;
}

// ── Manual two-mip trilinear (VT-06 / VT-11) ─────────────────────────────────────────────────
// Ported from UE 5.6 `VirtualTextureCommon.ush:345-363` (fetch the `vLevel + 1` page table entry too and
// alternate which level CARRIES the request by frame parity) and `:844-859` (`lerp(Sample1, Sample2,
// MipLevelFrac)`). The atlas has no hardware mip chain, so implicit mip filtering does nothing: this is the
// ONLY way a virtual texture gets a smooth LOD transition.
vec4 VTSampleVirtualTextureTrilinear(vec2 VirtualUV, float MipLevel, uint VtToken,
	uint RequestCapacity, vec2 SamplePosition, uint JitterOffset, uint FrameMod2,
	vec2 VirtualUVdx, vec2 VirtualUVdy, uint MaxAnisoTaps)
{
	const float FloorLevel = floor(MipLevel);
	const float Fraction   = MipLevel - FloorLevel;
	const uint  Level0     = uint(max(FloorLevel, 0.0));
	const uint  Level1     = Level0 + 1u;

	// The level that REQUESTS alternates every frame (even: level 0, odd: level 1), so both levels of the
	// pair are requested over two frames without doubling the atomic traffic this frame.
	const uint RequestMode0 = ((FrameMod2 & 1u) == 0u) ? 1u : 3u;
	const uint RequestMode1 = ((FrameMod2 & 1u) == 0u) ? 3u : 1u;

	const vec4 Sample0 = VTSampleVirtualTextureInternal(VirtualUV, Level0, VtToken, RequestCapacity,
		RequestMode0, JitterOffset, SamplePosition, VirtualUVdx, VirtualUVdy, MaxAnisoTaps);
	const vec4 Sample1 = VTSampleVirtualTextureInternal(VirtualUV, Level1, VtToken, RequestCapacity,
		RequestMode1, JitterOffset, SamplePosition, VirtualUVdx, VirtualUVdy, MaxAnisoTaps);
	return mix(Sample0, Sample1, Fraction);
}

// ── Automatic LOD (VT-06) ────────────────────────────────────────────────────────────────────
// The ONE entry a shipped material should call. `VirtualUVdx` / `VirtualUVdy` are the caller's derivatives
// of the VIRTUAL UV (fragment: `dFdx(VirtualUV)`, `dFdy(VirtualUV)`); `GlobalMipBias` is
// `IVirtualTextureService::GetStats().GlobalMipBias`, i.e. the closed-loop residency regulator's output,
// which is what makes an over-subscribed pool degrade in resolution instead of thrashing.
//
// W0.4: the SAME derivatives now also drive the anisotropic tap ladder, so a grazing-angle road stops
// smearing: the mip is chosen from the SMALLER axis (`VTMipLevelAniso2D`) while the taps integrate along the
// LONGER one. `MaxAnisoTaps` is the quality ceiling (`8` = the device default; `1` disables the ladder and
// restores the single bilinear fetch exactly).
vec4 VTSampleVirtualTextureAutoLOD(vec2 VirtualUV, vec2 VirtualUVdx, vec2 VirtualUVdy,
	float MipBias, float GlobalMipBias, float MaxAnisoLog2, uint VtToken, uint RequestCapacity,
	vec2 SamplePosition, uint JitterOffset, uint FrameMod2, uint AddressModeU, uint AddressModeV,
	uint MaxAnisoTaps)
{
	// Address-mode folding happens AFTER the derivatives were taken (UE `:451`, and the note at `:98-101`):
	// folding the UV first would put a discontinuity into the derivative the mip level is derived from.
	const vec2 Addressed = VTApplyAddressMode(VirtualUV, AddressModeU, AddressModeV);

	const int   TableLevels = textureQueryLevels(uPageTable);
	const float MaxMip      = float(max(TableLevels - 1, 1));
	const float Noise       = VTInterleavedGradientNoise(SamplePosition, float(FrameMod2));
	const float RawLevel    = VTMipLevelAniso2D(VirtualUVdx, VirtualUVdy, MaxAnisoLog2) + MipBias
		+ GlobalMipBias + Noise;
	const float Clamped = clamp(RawLevel, 0.0, MaxMip);
	return VTSampleVirtualTextureTrilinear(Addressed, Clamped, VtToken, RequestCapacity, SamplePosition,
		JitterOffset, FrameMod2, VirtualUVdx, VirtualUVdy, MaxAnisoTaps);
}

// The pre-W0.4 arity: identical to the call above with the ladder at its device ceiling, so a consumer written
// against the old signature keeps compiling AND keeps the (now anisotropic) best-quality behaviour.
vec4 VTSampleVirtualTextureAutoLOD(vec2 VirtualUV, vec2 VirtualUVdx, vec2 VirtualUVdy,
	float MipBias, float GlobalMipBias, float MaxAnisoLog2, uint VtToken, uint RequestCapacity,
	vec2 SamplePosition, uint JitterOffset, uint FrameMod2, uint AddressModeU, uint AddressModeV)
{
	return VTSampleVirtualTextureAutoLOD(VirtualUV, VirtualUVdx, VirtualUVdy, MipBias, GlobalMipBias,
		MaxAnisoLog2, VtToken, RequestCapacity, SamplePosition, JitterOffset, FrameMod2, AddressModeU,
		AddressModeV, KVTMaxAnisoTapsGLSL);
}

// ── Payload unpacking (VT-11 / VT-R15) ───────────────────────────────────────────────────────
// Ported from UE 5.6 `VirtualTextureCommon.ush:932-999` (HLSL spelled in GLSL types, exactly as the rest of
// this snippet). These are the pair of the CPU twins in `IVirtualTexture.h` (`VTUnpackYCoCg`,
// `VTUnpackNormalBC5`, `VTUnpackHeight16`), so a compressed layer decodes identically whether the pool did
// it on the CPU (no BC device) or the sampler does it inline.
vec3 VTUnpackBaseColorYCoCg(vec4 PackedValue)
{
	const float Y = PackedValue.a;
	const float Scale = 1.0 / ((255.0 / 8.0) * PackedValue.b + 1.0);
	const float Co = (PackedValue.r - 128.0 / 255.0) * Scale;
	const float Cg = (PackedValue.g - 128.0 / 255.0) * Scale;
	return vec3(Y + Co - Cg, Y + Cg, Y - Co - Cg);
}

vec3 VTUnpackNormal(vec2 PackedXY, float PackedSignZ)
{
	const vec2 NormalXY = PackedXY * (255.0 / 127.0) - 1.0;
	const float SignZ = PackedSignZ * 2.0 - 1.0;
	const float NormalZ = sqrt(clamp(1.0 - dot(NormalXY, NormalXY), 0.0, 1.0)) * SignZ;
	return vec3(NormalXY, NormalZ);
}

vec3 VTUnpackNormalBC5(vec4 PackedValue)
{
	return VTUnpackNormal(PackedValue.rg, 1.0);
}

vec3 VTUnpackNormalBC3(vec4 PackedValue)
{
	return VTUnpackNormal(PackedValue.ag, 1.0);
}

// Single-channel 16-bit height (`r * scale + bias`, UE `:975-979`).
float VTUnpackHeight(float PackedValue, vec2 UnpackHeightScaleBias)
{
	return PackedValue * UnpackHeightScaleBias.x + UnpackHeightScaleBias.y;
}

// Two-channel 16-bit height: `hi` in `r`, `lo` in `g` -> `(r*255*256 + g*255) / 65535 * scale + bias`.
// The height RVT layer stores its 16-bit field this way: 65536 levels are what makes a terrain height bake
// free of the 8-bit terracing a UNorm8 layer shows on a 1 km slope.
float VTUnpackHeight16(vec2 PackedHiLo, vec2 UnpackHeightScaleBias)
{
	const float High = floor(clamp(PackedHiLo.x, 0.0, 1.0) * 255.0 + 0.5);
	const float Low = floor(clamp(PackedHiLo.y, 0.0, 1.0) * 255.0 + 0.5);
	return ((High * 256.0 + Low) / 65535.0) * UnpackHeightScaleBias.x + UnpackHeightScaleBias.y;
}
