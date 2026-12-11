#version 450
// Maho GPU particle simulate (task W2B.3, pass 1): spawn + integrate + collide + compact.
layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

// -- The emitter block: GENERATED, not hand-written ------------------------------------------------
//
// `Shaders/Blocks/VfxEmitter.block` is the ONE declaration of `VfxEmitterBlock` (the GPU block) and of
// `FGpuVfxEmitterUniform` (its C++ mirror). `maho_generate_ubo_layout` emitted the offsets and this
// GLSL text from ONE std140 pass, `IVFX.h` pins every offset with `offsetof`, and
// `Maho::BuildVfxKernelSource` splices the declaration at the marker below. The block name
// (`VfxEmitterBlock`) and the instance name (`Emitter`) are FROZEN shader identifiers: every line of
// this kernel reads `Emitter.*`.
//@MAHO_UBO_BLOCK@

// -- The six Set 0 storage buffers: GENERATED too, one marker per declaration -----------------------
//
// `Shaders/Blocks/VfxParticleBuffer.block`, `VfxAliveIndexBuffer.block`, `VfxAliveCountBuffer.block`,
// `VfxSortKeyBuffer.block`, `VfxSortedIndexBuffer.block` and `VfxDrawArgsBuffer.block` are the ONE
// declaration of each SSBO: its block name, its access qualifier, its `set`/`binding` and its members.
// `maho_generate_ubo_layout` emitted the `K<Prefix>Binding` constant the C++ descriptor-set layout
// binds AND the GLSL text spliced below, from ONE std430 pass, so `Commands.BindStorageBuffer(<slot>)`
// and the `binding = N` in the declaration are the same number.
//
// The 64 B record type is NOT declared here any more: `struct VfxParticle` travels WITH the
// `VfxParticleBuffer` text, so the three kernels that declare that buffer share ONE definition instead
// of two verbatim copies plus a type-erased `uint` placeholder.
//
// `Maho::BuildVfxKernelSource` splices these markers in SOURCE ORDER.
// binding 12: the particle records (`struct VfxParticle` arrives with this text)
//@MAHO_UBO_BLOCK@
// binding 13: the compacted live slot list
//@MAHO_UBO_BLOCK@
// binding 14: the atomic alive counter and the published count
//@MAHO_UBO_BLOCK@
// binding 15: this frame's 32-bit sort keys
//@MAHO_UBO_BLOCK@
// binding 16: the sort payload (the particle slot behind each key)
//@MAHO_UBO_BLOCK@
// binding 17: the five indirect-draw words pass 3 writes
//@MAHO_UBO_BLOCK@

layout(set = 0, binding = 4) uniform sampler3D VfxSdfVolume;
layout(set = 0, binding = 5) uniform sampler2D VfxSceneDepth;

const float KVfxPi    = 3.14159265358979;
const float KVfxTwoPi = 6.283185307179586;
const float KVfxCurlK = 1.5;

// SplitMix32 -- the ONE random primitive of this plugin, bit-identical to VfxSplitMix32 in IVFX.h.
uint VfxHash(inout uint State)
{
	State += 0x9E3779B9u;
	uint Value = State;
	Value ^= Value >> 16u;
	Value *= 0x21F0AAADu;
	Value ^= Value >> 15u;
	Value *= 0x735A2D97u;
	Value ^= Value >> 15u;
	return Value;
}

float VfxUnit(inout uint State)
{
	return float(VfxHash(State) >> 8u) * (1.0 / 16777216.0);
}

float VfxRange(inout uint State, float MinValue, float MaxValue)
{
	return MinValue + (MaxValue - MinValue) * VfxUnit(State);
}

vec3 VfxCurlNoise(vec3 Position, float Phase)
{
	return vec3(-KVfxCurlK * cos(KVfxCurlK * Position.z + Phase),
	            -KVfxCurlK * cos(KVfxCurlK * Position.x + Phase),
	            -KVfxCurlK * cos(KVfxCurlK * Position.y + Phase));
}

// The RNG stream of one slot's spawn: plain wrap-around uint arithmetic in BOTH languages.
uint VfxSpawnState(uint Index)
{
	return Emitter.Seed + (Index + 1u) * 0x9E3779B9u;
}

