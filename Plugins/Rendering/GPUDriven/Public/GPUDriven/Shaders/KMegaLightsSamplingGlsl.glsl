
// ── The MegaLights reservoir (W3.2 / M06) — the 32 B std430 twin of `Maho::FMegaLightReservoir` ──
struct MegaLightsReservoir
{
  uint  LightIndex;      // the selected light, or KD_MEGALIGHTS_INVALID
  uint  SampleCount;     // M
  float WeightSum;       // w_sum
  float FinalWeight;     // W = (1 / p_hat) * (w_sum / M)
  float PHat;            // p_hat of the selected sample
  float CandidateWeight; // w of the selected sample
  float Estimate;        // luminance of the reconstructed radiance
  uint  Flags;           // bit 0 = valid, bit 1 = spatially reused, bit 2 = target miss
};

#define KD_MEGALIGHTS_INVALID   0xFFFFFFFFu
#define KD_MEGALIGHTS_VALID     1u
#define KD_MEGALIGHTS_REUSED    2u
#define KD_MEGALIGHTS_MISS      4u
#define KD_MEGALIGHTS_CANDIDATE_CEILING 64u

bool MegaLightsReservoirIsValid(MegaLightsReservoir R)
{
  return (R.Flags & KD_MEGALIGHTS_VALID) != 0u;
}

// The unbiased reconstruction: `L = f(x_sel) * W`.
vec3 MegaLightsReservoirReconstruct(vec3 SelectedContribution, MegaLightsReservoir R)
{
  return MegaLightsReservoirIsValid(R) ? SelectedContribution * R.FinalWeight : vec3(0.0);
}

// The ReSTIR merge: `w = p_hat(x) * W * M`, then `W_new = (1 / p_hat) * (w_sum / M_total)`.
// `TargetPHat` is the candidate's contribution evaluated at THIS pixel's shading point.
bool MegaLightsReservoirMerge(inout MegaLightsReservoir Target, MegaLightsReservoir Candidate,
                              float TargetPHat, float Selection)
{
  if (!MegaLightsReservoirIsValid(Candidate) || !(TargetPHat > 0.0) || !(Candidate.FinalWeight > 0.0))
  {
    return false;
  }
  const float MergeWeight = TargetPHat * Candidate.FinalWeight * float(Candidate.SampleCount);
  if (!(MergeWeight > 0.0))
  {
    return false;
  }
  Target.WeightSum += MergeWeight;
  Target.SampleCount += Candidate.SampleCount;
  if (Selection * Target.WeightSum < MergeWeight)
  {
    Target.LightIndex      = Candidate.LightIndex;
    Target.PHat            = TargetPHat;
    Target.CandidateWeight = MergeWeight;
    return true;
  }
  return false;
}
