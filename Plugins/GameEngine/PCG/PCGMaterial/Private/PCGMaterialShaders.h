/// @file
/// @brief The GLSL `#version 450` COMPUTE kernels `PCGMaterial.dll` bakes with: the public noise library
///        (`pcg3`, `h3`, `gn`, `fbm`, `vor`, `scr`, `rustMask`, `chipsF`, `paintDmg`, `emit`), the 35
///        procedural surface kernels (27 hard-surface + the 8 M4-A fantasy natural / ancient ones), and
///        the periodic Sobel normal pass.
///
/// Porting rules this file obeys (they are what make the result identical to the reference, not merely
/// similar):
///   - **Same maths, same constants, same evaluation order.** Every kernel below is a line-for-line
///     transcription of the reference `surf(vec2 uv)`; only the output device changed (three MRT
///     outputs became three `imageStore`s).
///   - **`smoothstep` is redefined as `sstep`.** The reference shader inverts several edges
///     (`smoothstep(w, w * 0.3, x)`), and the GLSL specification calls an inverted-edge `smoothstep`
///     UNDEFINED — a driver is free to short-circuit it to zero. `sstep` is the polynomial the reference
///     author meant, evaluated in the one well-defined way, so the bake is deterministic across vendors.
///   - **Bindings are the IRHI Set 0 storage-image group** (16 / 17 / 18, `rgba8` == `R8G8B8A8_UNorm`):
///     `16` = Albedo, `17` = ORM, `18` = 16-bit height (`R` high byte, `G` fractional byte). The Sobel
///     pass re-uses `16` as the READ-ONLY height input and `17` as the normal output.
///   - **Push constants are exactly `FPCGBakePushConstants`** (four `vec4`s, 64 B — half the 128 B floor
///     every Mobile-class device guarantees), never a uniform buffer: a bake has no descriptor churn.
///   - **No sRGB storage format.** The albedo is `pow(colour, 1/2.2)`-encoded into an `R8G8B8A8_UNorm`
///     storage image, which is legal on both Vulkan 1.1 and 1.3 (an sRGB format is FORBIDDEN as a
///     storage image). ORM and Normal stay strictly linear.
///   - **`local_size_x = local_size_y = 8`**, so a 128..1024 texture is 16..128 whole workgroups.
#pragma once

#include "PCGMaterialInternal.h"

#include <string>
#include <string_view>

namespace Maho::PCGMaterial::Detail
{

// ── The prologue: bindings, the shared push block, and the two globals a kernel reads ─────────

inline constexpr std::string_view KShaderPrologue = R"GLSL(#version 450

layout(local_size_x = 8, local_size_y = 8) in;

// IRHI Set 0 storage-image group, slots 0..2 -> bindings KStorageImageBindingBase + 0..2 (16, 17, 18).
// `rgba8` == ERHIFormat::R8G8B8A8_UNorm. NEVER an sRGB format: Vulkan forbids an sRGB storage image.
layout(set = 0, binding = 16, rgba8) uniform writeonly image2D uOutAlbedo;
layout(set = 0, binding = 17, rgba8) uniform writeonly image2D uOutOrm;
layout(set = 0, binding = 18, rgba8) uniform writeonly image2D uOutHeight;

layout(push_constant) uniform FPCGBakePushConstants
{
  vec4 uParams; // x = the material knob uP.x (paint damage / metal rust / glass dirt)
  vec4 uTint;   // rgb = LINEAR preset base colour, a = EPCGMaterialTintType as a float
  vec4 uMisc;   // x = seed, y = texel (1/Resolution), z = Resolution, w = Sobel strength uK
  vec4 uScales; // x = roughness scale, y = metalness scale, z = normal scale, w = reserved
};

#define TAU 6.28318530718
#define sat(x) clamp(x, 0.0, 1.0)

// Deterministic replacement for the built-in (see the file banner: inverted edges are used below).
float sstep(float e0, float e1, float x)
{
  float t = clamp((x - e0) / (e1 - e0), 0.0, 1.0);
  return t * t * (3.0 - 2.0 * t);
}
#define smoothstep(e0, e1, x) sstep(e0, e1, x)

// Per-invocation globals (set once in main(); a GLSL global is per-invocation storage).
float uSeed  = 1.0;
float uTexel = 0.00390625;
float uSize  = 256.0;
ivec2 uPix   = ivec2(0);

// sRGB-encoded 0..1 triple -> LINEAR (the reference's `L`).
vec3 L(float r, float g, float b) { return pow(vec3(r, g, b), vec3(2.2)); }
)GLSL";

// ── The noise / mask library (identical to the reference, with `uSeed` as a global) ──────────

inline constexpr std::string_view KNoiseLibrary = R"GLSL(
uvec3 pcg3(uvec3 v)
{
  v = v * 1664525u + 1013904223u;
  v.x += v.y * v.z; v.y += v.z * v.x; v.z += v.x * v.y;
  v ^= v >> 16u;
  v.x += v.y * v.z; v.y += v.z * v.x; v.z += v.x * v.y;
  return v;
}

vec3 h3(vec2 c, vec2 per, float s)
{
  c = mod(c, per);
  return vec3(pcg3(uvec3(uint(c.x + 0.5), uint(c.y + 0.5), uint(s + uSeed)))) * (1.0 / 4294967296.0);
}

float gn(vec2 p, vec2 per, float s)
{
  vec2 i = floor(p), f = p - i;
  vec2 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
  float a = dot(h3(i, per, s).xy * 2.0 - 1.0, f);
  float b = dot(h3(i + vec2(1.0, 0.0), per, s).xy * 2.0 - 1.0, f - vec2(1.0, 0.0));
  float c = dot(h3(i + vec2(0.0, 1.0), per, s).xy * 2.0 - 1.0, f - vec2(0.0, 1.0));
  float d = dot(h3(i + vec2(1.0, 1.0), per, s).xy * 2.0 - 1.0, f - vec2(1.0, 1.0));
  return mix(mix(a, b, u.x), mix(c, d, u.x), u.y);
}

// fractal noise, ~0..1 centred on 0.5 (std ~0.18)
float fbm(vec2 uv, vec2 f, int oct, float s)
{
  float a = 0.5, v = 0.0, t = 0.0;
  for (int i = 0; i < oct; i++)
  {
    v += a * gn(uv * f, f, s + float(i) * 7.0);
    t += a;
    a *= 0.5;
    f *= 2.0;
  }
  return sat(v / t * 1.8 + 0.5);
}

// voronoi: x = F1, y = F2, z = cell random, w = second cell random
vec4 vor(vec2 p, vec2 per, float s)
{
  vec2 i = floor(p), f = p - i;
  float d1 = 9.0, d2 = 9.0;
  vec2 id = vec2(0.0);
  for (int y = -1; y <= 1; y++)
  {
    for (int x = -1; x <= 1; x++)
    {
      vec2 o = vec2(float(x), float(y));
      vec3 r = h3(i + o, per, s);
      vec2 d = o + r.xy - f;
      float dd = dot(d, d);
      if (dd < d1) { d2 = d1; d1 = dd; id = vec2(r.z, fract(r.z * 37.0 + r.x * 11.0)); }
      else if (dd < d2) { d2 = dd; }
    }
  }
  return vec4(sqrt(d1), sqrt(d2), id);
}

// scattered straight scratches: f cells per tile, w half-width (cells), base angle + spread, density
float scr(vec2 uv, float f, float s, float w, float ang, float spread, float dens)
{
  vec2 p = uv * f;
  vec2 i = floor(p);
  vec2 fr = p - i;
  float m = 0.0;
  for (int y = -1; y <= 1; y++)
  {
    for (int x = -1; x <= 1; x++)
    {
      vec2 o = vec2(float(x), float(y));
      vec3 r = h3(i + o, vec2(f), s);
      vec3 r2 = h3(i + o, vec2(f), s + 31.0);
      vec2 c = o + r.xy - fr;
      float a = ang + (r.z - 0.5) * spread;
      vec2 dir = vec2(cos(a), sin(a));
      float al = dot(c, dir), ac = dot(c, vec2(-dir.y, dir.x));
      float len = 0.15 + r2.x * 0.8;
      m = max(m, smoothstep(w, w * 0.3, abs(ac)) * smoothstep(len, len * 0.7, abs(al))
                 * step(r2.y, dens) * (0.35 + 0.65 * r2.z));
    }
  }
  return m;
}

// soft, grainy rust patch mask: f = patch frequency, th = threshold (higher = rarer)
float rustMask(vec2 uv, vec2 f, float th, float s)
{
  float n = fbm(uv, f, 5, s), g = fbm(uv, f * 14.0, 3, s + 50.0);
  return smoothstep(th, th + 0.14, n + (g - 0.5) * 0.3) * (0.5 + 0.5 * g);
}

// ---- shared paint damage model ----
float chipsF(vec2 uv, vec2 f, float s, float dens, float rmax)
{
  vec4 v = vor(uv * f, f, s);
  float e = fbm(uv, f * 3.0, 3, s + 3.0) - 0.5;
  float r = rmax * (0.25 + 0.75 * v.w);
  return step(v.z, dens) * smoothstep(r, r * 0.55, v.x + e * 0.6);
}

// chip: 0 = intact paint .. 1 = through to substrate; stain: thin oxide halo;
// run: rust run below damage (-V is down)
void paintDmg(vec2 uv, float amt, out float chip, out float stain, out float run)
{
  float wearN = fbm(uv, vec2(3.0), 6, 21.0);
  float zone = smoothstep(0.58, 0.82, fbm(uv, vec2(2.0), 3, 22.0)); // damage clusters; most is clean
  float dn = (0.012 + 0.085 * zone) * (0.5 + amt);
  float c1 = chipsF(uv, vec2(20.0, 11.0), 23.0, dn, 0.24);           // vertically stretched flakes
  float c2 = chipsF(uv, vec2(64.0, 40.0), 24.0, dn * 1.6, 0.34);
  float th = 0.925 - 0.06 * amt;
  float c3 = smoothstep(th, th + 0.03, wearN + (fbm(uv, vec2(40.0), 3, 25.0) - 0.5) * 0.12);
  float s1 = scr(uv, 5.0, 26.0, 0.0035, 0.0, 0.4, 0.2 + 0.25 * amt);
  float s2 = scr(uv, 16.0, 27.0, 0.009, 1.57, 0.5, 0.12 + 0.2 * amt);
  float sbreak = smoothstep(0.4, 0.65, fbm(uv, vec2(50.0), 2, 28.0));
  chip = sat(max(max(c1, c2), max(c3, max(s1, s2) * sbreak)));
  vec4 v = vor(uv * vec2(20.0, 11.0), vec2(20.0, 11.0), 23.0);
  float b1 = step(v.z, dn) * smoothstep(0.42, 0.14, v.x) * (0.3 + 0.7 * v.w);
  float bn = fbm(uv, vec2(36.0), 4, 29.0);
  stain = sat(max(b1 * smoothstep(0.4, 0.7, bn) * 0.8,
                  smoothstep(th - 0.03, th + 0.02, wearN) * smoothstep(0.4, 0.7, bn) * 0.7));
  float streak = fbm(uv, vec2(120.0, 1.0), 3, 30.0);
  float rr = 0.0;
  for (int i = 1; i <= 4; i++)
  {
    vec2 q = uv + vec2(0.0, float(i) * 0.034);
    float src = max(chipsF(q, vec2(20.0, 11.0), 23.0, dn, 0.24),
                    smoothstep(th, th + 0.03, fbm(q, vec2(3.0), 6, 21.0)));
    rr = max(rr, src * (1.0 - float(i) / 5.0));
  }
  run = rr * smoothstep(0.5, 0.78, streak);
}
)GLSL";

// ── `emit`: the four preset tint recipes + the three image stores ───────────────────────────

