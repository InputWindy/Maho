/// @file Opt-in reference recorder and streaming differential checker. One
/// immutable observation per committed simulation step, including initial step 0.
#pragma once

#include <GameWorld/WorldObservation.h>
#include <Shader/ContentHash.h>

#include <array>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>

namespace Maho::Simulation
{

class FPlayerWorldTrace
{
public:
	explicit FPlayerWorldTrace(FEntityGuid Instance) : World(Instance), History(Instance, 2) {}

	~FPlayerWorldTrace()
	{
		if (!Temp.empty())
		{
			Writer.close();
			std::error_code Ignored;
			std::filesystem::remove(Temp, Ignored);
		}
	}

	[[nodiscard]] const std::string& Error() const { return Failure; }
	[[nodiscard]] std::uint64_t SizeBytes() const { return Bytes; }
	[[nodiscard]] double PublicationMs() const { return PublishMs; }
	[[nodiscard]] std::uint64_t PeakPayloadBytes() const { return PeakRetainedBytes; }
	[[nodiscard]] const auto& WorkCounters() const { return Counters; }

	struct FCounter
	{
		std::uint64_t Total = 0;
		std::uint64_t Maximum = 0;
	};

	bool Open(const std::filesystem::path& Record, const std::filesystem::path& Compare,
		const std::string& AttemptTag, const std::string& Descriptor)
	{
		if (!Compare.empty())
		{
			Reader.open(Compare, std::ios::binary);
			if (!Reader)
			{
				return Fail("cannot read comparison file");
			}
		}
		else
		{
			Destination = Record;
			std::error_code ErrorCode;
			if (!Record.parent_path().empty())
			{
				std::filesystem::create_directories(Record.parent_path(), ErrorCode);
			}
			auto Candidate = Record;
			Candidate += ".tmp-" + AttemptTag;
			if (ErrorCode || std::filesystem::exists(Candidate, ErrorCode) || ErrorCode)
			{
				return Fail("cannot reserve a new temporary output");
			}
			Writer.open(Candidate, std::ios::binary);
			if (!Writer)
			{
				return Fail("cannot open temporary output");
			}
			Temp = std::move(Candidate);
		}
		return Line("maho-world-v1 abs=1e-5 rel=1e-6 " + Descriptor);
	}

	bool Emit(FWorldObservation Observation)
	{
		Step = Observation.Step;
		const auto Started = std::chrono::steady_clock::now();
		FWorldHistory::FSnapshot Snapshot;
		if (History.Publish(std::move(Observation)) != EObservationStatusType::Available
			|| History.Read(World, Step, Snapshot) != EObservationStatusType::Available)
		{
			return Fail("invalid, non-finite, duplicate or unavailable observation");
		}
		PublishMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - Started).count();
		// This is the payload of both retained vectors per revision, excluding
		// allocator metadata and dynamic string storage. FMemory reports the whole process.
		const auto Payload = (Snapshot->Fields.capacity() + Snapshot->Work.capacity()) * sizeof(FObservedField)
			+ Snapshot->Events.capacity() * sizeof(FWorldEvent);
		PeakRetainedBytes = (std::max)(PeakRetainedBytes, LastPayload + Payload);
		LastPayload = Payload;
		for (const auto& Sample : Snapshot->Work)
		{
			auto& Stats = Counters[Sample.Name];
			const auto Amount = std::get<std::uint64_t>(Sample.Value);
			Stats.Total += Amount;
			Stats.Maximum = (std::max)(Stats.Maximum, Amount);
		}
		FContentHasher Digest;
		if (!Line(std::format("step {}", Step)))
		{
			return false;
		}
		FEntityGuid Last;
		for (const auto& Field : Snapshot->Fields)
		{
			if (Last != Field.Id)
			{
				Last = Field.Id;
				Object = Last.ToString();
				if (!Line("object " + Object, &Digest))
				{
					return false;
				}
			}
			if (const auto* Value = std::get_if<double>(&Field.Value))
			{
				if (!Line(std::format("f {} {}", Field.Name, *Value), &Digest, Value))
				{
					return false;
				}
			}
			else if (!Line(std::format("u {} {}", Field.Name, std::get<std::uint64_t>(Field.Value)), &Digest))
			{
				return false;
			}
		}
		for (const auto& Event : Snapshot->Events)
		{
			Object = Event.Id.ToString();
			const char* Name = Event.Type == EWorldEventType::Created ? "created"
				: Event.Type == EWorldEventType::Destroyed ? "destroyed" : "changed";
			if (!Line(std::format("event {} {}", Object, Name), &Digest))
			{
				return false;
			}
		}
		Object.clear();
		// Check the reference's own integrity. Different bit patterns for two
		// in-tolerance floats never cause a spurious digest mismatch.
		return Line("sha256 " + Digest.Finalize256().ToHexString());
	}

