
layout(location = 0) in vec3 vWorldPosition;
layout(location = 0) out vec4 oColor;

// The headland's own colour. A dry earth brown, R-dominant: no water pixel in this fixture can look like
// it (the lake reads green/blue and the foam reads near white), so a single pixel keeping this value is
// proof that the water fragment stage DISCARDED itself there.
const vec3 KLAND_COLOR = vec3(0.33, 0.22, 0.10);

void main()
{
  // Anything above the mean surface belongs to the headland, not to the bed.
  if (vWorldPosition.y > 0.05)
  {
    oColor = vec4(KLAND_COLOR, 1.0);
    return;
  }
  // A warm sand bed with a soft checker and a fine grain: enough structure that a caustic web crossing it
  // is visible in the readback, and flat enough that it never competes with the water's own colour.
  vec2  P        = vWorldPosition.xz;
  float Checker  = mod(floor(P.x * 0.5) + floor(P.y * 0.5), 2.0);
  float Grain    = 0.5 + 0.5 * sin(P.x * 3.1 + P.y * 2.3);
  float Shade    = 0.35 + 0.35 * Checker + 0.15 * Grain;
  vec3  Sand     = mix(vec3(0.50, 0.47, 0.38), vec3(0.62, 0.58, 0.46), Shade);
  oColor = vec4(Sand, 1.0);
}
