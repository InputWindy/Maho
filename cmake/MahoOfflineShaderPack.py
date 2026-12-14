#!/usr/bin/env python3
"""Offline Maho ShaderLibrary.bin (`MHSL` v1) builder.

Compiles every built-in runtime shader program offline via `glslangValidator`
for both Vulkan11 (SPIR-V 1.3) and Vulkan12 (SPIR-V 1.5), and writes a
deterministic `MHSL` v1 binary stamped with `KShaderRevision`.

Zero runtime shader compiler (`shaderc`, `ShaderProgramCompiler`,
`MaterialCompiler`) is needed in the engine tree or shipped binary.
"""

import argparse
import hashlib
import os
import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

# ── Exact C++ hash & token equivalents (`Shader/ContentHash.h`, `ShaderProgramKey.h`) ──

MASK64 = (1 << 64) - 1


def avalanche64(v: int) -> int:
    v = (v + 0x9E3779B97F4A7C15) & MASK64
    v = ((v ^ (v >> 30)) * 0xBF58476D1CE4E5B9) & MASK64
    v = ((v ^ (v >> 27)) * 0x94D049BB133111EB) & MASK64
    return (v ^ (v >> 31)) & MASK64


def define_token_from_text(text: str) -> bytes:
    data = text.encode("utf-8")
    lane_a = 0xCBF29CE484222325
    lane_b = 0x9E3779B97F4A7C15
    for b in data:
        lane_a = ((lane_a ^ b) * 0x100000001B3) & MASK64
        lane_b = ((lane_b + b + 1) * 0xC2B2AE3D27D4EB4F) & MASK64
        lane_b = (lane_b ^ (lane_b >> 27)) & MASK64
    n = len(data)
    lane_a = (lane_a ^ ((n * 0x9E3779B97F4A7C15) & MASK64)) & MASK64
    lane_b = (lane_b + ((n * 0x100000001B3) & MASK64)) & MASK64
    lane_a = avalanche64(lane_a)
    lane_b = avalanche64(lane_b)
    if lane_a == 0 and lane_b == 0:
        lane_a = 1
    return struct.pack(">QQ", lane_a, lane_b)


def append_text(h, text: str) -> None:
    b = text.encode("utf-8")
    h.update(struct.pack("<I", len(b)))
    h.update(b)


def compute_program_id_hash64(program_id: str) -> int:
    h = hashlib.sha256()
    append_text(h, "MahoProgramId")
    h.update(define_token_from_text(program_id))
    return struct.unpack(">Q", h.digest()[:8])[0]


def compute_defines_hash64(defines: list[tuple[str, str]]) -> int:
    items = sorted(
        (define_token_from_text(k), define_token_from_text(v))
        for k, v in defines
    )
    h = hashlib.sha256()
    append_text(h, "MahoDefines")
    h.update(struct.pack("<I", len(items)))
    for nt, vt in items:
        h.update(nt)
        h.update(vt)
    return struct.unpack(">Q", h.digest()[:8])[0]


def compute_program_key(
    stage: int,
    platform: int,
    compiler_abi: int,
    toolchain_digest64: int,
    glsl_bytes: bytes,
) -> tuple[int, int]:
    src_hash = hashlib.sha256(glsl_bytes).digest()[:16]
    h = hashlib.sha256()
    append_text(h, "Maho.ShaderProgram/1")
    h.update(struct.pack("<I", 1))
    h.update(struct.pack("<B", stage))
    h.update(struct.pack("<B", platform))
    h.update(struct.pack("<I", compiler_abi))
    h.update(struct.pack("<Q", toolchain_digest64))
    h.update(src_hash)
    d = h.digest()[:16]
    return struct.unpack(">QQ", d)


# ── Constants matching `ShaderPlatform.h` & `ShaderLibraryFormat.h` ──

STAGE_VERTEX = 0
STAGE_FRAGMENT = 1
STAGE_COMPUTE = 2

PLATFORM_VULKAN11 = 0
PLATFORM_VULKAN12 = 1

MHSL_MAGIC = 0x4C53484D
MHSL_VERSION = 1
MHSL_HEADER_BYTES = 64
MHSL_SECTION_BYTES = 56
MHSL_CATALOG_ENTRY_BYTES = 40
MHSL_BLOB_ENTRY_BYTES = 32

