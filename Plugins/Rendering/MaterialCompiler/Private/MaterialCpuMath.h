/// @file
/// @brief The baked-in CPU math self test: re-grades every UE 5.6 distilled formula the plugin emits.
///
/// This is the same battery the Sandbox unit test drives, kept inside the plugin so `MahoAgentHost` can
/// assert after a HOT RELOAD that the new DLL still honours the distillation — an Agent that edits the
/// emitter has no other way to know it did not quietly turn `WrapNoL` into the non-conserving
/// `NoL * 0.5 + 0.5`.
#pragma once

#include <cstdint>
#include <string>

namespace Maho::MaterialDetail
{

/// @brief Runs every numeric assertion and appends one `PASS` / `FAIL` line per check to `OutReport`.
/// @param OutReport Receives the human-readable transcript (never cleared; appended to).
/// @param OutFailures How many assertions failed.
/// @return `true` when every assertion passed.
[[nodiscard]] bool RunCpuMathSelfTest(std::string& OutReport, std::uint32_t& OutFailures);

} // namespace Maho::MaterialDetail
