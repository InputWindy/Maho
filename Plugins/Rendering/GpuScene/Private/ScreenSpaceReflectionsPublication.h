/// Publication byte counts and the immutable surface lease shared by the
/// reflection service. The surface publication is the same proof that produced
/// the depth of this view; a snapshot number alone is never a lease.
#pragma once

#include <GpuScene/IScreenSpaceReflections.h>
#include "SurfacePublication.h"

namespace Maho::GpuScene::Detail::Ssr
{
constexpr U64 ReportBytes = 4ull*KScreenSpaceReflectionsHeaderWords;
constexpr U64 SsrBytes(U32 Pixels) { return 4ull*Pixels*KSsrPixelWords; }
constexpr U64 SsgiBytes(U32 Pixels) { return 4ull*Pixels*KSsgiPixelWords; }
constexpr U64 PrevDepthBytes(U32 Pixels) { return 4ull*Pixels; }

constexpr U64 FeedbackBytes(const FScreenSpaceReflectionsDesc& Desc,U32 Pixels,bool Inspect)
{
	U64 Bytes = ReportBytes;
	if (Inspect && Desc.Ssr.Enabled) Bytes += SsrBytes(Pixels);
	if (Inspect && Desc.Ssgi.Enabled) Bytes += SsgiBytes(Pixels);
	return Bytes;
}

constexpr U64 MaxFeedbackBytes(U32 Pixels,bool Inspect)
{
	return ReportBytes+(Inspect?SsrBytes(Pixels)+SsgiBytes(Pixels):0);
}

struct FSsrRecording
{
	std::shared_ptr<const Surface::FSurfaceRecording> Receiver;
	FScreenSpaceReflectionsFrame Published; // before attaching Recording
};
} // namespace Maho::GpuScene::Detail::Ssr
