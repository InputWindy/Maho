layout(local_size_x = 64) in;

// WAVE 2C: the UE 5.6 exact histogram reduction + asymmetric eye adaptation
// (`PostProcess.ExposureAdaptUe`).
//
// Reduction (`PostProcessHistogramCommon.ush:128-156`): the percentile window is a fraction of the
// histogram's TOTAL uint weight; the low end removes `min(v, MinFraction)` bin by bin (carrying the
// remainder), the high end does the same from the top, and the representative of bucket `i` is
// `i / (N - 1)` -- NOT `(i + 0.5) / N`. The average is accumulated in log2 and converted back with
// `exp2`, which is what makes the exposure target the geometric mean UE's meter is calibrated on.
//
// Adaptation (`PostProcessHistogramCommon.ush:176-219`): `exp2(-dt * Speed)` (NOT `exp`), the
// derivative modifiers `MUp/MDown` solved on the CPU from `StartDistance` (`PostProcessEyeAdaptation.cpp`)
// and the linear branch when `|LogDiff| > StartDistance`. `ForceTarget` snaps for manual / first frame /
// camera cut / an invalid EV window. The histogram is zeroed afterwards for the next frame.
//
// BINDINGS: 0 = uPost, 1 = uExpAdv, 12 = HistogramBuffer (read-write), 13 = ExposureBuffer (read-write).
//@MAHO_UBO_BLOCK@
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
  bool bManual = uPost.uPostExposure.x < 0.5;

  if (bManual)
  {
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
      float LowFraction = clamp(uPost.uPostAdaptation.x, 0.0, 1.0) * Total;
      float HighFraction = clamp(uPost.uPostAdaptation.y, 0.0, 1.0) * Total;
      float MinLog = uPost.uPostExposure.y;
      float Span = max(uPost.uPostExposure.z - MinLog, 1.0e-4);
      float SumLog = 0.0;
      float SumWeight = 0.0;
      for (int Index = 0; Index < 64; ++Index)
      {
        float Value = float(uBins[Index]);
        float LowSub = min(Value, LowFraction);
        Value -= LowSub;
        LowFraction -= LowSub;
        HighFraction -= LowSub;
        Value = min(Value, HighFraction);
        HighFraction -= Value;
        float LogLuminance = MinLog + (float(Index) / 63.0) * Span;
        SumLog += LogLuminance * Value;
        SumWeight += Value;
      }
      if (SumWeight > 0.0)
      {
        AverageLog = SumLog / max(SumWeight, 1.0e-4);
        float AverageLuminance = exp2(AverageLog);
        Target = max(uPost.uPostMisc.y, 1.0e-6) / max(AverageLuminance, 1.0e-6) * Compensation;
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

  // The same EV100 window the legacy path uses (`uPostMisc.z = 2^-MaxEV100`, `w = 2^-MinEV100`).
  Target = clamp(Target, max(uPost.uPostMisc.z, 1.0e-4), min(uPost.uPostMisc.w, 1.0e4));
  Target = clamp(Target, 1.0e-4, 1.0e4);

  float OldExposure = max(uExposure.x, 1.0e-6);
  float LogOld = log2(OldExposure);
  float LogTarget = log2(max(Target, 1.0e-6));
  float LogDiff = LogTarget - LogOld;
  float Speed = (LogDiff > 0.0) ? max(uPost.uPostAdaptation.z, 0.0)
    : max(uPost.uPostAdaptation.w, 0.0);
  float DeltaTime = max(uPost.uPostTiming.x, 0.0);
  float StartDistance = uExpAdv.uExpAdvAdapt.z;
  bool bForceTarget = uExpAdv.uExpAdvMisc.x > 0.5;
  float LogAdapted = LogOld;

  if (uExpAdv.uExpAdvMisc.y > 0.5)
  {
    float M = (LogDiff > 0.0) ? uExpAdv.uExpAdvAdapt.x : uExpAdv.uExpAdvAdapt.y;
    float ExpFactor = 1.0 - exp2(-DeltaTime * Speed);
    float ExpLog = LogOld + LogDiff * ExpFactor * M;
    float Offset = DeltaTime * Speed;
    float LinLog = (LogOld < LogTarget) ? min(LogTarget, LogOld + Offset)
      : max(LogTarget, LogOld - Offset);
    LogAdapted = (abs(LogDiff) > StartDistance) ? LinLog : ExpLog;
  }
  else
  {
    // The legacy smoothing is kept as the fallback when the block says the UE mode is not armed.
    float Alpha = (bForceTarget) ? 1.0 : (1.0 - exp(-DeltaTime * Speed));
    LogAdapted = mix(LogOld, LogTarget, clamp(Alpha, 0.0, 1.0));
  }

  if (bForceTarget)
  {
    LogAdapted = LogTarget;
  }

  uExposure = vec4(exp2(LogAdapted), AverageLog, LogAdapted, 0.0);

  // Reset the bins for the NEXT frame: the histogram kernel only ever adds.
  for (int Index = 0; Index < 64; ++Index)
  {
    uBins[Index] = 0u;
  }
}
