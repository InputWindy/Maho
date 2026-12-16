#include "Services.h"

namespace Maho::Test
{
namespace
{
class FPathsModule final : public IModule
{
public:
	bool Startup(FModuleContext& Context) override
	{
		return Context.Services.Register(&Paths);
	}

	void Shutdown(FModuleContext& Context) override
	{
		MAHO_VERIFY(!Context.Services.Find<FConfig>());
		MAHO_VERIFY(Context.Services.Unregister(&Paths));
	}

private:
	FPaths Paths;
};
} // namespace

MAHO_IMPLEMENT_MODULE(FPathsModule, "Paths", nullptr)
} // namespace Maho::Test
