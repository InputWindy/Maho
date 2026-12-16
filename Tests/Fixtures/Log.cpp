#include "Services.h"
#include "Log/ILog.h"

#include <cstdio>

namespace Maho::Test
{
namespace
{
class FLogModule final : public IModule, public ILog
{
public:
	bool Startup(FModuleContext& Context) override
	{
		Config = Context.Services.Find<FConfig>();
		return Config && Config->Paths && Config->Paths == Context.Services.Find<FPaths>()
			&& Context.Services.Register<ILog>(this);
	}

	void Shutdown(FModuleContext& Context) override
	{
		MAHO_VERIFY(Context.Services.Find<FConfig>() == Config);
		MAHO_VERIFY(Context.Services.Find<FPaths>() == Config->Paths);
		MAHO_VERIFY(Context.Services.Unregister<ILog>(this));
	}

	void LogRaw(ELogLevel, const char* Category, const char* Message) override
	{
		std::fprintf(stdout, "[%s] %s\n", Category, Message);
	}

	void Flush() override { std::fflush(stdout); }

private:
	FConfig* Config = nullptr;
};

constexpr const char* Dependencies[]{ "Paths", "Config", nullptr };
} // namespace

MAHO_IMPLEMENT_MODULE(FLogModule, "Log", Dependencies)
} // namespace Maho::Test