void VfxSpawnParticle(uint Index, out VfxParticle Result)
{
	uint Rng = VfxSpawnState(Index);

	// Uniform on a spherical cap around +Y (the exact `SampleConeDirection` of the CPU simulator).
	float CosMax   = cos(clamp(Emitter.Shape.z, 0.0, KVfxPi));
	float CosTheta = CosMax + (1.0 - CosMax) * VfxUnit(Rng);
	float SinTheta = sqrt(max(0.0, 1.0 - CosTheta * CosTheta));
	float Phi      = KVfxTwoPi * VfxUnit(Rng);
	vec3  Direction = vec3(SinTheta * cos(Phi), CosTheta, SinTheta * sin(Phi));

	float Speed     = VfxRange(Rng, Emitter.LifetimeSpeed.z, Emitter.LifetimeSpeed.w);
	float Lifetime  = max(VfxRange(Rng, Emitter.LifetimeSpeed.x, Emitter.LifetimeSpeed.y), 1.0e-4);
	float SeedUnit  = VfxUnit(Rng);

	Result.PositionAge  = vec4(Emitter.Origin.xyz, 0.0);
	Result.VelocitySize = vec4(Direction * Speed, Emitter.Shape.x);
	Result.Color        = Emitter.ColorStart;
	Result.Misc         = vec4(Lifetime, 0.0, SeedUnit, 1.0);
}

// The sample SDF is an R8_UNorm volume: `distance = (texel * 2 - 1) * SdfBounds.w`, addressed by the
// world box `SdfBounds.xyz +- SdfBounds.w`. Outside the box there is no surface, so the probe reports
// "far away" instead of clamping to a border texel (which would be a phantom wall).
float VfxSampleSdf(vec3 WorldPos)
{
	if (!(Emitter.SdfBounds.w > 0.0))
	{
		return 1.0e9;
	}
	vec3 Uvw = (WorldPos - Emitter.SdfBounds.xyz) / (2.0 * Emitter.SdfBounds.w) + 0.5;
	if (any(lessThan(Uvw, vec3(0.0))) || any(greaterThan(Uvw, vec3(1.0))))
	{
		return Emitter.SdfBounds.w;
	}
	return (textureLod(VfxSdfVolume, Uvw, 0.0).r * 2.0 - 1.0) * Emitter.SdfBounds.w;
}

vec3 VfxSampleSdfNormal(vec3 WorldPos)
{
	const float Step = max(Emitter.SdfBounds.w * 0.01, 1.0e-3);
	float dx = VfxSampleSdf(WorldPos + vec3(Step, 0.0, 0.0))
	         - VfxSampleSdf(WorldPos - vec3(Step, 0.0, 0.0));
	float dy = VfxSampleSdf(WorldPos + vec3(0.0, Step, 0.0))
	         - VfxSampleSdf(WorldPos - vec3(0.0, Step, 0.0));
	float dz = VfxSampleSdf(WorldPos + vec3(0.0, 0.0, Step))
	         - VfxSampleSdf(WorldPos - vec3(0.0, 0.0, Step));
	vec3 Normal = vec3(dx, dy, dz);
	return dot(Normal, Normal) > 0.0 ? normalize(Normal) : vec3(0.0, 1.0, 0.0);
}

// One collision resolver, shared by every mode: push the centre out of the surface and reflect only the
// INWARD velocity component, so a spark skids along a wall instead of sticking to it.
void VfxResolveSurface(inout vec3 Position, inout vec3 Velocity, vec3 Normal, float Distance,
	float Radius)
{
	Position += Normal * (Radius - Distance);
	float NormalVelocity = dot(Velocity, Normal);
	if (NormalVelocity < 0.0)
	{
		Velocity -= Normal * ((1.0 + clamp(Emitter.Shape.w, 0.0, 1.0)) * NormalVelocity);
	}
}

void VfxResolveCollisions(inout vec3 Position, inout vec3 Velocity, float Radius)
{
	// 1. analytic half-space: `d = dot(p, n) - w`
	if ((Emitter.CollisionFlags & 1u) != 0u)
	{
		vec3  Normal   = normalize(Emitter.CollisionPlane.xyz + vec3(0.0, 1.0e-6, 0.0));
		float Distance = dot(Position, Normal) - Emitter.CollisionPlane.w;
		if (Distance < Radius)
		{
			VfxResolveSurface(Position, Velocity, Normal, Distance, Radius);
		}
	}

	// 2. trilinear SDF volume
	if ((Emitter.CollisionFlags & 2u) != 0u)
	{
		float Distance = VfxSampleSdf(Position);
		if (Distance < Radius)
		{
			VfxResolveSurface(Position, Velocity, VfxSampleSdfNormal(Position), Distance, Radius);
		}
	}

	// 3. linear scene depth: a particle may never sink behind the geometry the depth buffer recorded.
	//    `ViewProj` is the ordinary column-major view-projection and the sampled value is the LINEAR
	//    view depth (`clip.w`), which is exactly what the soft-particle fade compares against too.
	if ((Emitter.CollisionFlags & 4u) != 0u)
	{
		vec4 Clip = Emitter.ViewProj * vec4(Position, 1.0);
		if (Clip.w > 0.0)
		{
			vec2 Uv = Clip.xy / Clip.w * 0.5 + 0.5;
			if (all(greaterThanEqual(Uv, vec2(0.0))) && all(lessThanEqual(Uv, vec2(1.0))))
			{
				float SceneDepth = textureLod(VfxSceneDepth, Uv, 0.0).r;
				if (Clip.w > SceneDepth)
				{
					vec3  Forward  = normalize(Emitter.CameraDirection.xyz + vec3(0.0, 0.0, 1.0e-6));
					float Overshoot = Clip.w - SceneDepth;
					Position    -= Forward * Overshoot;
					Velocity    -= Forward * max(dot(Velocity, Forward), 0.0);
				}
			}
		}
	}
}