inline constexpr std::string_view KEmitLibrary = R"GLSL(
// Writes the three targets for the current invocation.
//
// Albedo encoding (the authoritative contract, mirrored by `IPCGMaterial.h`): sRGB-GAMMA-ENCODED RGB
// (`pow(colour, 1/2.2)`) plus LINEAR alpha, into an R8G8B8A8_UNorm storage image. ORM and Normal stay
// strictly LINEAR. `Tint.a` selects one of the four preset recipes, exactly like the reference material
// factory (`SL_TINT` 0..3).
void emit(vec3 c, float a, float h, float ao, float r, float m)
{
  float cov = sat(a);
  vec3  tint = uTint.rgb;
  int   tintType = int(uTint.a + 0.5);
  vec3  col = c;
  float alpha = cov;
  if (tintType == 1)
  {
    // paint overlay: the baked rgb is the overlay, the baked alpha the paint coverage
    col = clamp(c, 0.0, 1.0) + tint * cov;
  }
  else if (tintType == 2)
  {
    // luminance-preserving painted concrete
    float lum = clamp(dot(c, vec3(0.3333)) / 0.19, 0.55, 1.35);
    col = mix(c, tint * lum, cov * 0.96);
  }
  else if (tintType == 3)
  {
    // full RGBA multiply (glass / alpha-cut wire)
    col = c * tint;
    alpha = sat(cov * uTint.a);
  }
  else
  {
    col = c * tint;
  }

  vec3  encoded = pow(clamp(col, 0.0, 1.0), vec3(1.0 / 2.2));
  imageStore(uOutAlbedo, uPix, vec4(encoded, clamp(alpha, 0.0, 1.0)));
  imageStore(uOutOrm, uPix,
    vec4(sat(ao), clamp(r * uScales.x, 0.03, 1.0), sat(m * uScales.y), 1.0));

  // 16-bit height packed into two 8-bit channels, exactly like the reference MRT output:
  // R = floor(h * 255) / 255 (the high byte), G = the normalized fraction (decoded as r + g / 255).
  float hh = sat(h) * 255.0;
  float fl = floor(hh);
  imageStore(uOutHeight, uPix, vec4(fl / 255.0, hh - fl, 0.0, 1.0));
}
)GLSL";

// ── The shared paint damage block (paint / hazard), hoisted into one function ───────────────

inline constexpr std::string_view KPaintCommonLibrary = R"GLSL(
// The reference's inline `n3` block, hoisted into one function (the damage model's three outputs come
// in as arguments — in the reference they were locals of `surf`, which GLSL cannot reach across a call).
void paintCommon(vec2 uv, float shade, float baseR, float chip, float stain, float run,
                 out vec3 nt, out float ta, out float h, out float ao, out float r, out float m)
{
  float fine  = fbm(uv, vec2(260.0), 2, 1.0);
  float mid   = fbm(uv, vec2(16.0), 4, 2.0);
  float big   = fbm(uv, vec2(2.0), 4, 3.0);
  float chalk = smoothstep(0.3, 0.8, fbm(uv, vec2(1.0, 2.0), 4, 4.0));
  float dirt  = smoothstep(0.42, 0.85, fbm(uv, vec2(3.0, 2.0), 5, 5.0));
  float vs1 = fbm(uv, vec2(70.0, 1.0), 3, 6.0);
  float vs2 = fbm(uv, vec2(22.0, 1.0), 3, 16.0);
  float vs3 = fbm(uv, vec2(9.0, 2.0), 3, 17.0);
  float steel  = smoothstep(0.55, 0.8, chip);
  float primer = smoothstep(0.15, 0.4, chip) * (1.0 - steel);
  float rustN = fbm(uv, vec2(60.0), 4, 7.0);
  float fresh = steel * smoothstep(0.78, 0.86, fbm(uv, vec2(25.0), 3, 8.0));
  vec3 rustC = mix(L(0.2, 0.135, 0.105), L(0.36, 0.23, 0.15), rustN);
  rustC = mix(rustC, L(0.5, 0.33, 0.18), smoothstep(0.7, 0.95, fbm(uv, vec2(120.0), 2, 9.0)) * 0.5);
  nt = vec3(0.0);
  ta = shade * (0.9 + 0.2 * (mid - 0.5) + 0.2 * (big - 0.5));
  // dirt film: broad grime + fine and broad vertical wash streaks
  float df = sat(dirt * 0.3 + smoothstep(0.55, 0.85, vs1) * 0.3 * (0.4 + dirt)
               + smoothstep(0.55, 0.8, vs2) * 0.38 * (0.3 + dirt)
               + smoothstep(0.5, 0.8, vs3) * 0.2);
  float clean = smoothstep(0.6, 0.85, 1.0 - vs2) * 0.5; // rain-washed lighter streaks
  float rs = sat(stain * 0.7 + run * 0.85);
  ta *= 1.0 + clean * 0.08 - chalk * 0.06;
  OV(vec3(0.72), chalk * 0.075 + clean * 0.02);
  OV(L(0.24, 0.22, 0.19), df * 0.42);
  OV(mix(L(0.3, 0.2, 0.14), L(0.44, 0.28, 0.16), rustN), rs * 0.5);
  OV(mix(L(0.5, 0.25, 0.2), L(0.55, 0.54, 0.5), 0.35), primer);
  OV(rustC, steel);
  OV(L(0.55, 0.55, 0.57), fresh);
  h = 0.62 + (fine - 0.5) * 0.05 + (mid - 0.5) * 0.04;
  h = mix(h, 0.5, primer);
  h = mix(h, 0.36 + rustN * 0.14, steel);
  h += rs * 0.02 * rustN;
  r = baseR + chalk * 0.26 + df * 0.3 - clean * 0.06 + (mid - 0.5) * 0.14 + (big - 0.5) * 0.1;
  r = mix(r, 0.75, primer);
  r = mix(r, 0.92, steel);
  r = mix(r, 0.35, fresh);
  r = mix(r, 0.72, rs * 0.6);
  m = fresh * 0.95 + (steel - fresh) * 0.15;
  ao = 1.0 - steel * 0.25 - primer * 0.1;
}
)GLSL";

// ── The 27 procedural kernels ───────────────────────────────────────────────────────────────

inline constexpr std::string_view KSurfAsphalt = R"GLSL(
void surf(vec2 uv)
{
  vec4 a = vor(uv * 110.0, vec2(110.0), 1.0);
  vec4 b = vor(uv * 230.0 + 3.0, vec2(230.0), 2.0);
  float big = fbm(uv, vec2(3.0), 4, 5.0), mid = fbm(uv, vec2(24.0), 4, 6.0);
  float fine = fbm(uv, vec2(300.0), 2, 7.0);
  float jag = fbm(uv, vec2(420.0), 2, 8.0) - 0.5;
  float sa = smoothstep(0.46, 0.3, a.x + jag * 0.3 - (a.y - a.x) * 0.2 + (1.0 - a.w) * 0.12)
           * step(a.z, 0.62);
  float sb = smoothstep(0.46, 0.3, b.x + jag * 0.2 + (1.0 - b.w) * 0.15) * step(b.z, 0.85);
  float h = max(sa * (0.45 + 0.55 * a.w), sb * 0.5 * (0.5 + 0.5 * b.w));
  h = h * 0.6 + fine * 0.3 + mid * 0.1;
  float wearK = smoothstep(0.3, 0.7, big);
  float stone = sat(max(sa, sb * 0.8));
  vec3 stA = mix(L(0.28, 0.28, 0.29), L(0.45, 0.43, 0.41), a.w);
  stA = mix(stA, L(0.42, 0.35, 0.28), step(0.9, a.z * 0.5 + a.w * 0.6));
  vec3 stB = mix(L(0.26, 0.26, 0.28), L(0.44, 0.43, 0.42), b.w);
  vec3 col = L(0.13, 0.13, 0.135) * (0.8 + 0.4 * mid);
  col = mix(col, stB, sb * 0.7 * (0.45 + 0.55 * wearK));
  col = mix(col, stA, sa * (0.5 + 0.45 * wearK));
  col *= 0.8 + 0.4 * big;
  float cn = fbm(uv + vec2(0.13, 0.4), vec2(2.0), 3, 9.0);
  float band = smoothstep(0.016, 0.009, abs(cn - 0.5) + (fbm(uv, vec2(70.0), 2, 13.0) - 0.5) * 0.008)
             * smoothstep(0.4, 0.6, fbm(uv, vec2(2.0), 2, 12.0));
  col = mix(col, L(0.075, 0.075, 0.08), band * 0.93);
  h = mix(h, 0.74 + fine * 0.05 + sa * 0.04, band * 0.88);
  float r = mix(0.93, 0.74, stone * (0.4 + 0.6 * wearK));
  r = mix(r, 0.36, band);
  float oil = smoothstep(0.72, 0.86, fbm(uv + 0.5, vec2(5.0), 4, 14.0));
  col *= 1.0 - oil * 0.45;
  r = mix(r, 0.5, oil * 0.6);
  emit(col, 1.0, h, mix(0.55, 1.0, smoothstep(0.0, 0.6, h)), r, 0.0);
}
)GLSL";

inline constexpr std::string_view KSurfConcrete = R"GLSL(
void surf(vec2 uv)
{
  float big = fbm(uv, vec2(2.0), 5, 1.0), mid = fbm(uv, vec2(12.0), 5, 2.0);
  float fine = fbm(uv, vec2(180.0), 3, 3.0);
  float form = fbm(uv, vec2(2.0, 7.0), 5, 4.0);
  vec4 po = vor(uv * 70.0, vec2(70.0), 5.0);
  float pore = step(po.z, 0.35) * smoothstep(0.16 * po.w + 0.03, 0.02, po.x);
  vec4 po2 = vor(uv * 260.0, vec2(260.0), 6.0);
  float pore2 = step(po2.z, 0.5) * smoothstep(0.3 * po2.w, 0.05, po2.x);
  vec2 wu = uv + (vec2(fbm(uv, vec2(6.0), 3, 7.0), fbm(uv, vec2(6.0), 3, 8.0)) - 0.5) * 0.12
          + (vec2(fbm(uv, vec2(48.0), 3, 17.0), fbm(uv, vec2(48.0), 3, 18.0)) - 0.5) * 0.022;
  vec4 cr = vor(wu * 3.0, vec2(3.0), 9.0);
  float crack = smoothstep(0.0045, 0.0012, cr.y - cr.x) * smoothstep(0.45, 0.6, fbm(uv, vec2(3.0), 2, 10.0));
  float chip = smoothstep(0.83, 0.87, fbm(uv, vec2(7.0), 4, 11.0) + (fine - 0.5) * 0.08 + (mid - 0.5) * 0.06);
  vec4 ag = vor(uv * 140.0, vec2(140.0), 12.0);
  float stone = smoothstep(0.5, 0.3, ag.x) * step(ag.z, 0.6);
  vec2 dj = min(uv, 1.0 - uv);
  float jd = min(dj.x, dj.y);
  float joint = smoothstep(0.0022, 0.0012, jd);
  float jstain = smoothstep(0.07, 0.0, jd + (mid - 0.5) * 0.04);
  float h = 0.6 + (mid - 0.5) * 0.25 + (fine - 0.5) * 0.12 + (form - 0.5) * 0.06;
  h -= pore * 0.35 + pore2 * 0.08 + crack * 0.2;
  h = mix(h, 0.42 + stone * 0.12 + fine * 0.08, chip);
  h = mix(h, 0.05, joint);
  vec3 col = L(0.53, 0.52, 0.49) * (0.72 + 0.4 * big + 0.22 * (mid - 0.5) + 0.08 * (form - 0.5));
  col *= mix(vec3(1.04, 1.0, 0.94), vec3(0.95, 1.0, 1.05), fbm(uv, vec2(3.0), 3, 13.0));
  float st = smoothstep(0.55, 0.8, fbm(uv, vec2(4.0), 5, 14.0));
  col *= 1.0 - st * 0.3;
  float ef = smoothstep(0.66, 0.85, fbm(uv, vec2(5.0), 4, 15.0)) * sat(fine * 1.6 - 0.2);
  col = mix(col, L(0.68, 0.67, 0.64), ef * 0.22);
  col *= 1.0 - pore * 0.5 - pore2 * 0.2 - crack * 0.6;
  vec3 agc = mix(L(0.38, 0.37, 0.35), L(0.54, 0.52, 0.47), ag.w);
  agc = mix(agc, L(0.46, 0.41, 0.34), step(0.45, ag.z));
  col = mix(col, mix(L(0.4, 0.39, 0.37) * (0.8 + 0.4 * fine), agc, stone * 0.8), chip);
  col *= 1.0 - jstain * 0.25;
  col = mix(col, L(0.1, 0.1, 0.1), joint);
  float r = 0.82 + (mid - 0.5) * 0.2 - (form - 0.5) * 0.15;
  r = mix(r, 0.95, chip);
  r = mix(r, 0.62, st * 0.3);
  float ao = 1.0 - pore * 0.5 - crack * 0.5 - joint * 0.6 - chip * 0.15;
  float pa = smoothstep(0.40, 0.47, fbm(uv, vec2(9.0), 5, 16.0) + (mid - 0.5) * 0.2)
           * (1.0 - chip) * (1.0 - crack) * (1.0 - pore);
  emit(col, pa, h, ao, r, 0.0);
}
)GLSL";

