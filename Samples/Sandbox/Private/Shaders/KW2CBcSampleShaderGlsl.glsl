
#version 450

layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;

// Set 0 slot 0 of the sampled-texture group -> binding KMaxUniformBindings + 0 == 4.
layout(set = 0, binding = 4) uniform sampler2D Source;

// Set 0 slot 0 of the storage-buffer group -> binding KStorageBufferBindingBase + 0 == 12.
//@MAHO_UBO_BLOCK@

//@MAHO_UBO_BLOCK@

void main()
{
	Out.Values[0] = texture(Source, P.UvA.xy);
	Out.Values[1] = texture(Source, P.UvA.zw);
	Out.Values[2] = texture(Source, P.UvB.xy);
	Out.Values[3] = texture(Source, P.UvB.zw);
}
