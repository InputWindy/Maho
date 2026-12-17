#version 450
// The producer and both indirect consumers execute under the same graphics
// submission. The queue carries the view and all three snapshot identities.
//@MAHO_UBO_BLOCK@
uvec2 vfDisplay() { return uvec2(vfWork.SceneLo,vfWork.SceneHi); }
uvec2 vfInstallation() { return uvec2(vfWork.GeometryLo,vfWork.GeometryHi); }
uvec2 vfMapping() { return uvec2(vfWork.TextureLo,vfWork.TextureHi); }
