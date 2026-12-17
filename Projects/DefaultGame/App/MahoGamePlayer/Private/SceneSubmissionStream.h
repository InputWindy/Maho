/// Inspection only. Stream one JSON document in submission order. Validate
/// an entire bounded row before exposing its delimiter or any of its bytes.
#pragma once

#include <ostream>
#include <streambuf>
#include <string>
#include <string_view>

namespace Maho::Inspection::Published
{
inline constexpr std::size_t KSceneReportLimit = 256ull<<20;

class FSubmissionRow final : public std::ostream
{
	class FBuffer final : public std::streambuf
	{
	public:
		explicit FBuffer(std::size_t Bound) : Limit(Bound) {}
		std::string Text;
	private:
		const std::size_t Limit;
		std::streamsize xsputn(const char* Source,std::streamsize Count) override
		{
			if (Count<=0 || static_cast<std::size_t>(Count)>Limit-Text.size()) return 0;
			Text.append(Source,static_cast<std::size_t>(Count));
			return Count;
		}
		int_type overflow(int_type Value) override
		{
			if (traits_type::eq_int_type(Value,traits_type::eof())) return traits_type::not_eof(Value);
			if (Text.size()==Limit) return traits_type::eof();
			Text.push_back(traits_type::to_char_type(Value));
			return Value;
		}
	};
	FBuffer Buffer;
public:
	explicit FSubmissionRow(std::size_t Limit=KSceneReportLimit) : std::ostream(nullptr),Buffer(Limit)
	{
		rdbuf(&Buffer);
	}
	[[nodiscard]] std::string_view view() const { return Buffer.Text; }
};

class FSubmissionStream final
{
	std::ostream& Output;
	const std::size_t Limit;
	bool Started{}, Rejected{}, Closed{};

	void Start()
	{
		Output << "{\"submissions\":[\n";
		Started = true;
	}

public:
	explicit FSubmissionStream(std::ostream& Sink,std::size_t Bound=KSceneReportLimit) : Output(Sink),Limit(Bound) {}

	template<class TRow>
	[[nodiscard]] bool Append(const TRow& Row)
	{
		if (Closed || Rejected || !Output.good()) return false;
		const auto Text = Row.view();
		if (!Row.good() || Text.size()>Limit || !Text.starts_with('{') || !Text.ends_with('}') ||
			Text.find_first_of("\r\n")!=Text.npos)
		{
			Rejected = true;
			return false;
		}
		if (Started) Output.put(',');
		else Start();
		Output << Text << '\n' << std::flush;
		return Output.good();
	}

	// Fields contains complete members, each followed by a comma. A failed
	// device submission still gets its original error and lifetime checks.
	[[nodiscard]] bool Close(bool Success,std::string_view Fields,std::string_view Timings)
	{
		if (Closed || !Output.good()) return false;
		Closed = true;
		if (!Started) Start();
		if (Fields.size()>Limit || Timings.size()>Limit-Fields.size())
		{
			Output << "],\"ok\":false,\"error\":\"View stream summary over budget\"}\n" << std::flush;
			return false;
		}
		Success = Success && !Rejected;
		Output << "],\"ok\":" << (Success?"true":"false") << ',' << Fields
			<< "\"gpuTimings\":[" << Timings << "]}\n" << std::flush;
		return Success && Output.good();
	}
};
} // namespace Maho::Inspection::Published