inline constexpr std::string_view KSurfBrick = R"GLSL(
void surf(vec2 uv)
{
  float rows = 24.0, cols = 8.0;
  float y = uv.y * rows;
  float row = floor(y);
  float x = uv.x * cols + 0.5 * mod(row, 2.0);
  float cl = floor(x);
  vec2 f = vec2(fract(x), fract(y));
  vec3 id = h3(vec2(cl, row), vec2(cols, rows), 1.0);
  float ed = fbm(uv, vec2(60.0), 3, 2.0);
  vec2 d = min(f, 1.0 - f) * vec2(225.0, 75.0);
  float mort = 5.0 + (ed - 0.5) * 5.0;
  float dm = min(d.x, d.y);
  float brick = smoothstep(mort, mort + 3.0, dm);
  float fine = fbm(uv, vec2(200.0), 3, 3.0), mid = fbm(uv, vec2(30.0), 4, 4.0);
  vec3 c = mix(L(0.52, 0.27, 0.2), L(0.42, 0.2, 0.15), id.x);
  c = mix(c, L(0.3, 0.17, 0.15), smoothstep(0.75, 1.0, id.y));
  c = mix(c, L(0.58, 0.38, 0.26), smoothstep(0.85, 1.0, id.z));
  c *= (0.8 + 0.4 * mid) * (0.9 + 0.2 * fine);
  float pit = smoothstep(0.7, 0.8, fbm(uv, vec2(90.0), 3, 5.0));
  c *= 1.0 - pit * 0.35;
  vec3 mc = L(0.5, 0.48, 0.44) * (0.75 + 0.5 * fine);
  float soot = smoothstep(0.5, 0.8, fbm(uv, vec2(3.0), 4, 6.0));
  vec3 col = mix(mc, c, brick) * (1.0 - soot * 0.35);
  float ef = smoothstep(0.7, 0.85, fbm(uv, vec2(5.0), 4, 7.0)) * brick;
  col = mix(col, L(0.7, 0.68, 0.64), ef * 0.3);
  float h = mix(0.25 + fine * 0.1,
                0.7 + (mid - 0.5) * 0.15 + (fine - 0.5) * 0.1 - pit * 0.2 + (id.x - 0.5) * 0.12, brick);
  emit(col, 1.0, h, mix(0.6, 1.0, brick) * (1.0 - pit * 0.3),
       mix(0.95, 0.86 + (mid - 0.5) * 0.15, brick), 0.0);
}
)GLSL";

inline constexpr std::string_view KSurfEpoxy = R"GLSL(
void surf(vec2 uv)
{
  float big = fbm(uv, vec2(3.0), 5, 1.0), mid = fbm(uv, vec2(20.0), 4, 2.0);
  float fine = fbm(uv, vec2(250.0), 2, 3.0), mott = fbm(uv, vec2(9.0), 5, 11.0);
  vec3 col = L(0.41, 0.445, 0.435) * (0.78 + 0.3 * big + 0.22 * (mott - 0.5));
  col *= mix(vec3(1.03, 1.0, 0.97), vec3(0.95, 1.0, 1.03), fbm(uv, vec2(2.0), 3, 19.0));
  vec4 ag = vor(uv * 180.0, vec2(180.0), 12.0);
  col *= 1.0 + (ag.w - 0.5) * 0.14 * smoothstep(0.5, 0.2, ag.x);
  float gloss = smoothstep(0.35, 0.62, fbm(uv, vec2(5.0), 5, 4.0));      // sealer still intact
  float lane = smoothstep(0.35, 0.65, fbm(uv, vec2(1.0, 3.0), 3, 13.0)); // traffic lanes worn matt
  float worn = sat(1.0 - gloss * 0.85 + lane * 0.45 - 0.15);
  float sc1 = scr(uv, 14.0, 5.0, 0.012, 0.5, 6.3, 0.7), sc2 = scr(uv, 40.0, 6.0, 0.02, 0.0, 6.3, 0.5);
  float t1 = abs(uv.y - 0.31 - 0.06 * sin(uv.x * TAU));
  float t2 = abs(uv.x - 0.62 - 0.09 * sin(uv.y * TAU + 1.0));
  float t3 = abs(uv.y - 0.74 - 0.1 * sin(uv.x * TAU * 2.0 + 2.0));
  float t4 = abs(uv.x - 0.2 - 0.05 * sin(uv.y * TAU + 4.0));
  float tread = 0.6 + 0.4 * sin((uv.x + uv.y) * TAU * 90.0);
  float tm = smoothstep(0.022, 0.016, t1) * smoothstep(0.35, 0.6, fbm(uv, vec2(8.0), 3, 7.0))
           + smoothstep(0.02, 0.014, t2) * smoothstep(0.4, 0.65, fbm(uv, vec2(6.0), 3, 8.0))
           + smoothstep(0.026, 0.018, t3) * smoothstep(0.45, 0.7, fbm(uv, vec2(5.0), 3, 14.0))
           + smoothstep(0.018, 0.012, t4) * smoothstep(0.4, 0.65, fbm(uv, vec2(7.0), 3, 15.0));
  tm = sat(tm * tread);
  col = mix(col, L(0.1, 0.1, 0.105), tm * 0.75);
  col *= 1.0 - worn * 0.1;
  col = mix(col, col * 1.25, sc1 * 0.4);
  float dirt = smoothstep(0.55, 0.85, fbm(uv, vec2(2.0), 4, 9.0));
  col = mix(col, L(0.3, 0.29, 0.26), dirt * 0.3);
  float r = mix(0.1, 0.52, worn) + sc1 * 0.2 + sc2 * 0.15 + tm * 0.3 + dirt * 0.2
          + (mid - 0.5) * 0.12 + (mott - 0.5) * 0.1;
  float h = 0.5 + (fine - 0.5) * 0.05 + (mid - 0.5) * 0.06 - sc1 * 0.2 - sc2 * 0.08
          + tm * 0.05 + (gloss - 0.5) * 0.03;
  float chip = smoothstep(0.87, 0.9, fbm(uv, vec2(14.0), 5, 10.0) + (fine - 0.5) * 0.06);
  col = mix(col, L(0.44, 0.44, 0.43) * (0.75 + 0.5 * fine), chip);
  h -= chip * 0.3;
  r = mix(r, 0.85, chip);
  emit(col, 1.0, h, 1.0 - chip * 0.2, r, 0.0);
}
)GLSL";

inline constexpr std::string_view KSurfPaint = R"GLSL(
void surf(vec2 uv)
{
  float chip, stain, run;
  paintDmg(uv, uParams.x, chip, stain, run);
  vec3 nt; float ta, h, ao, r, m;
  paintCommon(uv, 0.8, 0.40, chip, stain, run, nt, ta, h, ao, r, m);
  emit(nt, ta, h, ao, r, m);
}
)GLSL";

inline constexpr std::string_view KSurfHazard = R"GLSL(
void surf(vec2 uv)
{
  float chip, stain, run;
  paintDmg(uv, 1.4, chip, stain, run);
  vec3 nt; float ta, h, ao, r, m;
  paintCommon(uv, 1.0, 0.5, chip, stain, run, nt, ta, h, ao, r, m);
  float s = fract((uv.x + uv.y) * 5.0);
  float yel = smoothstep(0.244, 0.256,
    abs(s - 0.5) + (fbm(uv, vec2(80.0), 2, 41.0) - 0.5) * 0.02);
  vec3 pc = mix(L(0.1, 0.1, 0.11), L(0.86, 0.66, 0.1), yel);
  emit(nt + pc * ta, 1.0, h, ao, r, m);
}
)GLSL";

inline constexpr std::string_view KSurfHull = R"GLSL(
void surf(vec2 uv)
{
  float ry = uv.y * 2.0;
  float row = floor(ry);
  float fy = fract(ry);
  float sx = fract(uv.x + 0.5 * mod(row, 2.0));
  float dh = min(fy, 1.0 - fy) * 2.0, dv = min(sx, 1.0 - sx) * 4.0;
  float dseam = min(dh, dv);
  float wn = fbm(uv, vec2(200.0), 2, 1.0);
  float bead = smoothstep(0.012, 0.004, dseam + (wn - 0.5) * 0.004);
  float ripple = 0.75 + 0.25 * sin((uv.x + uv.y) * TAU * 400.0);
  float dish = cos(uv.x * TAU * 8.0) * 0.5 + 0.5;
  float big = fbm(uv, vec2(2.0), 4, 2.0), mid = fbm(uv, vec2(14.0), 4, 3.0);
  float fine = fbm(uv, vec2(220.0), 2, 4.0);
  float roller = fbm(uv, vec2(120.0, 30.0), 3, 5.0);
  float seamK = smoothstep(0.12, 0.0, dseam);
  float pit = fbm(uv, vec2(70.0), 4, 7.0);
  float rust = smoothstep(0.72, 0.79, fbm(uv, vec2(10.0), 5, 6.0) + seamK * 0.2);
  rust *= smoothstep(0.3, 0.5, pit + rust * 0.3);
  float streak = fbm(uv, vec2(110.0, 1.0), 3, 8.0);
  float wp = 0.0;
  for (int i = 1; i <= 4; i++)
  {
    vec2 q = uv + vec2(0.0, float(i) * 0.03);
    float qy = fract(q.y * 2.0);
    float qs = smoothstep(0.02, 0.0, min(qy, 1.0 - qy) * 2.0);
    float qr = smoothstep(0.72, 0.79, fbm(q, vec2(10.0), 5, 6.0));
    wp = max(wp, max(qs * 0.7, qr) * (1.0 - float(i) / 5.0));
  }
  float weep = wp * smoothstep(0.4, 0.75, streak);
  float salt = smoothstep(0.6, 0.85, fbm(uv, vec2(3.0, 9.0), 4, 9.0));
  vec3 nt = vec3(0.0);
  float ta = 0.82 * (0.88 + 0.2 * (big - 0.5) + 0.14 * (mid - 0.5) + 0.08 * (roller - 0.5));
  OV(vec3(0.6), salt * 0.025 * (0.5 + roller));
  OV(L(0.45, 0.27, 0.14), weep * 0.7);
  OV(mix(L(0.25, 0.16, 0.11), L(0.5, 0.31, 0.17), pit), rust);
  float h = 0.5 + (roller - 0.5) * 0.05 + (fine - 0.5) * 0.03 + bead * 0.35 * ripple
          + (dish - 0.5) * 0.1 - rust * 0.08 * (1.0 - pit);
  float r = 0.5 + (mid - 0.5) * 0.15 + salt * 0.2;
  r = mix(r, 0.9, rust);
  r = mix(r, 0.7, weep * 0.5);
  emit(nt, ta, h, 1.0 - rust * 0.2 - smoothstep(0.03, 0.012, dseam) * (1.0 - bead) * 0.3, r,
       rust * 0.1);
}
)GLSL";

