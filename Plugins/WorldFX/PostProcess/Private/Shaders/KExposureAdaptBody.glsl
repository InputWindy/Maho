
layout(local_size_x = 64) in;

// READ-WRITE on purpose: this pass both reduces the histogram and ZEROES it for the next frame,
// which is what keeps the whole exposure loop inside one command list with no CPU round trip.
//
// TWO generated blocks, in this order (the order is the `.glsl`'s own, and the assembler walks the
// markers in source order -- see `PostProcessShaders.h`):
//   `HistogramBuffer` at `binding 12`  -- `Private/Shaders/Blocks/HistogramBuffer.block`;
//   `ExposureBuffer`  at `binding 13`  -- `Private/Shaders/Blocks/ExposureBuffer.block` (the read-write
//                                         half of the exposure state; the tone-map pass declares the
//                                         SAME block `readonly` at `binding 12`, which is why that pass
//                                         has its own `ExposureReadBuffer.block`).
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@

void main()
{
  if (gl_GlobalInvocationID.x != 0u)
  {
    return;
  }

  float Compensation = max(uPost.uPostTiming.w, 0.0);
  float Target = 1.0;
  float AverageLog = uExposure.y;

  if (uPost.uPostExposure.x < 0.5)
  {
    // Manual exposure: EV100 = 0 means "1.0 stays 1.0".
    Target = exp2(-uPost.uPostTiming.z) * Compensation;
  }
  else
  {
    float Total = 0.0;
    for (int Index = 0; Index < 64; ++Index)
    {
      Total += float(uBins[Index]);
    }
    if (Total > 0.0)
    {
      float Low  = clamp(uPost.uPostAdaptation.x, 0.0, 1.0) * Total;
      float High = clamp(uPost.uPostAdaptation.y, 0.0, 1.0) * Total;
      float BinCount = max(uPost.uPostExposure.w, 1.0);
      float Span = max(uPost.uPostExposure.z - uPost.uPostExposure.y, 1.0e-4);
      float Weighted = 0.0;
      float Weight = 0.0;
      float Cursor = 0.0;
      for (int Index = 0; Index < 64; ++Index)
      {
        float Count = float(uBins[Index]);
        float Begin = Cursor;
        Cursor += Count;
        if (Count <= 0.0)
        {
          continue;
        }
        float Overlap = min(Cursor, High) - max(Begin, Low);
        if (Overlap > 0.0)
        {
          float Centre = uPost.uPostExposure.y + (float(Index) + 0.5) * Span / BinCount;
          Weighted += Centre * Overlap;
          Weight += Overlap;
        }
      }
      if (Weight > 0.0)
      {
        AverageLog = Weighted / Weight;
        Target = max(uPost.uPostMisc.y, 1.0e-6) / max(exp2(AverageLog), 1.0e-6) * Compensation;
      }
      else
      {
        Target = uExposure.x;
      }
    }
    else
    {
      Target = uExposure.x;
    }
  }

  // Gap #3: the automatic path is bounded by the SAME EV100 window the manual path uses.
  // `uPostMisc.z` is `2^-MaxEV100` (the darkest exposure the eye may adapt to) and `uPostMisc.w` is
  // `2^-MinEV100` (the brightest). This is the exact GPU mirror of `ExposureFromHistogram`'s
  // `ClampEvWindow`; the `1e-4 .. 1e4` numeric guard stays as the outer bound so a NaN-producing
  // parameter still cannot escape into `uExposure`.
  Target = clamp(Target, max(uPost.uPostMisc.z, 1.0e-4), min(uPost.uPostMisc.w, 1.0e4));
  Target = clamp(Target, 1.0e-4, 1.0e4);

  // Eye adaptation: the SMOOTHING HAPPENS IN LOG SPACE, because a factor of two is one "stop" no
  // matter whether the scene is at 0.001 or 1000 nits.
  float LogPrevious = log2(max(uExposure.x, 1.0e-6));
  float LogTarget   = log2(max(Target, 1.0e-6));
  float DeltaTime   = max(uPost.uPostTiming.x, 0.0);
  float Speed = (LogTarget > LogPrevious) ? max(uPost.uPostAdaptation.z, 0.0)
                                          : max(uPost.uPostAdaptation.w, 0.0);
  float Alpha = (uPost.uPostTiming.y > 0.5) ? 1.0 : (1.0 - exp(-DeltaTime * Speed));
  float LogAdapted = mix(LogPrevious, LogTarget, clamp(Alpha, 0.0, 1.0));

  uExposure = vec4(exp2(LogAdapted), AverageLog, LogAdapted, 0.0);

  // Reset the bins for the NEXT frame: the histogram kernel only ever adds.
  for (int Index = 0; Index < 64; ++Index)
  {
    uBins[Index] = 0u;
  }
}
