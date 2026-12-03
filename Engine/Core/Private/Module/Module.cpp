#include <Core/Module/Module.h>

#include <Core/Base/Fatal.h>

#include <algorithm>
#include <queue>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace Maho
{

struct FModuleManager::FImpl
{
	struct FLoadedModule
	{
		std::string              Name;
		std::string              Path;
		std::vector<std::string> Dependencies;
		FAssembly                Assembly;
		const FModuleDescriptor* Descriptor = nullptr;
		IModule*                 Instance   = nullptr;
	};

	struct FStagedModule
	{
		std::string              Name;
		std::string              RequestPath;
		std::vector<std::string> Dependencies;
		FAssembly                Assembly;
		const FModuleDescriptor* Descriptor = nullptr;
	};

	explicit FImpl(FServiceRegistry& InServices)
		: Services(InServices)
	{
	}

	FServiceRegistry&          Services;
	std::function<void()>      QuiescenceFence;
	bool                       bShadowCopy = false;
	std::vector<FLoadedModule> Modules; // always stored in valid topological install order

	[[nodiscard]] std::ptrdiff_t FindIndex(std::string_view Name) const
	{
		for (std::size_t I = 0; I < Modules.size(); ++I)
		{
			if (Modules[I].Name == Name)
			{
				return static_cast<std::ptrdiff_t>(I);
			}
		}
		return -1;
	}

	[[nodiscard]] std::vector<std::string> FindDirectDependents(std::string_view Name) const
	{
		std::vector<std::string> Dependents;
		for (const FLoadedModule& Mod : Modules)
		{
			if (std::find(Mod.Dependencies.begin(), Mod.Dependencies.end(), Name) != Mod.Dependencies.end())
			{
				Dependents.push_back(Mod.Name);
			}
		}
		return Dependents;
	}

	bool StageAssembly(std::string_view DllPath, FStagedModule& OutStaged) const
	{
		FAssembly Asm;
		if (!Asm.Load(DllPath, FAssemblyLoadOptions{ bShadowCopy }))
		{
			ReportError((std::string("FModuleManager: failed to load '")
				+ std::string(DllPath) + "': " + Asm.GetLastError()).c_str());
			return false;
		}

		const auto GetDesc = Asm.GetSymbolAs<FGetModuleDescriptorFn>(KModuleEntrySymbol);
		if (GetDesc == nullptr)
		{
			ReportError((std::string("FModuleManager: '")
				+ std::string(DllPath) + "' exports no '" + KModuleEntrySymbol + "'").c_str());
			return false;
		}

		const FModuleDescriptor* Desc = GetDesc();
		if (Desc == nullptr || Desc->Name == nullptr || Desc->Name[0] == '\0'
			|| Desc->CreateModule == nullptr || Desc->DestroyModule == nullptr)
		{
			ReportError((std::string("FModuleManager: invalid descriptor in '")
				+ std::string(DllPath) + "'").c_str());
			return false;
		}

		if (Desc->AbiVersion != KModuleAbiVersion)
		{
			ReportError((std::string("FModuleManager: ABI version mismatch in '")
				+ Desc->Name + "'").c_str());
			return false;
		}

		OutStaged.Name        = Desc->Name;
		OutStaged.RequestPath = Asm.GetLoadedPath();
		OutStaged.Descriptor  = Desc;
		OutStaged.Dependencies.clear();
		if (Desc->Dependencies != nullptr)
		{
			for (const char* const* DepPtr = Desc->Dependencies; *DepPtr != nullptr; ++DepPtr)
			{
				if ((*DepPtr)[0] != '\0')
				{
					OutStaged.Dependencies.emplace_back(*DepPtr);
				}
			}
		}
		OutStaged.Assembly = std::move(Asm);
		return true;
	}

	bool ActivateStaged(FStagedModule Staged, FModuleManager& Owner)
	{
		if (FindIndex(Staged.Name) >= 0)
		{
			ReportError((std::string("FModuleManager: module '")
				+ Staged.Name + "' is already installed").c_str());
			return false;
		}

		for (const std::string& Dep : Staged.Dependencies)
		{
			if (FindIndex(Dep) < 0)
			{
				ReportError((std::string("FModuleManager: module '")
					+ Staged.Name + "' missing required dependency '" + Dep + "'").c_str());
				return false;
			}
		}

		IModule* Instance = nullptr;
		try
		{
			Instance = Staged.Descriptor->CreateModule();
		}
		catch (const std::exception& Error)
		{
			ReportError((std::string("FModuleManager: CreateModule threw in '")
				+ Staged.Name + "': " + Error.what()).c_str());
			return false;
		}
		catch (...)
		{
			ReportError((std::string("FModuleManager: CreateModule threw unknown exception in '")
				+ Staged.Name + "'").c_str());
			return false;
		}

		if (Instance == nullptr)
		{
			ReportError((std::string("FModuleManager: CreateModule returned null in '")
				+ Staged.Name + "'").c_str());
			return false;
		}

		FModuleContext Context{ Services, Owner };
		bool bStarted = false;
		try
		{
			bStarted = Instance->Startup(Context);
		}
		catch (const std::exception& Error)
		{
			ReportError((std::string("FModuleManager: Startup threw in '")
				+ Staged.Name + "': " + Error.what()).c_str());
			bStarted = false;
		}
		catch (...)
		{
			ReportError((std::string("FModuleManager: Startup threw unknown exception in '")
				+ Staged.Name + "'").c_str());
			bStarted = false;
		}

		if (!bStarted)
		{
			Staged.Descriptor->DestroyModule(Instance);
			Staged.Assembly.Unload();
			return false;
		}

		FLoadedModule Entry;
		Entry.Name         = std::move(Staged.Name);
		Entry.Path         = std::move(Staged.RequestPath);
		Entry.Dependencies = std::move(Staged.Dependencies);
		Entry.Assembly     = std::move(Staged.Assembly);
		Entry.Descriptor   = Staged.Descriptor;
		Entry.Instance     = Instance;
		Modules.push_back(std::move(Entry));
		return true;
	}

	void UnloadSlot(std::size_t Index, FModuleManager& Owner)
	{
		if (QuiescenceFence)
		{
			QuiescenceFence();
		}

		FLoadedModule Mod = std::move(Modules[Index]);
		Modules.erase(Modules.begin() + static_cast<std::ptrdiff_t>(Index));

		FModuleContext Context{ Services, Owner };
		if (Mod.Instance != nullptr)
		{
			try
			{
				Mod.Instance->Shutdown(Context);
			}
			catch (const std::exception& Error)
			{
				ReportError((std::string("FModuleManager: Shutdown threw in '")
					+ Mod.Name + "': " + Error.what()).c_str());
			}
			catch (...)
			{
				ReportError((std::string("FModuleManager: Shutdown threw unknown exception in '")
					+ Mod.Name + "'").c_str());
			}

			Mod.Descriptor->DestroyModule(Mod.Instance);
			Mod.Instance = nullptr;
		}

		Mod.Assembly.Unload();
	}
};

FModuleManager::FModuleManager(FServiceRegistry& InServices)
	: Impl(std::make_unique<FImpl>(InServices))
{
}

FModuleManager::~FModuleManager()
{
	UninstallAll();
}

void FModuleManager::SetQuiescenceFence(std::function<void()> InFence)
{
	Impl->QuiescenceFence = std::move(InFence);
}

void FModuleManager::SetShadowCopyEnabled(bool bEnabled) noexcept
{
	Impl->bShadowCopy = bEnabled;
}

bool FModuleManager::IsShadowCopyEnabled() const noexcept
{
	return Impl->bShadowCopy;
}

bool FModuleManager::Install(std::string_view DllPath, std::string* OutModuleName)
{
	FImpl::FStagedModule Staged;
	if (!Impl->StageAssembly(DllPath, Staged))
	{
		return false;
	}
	const std::string Name = Staged.Name;
	if (!Impl->ActivateStaged(std::move(Staged), *this))
	{
		return false;
	}
	if (OutModuleName != nullptr)
	{
		*OutModuleName = Name;
	}
	return true;
}

bool FModuleManager::InstallBatch(std::span<const std::string_view> DllPaths)
{
	if (DllPaths.empty())
	{
		return true;
	}

	// Phase 1: load assemblies and inspect pure C descriptors without starting any module.
	std::vector<FImpl::FStagedModule> Staged;
	Staged.reserve(DllPaths.size());
	std::unordered_map<std::string, std::size_t> BatchIndex;

	for (std::string_view Path : DllPaths)
	{
		FImpl::FStagedModule Mod;
		if (!Impl->StageAssembly(Path, Mod))
		{
			return false;
		}
		if (Impl->FindIndex(Mod.Name) >= 0 || BatchIndex.count(Mod.Name) != 0)
		{
			ReportError((std::string("FModuleManager::InstallBatch: duplicate module '")
				+ Mod.Name + "'").c_str());
			return false;
		}
		BatchIndex.emplace(Mod.Name, Staged.size());
		Staged.push_back(std::move(Mod));
	}

	// Phase 2: Kahn topological sort across the batch (checking against already-installed modules too).
	const std::size_t N = Staged.size();
	std::vector<std::size_t>              InDegree(N, 0);
	std::vector<std::vector<std::size_t>> Edges(N);

	for (std::size_t I = 0; I < N; ++I)
	{
		for (const std::string& Dep : Staged[I].Dependencies)
		{
			if (Impl->FindIndex(Dep) >= 0)
			{
				continue; // already installed before this batch
			}
			const auto It = BatchIndex.find(Dep);
			if (It == BatchIndex.end())
			{
				ReportError((std::string("FModuleManager::InstallBatch: module '")
					+ Staged[I].Name + "' missing dependency '" + Dep + "'").c_str());
				return false;
			}
			Edges[It->second].push_back(I);
			++InDegree[I];
		}
	}

	std::queue<std::size_t> Ready;
	for (std::size_t I = 0; I < N; ++I)
	{
		if (InDegree[I] == 0)
		{
			Ready.push(I);
		}
	}

	std::vector<std::size_t> Order;
	Order.reserve(N);
	while (!Ready.empty())
	{
		const std::size_t Cur = Ready.front();
		Ready.pop();
		Order.push_back(Cur);
		for (std::size_t Next : Edges[Cur])
		{
			if (--InDegree[Next] == 0)
			{
				Ready.push(Next);
			}
		}
	}

	if (Order.size() != N)
	{
		ReportError("FModuleManager::InstallBatch: cyclic module dependency detected; batch aborted");
		return false;
	}

	// Phase 3: activate in valid topological order; roll back started modules on any failure.
	std::vector<std::string> StartedNames;
	StartedNames.reserve(N);
	for (std::size_t Idx : Order)
	{
		const std::string Name = Staged[Idx].Name;
		if (!Impl->ActivateStaged(std::move(Staged[Idx]), *this))
		{
			for (auto It = StartedNames.rbegin(); It != StartedNames.rend(); ++It)
			{
				(void)Uninstall(*It);
			}
			return false;
		}
		StartedNames.push_back(Name);
	}
	return true;
}

bool FModuleManager::Uninstall(std::string_view ModuleName)
{
	const std::ptrdiff_t Index = Impl->FindIndex(ModuleName);
	if (Index < 0)
	{
		return false;
	}

	const std::vector<std::string> Dependents = Impl->FindDirectDependents(ModuleName);
	if (!Dependents.empty())
	{
		std::string List;
		for (std::size_t I = 0; I < Dependents.size(); ++I)
		{
			if (I > 0)
			{
				List += ", ";
			}
			List += Dependents[I];
		}
		ReportError((std::string("FModuleManager::Uninstall refused for '")
			+ std::string(ModuleName) + "': still required by [" + List + "]").c_str());
		return false;
	}

	Impl->UnloadSlot(static_cast<std::size_t>(Index), *this);
	return true;
}

std::size_t FModuleManager::UninstallCascade(std::string_view ModuleName)
{
	if (Impl->FindIndex(ModuleName) < 0)
	{
		return 0;
	}

	std::unordered_set<std::string> ToRemove;
	ToRemove.emplace(ModuleName);

	bool bGrew = true;
	while (bGrew)
	{
		bGrew = false;
		for (const FImpl::FLoadedModule& Mod : Impl->Modules)
		{
			if (ToRemove.count(Mod.Name) != 0)
			{
				continue;
			}
			for (const std::string& Dep : Mod.Dependencies)
			{
				if (ToRemove.count(Dep) != 0)
				{
					ToRemove.insert(Mod.Name);
					bGrew = true;
					break;
				}
			}
		}
	}

	std::size_t Unloaded = 0;
	for (std::ptrdiff_t I = static_cast<std::ptrdiff_t>(Impl->Modules.size()) - 1; I >= 0; --I)
	{
		if (ToRemove.count(Impl->Modules[static_cast<std::size_t>(I)].Name) != 0)
		{
			Impl->UnloadSlot(static_cast<std::size_t>(I), *this);
			++Unloaded;
		}
	}
	return Unloaded;
}

void FModuleManager::UninstallAll()
{
	while (!Impl->Modules.empty())
	{
		Impl->UnloadSlot(Impl->Modules.size() - 1, *this);
	}
}

bool FModuleManager::Reload(std::string_view ModuleName)
{
	const std::ptrdiff_t Index = Impl->FindIndex(ModuleName);
	if (Index < 0)
	{
		ReportError((std::string("FModuleManager::Reload: module '")
			+ std::string(ModuleName) + "' is not installed").c_str());
		return false;
	}
	const std::string SavedPath = Impl->Modules[static_cast<std::size_t>(Index)].Path;
	if (!Uninstall(ModuleName))
	{
		return false;
	}
	return Install(SavedPath);
}

bool FModuleManager::IsInstalled(std::string_view ModuleName) const
{
	return Impl->FindIndex(ModuleName) >= 0;
}

std::size_t FModuleManager::InstalledCount() const
{
	return Impl->Modules.size();
}

std::vector<std::string> FModuleManager::ListInstalled() const
{
	std::vector<std::string> Names;
	Names.reserve(Impl->Modules.size());
	for (const FImpl::FLoadedModule& Mod : Impl->Modules)
	{
		Names.push_back(Mod.Name);
	}
	return Names;
}

void* FModuleManager::GetSymbol(std::string_view ModuleName, const char* SymbolName) const
{
	const std::ptrdiff_t Index = Impl->FindIndex(ModuleName);
	if (Index < 0)
	{
		return nullptr;
	}
	return Impl->Modules[static_cast<std::size_t>(Index)].Assembly.GetSymbol(SymbolName);
}

} // namespace Maho