PROGRAM_TYPE_BUILTIN = 0

MARKER = "//@MAHO_UBO_BLOCK@"


def read_text(path: Path) -> str:
    raw = path.read_bytes()
    if raw.startswith(b"\xef\xbb\xbf"):
        raw = raw[3:]
    return raw.decode("utf-8").replace("\r\n", "\n").replace("\r", "\n")


def extract_generated_block_glsl(generated_header: Path) -> str:
    """Extract the `K<Prefix>BlockGlsl` raw string literal from `<Name>.generated.h`."""
    text = read_text(generated_header)
    m = re.search(
        r'BlockGlsl\s*=\s*R"([A-Za-z0-9_]*)\((.*?)\)\1";',
        text,
        re.DOTALL,
    )
    if not m:
        raise RuntimeError(f"Could not extract BlockGlsl from {generated_header}")
    return m.group(2)


def splice_blocks(
    source: str,
    blocks: list[tuple[str, str | None]],
    extra_newline: bool = False,
) -> str:
    """Replace each `//@MAHO_UBO_BLOCK@` marker in order with (block_glsl, binding_macro_or_None)."""
    out = []
    pos = 0
    for block_glsl, binding_val in blocks:
        idx = source.find(MARKER, pos)
        if idx < 0:
            raise RuntimeError(f"Expected marker {MARKER} not found in shader source")
        out.append(source[pos:idx])
        if binding_val is not None:
            out.append(f"#undef GD_UBO_BINDING\n#define GD_UBO_BINDING {binding_val}\n")
        out.append(block_glsl)
        if extra_newline:
            out.append("\n")
        pos = idx + len(MARKER)
    if source.find(MARKER, pos) >= 0:
        raise RuntimeError(f"Unconsumed marker {MARKER} remaining in shader source")
    out.append(source[pos:])
    return "".join(out)


def compile_glsl(
    glslang: str,
    source: str,
    stage: int,
    platform: int,
    debug_name: str,
    tmp_dir: Path,
) -> bytes:
    ext = {STAGE_VERTEX: "vert", STAGE_FRAGMENT: "frag", STAGE_COMPUTE: "comp"}[stage]
    target_env = "vulkan1.1" if platform == PLATFORM_VULKAN11 else "vulkan1.2"
    safe = re.sub(r"[^A-Za-z0-9_.-]", "_", debug_name)
    src_file = tmp_dir / f"{safe}.{ext}"
    spv_file = tmp_dir / f"{safe}.{target_env}.spv"
    src_file.write_bytes(source.encode("utf-8"))
    cmd = [
        glslang,
        "-V",
        "--target-env",
        target_env,
        "-S",
        ext,
        "-o",
        str(spv_file),
        str(src_file),
    ]
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(
            f"glslangValidator failed for {debug_name} ({target_env}):\n"
            f"STDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}\n"
            f"--- SOURCE ---\n{source[:2000]}"
        )
    spv = spv_file.read_bytes()
    if len(spv) < 4 or (len(spv) % 4) != 0:
        raise RuntimeError(f"Invalid SPIR-V size {len(spv)} for {debug_name}")
    magic = struct.unpack_from("<I", spv, 0)[0]
    if magic != 0x07230203:
        raise RuntimeError(f"Bad SPIR-V magic 0x{magic:08x} for {debug_name}")
    return spv


