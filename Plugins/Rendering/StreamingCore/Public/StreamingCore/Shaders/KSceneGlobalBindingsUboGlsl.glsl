
struct FSceneGlobalBindings
{
  uint64_t InstanceBoundsBda;
  uint64_t InstanceMetaBda;
  uint64_t InstanceCustomDataBda;
  uint64_t MaterialParamBda;
  uint64_t FeedbackHashBda;
  uint   CsmAtlasBindlessSlot;
  uint   SurfaceCacheRadianceBindlessSlot;
  uint   SkyCubeBindlessSlot;
  uint   VtAtlasBindlessSlot;
  uint   AbiVersion;
  uint   InstanceCount;
  uint   InstanceCapacity;
  uint   FrameEpoch;
};