void main()
{
	uint Index = gl_GlobalInvocationID.x;
	if (Index >= Emitter.ParticleCapacity)
	{
		return;
	}

	// The reset pass: re-seed every slot and leave the compaction to the next frame. `AliveCounts[0]`
	// is cleared by `RecordReset`'s device-side fill, so a reset is exactly "one spawn dispatch".
	if ((Emitter.Flags & 1u) != 0u)
	{
		VfxParticle Fresh;
		VfxSpawnParticle(Index, Fresh);
		Particles[Index] = Fresh;
		return;
	}

	VfxParticle Particle = Particles[Index];
	float DeltaSeconds   = max(Emitter.Timing.x, 0.0);

	// A dead slot may re-spawn: `SpawnBudget` is a PERMILLE budget and the slot's own hash decides, so
	// the count per frame is a deterministic function of (slot, frame) -- no host-side accumulator.
	if (Particle.Misc.x <= 0.0 || Particle.Misc.w < 0.5)
	{
		float SpawnChance = clamp(float(Emitter.SpawnBudget) * 0.001, 0.0, 1.0);
		if (SpawnChance > 0.0)
		{
			uint SpawnRng = VfxSpawnState(Index) ^ (uint(Emitter.Timing.y * 1000.0) * 0x85EBCA6Bu);
			if (VfxUnit(SpawnRng) < SpawnChance)
			{
				VfxSpawnParticle(Index, Particle);
			}
		}
	}

	float Lifetime = Particle.Misc.x;
	float Age      = Particle.PositionAge.w + DeltaSeconds;
	bool  bAlive   = (Lifetime > 0.0) && (Age < Lifetime);
	if (!bAlive)
	{
		// Dead: the CPU kernel returns BEFORE integrating, so a dying particle keeps its last position.
		Particle.Misc.w = 0.0;
		Particles[Index] = Particle;
		return;
	}

	vec3 Position = Particle.PositionAge.xyz;
	vec3 Velocity = Particle.VelocitySize.xyz;

	Velocity += Emitter.Gravity.xyz * DeltaSeconds;
	if ((Emitter.Flags & 2u) != 0u && Emitter.Timing.z != 0.0)
	{
		float Phase = Particle.Misc.z * KVfxTwoPi + Emitter.Timing.y * 0.7;
		Velocity += VfxCurlNoise(Position, Phase) * (Emitter.Timing.z * DeltaSeconds);
	}
	Velocity *= 1.0 / (1.0 + max(Emitter.Timing.w, 0.0) * DeltaSeconds);
	Position += Velocity * DeltaSeconds;

	float Radius = max(Particle.VelocitySize.w * 0.5, 1.0e-3);
	VfxResolveCollisions(Position, Velocity, Radius);

	float AgeFraction = clamp(Age / Lifetime, 0.0, 1.0);
	Particle.PositionAge  = vec4(Position, Age);
	Particle.VelocitySize = vec4(Velocity,
		mix(Emitter.Shape.x, Emitter.Shape.y, AgeFraction));
	Particle.Color        = mix(Emitter.ColorStart, Emitter.ColorEnd, AgeFraction);
	Particle.Misc.y       = Particle.Misc.y + DeltaSeconds * 0.5;
	Particle.Misc.w       = 1.0;
	Particles[Index]      = Particle;

	// ATOMIC ALIVE COMPACTION: the slot list is dense and race-free (one atomic per live particle) and
	// `AliveCounts[0]` is the SINGLE number the indirect-args pass consumes, so no host readback exists.
	uint Slot = atomicAdd(AliveCounts[0], 1u);
	if (Slot < Emitter.ParticleCapacity)
	{
		AliveIndices[Slot] = Index;
	}
}
