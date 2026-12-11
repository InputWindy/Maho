
layout(location = 0) flat out uint vDecalIndex;

void main()
{
  // 12 triangles of a `[-1, +1]^3` cube, wound STRICTLY OUTWARD (CCW seen from outside the cube).
  //
  // THE TABLE IS NOT WRITTEN HERE. `BuildDecalVertexSource` emits this `const vec3 Corners[36]` declaration
  // from `Maho::KGPUDrivenDecalProxyCorners` (`Public/GPUDriven/DecalProxyGeometry.h`), so the array the GPU
  // compiles IS the array `Samples/Sandbox` grades -- `dot(cross(v1 - v0, v2 - v0), FaceCentre) == +4.0` for
  // all twelve, and the face centre is recovered from the triangle itself so there is no second table to
  // drift. The emission is a sign-for-sign text substitution (`-1.0` / `1.0`), never a float format, so no
  // locale and no rounding can reach it.
  //
  // WHY THE WINDING DECIDES WHETHER ANY DECAL IS VISIBLE, and why the previous table (five of its six faces
  // wound INWARD, i.e. `dot == -4.0`) drew NOTHING on the two faces a decal actually lives on:
  //
  //   * the pipeline is `CullMode::Front` + `FrontFace::CounterClockwise` (`EnsureDecalPipeline`), i.e. it
  //     keeps the box's BACK faces on purpose -- that is what keeps a decal alive when the camera walks
  //     inside its own box (a floor decal under the player's feet), and it is also what guarantees exactly
  //     ONE fragment per covered pixel, so the alpha blend can never composite a decal twice;
  //   * `FMat4::Perspective` (Vulkan Reverse-Z) writes `At(1, 1) = -Focal` and the viewport is
//     `SetViewport(0, 0, W, H)`
  //     with `H > 0` (`VulkanCommandList`), so an outward-CCW triangle that FACES the camera lands
  //     counter-clockwise in framebuffer space as well and is therefore classified FRONT -- `CullMode::Front`
  //     removes it. (The same pair is what the RHI's inverted-hull outline pass relies on; see
  //     `Samples/RHIDemo`'s `OutlineTarget`, which keeps the default front face and culls the NEAR faces.)
  //   * an INWARD-wound face is the exact mirror of an outward one, but the mirror is in the FACE, not in the
  //     screen: an inward triangle's cross product points the opposite way, and on one box AXIS those two
  //     errors cancel. Concretely, on a FLOOR decal (`rotX = -90 deg`, the box's local `Z` pointing at the
  //     floor) the local `+Z` face was wound correctly and the local `-Z` face was wound inward -- and BOTH
  //     then had their `cross(v1-v0, v2-v0)` pointing UP, i.e. both landed with the SAME screen winding, so
  //     `CullMode::Front` gave them the same verdict. For a camera above the floor that verdict is
  //     "front => cull", so the two faces the decal actually projects with were removed TOGETHER and the
  //     pass kept only a 6-10 cm side sliver (the `X` / `Y` faces, which are edge-on to the projection
  //     axis). That is the whole of "1 704 decals compile, draw, and paint nothing".
  //
  // With the emitted table, for ANY box orientation: from OUTSIDE the box exactly the far faces survive (they
  // face away from the camera => clockwise => BACK => kept) and every near face is removed; from INSIDE the
  // box every one of the six faces faces away, so all six survive and the box still bounds the whole screen.
  // Either way the depth-projected fragment stage sees each covered pixel exactly once.
  DECAL_PROXY_CORNERS_GLSL

  const DecalGpu Decal = uDecals[gl_InstanceIndex];
  const vec3     Local = Corners[gl_VertexIndex] * max(Decal.HalfExtentSort.xyz, vec3(1.0e-5));
  vDecalIndex = uint(gl_InstanceIndex);
  gl_Position = pc.ViewProj * (Decal.LocalToWorld * vec4(Local, 1.0));
}
