#version 450

layout(location = 0) in vec2 vUV;

layout(set = 0, binding = 4) uniform sampler2D uAlbedo;
// `readonly`: a fragment-stage SSBO must carry the NonWritable decoration unless
// `fragmentStoresAndAtomics` is enabled, and this palette is read-only by design.
//@MAHO_UBO_BLOCK@

layout(location = 0) out vec4 OutColor;

void main()
{
	const vec4 Sample = texture(uAlbedo, vUV);
	// The SSBO read is the "SSBO in a graphics pass" proof: this pipeline declares
	// StorageBufferBindingCount = 1 and the pass binds a real buffer before the draw.
	const float Bias = Values[0];
	OutColor = vec4(Sample.rgb * Bias, Sample.a);
}
