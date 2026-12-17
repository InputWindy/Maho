/// Print the exact fields that survived publication through the wire schema.
#pragma once

#include "InspectionHost.h"
#include <ProjectImporter/RenderSceneIndexFields.h>

#include <charconv>
#include <ostream>

namespace Maho::Inspection
{
namespace SceneJson
{
struct FObject
{
	std::ostream& Out;
	bool bFirst = true;

	template<class T>
	void operator()(const char* Name, const T& Value)
	{
		if (!bFirst) Out.put(',');
		bFirst = false;
		Out << JsonQuoted(Name) << ':';
		Write(Value);
	}

	template<class T>
	void Write(const T& V)
	{
		if constexpr (std::is_same_v<T, std::string>) Out << JsonQuoted(V);
		else if constexpr (std::is_same_v<T, bool>) Out << (V ? "true" : "false");
		else if constexpr (std::is_enum_v<T>) Write(static_cast<std::uint32_t>(V));
		else if constexpr (std::is_arithmetic_v<T>)
		{
			char Buffer[64];
			const auto Result = std::to_chars(std::begin(Buffer), std::end(Buffer), V);
			if (Result.ec == std::errc{}) Out.write(Buffer, Result.ptr - Buffer);
			else Out.setstate(std::ios::failbit);
		}
		else if constexpr (std::is_same_v<T, FContentHash256>) Out << JsonQuoted(V.ToHexString());
		else if constexpr (std::is_same_v<T, FEntityGuid>) Out << JsonQuoted(V.ToString());
		else if constexpr (std::is_same_v<T, FVec2>) Write(std::array{ V.X, V.Y });
		else if constexpr (std::is_same_v<T, FVec3>) Write(std::array{ V.X, V.Y, V.Z });
		else if constexpr (std::is_same_v<T, FVec4>) Write(std::array{ V.X, V.Y, V.Z, V.W });
		else if constexpr (requires { V.begin(); V.end(); })
		{
			Out.put('[');
			bool bStart = true;
			for (const auto& Element : V)
			{
				if (!bStart) Out.put(',');
				bStart = false;
				Write(Element);
			}
			Out.put(']');
		}
		else
		{
			Out.put('{');
			FObject Child{ Out };
			RenderSceneDetail::VisitFields(V, Child);
			Out.put('}');
		}
	}
};
} // namespace SceneJson

inline void WriteRenderSceneIndex(std::ostream& Out, const FRenderSceneIndex& Scene)
{
	SceneJson::FObject{ Out }.Write(Scene);
}
} // namespace Maho::Inspection
