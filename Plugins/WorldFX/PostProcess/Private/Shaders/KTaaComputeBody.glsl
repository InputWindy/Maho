
layout(local_size_x = 8, local_size_y = 8) in;

// The TAA block lives at `set 0, binding 0` of ITS OWN pipeline (see `FTaaGpuParams`). It is NOT the
// post-process block: the TAA kernel needs two 64-byte matrices that the frozen 192-byte
// `FPostProcessGpuParams` ABI can never carry, and adding them there would break every consumer that
// pins that block by `static_assert`.
// GENERATED (`Private/Shaders/Blocks/TaaBlock.block` -> `KTaaBlockGlsl`, spliced by `BuildTaaSource`):
// every member carries its own `layout(offset = N)` from the ONE std140 pass that also produced the
// `offsetof` numbers `IPostProcess.h` pins `FTaaGpuParams` with. The marker sits exactly where the
// hand-written std140 `TaaBlock` declaration (instance `uTaa`) used to be.
//@MAHO_UBO_BLOCK@

layout(binding = 4) uniform sampler2D uSceneColor;
layout(binding = 5) uniform sampler2D uDepth;
layout(binding = 6) uniform sampler2D uVelocity;
layout(binding = 7) uniform sampler2D uHistory;
layout(binding = 20, rgba16f) uniform image2D uDestination;

void main()
{
  ivec2 Size = imageSize(uDestination);
  ivec2 Texel = ivec2(gl_GlobalInvocationID.xy);
  if (Texel.x >= Size.x || Texel.y >= Size.y)
  {
    return;
  }

  vec2 SizeF = vec2(Size);
  vec2 Uv = (vec2(Texel) + 0.5) / SizeF;
  vec3 Current = texture(uSceneColor, Uv).rgb;
  float Depth = texture(uDepth, Uv).r;

  // The reset path: publish the current frame and touch NOTHING else. This is the frame that
  // initialises the history (the first frame, a resize, a cut, an explicit `bResetTaaHistory`).
  if (uTaa.uTaaMisc.y > 0.5 || !(Depth > 0.0))
  {
    imageStore(uDestination, Texel, vec4(Current, 1.0));
    return;
  }

  vec2 Jitter = uTaa.uTaaJitter.xy / SizeF;
  vec2 PrevJitter = uTaa.uTaaJitter.zw / SizeF;

  // ── 1) This pixel's world position and its previous screen position ──────────────────────────
  // The depth at `Texel` really belongs to the UNJITTERED position `Uv - Jitter`, because the renderer
  // offset the projection by that much when it wrote it.
  vec3 World = TaaUnproject(uTaa.uTaaCurrInvViewProj, Uv - Jitter, Depth);
  vec2 HistoryUv;
  if (uTaa.uTaaMisc.z > 0.5)
  {
    // A velocity buffer is authoritative for anything the depth cannot describe (skinned geometry).
    // Its contract is `PrevUv - CurrUv` in UNJITTERED UV, so the jitter correction is applied here.
    HistoryUv = Uv + texture(uVelocity, Uv).rg + (PrevJitter - Jitter);
  }
  else
  {
    // A static pixel: re-project the world position into the previous frame's (jittered) screen space.
    HistoryUv = TaaProject(uTaa.uTaaPrevViewProj, World) + PrevJitter;
  }
  vec2 VelocityUv = HistoryUv - Uv;

  // Off-screen history is not history. `clamp` would smear the border texel across the whole frame.
  if (HistoryUv.x < 0.0 || HistoryUv.x > 1.0 || HistoryUv.y < 0.0 || HistoryUv.y > 1.0)
  {
    imageStore(uDestination, Texel, vec4(Current, 1.0));
    return;
  }

  // ── 2) The depth disocclusion test ──────────────────────────────────────────────────────────
  // Compare the pixel's linear view depth with the depth of whatever the CURRENT frame shows at the
  // reprojected position. A newly revealed surface differs there by construction; a stable one does not.
  float ViewDepth = TaaViewDepth(uTaa.uTaaCurrInvViewProj, Uv - Jitter, Depth);
  vec2 DepthUv = clamp(HistoryUv, vec2(0.0), vec2(1.0));
  float ReprojectedDepth = texture(uDepth, DepthUv).r;
  bool bDisoccluded = false;
  if (ReprojectedDepth > 0.0 && ViewDepth > 0.0)
  {
    float ReprojectedViewDepth = TaaViewDepth(uTaa.uTaaCurrInvViewProj, DepthUv - Jitter,
      ReprojectedDepth);
    float DepthDelta = abs(ReprojectedViewDepth - ViewDepth) / max(ViewDepth, 1.0e-4);
    bDisoccluded = DepthDelta > uTaa.uTaaMisc.x;
  }

  // ── 3) The 3x3 YCoCg variance clip ─────────────────────────────────────────────────────────
  vec3 Neighbourhood[9];
  vec3 Minimum = vec3(3.0e38);
  vec3 Maximum = vec3(-3.0e38);
  vec3 Sum = vec3(0.0);
  vec3 SumSquares = vec3(0.0);
  int Index = 0;
  for (int OffsetY = -1; OffsetY <= 1; ++OffsetY)
  {
    for (int OffsetX = -1; OffsetX <= 1; ++OffsetX)
    {
      ivec2 SampleTexel = clamp(Texel + ivec2(OffsetX, OffsetY), ivec2(0), Size - 1);
      vec3 Sample = TaaYCoCgFromRgb(texture(uSceneColor, (vec2(SampleTexel) + 0.5) / SizeF).rgb);
      Neighbourhood[Index] = Sample;
      Minimum = min(Minimum, Sample);
      Maximum = max(Maximum, Sample);
      Sum += Sample;
      SumSquares += Sample * Sample;
      ++Index;
    }
  }
  vec3 Mean = Sum / 9.0;
  vec3 Deviation = sqrt(max(SumSquares / 9.0 - Mean * Mean, vec3(0.0)));
  float Gamma = max(uTaa.uTaaWeights.z, 0.0);
  // The box is the AABB INTERSECTED with `mean +/- Gamma * sigma` -- see `PostProcessDetail::VarianceClip`.
  vec3 BoxMin = max(Minimum, Mean - Gamma * Deviation);
  vec3 BoxMax = min(Maximum, Mean + Gamma * Deviation);

  vec3 History = TaaCatmullRom5(uHistory, HistoryUv, SizeF);
  vec3 HistoryYCoCg = TaaYCoCgFromRgb(History);
  vec3 ClippedHistory = TaaRgbFromYCoCg(clamp(HistoryYCoCg, BoxMin, BoxMax));

  // ── 4) The speed-weighted history and the resolve ──────────────────────────────────────────
  float Speed = length(VelocityUv * SizeF) * max(uTaa.uTaaWeights.w, 0.0);
  float HistoryWeight = mix(uTaa.uTaaWeights.x, uTaa.uTaaWeights.y, 1.0 / (1.0 + Speed * 0.125));
  if (bDisoccluded)
  {
    HistoryWeight = uTaa.uTaaWeights.x;
  }
  HistoryWeight = clamp(HistoryWeight, 0.0, 1.0);

  vec3 Resolved = mix(Current, ClippedHistory, HistoryWeight);
  imageStore(uDestination, Texel, vec4(max(Resolved, vec3(0.0)), 1.0));
}
