
// Maho standard soft-particle depth fade (task W2B.3). Requires `VfxSceneDepth`, a sampler2D holding
// the LINEAR view depth (clip.w) of the opaque scene, bound to Set 0 binding 5 -- the same texture the
// GPU collision pass samples, so the two can never disagree about what "the scene" is.
float VfxSoftParticleDepthFade(float SceneDepthLinear, float ParticleDepthLinear, float FadeDistance)
{
	if (!(FadeDistance > 0.0))
	{
		return 1.0; // no fade requested: the pre-Wave-2B hard edge, bit for bit
	}
	// `d > 0` means the particle is IN FRONT of the scene; the fade reaches exactly 0 at the surface,
	// which is what removes the visible intersection line of a sprite half-buried in a wall.
	float Delta = SceneDepthLinear - ParticleDepthLinear;
	return clamp(Delta / FadeDistance, 0.0, 1.0);
}