def build_program_list(src_root: Path, build_root: Path) -> list[tuple[str, int, str]]:
    """Assemble every built-in runtime shader program from the whitelisted plugins."""
    # Helper to load generated block headers from the build tree
    def blk(rel: str) -> str:
        p = build_root / rel
        if not p.is_file():
            raise RuntimeError(f"Missing generated UBO block header: {p}")
        return extract_generated_block_glsl(p)

    def glsl(rel: str) -> str:
        p = src_root / rel
        if not p.is_file():
            raise RuntimeError(f"Missing GLSL source: {p}")
        return read_text(p)

    programs: list[tuple[str, int, str]] = []

    # ── 1. Material Fallback (`Material.Fallback.Vertex` / `.Fragment`) ──
    mat_frame = blk("Plugins/Rendering/Material/GeneratedUboLayout/MaterialFrameConstants.generated.h")
    mat_push = blk("Plugins/Rendering/Material/GeneratedUboLayout/MaterialPushConstants.generated.h")
    mat_fb_v = splice_blocks(
        glsl("Plugins/Rendering/Material/Private/Shaders/KMaterialFallbackVertexGlsl.glsl"),
        [(mat_frame, None), (mat_push, None)],
        extra_newline=True,
    )
    mat_fb_f = splice_blocks(
        glsl("Plugins/Rendering/Material/Private/Shaders/KMaterialFallbackFragmentGlsl.glsl"),
        [(mat_frame, None)],
        extra_newline=True,
    )
    programs.append(("Material.Fallback.Vertex", STAGE_VERTEX, mat_fb_v))
    programs.append(("Material.Fallback.Fragment", STAGE_FRAGMENT, mat_fb_f))

    # ── 2. RenderKit HDR Resolve (`RenderKit.HdrResolve.Vertex` / `.Fragment`) ──
    rk_hdr_blk = blk("Plugins/Rendering/RenderKit/GeneratedUboLayout/HdrResolve.generated.h")
    pp_math = glsl("Plugins/WorldFX/PostProcess/Public/PostProcess/Shaders/KPostProcessMathGlsl.glsl")
    rk_v = glsl("Plugins/Rendering/RenderKit/Private/Shaders/KHdrResolveVertexShader.glsl")
    rk_ubo = splice_blocks(
        glsl("Plugins/Rendering/RenderKit/Private/Shaders/KHdrResolveUniformBlockGlsl.glsl"),
        [(rk_hdr_blk, None)],
    )
    rk_f = "#version 450\n" + pp_math + rk_ubo + glsl(
        "Plugins/Rendering/RenderKit/Private/Shaders/KHdrResolveFragmentBody.glsl"
    )
    programs.append(("RenderKit.HdrResolve.Vertex", STAGE_VERTEX, rk_v))
    programs.append(("RenderKit.HdrResolve.Fragment", STAGE_FRAGMENT, rk_f))

    # ── 3. SceneRenderer (`SceneRenderer.Mesh.Vertex` / `.Fragment`) ──
    sr_scene = blk("Plugins/Rendering/SceneRenderer/GeneratedUboLayout/MeshSceneUniform.generated.h")
    sr_push = blk("Plugins/Rendering/SceneRenderer/GeneratedUboLayout/MeshObjectPush.generated.h")
    sr_v = splice_blocks(
        glsl("Plugins/Rendering/SceneRenderer/Private/Shaders/KMeshFeatureVertexShader.glsl"),
        [(sr_scene, None), (sr_push, None)],
        extra_newline=True,
    )
    sr_f = splice_blocks(
        glsl("Plugins/Rendering/SceneRenderer/Private/Shaders/KMeshFeatureFragmentShader.glsl"),
        [(sr_scene, None)],
        extra_newline=True,
    )
    programs.append(("SceneRenderer.Mesh.Vertex", STAGE_VERTEX, sr_v))
    programs.append(("SceneRenderer.Mesh.Fragment", STAGE_FRAGMENT, sr_f))

    # ── 4. Atmosphere (10 programs) ──
    at_frame = blk("Plugins/WorldFX/Atmosphere/GeneratedUboLayout/AtmosphereFrame.generated.h")
    at_lut = blk("Plugins/WorldFX/Atmosphere/GeneratedUboLayout/AtmosphereLut.generated.h")
    at_vol = blk("Plugins/WorldFX/Atmosphere/GeneratedUboLayout/AtmosphereVolume.generated.h")
    at_lut_glsl = glsl("Plugins/WorldFX/Atmosphere/Public/Atmosphere/Shaders/KAtmosphereLutGlsl.glsl")
    at_local_glsl = glsl("Plugins/WorldFX/Atmosphere/Public/Atmosphere/Shaders/KAtmosphereLocalLightGlsl.glsl")
    at_frame_glsl = splice_blocks(
        glsl("Plugins/WorldFX/Atmosphere/Public/Atmosphere/Shaders/KAtmosphereGlsl.glsl"),
        [(at_frame, "0")],
    )

    # The CONSUMER prefix, in the byte order `BuildAtmosphereGlsl` / `AtmosphereDetail::
    # KAtmosphereConsumerPrefixParts` assembles it:
    #   [Preamble "#version 450\n"] [KAtmosphereLutGlsl] [frame head] [FRAME BLOCK] [frame tail]
    #                                                                         [KAtmosphereLocalLightGlsl]
    # `KAtmosphereGlsl` is a SNIPPET of the physics: `AtmosphereApplyHeightFog` calls
    # `AtmosphereHeightFogTransmittance`, `AtmosphereSampleFroxelIntegrated` calls
    # `AtmosphereFroxelDepthCoordinate`, and the Froxel bodies call `AtmosphereHenyeyGreenstein` /
    # `AtmosphereFroxelSliceDistance` -- all of them declared in `KAtmosphereLutGlsl`. A stage that
    # prepends only the frame snippet therefore compiles to `no matching overloaded function found` at the
    # FIRST call site, not to a subtly different shader.
    at_consumer_prefix = at_lut_glsl + at_frame_glsl + at_local_glsl

    def at_lut_prog(pid: str, body_rel: str):
        body = splice_blocks(glsl(body_rel), [(at_lut, "0")])
        programs.append((pid, STAGE_COMPUTE, "#version 450\n" + at_lut_glsl + body))

    at_lut_prog("Atmosphere.Transmittance", "Plugins/WorldFX/Atmosphere/Private/Shaders/KTransmittanceBody.glsl")
    at_lut_prog("Atmosphere.MultiScattering", "Plugins/WorldFX/Atmosphere/Private/Shaders/KMultiScatteringBody.glsl")
    at_lut_prog("Atmosphere.SkyView", "Plugins/WorldFX/Atmosphere/Private/Shaders/KSkyViewBody.glsl")

    def at_vol_prog(pid: str, body_rel: str):
        body = splice_blocks(glsl(body_rel), [(at_vol, "1")])
        programs.append((pid, STAGE_COMPUTE, "#version 450\n" + at_consumer_prefix + body))

    at_vol_prog("Atmosphere.FroxelScatter", "Plugins/WorldFX/Atmosphere/Private/Shaders/KFroxelScatterBody.glsl")
    at_vol_prog("Atmosphere.FroxelTemporal", "Plugins/WorldFX/Atmosphere/Private/Shaders/KFroxelTemporalBody.glsl")
    at_vol_prog("Atmosphere.FroxelSpatial", "Plugins/WorldFX/Atmosphere/Private/Shaders/KFroxelSpatialBody.glsl")
    programs.append((
        "Atmosphere.FroxelIntegrate",
        STAGE_COMPUTE,
        "#version 450\n" + at_consumer_prefix + glsl("Plugins/WorldFX/Atmosphere/Private/Shaders/KFroxelIntegrateBody.glsl"),
    ))
    programs.append((
        "Atmosphere.SkyPass.Vertex",
        STAGE_VERTEX,
        "#version 450\n" + glsl("Plugins/WorldFX/Atmosphere/Private/Shaders/KSkyPassVertexBody.glsl"),
    ))
    programs.append((
        "Atmosphere.SkyPass.Fragment",
        STAGE_FRAGMENT,
        "#version 450\n" + at_consumer_prefix + glsl("Plugins/WorldFX/Atmosphere/Private/Shaders/KSkyPassFragmentBody.glsl"),
    ))
    programs.append((
        "Atmosphere.ApplyFog.Fragment",
        STAGE_FRAGMENT,
        "#version 450\n" + at_consumer_prefix + glsl("Plugins/WorldFX/Atmosphere/Private/Shaders/KApplyFogFragmentBody.glsl"),
    ))

    # ── 5. PostProcess (11 programs) ──
    pp_blk = blk("Plugins/WorldFX/PostProcess/GeneratedUboLayout/PostProcessBlock.generated.h")
    pp_ups = blk("Plugins/WorldFX/PostProcess/GeneratedUboLayout/UpsamplePush.generated.h")
    pp_hist = blk("Plugins/WorldFX/PostProcess/GeneratedUboLayout/HistogramBuffer.generated.h")
    pp_exp = blk("Plugins/WorldFX/PostProcess/GeneratedUboLayout/ExposureBuffer.generated.h")
    pp_expr = blk("Plugins/WorldFX/PostProcess/GeneratedUboLayout/ExposureReadBuffer.generated.h")
    pp_taa = blk("Plugins/WorldFX/PostProcess/GeneratedUboLayout/TaaBlock.generated.h")
    pp_tsr = blk("Plugins/WorldFX/PostProcess/GeneratedUboLayout/TsrBlock.generated.h")
    pp_lens = blk("Plugins/WorldFX/PostProcess/GeneratedUboLayout/LensBlock.generated.h")

    pp_frame_glsl = splice_blocks(
        glsl("Plugins/WorldFX/PostProcess/Public/PostProcess/Shaders/KPostProcessGlsl.glsl"),
        [(pp_blk, "0")],
    )
    pp_down13 = glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KDownsample13Glsl.glsl")
    pp_up9 = glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KUpsampleTentGlsl.glsl")
    pp_taa_math = glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KTaaMathGlsl.glsl")
    pp_tsr_glsl = glsl("Plugins/WorldFX/PostProcess/Public/PostProcess/Shaders/KPostProcessTsrGlsl.glsl")
    pp_lens_glsl = glsl("Plugins/WorldFX/PostProcess/Public/PostProcess/Shaders/KPostProcessLensGlsl.glsl")

    # The CONSUMER prefix, in `PostProcessDetail::JoinParts` order:
    #   [Preamble "#version 450\n"] [KPostProcessMathGlsl] [snippet head] [PostProcessBlock] [snippet tail]
    # `KPostProcessGlsl` is a SNIPPET: its tone curves (`PostProcessToneMap`, `PostProcessLuminance`,
    # `PostProcessAces`, `PostProcessLinearToSrgb`) live in `KPostProcessMathGlsl`, which is BINDING-FREE
    # and therefore always in front of the frame snippet. A stage that prepends only the snippet fails at
    # the first call site with `no matching overloaded function found`, not with a different shader.
    pp_consumer_prefix = pp_math + pp_frame_glsl
    # The three Bloom kernels additionally call the 13-tap downsample and the tent upsample, so both
    # helpers are parts of their own -- in the order `KBloom*ProgramParts` lists them (downsample first).
    pp_bloom_prefix = pp_consumer_prefix + pp_down13 + pp_up9

    programs.append((
        "PostProcess.BloomPrefilter",
        STAGE_COMPUTE,
        "#version 450\n" + pp_bloom_prefix + glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KBloomPrefilterBody.glsl"),
    ))
    programs.append((
        "PostProcess.BloomDownsample",
        STAGE_COMPUTE,
        "#version 450\n" + pp_bloom_prefix + glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KBloomDownsampleBody.glsl"),
    ))
    programs.append((
        "PostProcess.BloomUpsample",
        STAGE_COMPUTE,
        "#version 450\n" + pp_bloom_prefix + splice_blocks(
            glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KBloomUpsampleBody.glsl"),
            [(pp_ups, None)],
        ),
    ))
    programs.append((
        "PostProcess.Histogram",
        STAGE_COMPUTE,
        "#version 450\n" + pp_consumer_prefix + splice_blocks(
            glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KHistogramBody.glsl"),
            [(pp_hist, None)],
        ),
    ))
    programs.append((
        "PostProcess.ExposureAdapt",
        STAGE_COMPUTE,
        "#version 450\n" + pp_consumer_prefix + splice_blocks(
            glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KExposureAdaptBody.glsl"),
            [(pp_hist, None), (pp_exp, None)],
        ),
    ))
    programs.append((
        "PostProcess.Fullscreen.Vertex",
        STAGE_VERTEX,
        "#version 450\n" + glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KFullscreenVertexBody.glsl"),
    ))
    programs.append((
        "PostProcess.ToneMap.Fragment",
        STAGE_FRAGMENT,
        "#version 450\n" + pp_consumer_prefix + splice_blocks(
            glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KToneMapFragmentBody.glsl"),
            [(pp_expr, None)],
        ),
    ))
    programs.append((
        "PostProcess.FXAA.Fragment",
        STAGE_FRAGMENT,
        "#version 450\n" + pp_consumer_prefix + glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KFxaaFragmentBody.glsl"),
    ))
    # The two resolves DELIBERATELY omit `KPostProcessGlsl`: their uniform block is their own (`binding 0`),
    # so the frozen post-process block would be a redeclaration of `uPost` (see `KTaaProgramParts`).
    programs.append((
        "PostProcess.Taa",
        STAGE_COMPUTE,
        "#version 450\n" + pp_taa_math + splice_blocks(
            glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KTaaComputeBody.glsl"),
            [(pp_taa, "0")],
        ),
    ))
    programs.append((
        "PostProcess.Tsr",
        STAGE_COMPUTE,
        "#version 450\n" + pp_math + pp_taa_math + pp_tsr_glsl + splice_blocks(
            glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KTsrComputeBody.glsl"),
            [(pp_tsr, "0")],
        ),
    ))
    programs.append((
        "PostProcess.Lens",
        STAGE_COMPUTE,
        "#version 450\n" + pp_consumer_prefix + pp_lens_glsl + splice_blocks(
            glsl("Plugins/WorldFX/PostProcess/Private/Shaders/KLensComputeBody.glsl"),
            [(pp_lens, "0")],
        ),
    ))

    return programs


