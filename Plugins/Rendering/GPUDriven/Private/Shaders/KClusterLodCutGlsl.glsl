
#define K_BUCKET_OVERFLOW_SLOT (K_BUCKETS * 2u)
#define K_DEFERRED_OVERFLOW_SLOT (K_BUCKETS * 2u + 1u)
// Plan B: an instance published as a NanoMesh OBJECT is NEVER drawn by the per-cluster flat cull; the
// bounded `GPUDriven.Nano*` passes expand it into visible clusters. The flag lives in the high bits of the
// instance's material word (low 16 bits = material id), so the flat kernels skip exactly those rows.
#define K_NANO_INSTANCE_FLAG 0x40000000u
// W2B.4b: the `CustomFlags` word's NanoMesh node-table slot window (TWELVE bits, `slot + 1`, `0` = none).
// Declared HERE -- in the snippet every kernel of this file concatenates -- because the flat cull, the
// Phase-2 re-test and the hierarchy traversal all read it, not only the plan-B kernels (whose own prologue
// repeats the same three numbers). The `#ifndef` is what keeps the ONE cluster-cull kernel that concatenates
// BOTH snippets a single definition instead of a redefinition.
#ifndef K_NANO_SLOT_SHIFT
#define K_NANO_SLOT_SHIFT 16u
#endif
#ifndef K_NANO_SLOT_MASK
#define K_NANO_SLOT_MASK 0xFFFu
#endif
#ifndef K_NANO_MAX_ASSETS
#define K_NANO_MAX_ASSETS 2048u
#endif

bool PassesClusterLodCut(Instance Inst, MeshRange Range)
{
  if ((Range.Range.w & 1u) == 0u)
  {
    return true; // a traditional whole-mesh range
  }

  const float Threshold = max(uView.uCameraPos.w, 1.0e-5);
  const float MaxScale  = max(max(length(Inst.Model[0].xyz), length(Inst.Model[1].xyz)),
                              length(Inst.Model[2].xyz));

  // NM-18: the projected scale of a view is NOT `abs(ViewProj[1][1])` in general.
  //
  // A PERSPECTIVE view's `[1][1]` is the focal term, so `error * MaxScale * focal / distance` is the projected
  // error in NDC. An ORTHOGRAPHIC view (a sun-CSM cascade, a top-down capture) has a CONSTANT scale: its
  // `[1][1]` is `2 / (top - bottom)`, which has nothing to do with distance, so dividing by the distance made
  // every cascade's LOD an arbitrary function of its own extents (the shadow either lost all detail or
  // exploded). UE's `GetProjectedEdgeScales` answers `(1, 1)` for such a view
  // (`NaniteClusterCulling.usf:242-246`), which turns the cut into a pure OBJECT-SPACE compare -- that is the
  // branch below, and `uLod.x` is the per-view `LODScale` both cases are multiplied by.
  const bool  bOrtho    = ((uint(uView.uLod.w) & 1u) != 0u);
  const float LodScale  = max(uView.uLod.x, 1.0e-4);
  const float ProjScale = bOrtho ? 1.0 : max(abs(uView.uViewProj[1][1]), 0.1);

  // ROOT / MISSING-BOUNDS FALLBACK: the registration writes a positive component sphere for every
  // cluster, so `ParentBounds.w <= 0` is only reachable for a hand-authored range. Falling back to the
  // cluster's own sphere keeps `K` finite WITHOUT giving the two halves different denominators.
  vec3  SharedCenter = Range.ParentBounds.xyz;
  float SharedRadius = Range.ParentBounds.w;
  if (!(SharedRadius > 0.0))
  {
    SharedCenter = Range.LocalBounds.xyz;
    SharedRadius = Range.LocalBounds.w;
  }

  // The SINGLE denominator: both halves are scaled by this exact value. An orthographic view has no distance
  // falloff, so the distance term is replaced by 1 -- see the `bOrtho` comment above.
  const vec3  Center = (Inst.Model * vec4(SharedCenter, 1.0)).xyz;
  const float Radius = SharedRadius * MaxScale;
  const float Dist   = bOrtho ? 1.0 : max(length(Center - uView.uCameraPos.xyz) - Radius, 1.0e-3);
  const float K      = (MaxScale * ProjScale * LodScale) / Dist;

  const float SelfProj   = (Range.Min.w <= 0.0) ? 0.0 : (Range.Min.w * K);
  const float ParentProj = (Range.Extent.w >= 1.0e29) ? 1.0e30 : (Range.Extent.w * K);

  // Residency fallback: a cluster whose finer pages are not resident yet is the FINEST representation that
  // exists on the GPU, so its own bound must not exclude it (that would be a hole exactly where the budget
  // asked for more detail). The parent's bound still applies, so the fallback stops at the level the
  // budget asks for and disappears the frame the page streams in.
  if ((Range.Range.w & 4u) != 0u)
  {
    return ParentProj > Threshold;
  }

  return (SelfProj <= Threshold) && (ParentProj > Threshold);
}
