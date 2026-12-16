/// @file Reproducible CPU scheduling benchmark. See docs/SCHEDULING_DESIGN.md.
#include <Core/Memory/Memory.h>
#include <Core/Task/TaskSystem.h>
#include <Runtime/ComputeGraph.h>
#include <Runtime/EngineRuntime.h>

#include <algorithm>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace
{
using namespace Maho;
using FClock = std::chrono::steady_clock;
using FWord = std::uint32_t;
using FBuffer = std::vector<FWord>;
using FOwner = std::shared_ptr<FBuffer>;
using FCount = std::uint64_t;

constexpr std::string_view Modes[]{ "Direct", "Core", "SubmitCpu", "Plan", "Graph" };
constexpr std::size_t KWidth = 128;
constexpr std::size_t KWords = 65536;
constexpr auto KTimeout = std::chrono::seconds(30);
const FGraphFormat Format{ 1, sizeof(FWord), {}, 0 };

struct FShape
{
	std::string_view Name;
	std::size_t Sources, Words;
	unsigned Rounds;
};

constexpr FShape Shapes[]{
	{ "single", 1, 1, 1 }, { "wide", KWidth, 1, 1 }, { "chain", 1, 1, 1 }, { "fork", 1, 1, 1 },
	{ "coarse", 1, KWords, 8 }, { "medium", 16, KWords / 16, 8 }, { "fine", KWidth, KWords / KWidth, 8 },
	{ "ranges", KWidth, 1, 1 }
};

struct FOptions
{
	unsigned Workers = 4, Capacity = 256, Warmup = 12, Samples = 120;
	std::string_view Mode, Shape;
	std::string Out = "runtime.csv";
};

void Check(bool Ok, std::string_view Message)
{
	if (!Ok)
	{
		std::cerr << "RuntimeBench failed: " << Message << '\n';
		std::exit(EXIT_FAILURE);
	}
}

FOptions Parse(int Argc, char** Argv)
{
	FOptions Options;
	for (int I = 1; I < Argc; ++I)
	{
		const std::string_view Arg(Argv[I]);
		const auto Split = Arg.find('=');
		Check(Split != Arg.npos && Split + 1 < Arg.size(), "expected --name=value");
		const auto Key = Arg.substr(0, Split);
		const auto Value = Arg.substr(Split + 1);
		const auto Number = [Value](unsigned Min, unsigned Max)
		{
			unsigned N = 0;
			const auto* End = Value.data() + Value.size();
			const auto Result = std::from_chars(Value.data(), End, N);
			Check(Result.ec == std::errc{} && Result.ptr == End && N >= Min && N <= Max, "invalid numeric argument");
			return N;
		};
		if (Key == "--workers") { Options.Workers = Number(1, 256); }
		else if (Key == "--capacity") { Options.Capacity = Number(1, 65536); }
		else if (Key == "--warmup") { Options.Warmup = Number(0, 1000000); }
		else if (Key == "--samples") { Options.Samples = Number(1, 1000000); }
		else if (Key == "--mode") { Options.Mode = Value; }
		else if (Key == "--shape") { Options.Shape = Value; }
		else if (Key == "--out") { Options.Out = Value; }
		else { Check(false, "unknown argument"); }
	}
	Check(Options.Mode.empty() || std::ranges::find(Modes, Options.Mode) != std::end(Modes), "unknown mode");
	Check(Options.Shape.empty() || std::ranges::find(Shapes, Options.Shape, &FShape::Name) != std::end(Shapes), "unknown shape");
	return Options;
}

// Every path uses exactly this unsigned transform, including the untimed serial reference.
void Transform(FWord* D, const FWord* A, const FWord* B, std::size_t Words, unsigned Rounds)
{
	for (std::size_t I = 0; I < Words; ++I)
	{
		FWord X = A[I] + (B ? B[I] : 0x9e3779b9u);
		for (unsigned R = 0; R < Rounds; ++R) { X = std::rotl(X * 1664525u + 1013904223u, 7); }
		D[I] = X;
	}
}

auto Setup(FBuffer* In, FBuffer* Other, FBuffer* Out, const FShape& Shape)
{
	return [=, Spans = Shape.Name == "ranges", Words = Shape.Words, Rounds = Shape.Rounds](FTaskBuilder& Builder)
	{
		const auto* A = Spans ? Builder.ReadSpan(*In).data() : Builder.Read(*In)->data();
		const auto* B = Other ? (Spans ? Builder.ReadSpan(*Other).data() : Builder.Read(*Other)->data()) : nullptr;
		auto* D = Spans ? Builder.WriteSpan(*Out).data() : Builder.Write(*Out)->data();
		return [=] { Transform(D, A, B, Words, Rounds); };
	};
}

FBuffer* Buffer(const FGraphReplica& Replica)
{
	const auto* Lease = Replica.Storage.Get<FOwner>();
	Check(Lease && *Lease, "invalid graph storage");
	return Lease->get();
}

struct FNode
{
	std::size_t A, B = KGraphNone;
};

struct FWorkload
{
	FShape Shape;
	std::vector<FNode> Nodes;
	std::vector<FOwner> Storage;
	std::vector<FBuffer> Expected;
	FGraphRequest Request;

	explicit FWorkload(FShape InShape) : Shape(InShape)
	{
		if (Shape.Name == "chain")
		{
			for (std::size_t I = 0; I < 64; ++I) { Nodes.push_back({ I }); }
		}
		else if (Shape.Name == "fork")
		{
			// Value 1 fans out to values 2..33. Each subsequent pair produces one reduction.
			Nodes.push_back({ 0 });
			for (unsigned I = 0; I < 32; ++I) { Nodes.push_back({ 1 }); }
			for (std::size_t I = 2; I < 64; I += 2) { Nodes.push_back({ I, I + 1 }); }
		}
		else
		{
			for (std::size_t I = 0; I < Shape.Sources; ++I) { Nodes.push_back({ I }); }
		}

		// A separate block per value, reused only once all work has retired. Allocation of the
		// benchmark's data is outside every timing window, including Direct and Graph.
		const auto Count = Nodes.size() + Shape.Sources;
		Expected.resize(Count, FBuffer(Shape.Words));
		for (std::size_t I = 0; I < Count; ++I)
		{
			Storage.push_back(std::make_shared<FBuffer>(Shape.Words));
			Request.Values.push_back({ I + 1, 1, 1, 1, 1, 0, Shape.Words });
			if (I < Shape.Sources)
			{
				Request.Sources.push_back({ { I, Format }, FComputeOperation::Make(Storage[I]), Bytes() });
			}
		}
		for (std::size_t I = 0; I < Nodes.size(); ++I)
		{
			const auto [A, B] = Nodes[I];
			FGraphTask Task;
			Task.Inputs.push_back(A);
			if (B != KGraphNone) { Task.Inputs.push_back(B); }
			Task.Operation = Task.Inputs.size();
			Task.Contract = 1;
			const auto Output = Shape.Sources + I;
			Task.Outputs.push_back(Output);
			Request.Tasks.push_back(std::move(Task));
			if (Nodes.size() == Shape.Sources || Output + 1 == Count)
			{
				Request.Targets.push_back({ Output, Format });
			}
		}
		for (std::size_t Arity = 1; Arity <= (Shape.Name == "fork" ? 2u : 1u); ++Arity)
		{
			FGraphImplementation Impl;
			Impl.Operation = Arity;
			Impl.Contract = Impl.Revision = Impl.Cost = 1;
			Impl.Inputs.assign(Arity, FGraphPort{ 1, Format });
			Impl.Outputs = { { 1, Format } };
			Impl.Prepare = [this](const FGraphInvocation&, std::span<const FGraphReplica> Inputs,
				std::span<const FGraphTarget> Outputs)
			{
				FGraphWork Work;
				const auto& Dest = Storage.at(Outputs[0].Value);
				Work.Outputs.push_back({ Outputs[0], FComputeOperation::Make(Dest), Bytes() });
				Work.Cpu = Setup(Buffer(Inputs[0]), Inputs.size() == 2 ? Buffer(Inputs[1]) : nullptr, Dest.get(), Shape);
				return Work;
			};
			Request.Implementations.push_back(std::move(Impl));
		}
	}

	FWorkload(const FWorkload&) = delete;
	FWorkload& operator=(const FWorkload&) = delete;
	FCount Bytes() const { return Shape.Words * sizeof(FWord); }

	void Seed(unsigned Sample)
	{
		for (auto& V : Request.Values) { V.Version = static_cast<FCount>(Sample) + 1; }
		FWord X = Sample * 0x85ebca6bu;
		for (std::size_t I = 0; I < Shape.Sources; ++I)
		{
			for (auto& Word : Expected[I]) { Word = (X = X * 1664525u + 1013904223u); }
			*Storage[I] = Expected[I];
		}
		for (std::size_t I = 0; I < Nodes.size(); ++I)
		{
			const auto [A, B] = Nodes[I];
			const auto D = Shape.Sources + I;
			Transform(Expected[D].data(), Expected[A].data(), B == KGraphNone ? nullptr : Expected[B].data(),
				Shape.Words, Shape.Rounds);
			for (std::size_t J = 0; J < Shape.Words; ++J) { (*Storage[D])[J] = ~Expected[D][J]; }
		}
	}

	void Run(FNode Node, std::size_t D)
	{
		Transform(Storage[D]->data(), Storage[Node.A]->data(),
			Node.B == KGraphNone ? nullptr : Storage[Node.B]->data(), Shape.Words, Shape.Rounds);
	}

	auto Job(std::size_t I)
	{
		const auto [A, B] = Nodes[I];
		return Setup(Storage[A].get(), B == KGraphNone ? nullptr : Storage[B].get(), Storage[Shape.Sources + I].get(), Shape);
	}

	FCount Validate() const
	{
		FCount Hash = 14695981039346656037ull;
		for (std::size_t I = 0; I < Storage.size(); ++I)
		{
			Check(*Storage[I] == Expected[I], "word mismatch or missed node");
			if (I < Shape.Sources) { continue; }
			for (FWord Word : *Storage[I]) { Hash = (Hash ^ Word) * 1099511628211ull; }
		}
		return Hash;
	}

	// The planner has no execution side effects. Replay its physical slot references off the
	// clock. Poison in every output catches duplicate actions that omitted a required producer.
	void CheckPlan(const FGraphPlan& Plan, bool Replay)
	{
		Check(Plan.Error == EGraphError::None && Plan.Exhaustive && Plan.Actions.size() == Nodes.size()
			&& Plan.Cost == Nodes.size() && Plan.Slots.size() == Storage.size() && Plan.Bytes == Storage.size() * Bytes()
			&& Plan.Targets.size() == Request.Targets.size(), "incomplete plan");
		for (const auto& Action : Plan.Actions)
		{
			const auto& Task = Request.Tasks.at(Action.Task);
			Check(Action.Implementation + 1 == Task.Operation && Action.Inputs.size() == Task.Inputs.size()
				&& Action.Outputs.size() == 1, "plan signature mismatch");
			for (std::size_t I = 0; I < Action.Inputs.size(); ++I)
			{
				Check(Plan.Slots.at(Action.Inputs[I]).Value == Task.Inputs[I], "plan input mismatch");
			}
			const auto D = Plan.Slots.at(Action.Outputs[0]).Value;
			Check(D == Task.Outputs[0], "plan output mismatch");
			if (Replay)
			{
				const auto A = Plan.Slots[Action.Inputs[0]].Value;
				const auto B = Action.Inputs.size() == 2 ? Plan.Slots[Action.Inputs[1]].Value : KGraphNone;
				Run({ A, B }, D);
			}
		}
		for (std::size_t I = 0; I < Plan.Targets.size(); ++I)
		{
			Check(Plan.Slots.at(Plan.Targets[I]) == Request.Targets[I], "plan target mismatch");
		}
	}
};

struct FSample
{
	FCount Advance = 0, Submit = 0, Retire = 0, Allocs = 0, Frees = 0, Peak = 0;
	std::int64_t LiveDelta = 0;
	FCount Busy = 0, Completed = 0, Explored = 0, Digest = 0;
	FCount Total() const { return Submit + Retire; }
};

FCount Elapsed(FClock::time_point Begin, FClock::time_point End)
{
	return static_cast<FCount>(std::chrono::duration_cast<std::chrono::nanoseconds>(End - Begin).count());
}

FSample Measure(FTaskSystem& Tasks, ICompute& Host, FWorkload& Work, std::string_view Mode)
{
	FSample S;
	const auto AdvanceStart = FClock::now();
	Tasks.Advance(Tasks.Frame() + 1);
	S.Advance = Elapsed(AdvanceStart, FClock::now());
	const auto Before = FMemory::CaptureSnapshot();
	const auto N = Work.Nodes.size();
	const auto Begin = FClock::now();
	FClock::time_point Submitted, End;

	if (Mode == "Direct")
	{
		for (std::size_t I = 0; I < N; ++I) { Work.Run(Work.Nodes[I], Work.Shape.Sources + I); }
		Submitted = End = FClock::now();
		S.Completed = N;
	}
	else if (Mode == "Core")
	{
		for (std::size_t I = 0; I < N; ++I) { Tasks.AddTask("Bench", Work.Job(I)); }
		Submitted = FClock::now();
		Tasks.Wait();
		End = FClock::now();
		S.Completed = N;
	}
	else if (Mode == "SubmitCpu")
	{
		bool Success = true;
		for (std::size_t I = 0; I < N;)
		{
			const auto Offer = Host.SubmitCpu(Work.Job(I), [&](FComputeResult Result)
			{
				Success &= Result.Status == EComputeStatus::Succeeded && Result.Ticket.IsValid();
				++S.Completed;
			});
			if (Offer.Admission == EComputeAdmission::Busy)
			{
				++S.Busy;
				Check(FClock::now() - Begin < KTimeout, "SubmitCpu timeout");
				if (Host.Pump() == 0) { std::this_thread::yield(); }
				continue;
			}
			Check(Offer.Admission == EComputeAdmission::Accepted, "CPU rejected");
			++I;
		}
		Submitted = FClock::now();
		Host.Drain();
		End = FClock::now();
		Check(Success, "CPU execution failed");
	}
	else if (Mode == "Plan")
	{
		const auto Plan = Host.Graphs().Plan(Work.Request);
		Submitted = End = FClock::now();
		Work.CheckPlan(Plan, true);
		S.Completed = Plan.Actions.size();
		S.Explored = Plan.Explored;
	}
	else
	{
		FGraphResult Result;
		unsigned Calls = 0;
		const auto Offer = Host.Graphs().Submit(Work.Request, [&](FGraphResult Done)
		{
			Result = std::move(Done);
			++Calls;
		});
		Submitted = FClock::now();
		Check(Offer.Admission == EComputeAdmission::Accepted, "graph rejected");
		Host.Drain();
		End = FClock::now();
		Check(Calls == 1 && Result.Ticket == Offer.Ticket && Result.Status == EComputeStatus::Succeeded
			&& Result.Outputs.size() == Work.Request.Targets.size() && !Result.DeviceTasks && !Result.Transfers,
			"graph execution failed");
		Work.CheckPlan(Result.Plan, false);
		for (std::size_t I = 0; I < Result.Outputs.size(); ++I)
		{
			const auto& Target = Work.Request.Targets[I];
			const auto& Output = Result.Outputs[I];
			Check(Output.Target == Target && Output.Capacity == Work.Bytes()
				&& Buffer(Output) == Work.Storage[Target.Value].get(), "incorrect graph result");
		}
		S.Completed = Result.CpuTasks;
		S.Explored = Result.Plan.Explored;
	}

	// Count frees of delivered envelopes and plans too. Verification uses only existing buffers.
	const auto After = FMemory::CaptureSnapshot();
	S.Allocs = After.TotalAllocCount - Before.TotalAllocCount;
	S.Frees = After.TotalFreeCount - Before.TotalFreeCount;
	S.LiveDelta = static_cast<std::int64_t>(After.TotalCurrentBytes) - static_cast<std::int64_t>(Before.TotalCurrentBytes);
	S.Peak = After.TotalPeakBytes;
	S.Submit = Elapsed(Begin, Submitted);
	S.Retire = Elapsed(Submitted, End);
	Check(End - Begin < KTimeout, "sample timeout");
	Check(S.Completed == N && !Host.InFlight() && !Host.Graphs().InFlight(), "unfinished work");
	S.Digest = Work.Validate();
	return S;
}

void Report(std::ofstream& Csv, const FOptions& Opt, const FWorkload& Work, std::string_view Mode,
	const std::vector<FSample>& Samples)
{
	const auto N = Samples.size();
	const auto Nodes = Work.Nodes.size();
	const auto& Shape = Work.Shape;
	std::vector<FCount> Times;
	FCount Total = 0, Allocs = 0;
	for (std::size_t I = 0; I < N; ++I)
	{
		const auto& S = Samples[I];
		Csv << Opt.Workers << ',' << Opt.Capacity << ',' << Opt.Warmup << ',' << I << ','
			<< Shape.Name << ',' << Mode << ',' << Nodes << ',' << Shape.Words << ',' << Shape.Rounds << ','
			<< S.Advance << ',' << S.Submit << ',' << S.Retire << ',' << S.Total() << ',' << S.Allocs << ','
			<< S.Frees << ',' << S.LiveDelta << ',' << S.Peak << ',' << S.Busy << ',' << S.Completed << ','
			<< S.Explored << ',' << S.Digest << ',' << MAHO_WITH_STATS << '\n';
		Times.push_back(S.Total());
		Total += S.Total();
		Allocs += S.Allocs;
	}
	Csv.flush();
	Check(Csv.good(), "CSV write failed");
	std::sort(Times.begin(), Times.end());
	const auto Rank = [&](std::size_t P) { return Times[(P * N + 99) / 100 - 1]; };
	const auto Count = static_cast<double>(N);
	std::cout << Shape.Name << ' ' << Mode << " p50_ns=" << Rank(50) << " p95_ns=" << Rank(95)
		<< " p99_ns=" << Rank(99) << " max_ns=" << Times.back()
		<< " samples_per_s=";
	if (Total) { std::cout << 1.0e9 * Count / static_cast<double>(Total); }
	else { std::cout << "n/a"; }
	std::cout << " allocs_per_sample=" << static_cast<double>(Allocs) / Count << '\n';
}
} // namespace

