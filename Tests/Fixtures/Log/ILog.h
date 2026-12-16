/// Service shared by the test executable and the anonymous fixture DLLs.
#pragma once

namespace Maho
{

enum class ELogLevel { Info };

class ILog
{
public:
	virtual ~ILog() = default;
	virtual void LogRaw(ELogLevel Level, const char* Category, const char* Message) = 0;
	virtual void Flush() = 0;
};

} // namespace Maho
