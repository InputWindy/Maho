
layout(set = 0, binding = 4) uniform sampler2D uAlbedoAtlas;
layout(set = 0, binding = 5) uniform sampler2D uNormalAtlas;
layout(set = 0, binding = 6) uniform sampler2D uDepthAtlas;
#if KSC_ENCODED
layout(set = 0, binding = 7)  uniform sampler2D uEmissiveAtlas;
layout(set = 0, binding = 8)  uniform sampler2D uRadianceHistory;
layout(set = 0, binding = 9)  uniform sampler3D uSdfClipmap;
layout(set = 0, binding = 10) uniform sampler2D uShadowMap;
#else
layout(set = 0, binding = 7) uniform sampler2D uRadianceHistory;
layout(set = 0, binding = 8) uniform sampler3D uSdfClipmap;
layout(set = 0, binding = 9) uniform sampler2D uShadowMap;
#endif