int main(int Argc, char** Argv)
{
	const auto Opt = Parse(Argc, Argv);
	std::ofstream Csv(Opt.Out, std::ios::binary);
	Check(Csv.good(), "cannot open CSV");
	Csv << "workers,capacity,warmup,sample,shape,mode,nodes,words,rounds,advance_ns,submit_ns,retire_ns,total_ns,"
		"allocs,frees,live_delta,peak_bytes,busy,completed,explored,digest,stats\n";
	FEngineConfig Config;
	Config.NumWorkers = Opt.Workers;
	Config.ComputeCapacity = Opt.Capacity;
	FEngineRuntime Runtime;
	Check(Runtime.Initialize(Argc, Argv, Config), "runtime startup failed");
	auto* Host = GetService<ICompute>();
	Check(Host && Runtime.GetWorkerPool()->GetWorkerCount() == Opt.Workers, "host configuration mismatch");
	for (const auto& Shape : Shapes)
	{
		if (!Opt.Shape.empty() && Opt.Shape != Shape.Name) { continue; }
		FWorkload Work(Shape);
		for (auto Mode : Modes)
		{
			if (!Opt.Mode.empty() && Opt.Mode != Mode) { continue; }
			std::vector<FSample> Samples;
			Samples.reserve(Opt.Samples);
			for (unsigned I = 0; I < Opt.Warmup + Opt.Samples; ++I)
			{
				const bool Warm = I < Opt.Warmup;
				Work.Seed(Warm ? Opt.Samples + I : I - Opt.Warmup);
				const auto Sample = Measure(*Runtime.GetTaskSystem(), *Host, Work, Mode);
				if (!Warm) { Samples.push_back(Sample); }
			}
			Report(Csv, Opt, Work, Mode, Samples);
		}
	}
	Runtime.Shutdown();
	Csv.close();
	Check(Csv.good(), "CSV close failed");
	return EXIT_SUCCESS;
}
