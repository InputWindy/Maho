/// A borrowed dependency must remain registered until the borrower shuts down.
#pragma once

#include <Core/Base/Fatal.h>
#include <Core/Module/Module.h>

namespace Maho::Test
{
struct FPaths {};
struct FConfig
{
	FPaths* Paths = nullptr;
};
} // namespace Maho::Test
