
//@MAHO_UBO_BLOCK@

layout(location = 0) in vec3 aWorldPosition;
layout(location = 0) out vec3 vWorldPosition;

void main()
{
  vWorldPosition = aWorldPosition;
  gl_Position    = uPush.uViewProj * vec4(aWorldPosition, 1.0);
}