inline constexpr std::string_view KSurfGalv = R"GLSL(
void surf(vec2 uv)
{
  vec2 wu = uv + (vec2(fbm(uv, vec2(8.0), 2, 1.0), fbm(uv, vec2(8.0), 2, 2.0)) - 0.5) * 0.03;
  vec4 a = vor(wu * 22.0, vec2(22.0), 3.0);
  vec4 b = vor(wu * 50.0 + 1.5, vec2(50.0), 4.0);
  float sp = mix(a.w, b.w, 0.35);
  float edge = smoothstep(0.0, 0.08, a.y - a.x);
  float big = fbm(uv, vec2(2.0), 4, 5.0), fine = fbm(uv, vec2(200.0), 2, 6.0);
  float mid = fbm(uv, vec2(20.0), 4, 7.0);
  vec3 col = vec3(0.56, 0.58, 0.6) * (0.72 + 0.4 * sp) * (0.92 + 0.16 * big);
  float wr = smoothstep(0.55, 0.85, fbm(uv, vec2(6.0), 5, 8.0))
           * (0.4 + 0.6 * fbm(uv, vec2(90.0), 3, 10.0));
  col = mix(col, L(0.74, 0.74, 0.72), wr * 0.4);
  float rs = rustMask(uv, vec2(9.0), 0.8, 9.0);
  col = mix(col, L(0.42, 0.27, 0.16) * (0.7 + 0.6 * fine), rs);
  float r = 0.3 + 0.28 * sp + (mid - 0.5) * 0.15 + wr * 0.3;
  r = mix(r, 0.9, rs);
  float h = 0.5 + (sp - 0.5) * 0.08 * edge + (fine - 0.5) * 0.04 + wr * 0.05 * fine
          - (1.0 - edge) * 0.03;
  emit(col, 1.0, h, 1.0, r, 1.0 - wr * 0.45 - rs * 0.9);
}
)GLSL";

inline constexpr std::string_view KSurfMetal = R"GLSL(
void surf(vec2 uv)
{
  float big = fbm(uv, vec2(2.0), 5, 1.0), mid = fbm(uv, vec2(18.0), 4, 2.0);
  float fine = fbm(uv, vec2(240.0), 2, 3.0);
  float smudge = fbm(uv, vec2(5.0, 7.0), 5, 4.0);
  float s1 = scr(uv, 9.0, 5.0, 0.006, 0.2, 6.3, 0.6), s2 = scr(uv, 30.0, 6.0, 0.012, 1.0, 6.3, 0.5);
  float s3 = scr(uv, 70.0, 7.0, 0.03, 2.0, 6.3, 0.4);
  float sc = sat(max(s1, max(s2 * 0.8, s3 * 0.5)));
  float rust = rustMask(uv, vec2(12.0), 0.74, 8.0) * uParams.x;
  float scale_ = smoothstep(0.4, 0.7, fbm(uv, vec2(7.0), 4, 10.0));
  vec3 nt = vec3(0.0);
  float ta = 0.95 * (0.85 + 0.2 * (big - 0.5) + 0.16 * (mid - 0.5)) * (1.0 - scale_ * 0.18);
  OV(vec3(0.55, 0.56, 0.58), sc * 0.3);
  OV(mix(L(0.27, 0.17, 0.12), L(0.5, 0.31, 0.17), fbm(uv, vec2(90.0), 3, 11.0)), rust);
  float r = 0.42 + (smudge - 0.5) * 0.3 + (mid - 0.5) * 0.1 - sc * 0.15 + scale_ * 0.08;
  r = mix(r, 0.9, rust);
  float h = 0.5 + (fine - 0.5) * 0.04 + (mid - 0.5) * 0.04 - sc * 0.12 + rust * 0.08 * fine;
  emit(nt, ta, h, 1.0 - rust * 0.2, r, 1.0 - rust * 0.85);
}
)GLSL";

inline constexpr std::string_view KSurfBrushed = R"GLSL(
void surf(vec2 uv)
{
  float l1 = fbm(uv, vec2(2.0, 300.0), 3, 1.0), l2 = fbm(uv, vec2(6.0, 120.0), 3, 2.0);
  float l3 = fbm(uv, vec2(1.0, 500.0), 2, 12.0);
  float big = fbm(uv, vec2(3.0), 4, 3.0), smudge = fbm(uv, vec2(6.0), 5, 4.0);
  float sc = scr(uv, 12.0, 5.0, 0.008, 0.6, 6.3, 0.4);
  float tar = smoothstep(0.45, 0.9, fbm(uv, vec2(5.0), 5, 6.0));
  vec3 nt = vec3(0.0);
  float ta = 0.95 * (0.82 + 0.16 * (l1 - 0.5) + 0.14 * (l2 - 0.5) + 0.1 * (big - 0.5))
           * (1.0 - tar * 0.13);
  OV(vec3(0.7), sc * 0.2);
  float r = 0.3 + (l1 - 0.5) * 0.2 + (smudge - 0.5) * 0.2 + tar * 0.18 - sc * 0.08;
  float h = 0.5 + (l1 - 0.5) * 0.2 + (l3 - 0.5) * 0.2 + (l2 - 0.5) * 0.1 - sc * 0.2;
  emit(nt, ta, h, 1.0, r, 1.0);
}
)GLSL";

inline constexpr std::string_view KSurfRust = R"GLSL(
void surf(vec2 uv)
{
  vec2 wu = uv + (vec2(fbm(uv, vec2(5.0), 3, 1.0), fbm(uv, vec2(5.0), 3, 2.0)) - 0.5) * 0.08;
  float n = fbm(wu, vec2(6.0), 7, 3.0);
  float fl = fbm(wu, vec2(11.0), 6, 4.0);
  float tf = fract(fl * 4.0);
  float layer = floor(fl * 4.0) / 4.0 + smoothstep(0.0, 0.45, tf) * 0.25;
  float flakeEdge = smoothstep(0.1, 0.0, tf) * smoothstep(0.4, 0.6, fbm(uv, vec2(9.0), 3, 14.0));
  vec4 pv = vor(uv * 70.0, vec2(70.0), 5.0);
  float pit = step(pv.z, 0.5) * smoothstep(0.35 * pv.w + 0.05, 0.03, pv.x);
  vec4 pv2 = vor(uv * 190.0, vec2(190.0), 15.0);
  float speck = smoothstep(0.35, 0.1, pv2.x) * step(pv2.z, 0.4);
  float grain = fbm(uv, vec2(220.0), 3, 6.0);
  float scaleI = smoothstep(0.75, 0.8, fbm(wu, vec2(4.0), 5, 7.0) + (grain - 0.5) * 0.1);
  float h = 0.25 + layer * 0.4 + (n - 0.5) * 0.3 + (grain - 0.5) * 0.14 - pit * 0.2 + speck * 0.04;
  h = mix(h, 0.8 + (grain - 0.5) * 0.04, scaleI);
  float t = sat(layer * 0.5 + n * 0.55 + (grain - 0.5) * 0.35);
  vec3 c = mix(L(0.26, 0.17, 0.13), L(0.4, 0.25, 0.16), smoothstep(0.25, 0.6, t));
  float bloom = smoothstep(0.55, 0.85, fbm(uv, vec2(7.0), 5, 8.0));
  c = mix(c, L(0.55, 0.34, 0.17), bloom * (0.35 + 0.65 * smoothstep(0.4, 0.7, t)));
  c = mix(c, L(0.62, 0.45, 0.25), smoothstep(0.7, 0.95, fbm(uv, vec2(34.0), 4, 18.0)) * 0.4);
  c = mix(c, L(0.2, 0.14, 0.12), sat(flakeEdge * 0.6 + pit * 0.7));
  c *= (0.8 + 0.4 * grain) * (0.9 + 0.2 * speck);
  float streak = fbm(uv, vec2(60.0, 2.0), 3, 9.0);
  c = mix(c, L(0.5, 0.31, 0.17), smoothstep(0.55, 0.8, streak) * 0.2);
  c = mix(c, L(0.3, 0.3, 0.33) * (0.8 + 0.4 * grain), scaleI);
  float r = 0.9 + (grain - 0.5) * 0.15 - bloom * 0.06;
  r = mix(r, 0.55, scaleI);
  emit(c, 1.0, h, 1.0 - pit * 0.4 - flakeEdge * 0.25, r, scaleI * 0.35);
}
)GLSL";

inline constexpr std::string_view KSurfDiamond = R"GLSL(
void surf(vec2 uv)
{
  vec2 p = uv * 12.0;
  vec2 i = floor(p);
  vec2 q = fract(p) - 0.5;
  float par = mod(i.x + i.y, 2.0);
  vec2 d = (par < 0.5 ? vec2(q.x + q.y, q.x - q.y) : vec2(q.x - q.y, q.x + q.y)) * 0.7071;
  float e = length(d * vec2(1.0 / 0.46, 1.0 / 0.13));
  float loz = smoothstep(1.0, 0.55, e), top = smoothstep(0.75, 0.4, e);
  float big = fbm(uv, vec2(2.0), 4, 1.0), mid = fbm(uv, vec2(16.0), 4, 2.0);
  float fine = fbm(uv, vec2(200.0), 2, 3.0);
  float wear = smoothstep(0.3, 0.7, big);
  float grime = (1.0 - loz) * smoothstep(0.3, 0.65, fbm(uv, vec2(8.0), 4, 4.0));
  float sc = scr(uv, 20.0, 5.0, 0.02, 0.0, 6.3, 0.5);
  vec3 col = vec3(0.42, 0.43, 0.45) * (0.85 + 0.3 * (mid - 0.5));
  col = mix(col, vec3(0.68, 0.69, 0.7), top * (0.4 + 0.6 * wear));
  col = mix(col, L(0.22, 0.19, 0.16), grime * 0.8);
  float rust = smoothstep(0.7, 0.86, fbm(uv, vec2(10.0), 5, 6.0) + (fine - 0.5) * 0.12)
             * (1.0 - top) * (0.6 + 0.4 * fine);
  col = mix(col, L(0.42, 0.27, 0.16) * (0.7 + 0.6 * fine), rust);
  float r = 0.5 + (mid - 0.5) * 0.15;
  r = mix(r, 0.22, top * (0.4 + 0.6 * wear));
  r = mix(r, 0.85, grime);
  r = mix(r, 0.9, rust);
  r -= sc * 0.1;
  float h = 0.2 + loz * 0.7 + (fine - 0.5) * 0.03 - sc * 0.03 * top;
  emit(col, 1.0, h, mix(1.0, 0.6, smoothstep(1.5, 1.0, e) * (1.0 - loz)), r,
       1.0 - grime * 0.8 - rust * 0.9);
}
)GLSL";

inline constexpr std::string_view KSurfCorrugated = R"GLSL(
void surf(vec2 uv)
{
  float w = uv.x * 10.0;
  float cz = 0.5 + 0.5 * cos(w * TAU);
  float big = fbm(uv, vec2(2.0), 4, 1.0), fine = fbm(uv, vec2(160.0, 480.0), 2, 3.0);
  float streak = fbm(uv, vec2(40.0, 1.0), 3, 6.0), streak2 = fbm(uv, vec2(10.0, 1.0), 3, 16.0);
  float lapV = smoothstep(0.004, 0.0015, abs(uv.y - 0.012) * 2.286);
  float lapZone = smoothstep(0.32, 0.0, (uv.y - 0.012) * 2.286) * step(0.012, uv.y);
  float fi = floor(w + 0.5);
  float onC = step(mod(fi, 5.0), 0.5);
  float fd = length(vec2((w - fi) / 10.0 * 0.762, (uv.y - 0.5) * 2.286));
  float fast = onC * smoothstep(0.008, 0.006, fd);
  float washer = onC * smoothstep(0.014, 0.011, fd) * (1.0 - fast);
  float rg = fbm(uv, vec2(90.0, 270.0), 3, 15.0);
  float which = smoothstep(0.45, 0.7, fbm(uv, vec2(3.0, 1.0), 3, 5.0));
  float rust = smoothstep(0.5, 0.95, lapZone * which * (0.55 + 0.9 * streak) + (rg - 0.5) * 0.22)
             * (0.5 + 0.5 * rg);
  vec3 col = vec3(0.43, 0.47, 0.52) * (0.9 + 0.2 * (big - 0.5)) * (0.95 + 0.1 * (streak2 - 0.5));
  col = mix(col, vec3(0.6, 0.62, 0.64), smoothstep(0.6, 0.9, streak) * 0.12);
  float dirtV = (1.0 - cz) * smoothstep(0.4, 0.75, fbm(uv, vec2(3.0, 2.0), 4, 7.0)) * 0.5;
  col = mix(col, L(0.25, 0.24, 0.22), dirtV * 0.6);
  col = mix(col, mix(L(0.24, 0.16, 0.12), L(0.42, 0.28, 0.17), rg), rust);
  col = mix(col, vec3(0.5, 0.52, 0.54), fast);
  col *= 1.0 - washer * 0.4;
  col *= 1.0 - lapV * 0.5;
  float h = cz * 0.9 + (fine - 0.5) * 0.008 + fast * 0.05 - lapV * 0.03;
  float r = 0.5 + (streak2 - 0.5) * 0.14 + (big - 0.5) * 0.12;
  r = mix(r, 0.8, dirtV);
  r = mix(r, 0.92, rust);
  emit(col, 1.0, h, mix(0.72, 1.0, smoothstep(0.0, 0.6, cz)) * (1.0 - lapV * 0.4), r,
       0.72 * (1.0 - rust * 0.9) * (1.0 - dirtV * 0.6));
}
)GLSL";

