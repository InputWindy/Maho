/// @file
/// @brief The particle GLSL stages: `GPUParticles.Emit`, `GPUParticles.Simulate`, `GPUParticles.Compact`,
///        the billboard vertex stage and its two blend variants (Additive / AlphaBlend).
///
/// Every stage is assembled from the PUBLIC snippet `KParticlesGlsl` (which itself prepends the header-only
/// `KVoxelSdfGlsl`), so the CPU reference in `Public/GPUParticles/IGPUParticles.h` and the GPU
/// implementation are the same expression tree by construction -- the curl field, the SDF resolve, the
/// Reverse-Z linearisation and the age curves cannot drift, because they are literally the same text.
///
/// Three structural decisions are worth spelling out:
///
///   1. **The particle buffer is declared as `vec4` rows, not as a struct.** Four `vec4` rows per particle
///      is exactly `std430`'s `vec4[]` stride, so the record's C++ layout, the GLSL layout and the CPU
///      fallback's `memcpy` are all the same 64 bytes -- and no float ever travels through an integer
///      register where a driver could canonicalise a NaN.
///
///   2. **The counters live INSIDE the indirect-argument buffer.** One buffer therefore carries both the
///      `FRHIDrawIndexedIndirectCommand` (at offset 0, layout-compatible) and the parity-paired counters,
///      which is what keeps the whole loop within the RHI's four Set 0 storage-buffer slots.
///
///   3. **The dead / alive lists are parity addressed.** `Emit` reads parity `p ^ 1` (last frame's
///      production), `Compact` writes parity `p`, and `Draw` reads parity `p` -- so no dispatch ever resets
///      a counter another thread of the same dispatch is appending to.
#pragma once

#include <GPUParticles/IGPUParticles.h>

#include <string>
#include <string_view>

namespace Maho::GPUParticlesShaders
{

/// @brief The shared buffer declarations of the three compute passes (bindings 12 / 13 / 14).
///
/// `uCounters[0..3]` is parity 0 (`AliveCount`, `DeadCount`, `DeadPop`, `EmittedCount`) and `[4..7]` is
/// parity 1. The indices are `KGPUParticlesCounterWords` apart, exactly like the C++ struct.
inline constexpr const char* KParticleComputeBuffersGlsl = R"GLSL(
layout(set = 0, binding = 12, std430) buffer ParticleRecords
{
  vec4 uRecords[];   // four vec4 rows per particle (64 B)
} uParticleData;

// ONE `FRHIDrawIndexedIndirectCommand` (20 B) followed by the eight parity-paired counters.
layout(set = 0, binding = 13, std430) buffer ParticleArgs
{
  uint uIndexCount;
  uint uInstanceCount;
  uint uFirstIndex;
  int  uVertexOffset;
  uint uFirstInstance;
  uint uCounters[8];
} uArgs;

// The dead lists live at `[0, 2 * Capacity)` and the alive lists at `[2 * Capacity, 4 * Capacity)`.
layout(set = 0, binding = 14, std430) buffer ParticleIndexLists
{
  uint uIndices[];
} uIndexLists;
)GLSL";

