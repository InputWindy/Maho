
layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

// Set 0 binding 12: the request array, 4 words per record (the FStreamingRequestGpu stride).
//
// The declaration here is GENERATED, not written: `Shaders/Blocks/StreamingProduceOutput.block` is its
// single source (block name, `writeonly`, binding `KStreamingProduceOutputBinding`, std430, a runtime
// array at offset 0) and `Maho::StreamingCoreDetail::BuildKernelSource`
// (`Private/StreamingCoreShaderBlocks.h`) splices the generated text at this marker when the kernel is
// assembled. The marker must stay EXACTLY where the hand-written
// `buffer StreamingProduceOutput { uint uRequests[]; };` declaration used to be: a block declaration's
// position is load-bearing (moving one reproducibly changed a driver's codegen in this codebase while the
// SPIR-V offsets stayed identical), so `StreamingCoreShaderBlocks.h` asserts the marker COUNT of every
// kernel at compile time.
//@MAHO_UBO_BLOCK@

// The push constant is generated the same way from `Shaders/Blocks/StreamingProducePush.block`;
// `KStreamingProducePushBlockBytes` (16 B) is the `VkPushConstantRange::size` the pipeline declares and
// the size the dispatch pushes -- one number, both call sites.
//@MAHO_UBO_BLOCK@

void main()
{
  const uint ThreadId = gl_GlobalInvocationID.x;
  if (ThreadId >= uProduce.ThreadCount)
  {
    return;
  }

  const uint PixelX = ThreadId % uProduce.SimulatedWidth;
  const uint PixelY = ThreadId / uProduce.SimulatedWidth;
  const uint TilesPerRow = (uProduce.SimulatedWidth + (1u << uProduce.TileShift) - 1u) >> uProduce.TileShift;
  const uint TileX = PixelX >> uProduce.TileShift;
  const uint TileY = PixelY >> uProduce.TileShift;
  const uint PageIndex = TileY * TilesPerRow + TileX;   // one unique page per simulated tile

  const uint CategoryCount = max(uProduce.CategoryCount, 1u);
  const uint Category = PageIndex % CategoryCount;
  // The priority is TILE-constant, not pixel-constant: a per-pixel priority would make every pixel its own
  // unique request and defeat the whole point of the dedupe.
  const float Priority = float((PageIndex % 8u) + 1u) * 0.25;

  const uint Base = ThreadId * 4u;
  uRequests[Base + 0u] = (Category << KStreamingCategoryShift) | (PageIndex & 0x3FFFFFFFu);
  uRequests[Base + 1u] = ((PageIndex & 0xFFFFFu) << 12u) | 1u;
  uRequests[Base + 2u] = QuantizeStreamingPriority(Category, Priority);
  uRequests[Base + 3u] = ThreadId;   // provenance, so the CPU can audit without re-simulating
}