inline constexpr std::string_view KSurfChainlink = R"GLSL(
void surf(vec2 uv)
{
  float n = 7.0;
  float a = (uv.x + uv.y) * n, b = (uv.x - uv.y) * n;
  float da = abs(fract(a) - 0.5), db = abs(fract(b) - 0.5);
  float rw = 0.044;
  float over = (mod(floor(a) + floor(b), 2.0) < 0.5) ? 1.0 : -1.0;
  float pa = sqrt(max(0.0, 1.0 - (da / rw) * (da / rw)));
  float pb = sqrt(max(0.0, 1.0 - (db / rw) * (db / rw)));
  float za = over * cos((fract(b) - 0.5) * 3.14159);
  float zb = -over * cos((fract(a) - 0.5) * 3.14159);
  float ha = (da < rw) ? 0.45 + 0.2 * za + 0.3 * pa : 0.0;
  float hb = (db < rw) ? 0.45 + 0.2 * zb + 0.3 * pb : 0.0;
  float px = uTexel * n * 1.41421;
  float alpha = max(smoothstep(rw + px * 0.5, rw - px * 0.5, da),
                    smoothstep(rw + px * 0.5, rw - px * 0.5, db));
  float fine = fbm(uv, vec2(120.0), 3, 1.0);
  vec3 col = vec3(0.6, 0.62, 0.64) * (0.8 + 0.3 * fine);
  float rust = smoothstep(0.62, 0.75, fbm(uv, vec2(9.0), 4, 3.0));
  col = mix(col, L(0.42, 0.26, 0.15), rust * 0.8);
  emit(col, alpha, max(ha, hb), 1.0, mix(0.4 + 0.2 * fine, 0.9, rust), 1.0 - rust * 0.9);
}
)GLSL";

inline constexpr std::string_view KSurfGunmetal = R"GLSL(
void surf(vec2 uv)
{
  float fine = fbm(uv, vec2(160.0), 3, 1.0), mid = fbm(uv, vec2(12.0), 4, 2.0);
  float big = fbm(uv, vec2(2.0), 4, 3.0);
  vec4 g = vor(uv * 200.0, vec2(200.0), 4.0);
  float wear = smoothstep(0.66, 0.92, fbm(uv, vec2(4.0), 5, 5.0) + (fine - 0.5) * 0.1) * uParams.x;
  float s1 = scr(uv, 8.0, 6.0, 0.005, 0.3, 6.3, 0.3), s2 = scr(uv, 24.0, 7.0, 0.011, 1.2, 6.3, 0.32);
  float s3 = scr(uv, 60.0, 8.0, 0.03, 0.0, 6.3, 0.3);
  float sc = sat(max(s1 * uParams.x, max(s2 * 0.8, s3 * 0.6)));
  float bright = sat(wear * 0.22 + sc * (0.3 + 0.4 * uParams.x));
  float oil = smoothstep(0.4, 0.75, fbm(uv, vec2(3.0, 5.0), 4, 9.0));
  vec3 nt = vec3(0.0);
  float ta = 0.9 * (0.8 + 0.25 * (mid - 0.5) + 0.2 * (g.w - 0.5) + 0.15 * (big - 0.5));
  OV(vec3(0.42, 0.42, 0.44), bright * 0.6);
  float r = 0.58 + (g.w - 0.5) * 0.12 + (mid - 0.5) * 0.1 - oil * 0.14 - wear * 0.14;
  r = mix(r, 0.3, bright * 0.8);
  float h = 0.5 + (g.x - 0.5) * 0.12 + (fine - 0.5) * 0.1 - sc * 0.25 - wear * 0.05;
  emit(nt, ta, h, 1.0 - sc * 0.1, r, mix(0.75, 1.0, bright));
}
)GLSL";

inline constexpr std::string_view KSurfPolymer = R"GLSL(
void surf(vec2 uv)
{
  vec4 g = vor(uv * 40.0, vec2(40.0), 1.0);
  vec4 g2 = vor(uv * 90.0 + 0.5, vec2(90.0), 2.0);
  float fine = fbm(uv, vec2(120.0), 2, 3.0), big = fbm(uv, vec2(3.0), 4, 4.0);
  float stip = smoothstep(0.6, 0.1, g.x) * (0.5 + 0.5 * g.w) * 0.7 + smoothstep(0.6, 0.1, g2.x) * 0.3;
  float scuff = smoothstep(0.62, 0.8, fbm(uv, vec2(4.0), 5, 5.0));
  float sc = scr(uv, 10.0, 6.0, 0.01, 0.5, 6.3, 0.4);
  vec3 nt = vec3(0.0);
  float ta = 0.92 * (0.9 + 0.12 * (big - 0.5) + 0.08 * (fine - 0.5));
  OV(vec3(0.45), sc * 0.25 + scuff * 0.06);
  float h = 0.3 + stip * 0.6 * (1.0 - scuff * 0.6) + (fine - 0.5) * 0.05 - sc * 0.2;
  float r = 0.62 + (stip - 0.5) * 0.1 + (big - 0.5) * 0.1 - scuff * 0.22 + sc * 0.1;
  emit(nt, ta, h, 0.8 + 0.2 * stip, r, 0.0);
}
)GLSL";

inline constexpr std::string_view KSurfCarbon = R"GLSL(
void surf(vec2 uv)
{
  vec2 p = uv * 12.0;
  vec2 i = floor(p), q = fract(p);
  float warpTop = step(mod(i.x - i.y + 400.0, 4.0), 1.5);
  float prof = (warpTop > 0.5) ? sin(q.x * 3.14159) : sin(q.y * 3.14159);
  float fib = (warpTop > 0.5) ? fbm(uv, vec2(240.0, 12.0), 2, 1.0) : fbm(uv, vec2(12.0, 240.0), 2, 5.0);
  float h = 0.35 + 0.5 * pow(prof, 0.6) + (fib - 0.5) * 0.12;
  vec3 col = vec3(0.035, 0.036, 0.04) * (0.7 + 0.6 * fib) * ((warpTop > 0.5) ? 1.0 : 0.8);
  float big = fbm(uv, vec2(2.0), 3, 2.0);
  emit(col, 1.0, h, 0.6 + 0.4 * prof, 0.32 + (fib - 0.5) * 0.2 + (big - 0.5) * 0.1, 0.0);
}
)GLSL";

inline constexpr std::string_view KSurfFabric = R"GLSL(
void surf(vec2 uv)
{
  float f = 36.0;
  vec2 p = uv * f;
  vec2 i = floor(p), q = fract(p);
  float top = mod(i.x + i.y, 2.0);
  float pw = sin(q.x * 3.14159), pf = sin(q.y * 3.14159);
  float h = (top > 0.5) ? pw * (0.6 + 0.4 * pf) : pf * (0.6 + 0.4 * pw) * 0.85;
  float fz = fbm(uv, vec2(150.0), 3, 1.0), big = fbm(uv, vec2(2.0), 4, 2.0);
  float thr = h3(vec2((top > 0.5) ? i.x : i.y, top), vec2(f), 3.0).x;
  float ta = 0.9 * (0.55 + 0.45 * h)
           * (0.85 + 0.2 * (thr - 0.5) + 0.2 * (fz - 0.5) + 0.2 * (big - 0.5));
  emit(vec3(0.0), ta, 0.2 + h * 0.7 + (fz - 0.5) * 0.15, 0.5 + 0.5 * h, 0.92, 0.0);
}
)GLSL";

inline constexpr std::string_view KSurfArmor = R"GLSL(
void surf(vec2 uv)
{
  float chip, stain, run;
  paintDmg(uv, 0.5, chip, stain, run);
  float fine = fbm(uv, vec2(200.0), 2, 1.0), mid = fbm(uv, vec2(14.0), 4, 2.0);
  float big = fbm(uv, vec2(2.0), 4, 3.0);
  float grime = smoothstep(0.45, 0.8, fbm(uv, vec2(3.0, 4.0), 5, 4.0));
  float sc = scr(uv, 14.0, 5.0, 0.008, 0.4, 6.3, 0.5);
  float sub = smoothstep(0.5, 0.75, chip);
  float prim = smoothstep(0.15, 0.4, chip) * (1.0 - sub);
  vec3 nt = vec3(0.0);
  float ta = 0.85 * (0.92 + 0.14 * (mid - 0.5) + 0.1 * (big - 0.5));
  OV(L(0.2, 0.18, 0.15), grime * 0.07 * (0.5 + fine));
  OV(vec3(0.55), sc * 0.3);
  OV(L(0.5, 0.5, 0.47), prim);
  float wv = fbm(uv, vec2(160.0, 8.0), 2, 6.0);
  OV(L(0.4, 0.38, 0.33) * (0.6 + 0.8 * wv), sub);
  float h = 0.6 + (fine - 0.5) * 0.04 + (mid - 0.5) * 0.03 - prim * 0.1 - sub * 0.25 - sc * 0.08;
  float r = 0.36 + (mid - 0.5) * 0.1 + grime * 0.1 + sc * 0.15;
  r = mix(r, 0.6, prim);
  r = mix(r, 0.75, sub);
  emit(nt, ta, h, 1.0 - sub * 0.2, r, 0.0);
}
)GLSL";

inline constexpr std::string_view KSurfWood = R"GLSL(
void surf(vec2 uv)
{
  vec4 kv = vor(uv * vec2(2.0, 4.0), vec2(2.0, 4.0), 1.0);
  float isK = step(kv.z, 0.3);
  float knot = isK * smoothstep(0.2, 0.0, length((kv.x) * vec2(1.0)));
  float core = isK * smoothstep(0.05, 0.03, kv.x);
  float wob = fbm(uv, vec2(1.0, 3.0), 3, 2.0);
  float ring = fract(uv.y * 44.0 + (wob - 0.5) * 2.4 + knot * knot * 4.0
                   + (fbm(uv, vec2(4.0, 30.0), 2, 12.0) - 0.5) * 0.35);
  float late = smoothstep(0.5, 0.92, ring) * (1.0 - smoothstep(0.92, 1.0, ring));
  float fib = fbm(uv, vec2(3.0, 260.0), 3, 3.0), fib2 = fbm(uv, vec2(8.0, 90.0), 3, 4.0);
  float saw = 0.5 + 0.5 * sin((uv.x + 0.02 * sin(uv.y * TAU * 2.0)) * TAU * 240.0);
  float sawK = smoothstep(0.35, 0.7, fbm(uv, vec2(3.0), 3, 5.0));
  float grey = smoothstep(0.2, 0.68, fbm(uv, vec2(2.0, 3.0), 5, 6.0));
  float crack = smoothstep(0.84, 0.87, fbm(uv, vec2(2.0, 110.0), 3, 7.0))
              * smoothstep(0.45, 0.65, fbm(uv, vec2(5.0, 3.0), 3, 8.0));
  vec3 early = L(0.58, 0.49, 0.38), lateC = L(0.36, 0.28, 0.2);
  float bigv = fbm(uv, vec2(1.0, 2.0), 3, 21.0);
  vec3 col = mix(early, lateC, late * 0.9) * (0.85 + 0.6 * (fib - 0.5) + 0.4 * (fib2 - 0.5))
           * (0.78 + 0.44 * bigv);
  col = mix(col, lateC * 0.8, knot * 0.5);
  col = mix(col, L(0.28, 0.17, 0.09), core);
  col = mix(col, L(0.47, 0.465, 0.45) * (0.7 + 0.6 * fib) * (1.0 - late * 0.3), grey * 0.82);
  float dirt = smoothstep(0.55, 0.85, fbm(uv, vec2(4.0), 5, 9.0));
  col *= 1.0 - dirt * 0.35;
  col *= 1.0 - crack * 0.55;
  float h = 0.5 + (fib - 0.5) * 0.4 + (late - 0.5) * 0.2 - (saw - 0.5) * 0.12 * sawK
          + (fib2 - 0.5) * 0.15 - crack * 0.3 + core * 0.05;
  emit(col, 1.0, h, 1.0 - crack * 0.5,
       0.82 + (fib - 0.5) * 0.15 + grey * 0.08 - core * 0.15, 0.0);
}
)GLSL";

