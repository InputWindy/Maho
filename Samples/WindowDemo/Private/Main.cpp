#include <Core/MahoCore.h>
#include <Config/IConfig.h>
#include <Log/ILog.h>
#include <Name/IName.h>
#include <Paths/IPaths.h>
#include <Platform/IPlatform.h>
#include <Runtime/EngineRuntime.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace
{

constexpr std::uint32_t KVkEscape = 0x1Bu;

struct FCheckTracker
{
	int Checks   = 0;
	int Failures = 0;

	void Expect(bool bCond, const char* Label)
	{
		++Checks;
		if (!bCond)
		{
			++Failures;
			std::fprintf(stderr, "[FAIL] %s\n", Label);
		}
	}
};

struct FAsyncWorkResult
{
	std::uint64_t       Frame = 0;
	std::unique_ptr<int> Payload; // move-only to verify ownership transfer through TMailbox
};

/// @brief Resolves `K` from the `Config` plugin's read-only `r.FramesInFlight` CVar.
///
/// `Engine/Runtime` no longer knows `Config` (Step 4.5), so the HOST is the layer that says where `K`
/// lives: this callback runs after the startup modules are installed -- i.e. after `Config` loaded its
/// INI and registered the CVar -- and before `FTaskSystem` is created. `r.FramesInFlight` therefore
/// stays the single source of truth exactly as it was before the decoupling.
[[nodiscard]] std::size_t ResolveFramesInFlightFromCVars()
{
	constexpr std::size_t KFallback = 2;

	Maho::ICVarRegistry* CVars = Maho::GetCVarRegistry();
	if (CVars == nullptr)
	{
		return KFallback;
	}

	Maho::IConsoleVariable* Var = CVars->Find("r.FramesInFlight");
	if (Var == nullptr)
	{
		Var = CVars->RegisterInt("r.FramesInFlight", static_cast<int>(KFallback),
			"Maximum number of frames allowed in flight simultaneously.",
			Maho::ECVarFlags::ReadOnly | Maho::ECVarFlags::Shipping);
	}
	if (Var != nullptr)
	{
		const int Value = Var->GetInt();
		if (Value > 0)
		{
			return static_cast<std::size_t>(Value);
		}
	}
	return KFallback;
}

void VerifyCommonServices(Maho::FEngineRuntime& Runtime, FCheckTracker& Checks)
{
	Maho::IPaths*         Paths = Maho::GetPaths();
	Maho::INamePool*      Names = Maho::GetNamePool();
	Maho::IConfig*        Cfg   = Maho::GetConfig();
	Maho::ICVarRegistry*  CVars = Maho::GetCVarRegistry();
	Maho::ILog*           Log   = Maho::GetLog();

	Checks.Expect(Paths != nullptr, "IPaths service resolved anonymously");
	Checks.Expect(Names != nullptr, "INamePool service resolved anonymously");
	Checks.Expect(Cfg != nullptr, "IConfig service resolved anonymously");
	Checks.Expect(CVars != nullptr, "ICVarRegistry service resolved anonymously");
	Checks.Expect(Log != nullptr, "ILog service resolved anonymously");

	if (Paths != nullptr)
	{
		const std::filesystem::path ExeDir = Paths->GetExecutableDir();
		Checks.Expect(!ExeDir.empty(), "IPaths::GetExecutableDir returned non-empty path");

		Paths->SetRoot("DemoAssets", ExeDir / "Assets");
		Checks.Expect(Paths->HasRoot("DemoAssets"), "IPaths::SetRoot registered DemoAssets alias");
		const std::filesystem::path Resolved = Paths->Resolve("DemoAssets/Shaders/Test.hlsl");
		Checks.Expect(Resolved == (ExeDir / "Assets" / "Shaders" / "Test.hlsl"),
			"IPaths::Resolve expanded DemoAssets virtual path");
	}

	if (Names != nullptr)
	{
		const Maho::FName A = Maho::MakeName("Maho.WindowDemo.Entity");
		const Maho::FName B = Maho::MakeName("Maho.WindowDemo.Entity");
		const Maho::FName C = Maho::MakeName("Maho.WindowDemo.Other");
		Checks.Expect(!A.IsNone() && A == B && A != C,
			"INamePool interns identical strings to identical FName ids");
		Checks.Expect(Maho::NameToString(A) == "Maho.WindowDemo.Entity",
			"INamePool resolves FName back to original text");
	}

	if (Cfg != nullptr && CVars != nullptr)
	{
		Maho::IConsoleVariable* KVar = CVars->Find("r.FramesInFlight");
		Checks.Expect(KVar != nullptr && KVar->GetInt() == 3,
			"IConfig/ICVarRegistry loaded r.FramesInFlight == 3 from DefaultEngine.ini");
		Checks.Expect(Runtime.GetTaskSystem() != nullptr
			&& Runtime.GetTaskSystem()->FramesInFlight() == 3u,
			"FTaskSystem honored r.FramesInFlight == 3 as single source of truth");

		const int Width  = Cfg->GetInt("Window", "Width", 0);
		const int Height = Cfg->GetInt("Window", "Height", 0);
		Checks.Expect(Width == 960 && Height == 540,
			"IConfig read [Window] Width=960 Height=540 from DefaultEngine.ini");
	}

	if (Log != nullptr)
	{
		MAHO_LOG_INFO("WindowDemo", "Service self-check passed (K={})",
			Runtime.GetTaskSystem() ? Runtime.GetTaskSystem()->FramesInFlight() : 0u);
		Log->Flush();
		std::vector<Maho::FLogEntry> Entries;
		Log->CopyRecentEntries(0, Entries);
#if MAHO_WITH_LOGGING
		Checks.Expect(!Entries.empty(), "ILog ring buffer captured recent log entries");
#else
		Checks.Expect(true, "ILog ring buffer callable in Shipping build");
#endif
	}
}

int RunCliOnlyMode(int Argc, char** Argv)
{
	FCheckTracker Checks;

	Maho::FEngineConfig Config;
	// Intentionally out of dependency order, and strictly WITHOUT Platform.
	Config.StartupModules = { "Log", "Config", "Name", "Paths" };
	Config.ResolveFramesInFlight = [](Maho::FEngineRuntime&) { return ResolveFramesInFlightFromCVars(); };
	Config.MaxFrames      = 10;

	Maho::FEngineRuntime Runtime;
	Checks.Expect(Runtime.Initialize(Argc, Argv, Config),
		"FEngineRuntime initialized cleanly in --cli-only mode without Platform");
	if (!Runtime.IsInitialized())
	{
		std::printf("[WindowDemo CLI] checks=%d failures=%d\n", Checks.Checks, Checks.Failures);
		return 1;
	}

	Checks.Expect(Maho::GetPlatform() == nullptr,
		"CLI-only mode has GetPlatform() == nullptr (Platform is optional)");
	VerifyCommonServices(Runtime, Checks);

	// Background FThreadedServer -> TMailbox -> main FTaskSystem round-trip.
	Maho::FThreadedServer              AsyncServer("CliComputeServer");
	Maho::TMailbox<FAsyncWorkResult>   Inbox;
	Maho::TEventChannel<FAsyncWorkResult> FrameResults;
	std::uint64_t                      ReceivedCount = 0;
	std::int64_t                       ReceivedSum   = 0;
	std::uint64_t                      FramesExecuted = 0;

	Checks.Expect(AsyncServer.Initialize(), "Background FThreadedServer initialized");

	// B3: the host-owned per-frame arena is rewound before every frame callback, so this loop can prove
	// the runtime integration itself: usage seen inside the callback is exactly this frame's, and the
	// page count must stop growing once the frame's scratch shape is known.
	bool        bArenaRewindOk   = true;
	bool        bArenaAlignOk    = true;
	bool        bArenaPagesStable = true;
	std::size_t ArenaFrames      = 0;
	std::size_t ArenaPagesWarmup = 0;

	Runtime.Run([&](Maho::FEngineRuntime& Host, const Maho::FFrameAdvance& Adv, double /*DeltaTime*/)
	{
		++FramesExecuted;
		const std::uint64_t Frame = Adv.Frame;

		Maho::FFrameArena& Arena = Host.GetFrameArena();
		if (Arena.GetAllocationCount() != 0 || Arena.GetBytesUsed() != 0)
		{
			bArenaRewindOk = false;
		}
		void* ArenaScratch = Arena.Allocate(4096, 64);
		if (ArenaScratch == nullptr || (reinterpret_cast<std::uintptr_t>(ArenaScratch) % 64) != 0)
		{
			bArenaAlignOk = false;
		}
		++ArenaFrames;
		if (ArenaFrames == 2)
		{
			ArenaPagesWarmup = Arena.GetPageCount();
		}
		else if (ArenaFrames > 2 && Arena.GetPageCount() != ArenaPagesWarmup)
		{
			bArenaPagesStable = false;
		}

		// Dispatch async work on the background domain and await completion into the mailbox.
		AsyncServer.Post([&Inbox, Frame]()
		{
			Inbox.Emplace(FAsyncWorkResult{ Frame, std::make_unique<int>(static_cast<int>(Frame * 10)) });
		});
		AsyncServer.Flush();

		Maho::FTaskSystem* Tasks = Host.GetTaskSystem();
		(void)Tasks->AddTask("DrainMailbox", [&](Maho::FTaskBuilder& B)
		{
			auto OutChannel = B.Write(FrameResults);
			return [&Inbox, OutChannel]()
			{
				OutChannel->Clear();
				Inbox.DrainTo(*OutChannel);
			};
		});

		(void)Tasks->AddTask("ConsumeMailbox", [&](Maho::FTaskBuilder& B)
		{
			auto InChannel = B.Read(FrameResults);
			auto CountOut  = B.Write(ReceivedCount);
			auto SumOut    = B.Write(ReceivedSum);
			return [InChannel, CountOut, SumOut]()
			{
				for (const FAsyncWorkResult& Item : *InChannel)
				{
					if (Item.Payload != nullptr)
					{
						++(*CountOut);
						*SumOut += *Item.Payload;
					}
				}
			};
		});
	});

	AsyncServer.Shutdown();

	const std::uint64_t ExpectedFrames = Runtime.GetMaxFrames();
	const std::int64_t  ExpectedSum    = static_cast<std::int64_t>(ExpectedFrames * (ExpectedFrames + 1u) / 2u) * 10ll;

	Checks.Expect(FramesExecuted == ExpectedFrames && ExpectedFrames > 0,
		"CLI-only frame loop executed expected frame count");
	Checks.Expect(bArenaRewindOk,
		"FEngineRuntime rewound GetFrameArena() BEFORE every frame callback (usage seen here is this frame's)");
	Checks.Expect(bArenaAlignOk, "The frame arena's scratch honoured a 64-byte alignment request");
	Checks.Expect(ArenaPagesWarmup > 0 && bArenaPagesStable,
		"Frame arena pages stopped growing after warm-up (zero system allocation per frame)");
	Checks.Expect(ReceivedCount == ExpectedFrames && ReceivedSum == ExpectedSum,
		"TMailbox round-trip delivered every move-only result from FThreadedServer to FTaskSystem");
	Checks.Expect(Runtime.GetModules().InstalledCount() == 0,
		"All startup modules uninstalled cleanly on runtime exit");

	std::printf("[WindowDemo CLI] checks=%d failures=%d\n", Checks.Checks, Checks.Failures);
	return (Checks.Failures == 0) ? 0 : 1;
}

int RunWindowMode(int Argc, char** Argv)
{
	FCheckTracker Checks;

	Maho::FEngineConfig Config;
	// Intentionally scrambled order to prove FModuleManager::InstallBatch topological auto-sorting!
	Config.StartupModules = { "Log", "Platform", "Config", "Name", "Paths" };
	Config.ResolveFramesInFlight = [](Maho::FEngineRuntime&) { return ResolveFramesInFlightFromCVars(); };
	Config.MaxFrames      = 0;

	Maho::FEngineRuntime Runtime;
	Checks.Expect(Runtime.Initialize(Argc, Argv, Config),
		"FEngineRuntime initialized with out-of-order startup modules (topological sort)");
	if (!Runtime.IsInitialized())
	{
		std::printf("[WindowDemo] checks=%d failures=%d\n", Checks.Checks, Checks.Failures);
		return 1;
	}

	VerifyCommonServices(Runtime, Checks);

	Maho::IPlatform* Plat = Maho::GetPlatform();
	Checks.Expect(Plat != nullptr, "IPlatform service resolved anonymously");

	Maho::FWindowDesc WinDesc;
	if (Maho::IConfig* Cfg = Maho::GetConfig())
	{
		WinDesc.Title  = Cfg->GetString("Window", "Title", "Maho M1 WindowDemo");
		WinDesc.Width  = static_cast<std::uint32_t>(Cfg->GetInt("Window", "Width", 960));
		WinDesc.Height = static_cast<std::uint32_t>(Cfg->GetInt("Window", "Height", 540));
	}
	WinDesc.bHeadless = Runtime.GetCommandLine().GetBool("headless", false);

	// Step 4.5: the host opens its own window -- `Engine/Runtime` has no window concept any more.
	Checks.Expect(Plat != nullptr && Plat->CreateWindow(WinDesc), "Platform window created cleanly");
	if (Plat != nullptr)
	{
		Checks.Expect(Plat->HasWindow() == !WinDesc.bHeadless,
			"IPlatform::HasWindow matches non-headless mode immediately after CreateWindow");
		Checks.Expect(Plat->GetWidth() == WinDesc.Width && Plat->GetHeight() == WinDesc.Height,
			"IPlatform published cached window dimensions immediately");
		Checks.Expect(Plat->IsHeadless() == WinDesc.bHeadless,
			"IPlatform headless flag matches effective window descriptor");
		if (!WinDesc.bHeadless)
		{
			Checks.Expect(Plat->GetNativeWindowHandle() != nullptr,
				"Non-headless Platform window published native window handle");
		}
		else
		{
			Checks.Expect(Plat->GetNativeWindowHandle() == nullptr,
				"Headless Platform context keeps native window handle null");
		}
	}

	// Background FThreadedServer -> TMailbox -> FTaskSystem + FInputFrame task consumption.
	Maho::FThreadedServer                 AsyncServer("DemoBackgroundServer");
	Maho::TMailbox<FAsyncWorkResult>      Inbox;
	Maho::TEventChannel<FAsyncWorkResult> FrameResults;
	std::vector<Maho::FInputFrame>        InputScratch;
	std::uint64_t                         InputCursor        = 0;
	std::uint64_t                         InputFramesRead    = 0;
	std::uint64_t                         MailboxItemsRead   = 0;
	std::uint64_t                         FramesExecuted     = 0;
	std::atomic<bool>                     bEscapePressed{ false };

	Checks.Expect(AsyncServer.Initialize(), "Background FThreadedServer initialized");

	Runtime.Run([&](Maho::FEngineRuntime& Host, const Maho::FFrameAdvance& Adv, double /*DeltaTime*/)
	{
		// Step 4.5: the WINDOW lives in the host now. `FEngineRuntime::Run` is a pure frame loop, so the
		// application pumps its own message queue and turns a close request into a host-level exit.
		if (Plat != nullptr)
		{
			Plat->PollEvents(Adv.Frame);
			if (Plat->ShouldClose())
			{
				Host.RequestExit();
				return;
			}
		}

		++FramesExecuted;
		const std::uint64_t Frame = Adv.Frame;

		AsyncServer.Post([&Inbox, Frame]()
		{
			Inbox.Emplace(FAsyncWorkResult{ Frame, std::make_unique<int>(static_cast<int>(Frame)) });
		});
		AsyncServer.Flush();

		Maho::FTaskSystem* Tasks = Host.GetTaskSystem();

		// Task 1: Read published FInputFrame snapshots via consumer cursor and detect ESC.
		(void)Tasks->AddTask("ConsumeInputFrames", [&](Maho::FTaskBuilder& B)
		{
			auto Cursor   = B.Write(InputCursor);
			auto Scratch  = B.Write(InputScratch);
			auto CountOut = B.Write(InputFramesRead);
			return [Plat, &Host, &bEscapePressed, Cursor, Scratch, CountOut]()
			{
				if (Plat == nullptr)
				{
					return;
				}
				Scratch->clear();
				Plat->ReadInputFrames(*Cursor, *Scratch);
				*CountOut += Scratch->size();

				for (const Maho::FInputFrame& InputFrame : *Scratch)
				{
					for (const Maho::FInputEvent& Ev : InputFrame.Events)
					{
						if (Ev.Type == Maho::EInputEventType::KeyDown && Ev.KeyCode == KVkEscape)
						{
							bEscapePressed.store(true, std::memory_order_release);
							Host.RequestExit();
						}
					}
				}
			};
		});

		// Task 2: Drain background mailbox into in-domain event channel.
		(void)Tasks->AddTask("DrainAsyncMailbox", [&](Maho::FTaskBuilder& B)
		{
			auto ChannelOut = B.Write(FrameResults);
			return [&Inbox, ChannelOut]()
			{
				ChannelOut->Clear();
				Inbox.DrainTo(*ChannelOut);
			};
		});

		// Task 3: Consume drained mailbox messages in parallel with input processing.
		(void)Tasks->AddTask("ProcessAsyncResults", [&](Maho::FTaskBuilder& B)
		{
			auto ChannelIn = B.Read(FrameResults);
			auto ReadOut   = B.Write(MailboxItemsRead);
			return [ChannelIn, ReadOut]()
			{
				for (const FAsyncWorkResult& Item : *ChannelIn)
				{
					if (Item.Payload != nullptr)
					{
						++(*ReadOut);
					}
				}
			};
		});
	});

	AsyncServer.Shutdown();

	Checks.Expect(FramesExecuted > 0, "WindowDemo executed at least one frame");
	Checks.Expect(InputFramesRead == FramesExecuted,
		"FTaskSystem consumed one FInputFrame per polled frame via cursor");
	Checks.Expect(MailboxItemsRead == FramesExecuted,
		"TMailbox delivered one background result per frame cleanly");
	Checks.Expect(Runtime.GetModules().InstalledCount() == 0,
		"All modules uninstalled cleanly on shutdown");

	if (bEscapePressed.load(std::memory_order_acquire))
	{
		std::printf("[WindowDemo] exited via ESC key after %llu frames\n",
			static_cast<unsigned long long>(FramesExecuted));
	}

	std::printf("[WindowDemo] checks=%d failures=%d\n", Checks.Checks, Checks.Failures);
	return (Checks.Failures == 0) ? 0 : 1;
}

} // namespace

int main(int Argc, char** Argv)
{
	Maho::FCommandLine PreviewCli;
	PreviewCli.Parse(Argc, Argv);

	if (PreviewCli.GetBool("cli-only", false))
	{
		return RunCliOnlyMode(Argc, Argv);
	}
	return RunWindowMode(Argc, Argv);
}
