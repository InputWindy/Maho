#version 450

layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;

// Set 0 slot 0..2 -> bindings 4..6 (the RHI's fixed binding table).
layout(set = 0, binding = 4) uniform usampler2D uVisibility; ///< R32G32_UInt: {InstanceId, PackedTri}
layout(set = 0, binding = 5) uniform usampler2D uPageTable;  ///< R32_UInt:    packed page entry
layout(set = 0, binding = 6) uniform usampler2D uIntegerClear; ///< R32G32_UInt: integer-cleared target

//@MAHO_UBO_BLOCK@

void main()
{
	uint Index = 0u;

	// [0 .. 31] the 4x4 R32G32_UInt texture, both channels per texel, row-major.
	for (int Y = 0; Y < 4; ++Y)
	{
		for (int X = 0; X < 4; ++X)
		{
			const uvec4 Sample = texelFetch(uVisibility, ivec2(X, Y), 0);
			Values[Index] = Sample.x;
			++Index;
			Values[Index] = Sample.y;
			++Index;
		}
	}

	// [32 .. 47] the 4x4 R32_UInt texture, one channel per texel, row-major.
	for (int Y = 0; Y < 4; ++Y)
	{
		for (int X = 0; X < 4; ++X)
		{
			Values[Index] = texelFetch(uPageTable, ivec2(X, Y), 0).x;
			++Index;
		}
	}

	// [48 .. 49] the integer CLEAR that `BeginRendering` wrote (texel (0,0) is never drawn over).
	const uvec4 Cleared = texelFetch(uIntegerClear, ivec2(0, 0), 0);
	Values[Index] = Cleared.x;
	++Index;
	Values[Index] = Cleared.y;
	++Index;

	// [50 .. 51] the texel the integer-format graphics pipeline actually drew (lower-right corner).
	const uvec4 Drawn = texelFetch(uIntegerClear, ivec2(3, 3), 0);
	Values[Index] = Drawn.x;
	++Index;
	Values[Index] = Drawn.y;
}