inline constexpr std::string_view KSurfPlastic = R"GLSL(
void surf(vec2 uv)
{
  float fine = fbm(uv, vec2(220.0), 3, 1.0), mid = fbm(uv, vec2(14.0), 4, 2.0);
  float big = fbm(uv, vec2(2.0), 4, 3.0);
  float scuff = smoothstep(0.55, 0.75, fbm(uv, vec2(5.0, 8.0), 5, 4.0));
  float s1 = scr(uv, 7.0, 5.0, 0.005, 0.2, 6.3, 0.35), s2 = scr(uv, 22.0, 6.0, 0.012, 1.0, 6.3, 0.3);
  float s3 = scr(uv, 50.0, 7.0, 0.03, 2.0, 6.3, 0.25);
  float sc = sat(max(s1, max(s2 * 0.8, s3 * 0.5)));
  float dirt = smoothstep(0.5, 0.85, fbm(uv, vec2(3.0), 5, 8.0));
  vec3 nt = vec3(0.0);
  float ta = 0.9 * (0.92 + 0.1 * (mid - 0.5) + 0.1 * (big - 0.5));
  OV(vec3(0.6), sc * 0.22 + scuff * 0.03 * fine);
  OV(L(0.25, 0.22, 0.18), dirt * 0.4);
  float h = 0.5 + (fine - 0.5) * 0.12 + (mid - 0.5) * 0.04 - sc * 0.25;
  emit(nt, ta, h, 1.0, 0.42 + (fine - 0.5) * 0.08 + scuff * 0.2 + sc * 0.2 + dirt * 0.2, 0.0);
}
)GLSL";

inline constexpr std::string_view KSurfTarp = R"GLSL(
void surf(vec2 uv)
{
  vec2 wu = uv + (vec2(fbm(uv, vec2(2.0), 3, 1.0), fbm(uv, vec2(2.0), 3, 2.0)) - 0.5) * 0.12;
  float f1 = 1.0 - abs(gn(wu * vec2(2.0, 7.0), vec2(2.0, 7.0), 3.0)) * 2.4;        // long drape folds
  float f2 = 1.0 - abs(gn(wu * vec2(5.0, 13.0) + 2.0, vec2(5.0, 13.0), 4.0)) * 2.4; // finer wrinkles
  f1 = smoothstep(0.0, 1.0, sat(f1));
  f2 = smoothstep(0.2, 1.0, sat(f2));
  float bill = fbm(wu, vec2(2.0, 3.0), 3, 5.0);
  float scrim = max(smoothstep(0.42, 0.5, abs(fract(uv.x * 200.0) - 0.5)),
                    smoothstep(0.42, 0.5, abs(fract(uv.y * 200.0) - 0.5)));
  float fine = fbm(uv, vec2(240.0), 2, 6.0), mid = fbm(uv, vec2(14.0), 4, 7.0);
  float h = 0.25 + bill * 0.35 + f1 * 0.22 + f2 * 0.07 + scrim * 0.02 + (fine - 0.5) * 0.012;
  float dirt = smoothstep(0.5, 0.85, fbm(uv, vec2(4.0), 5, 8.0) + (0.5 - f1) * 0.08);
  vec3 nt = vec3(0.0);
  float ta = 0.9 * (0.88 + 0.14 * (mid - 0.5)) * (1.0 - scrim * 0.06);
  OV(vec3(0.5), smoothstep(0.85, 1.0, f1) * 0.03);
  OV(L(0.3, 0.27, 0.22), dirt * 0.3);
  emit(nt, ta, h, 0.9 + 0.1 * smoothstep(0.1, 0.7, f1),
       0.48 + (mid - 0.5) * 0.15 + dirt * 0.25, 0.0);
}
)GLSL";

inline constexpr std::string_view KSurfCardboard = R"GLSL(
void surf(vec2 uv)
{
  float fl = 0.5 + 0.5 * cos(uv.y * TAU * 140.0);
  float fib = fbm(uv, vec2(40.0, 160.0), 3, 1.0), fine = fbm(uv, vec2(250.0), 2, 2.0);
  float big = fbm(uv, vec2(2.0), 4, 3.0);
  float sn = fbm(uv, vec2(3.0), 5, 4.0);
  float damp = smoothstep(0.62, 0.72, sn);
  float tide = smoothstep(0.61, 0.64, sn) * (1.0 - smoothstep(0.64, 0.7, sn));
  float crease = smoothstep(0.012, 0.004, abs(fbm(uv, vec2(2.0), 2, 5.0) - 0.5))
               * smoothstep(0.5, 0.7, fbm(uv, vec2(3.0), 2, 6.0));
  vec3 col = L(0.66, 0.52, 0.36) * (0.85 + 0.2 * (fib - 0.5) + 0.12 * (fine - 0.5)
             + 0.2 * (big - 0.5)) * (0.97 + 0.06 * fl);
  col *= (1.0 - damp * 0.3) * (1.0 - tide * 0.18);
  col = mix(col, col * 1.25, crease * 0.5);
  col *= 1.0 - smoothstep(0.8, 0.9, fbm(uv, vec2(120.0), 2, 7.0)) * 0.2;
  float h = 0.5 + (fl - 0.5) * 0.12 + (fib - 0.5) * 0.15 + (fine - 0.5) * 0.08 - crease * 0.3
          + damp * 0.2 * (fbm(uv, vec2(20.0), 3, 8.0) - 0.5);
  emit(col, 1.0, h, 1.0 - crease * 0.3, 0.9 - damp * 0.2 + (fib - 0.5) * 0.1, 0.0);
}
)GLSL";

inline constexpr std::string_view KSurfRope = R"GLSL(
void surf(vec2 uv)
{
  float a = (uv.x + uv.y) * 4.0;
  float prof = sin(fract(a) * 3.14159);
  float fib = fbm(uv, vec2(60.0), 3, 1.0);
  float yarn = 0.5 + 0.5 * sin((uv.x - uv.y) * 4.0 * TAU * 5.0 + 2.0 * sin(a * TAU));
  float h = pow(prof, 0.7) * 0.8 + yarn * 0.1 + (fib - 0.5) * 0.15;
  vec3 col = L(0.66, 0.6, 0.46) * (0.6 + 0.4 * prof) * (0.85 + 0.3 * (fib - 0.5))
           * (0.92 + 0.16 * yarn);
  float dirt = smoothstep(0.4, 0.8, fbm(uv, vec2(3.0), 4, 2.0));
  col = mix(col, L(0.25, 0.22, 0.18), dirt * 0.5 * (1.0 - prof * 0.5));
  emit(col, 1.0, h, 0.45 + 0.55 * prof, 0.95, 0.0);
}
)GLSL";

inline constexpr std::string_view KSurfTire = R"GLSL(
void surf(vec2 uv)
{
  float sv = fract(uv.y + 0.5) - 0.5;
  float v = abs(sv) * 2.0;
  float u = uv.x;
  float zig = 0.03 * abs(fract(u * 10.0) - 0.5) * 2.0;
  float g1 = smoothstep(0.035, 0.02, abs(v - 0.36 - zig));
  float g0 = smoothstep(0.03, 0.018, abs(v - zig * 0.5));
  float lat = smoothstep(0.06, 0.03, abs(fract(u * 10.0 + v * 1.2 * sign(sv)) - 0.5))
            * step(0.4, v) * step(v, 0.8);
  float sipe = smoothstep(0.012, 0.005, abs(fract(u * 20.0 + v * 0.8) - 0.5))
             * step(0.05, v) * step(v, 0.33);
  float groove = sat(max(max(g0, g1), max(lat, sipe * 0.6)));
  float side = smoothstep(0.84, 0.9, v);
  float rib = (0.5 + 0.5 * cos(v * TAU * 14.0)) * side;
  float fine = fbm(uv, vec2(200.0, 120.0), 3, 1.0), mid = fbm(uv, vec2(10.0, 6.0), 4, 2.0);
  float h = (1.0 - groove) * (1.0 - side) * 0.8 + side * (0.35 + rib * 0.1) + (fine - 0.5) * 0.04;
  float dust = smoothstep(0.4, 0.75, fbm(uv, vec2(4.0, 3.0), 5, 3.0));
  vec3 col = vec3(0.022) * (0.8 + 0.5 * (mid - 0.5));
  col = mix(col, L(0.22, 0.2, 0.17), dust * 0.25 + groove * (1.0 - side) * 0.2);
  emit(col, 1.0, h, 1.0 - groove * 0.5 * (1.0 - side),
       0.85 + (fine - 0.5) * 0.1 - side * 0.1, 0.0);
}
)GLSL";

inline constexpr std::string_view KSurfGlass = R"GLSL(
void surf(vec2 uv)
{
  float d = uParams.x;
  float big = fbm(uv, vec2(2.0), 5, 1.0), mid = fbm(uv, vec2(12.0), 4, 2.0);
  float fine = fbm(uv, vec2(200.0), 2, 3.0);
  float dust = sat(smoothstep(0.75 - 0.45 * d, 0.95 - 0.3 * d, big * 0.7 + mid * 0.3)
                 + fine * 0.15 * d);
  float st2 = fbm(uv, vec2(120.0, 3.0), 2, 5.0);
  float trail = smoothstep(0.62, 0.72, fbm(uv, vec2(50.0, 1.0), 2, 4.0))
              * smoothstep(0.3, 0.6, fbm(uv, vec2(50.0, 2.0), 2, 6.0));
  vec4 dv = vor(uv * 60.0, vec2(60.0), 7.0);
  float drop = step(dv.z, 0.45) * smoothstep(0.32 * dv.w + 0.06, 0.0, dv.x);
  vec4 dv2 = vor(uv * 150.0, vec2(150.0), 8.0);
  float drop2 = step(dv2.z, 0.5) * smoothstep(0.3 * dv2.w + 0.05, 0.0, dv2.x);
  dust *= 1.0 - trail * 0.7;
  vec3 col = mix(L(0.5, 0.6, 0.62) * 0.25, L(0.5, 0.47, 0.4), dust);
  float alpha = mix(0.16, 0.55 + 0.35 * d, dust) + drop * 0.08 + (st2 - 0.5) * 0.05 * d;
  float h = 0.3 + drop * 0.5 + drop2 * 0.15 + trail * 0.06 * st2;
  float r = mix(0.03, 0.55, dust);
  r = mix(r, 0.03, sat(drop * 2.0));
  emit(col, alpha, h, 1.0, r, 0.0);
}
)GLSL";

inline constexpr std::string_view KSurfWater = R"GLSL(
void surf(vec2 uv)
{
  float a = fbm(uv, vec2(6.0, 10.0), 4, 1.0), b = fbm(uv + 0.3, vec2(20.0, 30.0), 3, 2.0);
  emit(L(0.1, 0.16, 0.18) * 0.5, 1.0, 0.5 + (a - 0.5) * 0.6 + (b - 0.5) * 0.2, 1.0, 0.06, 0.0);
}
)GLSL";

// ── The eight M4-A fantasy natural / ancient-architecture kernels ───────────────────────────
//
// Every frequency below is an INTEGER multiple of the tile, because that is the only thing that makes a
// procedural texture SEAMLESS: `gn`/`fbm` hash lattice cells modulo their own period `per`, and `vor` /
// `scr` wrap their 3x3 neighbourhood the same way. A non-integer frequency would make the left edge of
// the tile disagree with its right edge no matter how good the height field is.