/// @brief `GPUParticles.Emit`: one invocation per requested spawn, `atomicAdd`-popped dead slots.
///
/// Invocation `0` additionally resets this frame's counters and the indirect arguments -- the one place in
/// the frame where nothing else touches parity `p`, so the reset cannot race an append. The spawn RATE is a
/// host-side quantity (`rate * dt` accumulated), but every spawn's position, velocity, colour, lifetime,
/// size and spin is computed HERE from the emitter and a hash of `(slot, ordinal, parity)`.
///
/// Bindings: `0` = the frame block, `12` = the particle records, `13` = the args + counters, `14` = the
/// index lists. Push constants: none.
[[nodiscard]] inline std::string BuildEmitGlsl()
{
	return BuildGPUParticlesGlsl(KParticleComputeBuffersGlsl + std::string(R"GLSL(
layout(local_size_x = 64) in;

void main()
{
  const uint Thread     = gl_GlobalInvocationID.x;
  const uint Capacity   = uint(uParticles.uCounts.x);
  const uint Parity     = uint(uParticles.uCounts.z) & 1u;
  const uint ReadParity = 1u - Parity;

  if (Thread == 0u)
  {
    uArgs.uIndexCount    = 6u;
    uArgs.uInstanceCount = 0u;
    uArgs.uFirstIndex    = 0u;
    uArgs.uVertexOffset  = 0;
    uArgs.uFirstInstance = 0u;
    uArgs.uCounters[Parity * 4u + 0u] = 0u;
    uArgs.uCounters[Parity * 4u + 1u] = 0u;
    uArgs.uCounters[Parity * 4u + 2u] = 0u;
    uArgs.uCounters[Parity * 4u + 3u] = 0u;
  }

  const uint SpawnBound = uint(uParticles.uCounts.w);
  if (Thread >= SpawnBound || Thread >= Capacity)
  {
    return;
  }

  // The dead list is consumed through an atomic cursor: a thread that finds no free slot returns instead
  // of overwriting an occupied record, which is what makes a capped burst safe with no clamp pass.
  const uint Pop = atomicAdd(uArgs.uCounters[ReadParity * 4u + 2u], 1u);
  if (Pop >= uArgs.uCounters[ReadParity * 4u + 1u])
  {
    return;
  }
  const uint Slot = uIndexLists.uIndices[ReadParity * Capacity + Pop];

  // Which emitter owns this thread (the host handed us the cumulative spawn counts).
  const uint EmitterCount = min(uint(uParticles.uCounts.y), KParticlesMaxEmittersGLSL);
  uint  Emitter = 0u;
  float Cursor  = float(Thread);
  for (uint Index = 0u; Index < EmitterCount; ++Index)
  {
    float Count = ParticleEmitCount(Index);
    if (Cursor < Count) { Emitter = Index; break; }
    Cursor -= Count;
  }
  ParticleEmitter Desc = ParticleEmitterAt(Emitter);

  const uint Seed = Desc.Seed ^ (Slot * 0x9e3779b1u) ^ (Parity * 0x85ebca77u)
    ^ (Thread * 0x2545f491u) ^ 0x51ed270bu;
  const vec3 R0 = ParticleRandom3(Seed);
  const vec3 R1 = ParticleRandom3(Seed ^ 0x7f4a7c15u);
  const vec3 R2 = ParticleRandom3(Seed ^ 0x1b56c4e9u);
  const float SizeJitter = ParticleHashFloat(ParticleHashUint(Seed ^ 0x51ed270bu));

  // 1) the birth position, by shape.
  vec3 Position = Desc.Position;
  if (Desc.Shape == 1u)
  {
    float Radial = Desc.Radius * (0.25 + 0.75 * R1.x);
    Position += ParticleUnitVectorFromRandom(R0) * Radial;
  }
  else if (Desc.Shape == 2u)
  {
    Position += (R0 * 2.0 - vec3(1.0)) * Desc.BoxExtent;
  }
  else if (Desc.Shape == 3u)
  {
    float Angle = R0.x * 2.0 * KParticlesPiGLSL;
    Position += vec3(cos(Angle) * Desc.Radius, (R0.y - 0.5) * 0.05, sin(Angle) * Desc.Radius);
  }

  // 2) the birth velocity: a cone around the emitter axis.
  vec3 Axis = Desc.Direction;
  float AxisLengthSq = dot(Axis, Axis);
  Axis = (AxisLengthSq > 1.0e-6) ? (Axis / sqrt(AxisLengthSq)) : vec3(0.0, 1.0, 0.0);
  vec3 Tangent;
  vec3 Bitangent;
  ParticleConeBasis(Axis, Tangent, Bitangent);
  float HalfAngle = clamp(Desc.ConeAngle / KParticlesPiGLSL, 0.0, 1.0) * KParticlesPiGLSL;
  float CosMax    = cos(HalfAngle);
  float CosTheta  = CosMax + (1.0 - CosMax) * R1.y;
  float SinTheta  = sqrt(max(1.0 - CosTheta * CosTheta, 0.0));
  float Phi       = R1.z * 2.0 * KParticlesPiGLSL;
  vec3  Direction = Axis * CosTheta + (Tangent * cos(Phi) + Bitangent * sin(Phi)) * SinTheta;
  float Speed     = Desc.SpeedMin + (Desc.SpeedMax - Desc.SpeedMin) * R1.z;
  vec3  Velocity  = Direction * max(Speed, 0.0);

  // 3) the HDR birth colour, the lifetime and the size.
  float Jitter      = 1.0 + (R2.x - 0.5) * 2.0 * clamp(Desc.ColorJitter, 0.0, 1.0);
  float LifetimeLow = max(Desc.LifetimeMin, 1.0e-3);
  float LifetimeHigh = max(Desc.LifetimeMax, LifetimeLow);
  float Lifetime    = LifetimeLow + (LifetimeHigh - LifetimeLow) * R2.y;
  float Size        = max(Desc.SizeStart, 1.0e-3) * (0.85 + 0.30 * SizeJitter);
  float Rotation    = R2.z * 2.0 * KParticlesPiGLSL;

  uParticleData.uRecords[Slot * 4u + 0u] = vec4(Position, 0.0);
  uParticleData.uRecords[Slot * 4u + 1u] = vec4(Velocity, Lifetime);
  uParticleData.uRecords[Slot * 4u + 2u] = vec4(Desc.ColorStart * Jitter, 1.0);
  uParticleData.uRecords[Slot * 4u + 3u] = vec4(Size, Rotation, Desc.RotationSpeed, float(Emitter));

  atomicAdd(uArgs.uCounters[Parity * 4u + 3u], 1u);
}
)GLSL"));
}

/// @brief `GPUParticles.Simulate`: age, curl noise, gravity / wind / drag, both collision paths.
///
/// Per live particle, per sub-step:
///   1. `age += dt`; a lifetime overflow marks the record DEAD (`VelocityAndLife.w = 0`) -- the Compact
///      pass owns the recycling, so the physics pass never touches an index list;
///   2. `v += (gravity * GravityScale + wind) * dt`;
///   3. `v += curlNoise(p - noiseTravel) * (amplitude * turbulence) * dt` -- the divergence-free field;
///   4. `v *= exp(-(drag + emitter.drag) * dt)`;
///   5. `p += v * dt`;
///   6. the SDF resolve (push out along the gradient, reflect with restitution + friction) and then the
///      `GroundPlaneY` fallback.
///
/// Bindings: `0` = the frame block, `4` = the SDF L1 indirection (`usampler3D`), `5` = the SDF L2 brick
/// pool (`sampler3D`), `12` / `13` / `14` = the particle records / args / index lists.
[[nodiscard]] inline std::string BuildSimulateGlsl()
{
	return BuildGPUParticlesGlsl(KParticleComputeBuffersGlsl + std::string(R"GLSL(
layout(local_size_x = 64) in;

layout(set = 0, binding = 4) uniform usampler3D uSdfIndirection;
layout(set = 0, binding = 5) uniform sampler3D  uSdfPool;

void main()
{
  const uint Capacity = uint(uParticles.uCounts.x);
  const uint Slot     = gl_GlobalInvocationID.x;
  if (Slot >= Capacity)
  {
    return;
  }

  const uint Base = Slot * 4u;
  vec4 PositionAndAge = uParticleData.uRecords[Base + 0u];
  vec4 VelocityAndLife = uParticleData.uRecords[Base + 1u];
  if (!(VelocityAndLife.w > 0.0))
  {
    return;
  }

  const uint EmitterIndex = uint(uParticleData.uRecords[Base + 3u].w);
  const ParticleEmitter Desc = ParticleEmitterAt(EmitterIndex);

  const float Lifetime = VelocityAndLife.w;
  const float Dt       = max(uParticles.uGravityAndDelta.w, 0.0);
  const uint  Steps    = uint(clamp(uParticles.uSimParams.x, 1.0, 4.0));
  const float Step     = Dt / float(Steps);
  const float Frequency = max(uParticles.uCurlParams.x, 1.0e-4);
  const float CurlGain  = max(uParticles.uCurlParams.y, 0.0) * max(Desc.Turbulence, 0.0);
  const float Drag      = max(uParticles.uWindAndDrag.w, 0.0) + max(Desc.Drag, 0.0);
  const float Radius    = max(uParticles.uGroundParams.w, 0.0);
  const float Restitution = clamp(Desc.Restitution * uParticles.uGroundParams.y, 0.0, 1.0);
  const float Friction    = clamp(uParticles.uGroundParams.z, 0.0, 1.0);
  const uint  Flags       = uint(uParticles.uSdfBricks.w);
  const bool  bSdf        = (Flags & 1u) != 0u;
  const bool  bGround     = (Flags & 2u) != 0u;

  float Age      = PositionAndAge.w;
  vec3  Position = PositionAndAge.xyz;
  vec3  Velocity = VelocityAndLife.xyz;
  bool  bAlive   = true;

  for (uint Index = 0u; Index < Steps; ++Index)
  {
    Age += Step;
    if (Age >= Lifetime)
    {
      Age    = Lifetime;
      bAlive = false;
      break;
    }

    Velocity += (uParticles.uGravityAndDelta.xyz * Desc.GravityScale
      + uParticles.uWindAndDrag.xyz) * Step;

    if (CurlGain > 0.0)
    {
      Velocity += ParticleCurlNoise(Position) * (CurlGain * Step);
    }
    if (Drag > 0.0)
    {
      Velocity *= exp(-Drag * Step);
    }

    Position += Velocity * Step;

    // The full-scene SDF: the push-out (never the velocity) is what makes a penetration impossible.
    if (bSdf)
    {
      ParticleSdfCollide(uSdfIndirection, uSdfPool, Position, Velocity, Radius, Restitution, Friction);
    }

    // The zero-dependency fallback (and a floor under a bound volume).
    if (bGround)
    {
      float Floor = uParticles.uGroundParams.x + Radius;
      if (Position.y < Floor)
      {
        Position.y = Floor;
        if (Velocity.y < 0.0)
        {
          Velocity.y = -Velocity.y * Restitution;
          Velocity.x *= 1.0 - Friction;
          Velocity.z *= 1.0 - Friction;
        }
      }
    }
  }

  uParticleData.uRecords[Base + 0u] = vec4(Position, Age);
  uParticleData.uRecords[Base + 1u] = vec4(Velocity, bAlive ? Lifetime : 0.0);
}
)GLSL"));
}

/// @brief `GPUParticles.Compact`: survivors into the alive list, corpses into the next dead list.
///
/// The alive append increments the INDIRECT ARGUMENT itself, so the instance count the draw consumes is
/// produced entirely on the device -- there is no readback between the simulation and the draw.
///
/// Bindings: `0` = the frame block, `12` = the particle records, `13` = the args + counters,
/// `14` = the index lists.
[[nodiscard]] inline std::string BuildCompactGlsl()
{
	return BuildGPUParticlesGlsl(KParticleComputeBuffersGlsl + std::string(R"GLSL(
layout(local_size_x = 64) in;

void main()
{
  const uint Capacity = uint(uParticles.uCounts.x);
  const uint Slot     = gl_GlobalInvocationID.x;
  if (Slot >= Capacity)
  {
    return;
  }
  const uint Parity = uint(uParticles.uCounts.z) & 1u;

  if (uParticleData.uRecords[Slot * 4u + 1u].w > 0.0)
  {
    // The SAME atomic hands out both the instance slot and the alive index, so `gl_InstanceIndex` and
    // the index list can never disagree.
    const uint Instance = atomicAdd(uArgs.uInstanceCount, 1u);
    uIndexLists.uIndices[2u * Capacity + Parity * Capacity + Instance] = Slot;
    atomicAdd(uArgs.uCounters[Parity * 4u + 0u], 1u);
  }
  else
  {
    const uint Dead = atomicAdd(uArgs.uCounters[Parity * 4u + 1u], 1u);
    uIndexLists.uIndices[Parity * Capacity + Dead] = Slot;
  }
}
)GLSL"));
}

/// @brief The billboard vertex stage: one instance == one alive particle, six indices, no vertex buffer.
///
/// The corner is decoded from `gl_VertexIndex` (the index buffer is the constant `{0,1,2, 0,2,3}`), the
/// sprite is rotated in the billboard plane by the particle's own spin, and the age drives both the size
/// (birth -> death) and the HDR colour gradient.
///
/// Bindings: `0` = the frame block, `12` = the particle records, `13` = the alive index list.
[[nodiscard]] inline std::string BuildDrawVertexGlsl()
{
	return BuildGPUParticlesGlsl(R"GLSL(
layout(set = 0, binding = 12, std430) readonly buffer ParticleRecords
{
  vec4 uRecords[];
} uParticleData;

layout(set = 0, binding = 13, std430) readonly buffer ParticleAlive
{
  uint uIndices[];
} uAliveLists;

layout(location = 0) out vec2  vCorner;
layout(location = 1) out vec4  vColor;
layout(location = 2) out vec3  vWorldPosition;

void main()
{
  const uint Capacity = uint(uParticles.uCounts.x);
  const uint Parity   = uint(uParticles.uCounts.z) & 1u;
  const uint Slot     = uAliveLists.uIndices[2u * Capacity + Parity * Capacity + uint(gl_InstanceIndex)];
  const uint Base     = Slot * 4u;

  vec4 PositionAndAge = uParticleData.uRecords[Base + 0u];
  vec4 VelocityAndLife = uParticleData.uRecords[Base + 1u];
  vec4 BirthColor     = uParticleData.uRecords[Base + 2u];
  vec4 SizeRotParam   = uParticleData.uRecords[Base + 3u];

  const float Lifetime = max(VelocityAndLife.w, 1.0e-4);
  const float AgeT     = clamp(PositionAndAge.w / Lifetime, 0.0, 1.0);
  const ParticleEmitter Desc = ParticleEmitterAt(uint(SizeRotParam.w));

  const float Size  = ParticleSizeAt(SizeRotParam.x, Desc.SizeStart, Desc.SizeEnd, AgeT);
  const float Angle = SizeRotParam.y + SizeRotParam.z * PositionAndAge.w;
  const float CosA  = cos(Angle);
  const float SinA  = sin(Angle);

  // The quad's corner from the index: (0,0) (1,0) (0,1) (1,1) -> +/-1 in the billboard plane.
  vec2 Corner = vec2(float(gl_VertexIndex & 1u), float((gl_VertexIndex >> 1u) & 1u)) * 2.0 - vec2(1.0);
  vec2 Local  = vec2(Corner.x * CosA - Corner.y * SinA, Corner.x * SinA + Corner.y * CosA)
    * (max(Size, 0.0) * 0.5);

  vec3 World = PositionAndAge.xyz + uParticles.uCameraRight.xyz * Local.x
    + uParticles.uCameraUp.xyz * Local.y;

  vCorner        = Corner;
  vColor         = vec4(ParticleColorAt(BirthColor.rgb, Desc.ColorEnd, AgeT), BirthColor.a);
  vWorldPosition = PositionAndAge.xyz;
  gl_Position    = uParticles.uViewProj * vec4(World, 1.0);
}
)GLSL");
}

/// @brief The billboard pixel stage: the round soft sprite, the Reverse-Z soft edge, the HDR glow.
///
/// `PARTICLES_BLEND_ADDITIVE == 1` premultiplies the colour and relies on the pipeline's `One / One`
/// state; mode `0` emits straight alpha and relies on `SrcAlpha / OneMinusSrcAlpha`. The two stages are
/// built from ONE source, so the soft edge and the radial falloff cannot diverge between the modes.
///
/// Bindings: `0` = the frame block, `4` = the opaque scene's Reverse-Z depth.
[[nodiscard]] inline std::string BuildDrawFragmentGlsl(bool bAdditive)
{
	std::string Defines;
	Defines += bAdditive ? "#define PARTICLES_BLEND_ADDITIVE 1\n"
						 : "#define PARTICLES_BLEND_ADDITIVE 0\n";

	return BuildGPUParticlesGlsl(R"GLSL(
layout(set = 0, binding = 4) uniform sampler2D uSceneDepth;

layout(location = 0) in vec2 vCorner;
layout(location = 1) in vec4 vColor;
layout(location = 2) in vec3 vWorldPosition;

layout(location = 0) out vec4 oColor;

void main()
{
  // A round sprite: the squared radius is the falloff parameter, and the corners are cut away.
  float RadiusSq = dot(vCorner, vCorner);
  if (RadiusSq > 1.0)
  {
    discard;
  }
  float Falloff = 1.0 - RadiusSq;
  Falloff *= Falloff;

  // The Reverse-Z soft edge: a sprite that meets geometry dissolves over `uDepthParams.z` metres.
  float Soft = 1.0;
  if ((uint(uParticles.uSdfBricks.w) & 4u) != 0u)
  {
    vec2  Uv       = gl_FragCoord.xy * uParticles.uScreenParams.zw;
    float SceneZ   = texture(uSceneDepth, Uv).r;
    Soft = ParticleSoftFade(SceneZ, gl_FragCoord.z);
  }

  float Alpha = Falloff * Soft * clamp(vColor.a, 0.0, 1.0);
  if (Alpha <= 1.0 / 255.0)
  {
    discard;
  }

  // A gentle sun-facing gain: an additive sprite glows harder when the eye looks towards the light,
  // which is what makes a drift of fireflies read as lit dust rather than as flat dots.
  vec3 Sun = uParticles.uSunDirection.xyz;
  vec3 View = normalize(vWorldPosition - uParticles.uCameraPosition.xyz);
  float Back = clamp(dot(View, Sun), 0.0, 1.0);
  float Glow = 0.75 + 0.50 * Back;

  vec3 Color = vColor.rgb * Glow * max(uParticles.uSunDirection.w, 0.0);

#if PARTICLES_BLEND_ADDITIVE
  oColor = vec4(Color * Alpha, Alpha);
#else
  oColor = vec4(Color, Alpha);
#endif
}
)GLSL", Defines);
}

} // namespace Maho::GPUParticlesShaders
