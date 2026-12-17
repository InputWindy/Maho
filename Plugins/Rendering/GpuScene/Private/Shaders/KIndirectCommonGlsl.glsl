#version 450
// Push values are immutable for both passes. The report also carries
// the exact source bits, independently of the light table revision.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
layout(local_size_x=64) in;

const uint IL_VERSION=1u;
const uint IL_RECEIVER_FLAGS=47u;
shared uint ilReady;
shared uint ilCounts[4];

void ilHeader(out uint words[23]) {
    words=uint[23](IL_VERSION,ilWork.View,ilWork.Width,ilWork.Height,
        ilWork.SceneLo,ilWork.SceneHi,ilWork.GeometryLo,ilWork.GeometryHi,
        ilWork.TextureLo,ilWork.TextureHi,ilWork.RevisionLo,ilWork.RevisionHi,
        ilWork.SkyLo,ilWork.SkyHi,ilWork.Present,0u,
        ilWork.Red,ilWork.Green,ilWork.Blue,ilWork.LowerRed,ilWork.LowerGreen,
        ilWork.LowerBlue,ilWork.Intensity);
}

void ilFault(uint bits) { atomicOr(ilReport[15],bits); }
uint ilGroup() { return gl_WorkGroupID.y*gl_NumWorkGroups.x+gl_WorkGroupID.x; }
uint ilSize() { return ilWork.Width*ilWork.Height; }

bool ilEnergy(vec3 v) {
    return all(greaterThanEqual(v,vec3(0.0))) && !any(isinf(v)) && !any(isnan(v));
}

bool ilLit(vec3 v) { return any(greaterThan(v,vec3(0.0))); }

void ilFlush(uint lane,uint first,uint total) {
    barrier();
    if (lane<4u && ilCounts[lane]!=0u)
        atomicAdd(ilReport[lane<3u?first+lane:total],ilCounts[lane]);
}