inline constexpr std::string_view KSurfLushGrass = R"GLSL(
void surf(vec2 uv)
{
  // Three blade layers. `scr` scatters thin STROKES, so three different scales and lean angles give a
  // hand-painted meadow instead of the isotropic "green noise" a plain fbm would produce.
  float b1 = scr(uv, 64.0, 1.0, 0.060, 1.50, 0.55, 0.92);
  float b2 = scr(uv, 96.0, 2.0, 0.048, 1.62, 0.80, 0.76);
  float b3 = scr(uv, 150.0, 3.0, 0.034, 1.42, 1.10, 0.60);
  float blade = sat(max(b1, max(b2 * 0.85, b3 * 0.62)));

  // The thatch / soil bed the blades grow out of, plus a dry warm clump breaking up the green.
  // (`patch` is a RESERVED GLSL keyword -- the tessellation qualifier -- so the clump is `clump`.)
  float bed   = fbm(uv, vec2(7.0), 4, 4.0);
  float clump = fbm(uv, vec2(2.0), 3, 5.0);
  float dry   = smoothstep(0.50, 0.76, fbm(uv, vec2(3.0), 4, 6.0));
  float fine  = fbm(uv, vec2(240.0), 2, 7.0);
  float shade = fbm(uv, vec2(11.0), 3, 8.0);

  vec3 soil  = L(0.07, 0.10, 0.045) * (0.70 + 0.55 * bed);
  vec3 grass = mix(L(0.13, 0.30, 0.07), L(0.34, 0.52, 0.14), clump);
  grass = mix(grass, L(0.52, 0.50, 0.16), dry * 0.55);
  grass *= 0.80 + 0.40 * fine;

  vec3 col = mix(soil, grass, sat(bed * 0.45 + 0.58));
  col = mix(col, col * 1.30, blade * 0.60);          // the lit tip of every blade
  col = mix(col, soil * 1.15, shade * 0.14);         // soil crevices showing through

  float h  = 0.30 + bed * 0.14 + blade * 0.52 + (fine - 0.5) * 0.06;
  float ao = mix(0.52, 1.0, sat(blade * 0.65 + bed * 0.55));
  float r  = 0.92 - blade * 0.14 + (bed - 0.5) * 0.10;
  emit(col, 1.0, h, ao, r, 0.0);
}
)GLSL";

inline constexpr std::string_view KSurfMossyRock = R"GLSL(
void surf(vec2 uv)
{
  // Two Voronoi scales: the big one is the joint pattern of the outcrop, the fine one the fissures.
  vec4 cell = vor(uv * 5.0, vec2(5.0), 1.0);
  vec4 fine = vor(uv * 17.0, vec2(17.0), 2.0);
  float crack   = smoothstep(0.060, 0.0, cell.y - cell.x);
  float fissure = smoothstep(0.035, 0.0, fine.y - fine.x) * 0.65;

  float big   = fbm(uv, vec2(3.0), 4, 3.0);
  float mid   = fbm(uv, vec2(14.0), 4, 4.0);
  float grain = fbm(uv, vec2(180.0), 3, 5.0);

  // Moss follows the broad shading, and the creases stay bare: a crack is where the water runs off.
  float mossN = fbm(uv, vec2(4.0), 5, 6.0);
  float moss  = smoothstep(0.44, 0.62, mossN + (mid - 0.5) * 0.18 - crack * 0.55 - fissure * 0.45);

  vec3 stone = mix(L(0.24, 0.24, 0.23), L(0.42, 0.41, 0.38), cell.w);
  stone *= 0.75 + 0.50 * big;
  stone = mix(stone, L(0.17, 0.16, 0.15), crack * 0.75 + fissure * 0.55);

  vec3 mossCol = mix(L(0.10, 0.22, 0.06), L(0.24, 0.38, 0.10), mid);
  vec3 col = mix(stone, mossCol, moss);
  col *= 0.88 + 0.24 * grain;

  float h  = 0.55 + (big - 0.5) * 0.30 + (mid - 0.5) * 0.15 + (grain - 0.5) * 0.06
           + moss * 0.12 - max(crack, fissure) * 0.34;
  float ao = 1.0 - crack * 0.60 - fissure * 0.35 - moss * 0.10;
  // Wet moss is the LOW roughness part: that is the whole "mossy rock" read.
  float r  = mix(0.84, 0.40, moss) + (mid - 0.5) * 0.12;
  emit(col, 1.0, h, ao, r, 0.0);
}
)GLSL";

inline constexpr std::string_view KSurfCliffStone = R"GLSL(
void surf(vec2 uv)
{
  // Horizontal sediment layers: the band index itself is hashed, so each stratum gets its own tint.
  float warp  = fbm(uv, vec2(3.0), 4, 1.0) - 0.5;
  float bands = uv.y * 9.0 + warp * 1.10;
  float fy    = fract(bands);
  float id    = mod(floor(bands), 9.0);
  vec3  tint  = h3(vec2(id, 3.0), vec2(64.0), 2.0);
  float seam  = smoothstep(0.070, 0.0, min(fy, 1.0 - fy));

  float layer = fbm(vec2(uv.x * 6.0, uv.y * 30.0), vec2(6.0, 30.0), 3, 3.0);
  float grain = fbm(uv, vec2(200.0), 3, 4.0);

  // Vertical weathering cracks: cells stretched along Y, so a joint reads as a tall fissure.
  vec4 vc = vor(vec2(uv.x * 12.0, uv.y * 3.0), vec2(12.0, 3.0), 5.0);
  float crack = smoothstep(0.045, 0.0, vc.y - vc.x)
              * smoothstep(0.35, 0.65, fbm(uv, vec2(4.0), 3, 6.0));

  vec3 col = mix(L(0.36, 0.35, 0.32), L(0.56, 0.54, 0.49), tint.x);
  col = mix(col, L(0.30, 0.31, 0.33), tint.y * 0.50);
  col *= 0.80 + 0.35 * layer + 0.10 * (grain - 0.5);
  col = mix(col, L(0.16, 0.15, 0.14), seam * 0.75);
  col *= 1.0 - crack * 0.55;

  float h  = 0.55 + (layer - 0.5) * 0.32 + (tint.x - 0.5) * 0.10
           - seam * 0.45 - crack * 0.30 + (grain - 0.5) * 0.05;
  float ao = 1.0 - seam * 0.55 - crack * 0.45;
  float r  = 0.80 + (layer - 0.5) * 0.14 - seam * 0.10;
  emit(col, 1.0, h, ao, r, 0.0);
}
)GLSL";

inline constexpr std::string_view KSurfAncientBark = R"GLSL(
void surf(vec2 uv)
{
  // Anisotropic grooves: high frequency across U, low across V, warped so the ridges are not straight.
  float warp = fbm(vec2(uv.x * 5.0, uv.y * 2.0), vec2(5.0, 2.0), 3, 1.0) - 0.5;
  float g1 = fbm(vec2(uv.x * 30.0 + warp * 1.20, uv.y * 3.0), vec2(30.0, 3.0), 4, 2.0);
  float g2 = fbm(vec2(uv.x * 66.0 + warp * 0.90, uv.y * 5.0), vec2(66.0, 5.0), 3, 3.0);
  float groove = sat(smoothstep(0.42, 0.14, g1) * 0.85 + smoothstep(0.36, 0.12, g2) * 0.45);
  float fine   = fbm(uv, vec2(230.0), 2, 4.0);

  // Knots: rare Voronoi cells whose centre ring is raised, the way a branch scar sits on a trunk.
  vec4 knotCell = vor(uv * 5.0, vec2(5.0), 5.0);
  float knots = step(knotCell.z, 0.14) * smoothstep(0.30, 0.06, abs(knotCell.x - 0.17));
  float lichen = smoothstep(0.60, 0.82, fbm(uv, vec2(8.0), 4, 6.0));

  vec3 col = mix(L(0.20, 0.15, 0.10), L(0.34, 0.26, 0.17), g1);
  col = mix(col, L(0.12, 0.09, 0.06), groove * 0.80);
  col = mix(col, L(0.26, 0.21, 0.14), knots * 0.60);
  col = mix(col, L(0.30, 0.35, 0.22), lichen * 0.35 * (1.0 - groove));
  col *= 0.82 + 0.36 * fine;

  float h  = 0.62 - groove * 0.48 + (g1 - 0.5) * 0.14 + knots * 0.16 + (fine - 0.5) * 0.05;
  float ao = 1.0 - groove * 0.60 - lichen * 0.05;
  float r  = 0.88 + (fine - 0.5) * 0.10 - lichen * 0.10;
  emit(col, 1.0, h, ao, r, 0.0);
}
)GLSL";

inline constexpr std::string_view KSurfCobbleStone = R"GLSL(
void surf(vec2 uv)
{
  // Rounded cobbles: the cell distance gives the dome, `F2 - F1` gives the mortar joint between them.
  vec4 cell = vor(uv * 6.0, vec2(6.0), 1.0);
  vec4 fine = vor(uv * 18.0, vec2(18.0), 2.0);
  float gap  = smoothstep(0.115, 0.030, cell.y - cell.x);
  float gap2 = smoothstep(0.070, 0.020, fine.y - fine.x) * 0.50;
  float dome = sqrt(sat(1.0 - cell.x * 1.70));
  float grain = fbm(uv, vec2(190.0), 3, 3.0);
  float mid   = fbm(uv, vec2(13.0), 4, 4.0);

  vec3 stone = mix(L(0.30, 0.29, 0.27), L(0.55, 0.53, 0.49), cell.w);
  stone = mix(stone, L(0.42, 0.36, 0.30), step(0.82, cell.z) * 0.50);
  stone *= 0.78 + 0.42 * mid;
  vec3 mortar = L(0.14, 0.13, 0.12) * (0.75 + 0.50 * grain);

  vec3 col = mix(stone, mortar, gap);
  col *= 1.0 - gap2 * 0.35;

  float h  = 0.30 + dome * 0.45 + (mid - 0.5) * 0.08 + (grain - 0.5) * 0.04 - gap * 0.28;
  float ao = mix(1.0, 0.30, gap) * (1.0 - gap2 * 0.25);
  float r  = mix(0.66 + (mid - 0.5) * 0.14, 0.94, max(gap, gap2 * 0.5));
  emit(col, 1.0, h, ao, r, 0.0);
}
)GLSL";

inline constexpr std::string_view KSurfRoofShingle = R"GLSL(
void surf(vec2 uv)
{
  // Staggered courses: the odd rows are shifted by half a tile, and the course above laps over this one.
  const float Rows = 9.0;
  const float Cols = 6.0;
  float y   = uv.y * Rows;
  float row = floor(y);
  float fy  = fract(y);
  float x   = uv.x * Cols + 0.5 * mod(row, 2.0);
  float fx  = fract(x);

  float cellRand = h3(vec2(floor(x), row), vec2(Cols, Rows), 1.0).x;
  float lap  = smoothstep(0.16, 0.0, fy);                        // the overhanging course above
  float side = min(fx, 1.0 - fx);
  float seam = smoothstep(0.035, 0.0, side);                     // the joint between two tiles
  float bulge = sqrt(sat(1.0 - pow((fy - 0.55) * 1.70, 2.0)));   // the tile's crowned face

  float grain   = fbm(uv, vec2(210.0), 3, 2.0);
  float weather = fbm(uv, vec2(5.0), 4, 3.0);
  float worn    = smoothstep(0.62, 0.86, fbm(uv, vec2(3.0), 4, 4.0)) * (1.0 - lap);

  vec3 wood = mix(L(0.22, 0.16, 0.11), L(0.40, 0.29, 0.18), cellRand);
  wood *= 0.82 + 0.36 * grain;
  wood = mix(wood, L(0.34, 0.31, 0.27), weather * 0.30);
  wood = mix(wood, L(0.52, 0.48, 0.42), worn * 0.35);            // bleached, weathered edges
  wood = mix(wood, L(0.09, 0.07, 0.05), max(lap, seam) * 0.75);

  float h  = 0.25 + bulge * 0.42 + (grain - 0.5) * 0.05 - lap * 0.22 - seam * 0.16;
  float ao = 1.0 - lap * 0.55 - seam * 0.35;
  float r  = 0.80 + (grain - 0.5) * 0.12 - worn * 0.12 + lap * 0.10;
  emit(wood, 1.0, h, ao, r, 0.0);
}
)GLSL";

