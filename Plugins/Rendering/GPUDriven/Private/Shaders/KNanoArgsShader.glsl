
// GENERATED: `Shaders/Blocks/NanoQueueArgs.block` (`std430` buffer, literal `binding 12` -- this probe's
// ONLY storage slot, which is why the plan-B queue has one `.block` per pass that declares it).
// `BuildNanoArgsShaderSource` splices it here, where the hand-written declaration used to sit.
//@MAHO_UBO_BLOCK@

void main()
{
  if (gl_GlobalInvocationID.x != 0u)
  {
    return;
  }
  const uint Level = uWords[K_NANO_W_LEVEL_OUT];
  const uint Count = ((Level & 1u) == 0u) ? uWords[K_NANO_W_COUNT0] : uWords[K_NANO_W_COUNT1];

  // Level cursor: `LEVEL_IN` is what the BFS kernel reads, so incrementing the "next level" word
  // cannot race the layer that is still reading its own cursor.
  uWords[K_NANO_W_LEVEL_IN]  = Level;
  uWords[K_NANO_W_LEVEL_OUT] = Level + 1u;

  uWords[K_NANO_W_ARGS + 0u] = (Count + 63u) / 64u;
  uWords[K_NANO_W_ARGS + 1u] = 1u;
  uWords[K_NANO_W_ARGS + 2u] = 1u;

  // Reset the NEXT ping-pong counter before its producer starts.
  if ((Level & 1u) == 0u)
  {
    uWords[K_NANO_W_COUNT1] = 0u;
  }
  else
  {
    uWords[K_NANO_W_COUNT0] = 0u;
  }

  // The cluster window is sized from the accumulated count, so the final probe (after the last layer)
  // publishes the real `GPUDriven.NanoClusterCull` dispatch.
  uWords[K_NANO_W_CLUSTER_ARGS + 0u] = (uWords[K_NANO_W_CLUSTERS] + 63u) / 64u;
  uWords[K_NANO_W_CLUSTER_ARGS + 1u] = 1u;
  uWords[K_NANO_W_CLUSTER_ARGS + 2u] = 1u;
}