def write_mhsl(
    out_path: Path,
    shader_revision: int,
    toolchain_digest64: int,
    compiler_abi: int,
    per_platform: dict[int, tuple[list[tuple[int, int, int, tuple[int, int]]], dict[tuple[int, int], tuple[int, bytes]]]],
) -> None:
    platforms = sorted(per_platform.keys())
    platform_count = len(platforms)

    # First pass: compute exact offsets
    cursor = MHSL_HEADER_BYTES + MHSL_SECTION_BYTES * platform_count
    sections_meta = []
    for plat in platforms:
        catalog_rows, blobs_map = per_platform[plat]
        # Sort catalog strictly by (IdHash, Stage, DefinesHash)
        catalog_sorted = sorted(catalog_rows, key=lambda r: (r[0], r[1], r[2]))
        # Sort blobs strictly by Key (High, Low)
        blobs_sorted = sorted(blobs_map.items(), key=lambda kv: kv[0])

        catalog_offset = cursor
        cursor += len(catalog_sorted) * MHSL_CATALOG_ENTRY_BYTES
        entries_offset = cursor
        cursor += len(blobs_sorted) * MHSL_BLOB_ENTRY_BYTES
        blob_offset = cursor

        blob_entries = []
        blob_payload = bytearray()
        for key, (stage, spv_bytes) in blobs_sorted:
            b_off = blob_offset + len(blob_payload)
            blob_entries.append((key, b_off, len(spv_bytes), PROGRAM_TYPE_BUILTIN, stage))
            blob_payload.extend(spv_bytes)

        blob_bytes = len(blob_payload)
        cursor += blob_bytes
        sections_meta.append({
            "platform": plat,
            "catalog_sorted": catalog_sorted,
            "blob_entries": blob_entries,
            "blob_payload": bytes(blob_payload),
            "catalog_offset": catalog_offset,
            "entries_offset": entries_offset,
            "blob_offset": blob_offset,
            "blob_bytes": blob_bytes,
        })

    total_bytes = cursor
    image = bytearray(total_bytes)

    # Write the header. `HeaderHash64` (offset 36) is EXCLUDED from its own digest, exactly like
    # `ShaderLibraryDetail::Hash64Excluding(header, 36u)` on the reader side:
    #     offset 0  Magic u32           offset 28 CompilerAbi u32
    #     offset 4  Version u16         offset 32 Flags u32
    #     offset 6  HeaderBytes u16     offset 36 HeaderHash64 u64   <-- excluded
    #     offset 8  PlatformCount u32   offset 44 TotalBytes u64
    #     offset 12 ShaderRevision u64  offset 52 Reserved[12]
    #     offset 20 ToolchainDigest64 u64
    # so the two hashed runs are [0..36) and [44..64) -- NOT [0..32)+[40..64), which would hash four bytes
    # of `HeaderHash64` itself and never match.
    struct.pack_into(
        "<IHHIQQIIQQ12s",
        image,
        0,
        MHSL_MAGIC,
        MHSL_VERSION,
        MHSL_HEADER_BYTES,
        platform_count,
        shader_revision,
        toolchain_digest64,
        compiler_abi,
        0,
        0,  # HeaderHash64 placeholder (offset 36, written below)
        total_bytes,
        b"\x00" * 12,
    )
    h_hdr = hashlib.sha256()
    h_hdr.update(image[0:36])
    h_hdr.update(image[44:64])
    header_hash64 = struct.unpack(">Q", h_hdr.digest()[:8])[0]
    struct.pack_into("<Q", image, 36, header_hash64)

    # Write each platform section + tables + blobs
    for idx, sec in enumerate(sections_meta):
        sec_off = MHSL_HEADER_BYTES + idx * MHSL_SECTION_BYTES
        # Write payload first so section hash can read it
        b_off = sec["blob_offset"]
        b_len = sec["blob_bytes"]
        image[b_off : b_off + b_len] = sec["blob_payload"]

        # Write catalog entries (40 B each)
        c_off = sec["catalog_offset"]
        for id_hash, stage, def_hash, (kh, kl) in sec["catalog_sorted"]:
            struct.pack_into("<QQQQB7s", image, c_off, id_hash, def_hash, kh, kl, stage, b"\x00" * 7)
            c_off += MHSL_CATALOG_ENTRY_BYTES

        # Write blob entries (32 B each)
        e_off = sec["entries_offset"]
        for (kh, kl), byte_off, byte_size, ptype, stage in sec["blob_entries"]:
            struct.pack_into("<QQQIBB2s", image, e_off, kh, kl, byte_off, byte_size, ptype, stage, b"\x00" * 2)
            e_off += MHSL_BLOB_ENTRY_BYTES

        # Write 48 non-checksum bytes of section
        struct.pack_into(
            "<B7sIIQQQQ",
            image,
            sec_off,
            sec["platform"],
            b"\x00" * 7,
            len(sec["catalog_sorted"]),
            len(sec["blob_entries"]),
            sec["catalog_offset"],
            sec["entries_offset"],
            sec["blob_offset"],
            sec["blob_bytes"],
        )
        h_sec = hashlib.sha256()
        h_sec.update(image[sec_off : sec_off + 48])
        if b_len > 0:
            h_sec.update(image[b_off : b_off + b_len])
        sec_hash64 = struct.unpack(">Q", h_sec.digest()[:8])[0]
        struct.pack_into("<Q", image, sec_off + 48, sec_hash64)

    out_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_out = out_path.with_suffix(out_path.suffix + ".tmp")
    tmp_out.write_bytes(image)
    os.replace(tmp_out, out_path)