inline constexpr std::string_view KSurfFantasySand = R"GLSL(
void surf(vec2 uv)
{
  // Wind ripples: a warped, low-frequency wave (integer harmonics, so the tile still wraps exactly).
  float warp = fbm(uv, vec2(4.0), 4, 1.0);
  float wave = sin((uv.y * 26.0 + warp * 2.20 + uv.x * 5.0) * TAU) * 0.5 + 0.5;
  float crest = pow(wave, 2.20);
  float fine  = fbm(uv, vec2(320.0), 2, 2.0);
  float wet   = smoothstep(0.55, 0.85, fbm(uv, vec2(2.0), 4, 3.0));

  vec3 col = mix(L(0.62, 0.53, 0.34), L(0.80, 0.70, 0.48), crest);
  col *= 0.88 + 0.24 * fine;
  col = mix(col, L(0.40, 0.33, 0.21), wet * 0.45);               // the dark, still-wet shoreline

  float h  = 0.48 + crest * 0.22 + (fine - 0.5) * 0.05;
  float ao = 0.86 + 0.14 * crest;
  float r  = 0.68 + 0.16 * (1.0 - crest) - wet * 0.30;
  emit(col, 1.0, h, ao, r, 0.0);
}
)GLSL";

inline constexpr std::string_view KSurfSnowDrift = R"GLSL(
void surf(vec2 uv)
{
  // Soft wind-packed ridges plus a micro-crystalline sparkle that drops the roughness locally.
  float big   = fbm(uv, vec2(3.0, 2.0), 5, 1.0);
  float drift = fbm(uv, vec2(7.0, 4.0), 4, 2.0);
  float ridge = sin((uv.x * 3.0 + big * 1.40) * TAU) * 0.5 + 0.5;
  float crest = pow(ridge, 1.60);

  float sparkle = step(0.88, fbm(uv, vec2(380.0), 2, 3.0))
                * step(0.55, fbm(uv, vec2(40.0), 2, 4.0));
  float dirt = smoothstep(0.72, 0.92, fbm(uv, vec2(6.0), 4, 5.0));

  vec3 col = mix(L(0.72, 0.78, 0.86), L(0.94, 0.97, 1.00), crest);
  col *= 0.94 + 0.10 * drift;
  col = mix(col, L(0.55, 0.56, 0.58), dirt * 0.35);              // wind-blown grit on the lee side
  col += sparkle * 0.30;

  float h  = 0.55 + crest * 0.30 + (drift - 0.5) * 0.16;
  float ao = 0.90 + 0.10 * crest;
  float r  = 0.62 - crest * 0.10 + (drift - 0.5) * 0.10 - sparkle * 0.26;
  emit(col, 1.0, h, ao, r, 0.0);
}
)GLSL";

// ── The compute entry point + the periodic Sobel normal pass ────────────────────────────────

inline constexpr std::string_view KShaderEntry = R"GLSL(
void main()
{
  uSeed  = uMisc.x;
  uTexel = uMisc.y;
  uSize  = uMisc.z;
  uPix   = ivec2(gl_GlobalInvocationID.xy);
  if (uPix.x >= int(uSize) || uPix.y >= int(uSize))
  {
    return;
  }
  // Pixel centre of texel (uPix) in [0, 1] -- the reference shader's `vUv`.
  vec2 uv = (vec2(uPix) + 0.5) / uSize;
  surf(uv);
}
)GLSL";

/// @brief The 16-bit-height -> tangent-space-normal pass (`R8G8B8A8_UNorm` in, `R8G8B8A8_UNorm` out).
///
/// 100% SEAMLESS BY CONSTRUCTION: every one of the eight neighbours is fetched through
/// `(coord + size) % size`, so the filter wraps around the tile instead of clamping at the edge — the
/// classic three-tap/clamped-Sobel seam is impossible here. `uK` = `bump * normalScale` comes in
/// `uMisc.w`, and the 16-bit height is decoded exactly like the bake wrote it (`r + g / 255`).
inline constexpr std::string_view KSobelShader = R"GLSL(#version 450

layout(local_size_x = 8, local_size_y = 8) in;

// Slot 0 (binding 16) = READ-ONLY height input, slot 1 (binding 17) = normal output.
layout(set = 0, binding = 16, rgba8) uniform readonly image2D uHeight;
layout(set = 0, binding = 17, rgba8) uniform writeonly image2D uOutNormal;

layout(push_constant) uniform FPCGBakePushConstants
{
  vec4 uParams;
  vec4 uTint;
  vec4 uMisc;   // z = Resolution, w = Sobel strength
  vec4 uScales;
};

int uSize = 1;
float uK  = 1.0;

// The bake resolution the reference `bump` table was authored against.
//
// A one-texel height difference is `dH/du * (1 / Size)` in UV units, so a RAW texel-difference Sobel
// gets WEAKER as the bake resolution grows: the same material baked at 1024 would show half the relief
// it shows at 512, which is a property of the sampling grid, not of the surface. Scaling the slope by
// `Size / PCG_REFERENCE_BAKE_SIZE` makes the derived normal INDEPENDENT of the bake resolution (and of
// the mip level it is sampled from), which is what a texture author expects from a normal map.
//
// `256` (not `512`) fixes the ABSOLUTE strength: at 128..256 -- the sizes a runtime bakery actually
// uses for props and terrain -- a 512-referenced slope is so gentle that a smooth material (galvanised
// steel, bead-blasted gunmetal) reads as a flat map, because the fine height detail that the reference
// resolved at a higher bake size simply is not in the 128-texel height field.
#define PCG_REFERENCE_BAKE_SIZE 256.0

// PERIODIC texel fetch: the modulo is what makes the normal map tile without a seam.
float H(ivec2 p)
{
  int s = uSize;
  ivec2 q = ivec2(((p.x % s) + s) % s, ((p.y % s) + s) % s);
  vec4 t = imageLoad(uHeight, q);
  return t.r + t.g / 255.0;
}

void main()
{
  ivec2 pix = ivec2(gl_GlobalInvocationID.xy);
  uSize = int(uMisc.z);
  uK    = uMisc.w * (uMisc.z / PCG_REFERENCE_BAKE_SIZE);
  if (pix.x >= uSize || pix.y >= uSize)
  {
    return;
  }

  float l  = H(pix + ivec2(-1,  0));
  float r  = H(pix + ivec2( 1,  0));
  float d  = H(pix + ivec2( 0, -1));
  float u  = H(pix + ivec2( 0,  1));
  float ld = H(pix + ivec2(-1, -1));
  float rd = H(pix + ivec2( 1, -1));
  float lu = H(pix + ivec2(-1,  1));
  float ru = H(pix + ivec2( 1,  1));

  float gx = (r - l) * 0.5 + (ru + rd - lu - ld) * 0.25;
  float gy = (u - d) * 0.5 + (ru + lu - rd - ld) * 0.25;

  vec3 n = normalize(vec3(-gx * uK, -gy * uK, 1.0));
  imageStore(uOutNormal, pix, vec4(n * 0.5 + 0.5, 1.0));
}
)GLSL";

/// @brief One shared `OV` (paint-overlay) macro definition, emitted before any kernel that uses it.
inline constexpr std::string_view KOverlayMacro = R"GLSL(
#define OV(D, k) { float k_ = sat(k); nt = mix(nt, D, k_); ta = mix(ta, 0.0, k_); }
)GLSL";

/// @brief The kernel source for one `EPCGSurfType` (`{}` only for an out-of-range value).
[[nodiscard]] inline std::string_view GetSurfSource(EPCGSurfType Surf) noexcept
{
	switch (Surf)
	{
	case EPCGSurfType::Asphalt:    return KSurfAsphalt;
	case EPCGSurfType::Concrete:   return KSurfConcrete;
	case EPCGSurfType::Brick:      return KSurfBrick;
	case EPCGSurfType::Epoxy:      return KSurfEpoxy;
	case EPCGSurfType::Paint:      return KSurfPaint;
	case EPCGSurfType::Hazard:     return KSurfHazard;
	case EPCGSurfType::Hull:       return KSurfHull;
	case EPCGSurfType::Galv:       return KSurfGalv;
	case EPCGSurfType::Metal:      return KSurfMetal;
	case EPCGSurfType::Brushed:    return KSurfBrushed;
	case EPCGSurfType::Rust:       return KSurfRust;
	case EPCGSurfType::Diamond:    return KSurfDiamond;
	case EPCGSurfType::Corrugated: return KSurfCorrugated;
	case EPCGSurfType::Chainlink:  return KSurfChainlink;
	case EPCGSurfType::Gunmetal:   return KSurfGunmetal;
	case EPCGSurfType::Polymer:    return KSurfPolymer;
	case EPCGSurfType::Carbon:     return KSurfCarbon;
	case EPCGSurfType::Fabric:     return KSurfFabric;
	case EPCGSurfType::Armor:      return KSurfArmor;
	case EPCGSurfType::Wood:       return KSurfWood;
	case EPCGSurfType::Plastic:    return KSurfPlastic;
	case EPCGSurfType::Tarp:       return KSurfTarp;
	case EPCGSurfType::Cardboard:  return KSurfCardboard;
	case EPCGSurfType::Rope:       return KSurfRope;
	case EPCGSurfType::Tire:       return KSurfTire;
	case EPCGSurfType::Glass:      return KSurfGlass;
	case EPCGSurfType::Water:      return KSurfWater;
	case EPCGSurfType::LushGrass:  return KSurfLushGrass;
	case EPCGSurfType::MossyRock:  return KSurfMossyRock;
	case EPCGSurfType::CliffStone: return KSurfCliffStone;
	case EPCGSurfType::AncientBark: return KSurfAncientBark;
	case EPCGSurfType::CobbleStone: return KSurfCobbleStone;
	case EPCGSurfType::RoofShingle: return KSurfRoofShingle;
	case EPCGSurfType::FantasySand: return KSurfFantasySand;
	case EPCGSurfType::SnowDrift:  return KSurfSnowDrift;
	}
	return {};
}

/// @brief `true` when the kernel writes `nt` / `ta` through the shared `OV` macro.
[[nodiscard]] inline bool SurfUsesOverlay(EPCGSurfType Surf) noexcept
{
	switch (Surf)
	{
	case EPCGSurfType::Hull:
	case EPCGSurfType::Metal:
	case EPCGSurfType::Brushed:
	case EPCGSurfType::Gunmetal:
	case EPCGSurfType::Polymer:
	case EPCGSurfType::Armor:
	case EPCGSurfType::Plastic:
	case EPCGSurfType::Tarp:
	case EPCGSurfType::Paint:
	case EPCGSurfType::Hazard:
		return true;
	default:
		return false;
	}
}

/// @brief `true` when the kernel calls `paintDmg` (the damage model is part of the noise library).
[[nodiscard]] inline bool SurfUsesPaintDamage(EPCGSurfType Surf) noexcept
{
	return Surf == EPCGSurfType::Paint || Surf == EPCGSurfType::Hazard
		|| Surf == EPCGSurfType::Armor;
}

/// @brief `true` when the kernel also needs the hoisted `paintCommon` block (paint / hazard only).
[[nodiscard]] inline bool SurfUsesPaintCommon(EPCGSurfType Surf) noexcept
{
	return Surf == EPCGSurfType::Paint || Surf == EPCGSurfType::Hazard;
}

/// @brief The complete `#version 450` compute source of one kernel.
[[nodiscard]] inline std::string BuildMaterialShaderSource(EPCGSurfType Surf)
{
	// One variant per kernel, assembled from the pieces that kernel actually needs: a set that never
	// touches the paint damage model does not pay for its six `fbm` chains, and the emitted SPIR-V stays
	// small enough to compile in a few milliseconds per set.
	std::string Source;
	Source.reserve(16384);
	Source.append(KShaderPrologue);
	Source.append(KNoiseLibrary);
	Source.append(KEmitLibrary);
	Source.append(KOverlayMacro);
	if (SurfUsesPaintCommon(Surf))
	{
		Source.append(KPaintCommonLibrary);
	}
	Source.append(GetSurfSource(Surf));
	Source.append(KShaderEntry);
	return Source;
}

/// @brief The complete `#version 450` compute source of the periodic Sobel normal pass.
[[nodiscard]] inline std::string_view GetSobelShaderSource() noexcept
{
	return KSobelShader;
}

} // namespace Maho::PCGMaterial::Detail