#include <VirtualTexture/IRuntimeVirtualTexture.h>

#include "RvtSession.h"

#include <Core/Module/Module.h>
#include <Log/ILog.h>

#include <memory>

namespace
{

/// The `VirtualTexture` module: owns the service slot and the live-session registry. Every GPU
/// resource belongs to a session (created by `CreateSession`), so the module itself holds no
/// device objects; `Shutdown` asks every live session to release its handles before the service is
/// unregistered.
class FVirtualTextureModule final
	: public Maho::IModule
	, public Maho::IRuntimeVirtualTextureService
{
public:
	bool Startup(Maho::FModuleContext& Context) override
	{
		if (Maho::GetService<Maho::IRuntimeVirtualTextureService>() != nullptr)
		{
			MAHO_LOG_ERROR("VirtualTexture", "an IRuntimeVirtualTextureService is already registered");
			return false;
		}
		Registry = std::make_shared<Maho::VirtualTextureDetail::FRvtSessionRegistry>();
		if (!Context.Services.Register<Maho::IRuntimeVirtualTextureService>(
				static_cast<Maho::IRuntimeVirtualTextureService*>(this)))
		{
			MAHO_LOG_ERROR("VirtualTexture",
				"the IRuntimeVirtualTextureService slot was rejected by the service registry");
			Registry.reset();
			return false;
		}
		MAHO_LOG_INFO("VirtualTexture",
			"installed (page-table SSBO, 3 physical atlases, BakePage + SampleAndFeedback compute)");
		return true;
	}

	void Shutdown(Maho::FModuleContext& Context) override
	{
		if (Registry) Registry->ShutdownAll();
		(void)Context.Services.Unregister<Maho::IRuntimeVirtualTextureService>(
			static_cast<Maho::IRuntimeVirtualTextureService*>(this));
		Registry.reset();
		MAHO_LOG_INFO("VirtualTexture", "shut down (every session GPU resource released)");
	}

	[[nodiscard]] std::unique_ptr<Maho::IRuntimeVirtualTexture> CreateSession() override
	{
		if (!Registry) return nullptr;
		return std::make_unique<Maho::VirtualTextureDetail::FRvtSession>(Registry);
	}

private:
	std::shared_ptr<Maho::VirtualTextureDetail::FRvtSessionRegistry> Registry;
};

} // namespace

// RHI / ShaderProgram are resolved at session Initialize time, so the module itself declares no
// hard runtime dependency (it can be installed in a process that never creates a session).
static constexpr const char* KVirtualTextureDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FVirtualTextureModule, "VirtualTexture", KVirtualTextureDependencies)