def main() -> int:
    parser = argparse.ArgumentParser(description="Offline Maho ShaderLibrary.bin packer")
    parser.add_argument("--src-root", required=True)
    parser.add_argument("--build-root", required=True)
    parser.add_argument("--revision-file", required=True)
    parser.add_argument("--glslang", required=True)
    parser.add_argument("--out", required=True)
    args = parser.parse_args()

    src_root = Path(args.src_root)
    build_root = Path(args.build_root)
    rev_hex = Path(args.revision_file).read_text(encoding="ascii").strip()
    shader_revision = int(rev_hex, 16)

    # Toolchain digest from glslangValidator version text
    ver = subprocess.run([args.glslang, "--version"], capture_output=True, text=True, check=True)
    toolchain_digest64 = struct.unpack(">Q", hashlib.sha256(ver.stdout.encode("utf-8")).digest()[:8])[0]
    compiler_abi = 0x4D484F31  # 'MHO1' offline glslangValidator ABI

    programs = build_program_list(src_root, build_root)
    empty_def_hash = compute_defines_hash64([])

    per_platform = {}
    with tempfile.TemporaryDirectory(prefix="maho_spv_") as td:
        tmp_dir = Path(td)
        for plat in (PLATFORM_VULKAN11, PLATFORM_VULKAN12):
            catalog_rows = []
            blobs_map = {}
            for pid, stage, src in programs:
                spv = compile_glsl(args.glslang, src, stage, plat, pid, tmp_dir)
                key = compute_program_key(stage, plat, compiler_abi, toolchain_digest64, src.encode("utf-8"))
                id_hash = compute_program_id_hash64(pid)
                catalog_rows.append((id_hash, stage, empty_def_hash, key))
                blobs_map[key] = (stage, spv)
            per_platform[plat] = (catalog_rows, blobs_map)

    out_path = Path(args.out)
    write_mhsl(out_path, shader_revision, toolchain_digest64, compiler_abi, per_platform)
    print(f"[MahoOfflineShaderPack] wrote {out_path} ({out_path.stat().st_size} bytes, {len(programs)} programs x 2 platforms, rev={rev_hex})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
