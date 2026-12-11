
layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 4) uniform sampler2D uField;
layout(set = 0, binding = 5) uniform sampler2D uColor;

// ONE `FRHIDrawIndexedIndirectCommand` (20 B). The GPU wrote `uInstanceCount` with an atomicAdd.
//@MAHO_UBO_BLOCK@

//@MAHO_UBO_BLOCK@

//@MAHO_UBO_BLOCK@

void main()
{
  ivec2 Texel = ivec2(gl_GlobalInvocationID.xy);
  int   Field = max(uPush.uInfo.x, 1);

  if (Texel.x == 0 && Texel.y == 0)
  {
    uOut.uCounters = uvec4(uArgs.uInstanceCount, uArgs.uIndexCount, 0u, 0u);
  }

  if (Texel.x < Field && Texel.y < Field)
  {
    vec2 Bend = texture(uField, (vec2(Texel) + vec2(0.5)) / float(Field)).rg;
    uOut.uBend[Texel.y * Field + Texel.x] = length(Bend);
  }

  // The lit-pixel census, eight texels per axis per invocation: a "lit" pixel is one the meadow changed
  // (the clear colour is black, so any luminance above the noise floor came from a blade).
  int Lit = 0;
  int Green = 0;
  for (int Y = 0; Y < 8; ++Y)
  {
    for (int X = 0; X < 8; ++X)
    {
      ivec2 Pixel = Texel * 8 + ivec2(X, Y);
      if (Pixel.x >= uPush.uInfo.y || Pixel.y >= uPush.uInfo.z)
      {
        continue;
      }
      vec3  Color = texelFetch(uColor, Pixel, 0).rgb;
      float Lum   = dot(Color, vec3(0.2126, 0.7152, 0.0722));
      if (Lum > 0.06)
      {
        ++Lit;
        if (Color.g > Color.r * 1.05 && Color.g > Color.b * 1.05)
        {
          ++Green;
        }
      }
    }
  }
  atomicAdd(uOut.uCounters.z, uint(Lit));
  atomicAdd(uOut.uCounters.w, uint(Green));
}
