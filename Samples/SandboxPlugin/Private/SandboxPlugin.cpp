#include <Core/MahoCore.h>
#include <IScoringService.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <new>
#include <vector>

namespace
{

class FScoringPluginModule final
	: public Maho::IModule
	, public Maho::Sandbox::IScoringService
{
public:
	bool Startup(Maho::FModuleContext& Context) override
	{
		TotalScore.store(0, std::memory_order_relaxed);
		return Context.Services.Register<Maho::Sandbox::IScoringService>(this);
	}

	void Shutdown(Maho::FModuleContext& Context) override
	{
		Context.Services.Unregister<Maho::Sandbox::IScoringService>(this);
	}

	void AddScore(std::int32_t Delta) override
	{
		TotalScore.fetch_add(Delta, std::memory_order_relaxed);
	}

	std::int32_t GetTotalScore() const override
	{
		return TotalScore.load(std::memory_order_relaxed);
	}

	const char* GetProviderName() const override
	{
		return "SandboxPlugin.dll";
	}

private:
	std::atomic<std::int32_t> TotalScore{ 0 };
};

} // namespace

// Export the C ABI descriptor so FModuleManager can install & safely unload this anonymous DLL.
MAHO_IMPLEMENT_MODULE(FScoringPluginModule, "SandboxPlugin", nullptr)

// Optional legacy-style extern "C" symbol to verify `FModuleManager::GetSymbolAs` escape hatch too.
extern "C" MAHO_EXPORT std::int32_t SandboxPluginGetVersion()
{
	return 2026;
}

// ── B3 cross-DLL heap proof ─────────────────────────────────────────────────────────────────────
//
// These symbols let the EXE allocate an object INSIDE this DLL and release it on the other side of the
// module boundary (and the other way round). Both directions are only safe because this DLL and the EXE
// both compile `Engine/Core/Private/Memory/GlobalNewOverride.cpp`, i.e. both route `new`/`delete` to
// `MahoCore.dll`'s `FMemory`. If either side were left on the CRT heap, the pairing below would be a
// cross-heap free -- exactly the failure this step exists to make impossible.
extern "C" MAHO_EXPORT void* SandboxPluginMakeBuffer(std::size_t Count, std::uint64_t Value)
{
	// Allocated by THIS module's `operator new`.
	return ::new std::vector<std::uint64_t>(Count, Value);
}

extern "C" MAHO_EXPORT void SandboxPluginFreeBuffer(void* Buffer)
{
	delete static_cast<std::vector<std::uint64_t>*>(Buffer);
}

extern "C" MAHO_EXPORT void SandboxPluginReleaseAlien(void* Block)
{
	// `Block` was allocated by the EXE; releasing it here crosses the boundary in the other direction.
	::operator delete(Block);
}
