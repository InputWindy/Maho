#include "Services.h"
#include "Log/ILog.h"

namespace Maho::Test
{
namespace
{
class FConfigModule final : public IModule
{
public:
	bool Startup(FModuleContext& Context) override
	{
		Config.Paths = Context.Services.Find<FPaths>();
		return Config.Paths && Context.Services.Register(&Config);
	}

	void Shutdown(FModuleContext& Context) override
	{
		MAHO_VERIFY(!Context.Services.Find<ILog>());
		MAHO_VERIFY(Context.Services.Find<FPaths>() == Config.Paths);
		MAHO_VERIFY(Context.Services.Unregister(&Config));
	}

private:
	FConfig Config;
};

constexpr const char* Dependencies[]{ "Paths", nullptr };
} // namespace

MAHO_IMPLEMENT_MODULE(FConfigModule, "Config", Dependencies)
} // namespace Maho::Test