	bool Finish()
	{
		if (Reader.is_open())
		{
			return (Reader.peek() == std::char_traits<char>::eof() && Reader.eof() && !Reader.bad())
				|| Fail("unexpected trailing data or read error");
		}
		Writer.close();
		if (!Writer)
		{
			return Fail("could not flush recording");
		}
		std::error_code ErrorCode;
		std::filesystem::rename(Temp, Destination, ErrorCode);
		if (ErrorCode)
		{
			return Fail("could not publish recording: " + ErrorCode.message());
		}
		Temp.clear();
		return true;
	}

private:
	bool Fail(const std::string& Message)
	{
		Failure = std::format("WorldTraceFailed: step={} object={} {}", Step,
			Object.empty() ? "-" : Object, Message);
		return false;
	}

	static bool WithinTolerance(std::string_view Expected, const std::string& Actual, double Value)
	{
		const auto Start = Actual.rfind(' ') + 1;
		if (!Expected.starts_with(std::string_view(Actual).substr(0, Start)))
		{
			return false;
		}
		double Target = 0;
		const auto* End = Expected.data() + Expected.size();
		const auto Result = std::from_chars(Expected.data() + Start, End, Target);
		return Result.ec == std::errc{} && Result.ptr == End && std::isfinite(Target)
			&& std::abs(Target - Value) <= 1e-5 + 1e-6 * (std::max)(std::abs(Target), std::abs(Value));
	}

	bool Line(const std::string& Actual, FContentHasher* Digest = nullptr, const double* Float = nullptr)
	{
		std::array<char, 1024> Buffer;
		if (Actual.size() >= Buffer.size() - 1 || Actual.find('\0') != std::string::npos)
		{
			return Fail("invalid or oversized record");
		}
		std::string_view Reference = Actual;
		if (Reader.is_open())
		{
			if (!Reader.getline(Buffer.data(), Buffer.size()) || Reader.eof())
			{
				return Fail("truncated or oversized record, actual=" + Actual);
			}
			Reference = { Buffer.data(), static_cast<std::size_t>(Reader.gcount() - 1) };
			if (Reference != Actual && !(Float && WithinTolerance(Reference, Actual, *Float)))
			{
				return Fail(std::format("expected={} actual={}", Reference, Actual));
			}
		}
		else if (!(Writer << Actual << '\n'))
		{
			return Fail("record write failed");
		}
		if (Digest)
		{
			Digest->AppendText(Reference);
		}
		Bytes += Reference.size() + 1;
		return true;
	}

	FEntityGuid World;
	FWorldHistory History;
	std::filesystem::path Temp, Destination;
	std::ifstream Reader;
	std::ofstream Writer;
	std::string Failure, Object;
	std::uint64_t Step = 0;
	std::uint64_t Bytes = 0;
	double PublishMs = 0;
	std::uint64_t LastPayload = 0;
	std::uint64_t PeakRetainedBytes = 0;
	std::map<std::string, FCounter> Counters;
};

} // namespace Maho::Simulation
