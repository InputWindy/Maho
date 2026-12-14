/// @file
/// @brief CPU projection and third-person lens collision, using the exact unjittered
///        Maho camera basis. See UE 5.6 SceneView.cpp:1523 and SpringArmComponent.cpp:197.
#pragma once

#include <GameWorld/SimulationSpatial.h>
#include <Components/StandardComponents.h>

#include <algorithm>
#include <array>
#include <cmath>

namespace Maho::Simulation
{

struct FViewRect
{
	float X{}, Y{}, Width{}, Height{};
};

struct FScreenPoint
{
	FVec2 UV{}, Pixel{};
	bool bValid{}, bInFront{}, bInView{};
};

struct FScreenBounds
{
	FVec2 Min{ 1, 1 }, Max{};
	bool bValid{}, bInView{}, bClipped{};
};

struct FScreenSight
{
	FScreenPoint Projection;
	FEntityGuid Blocker;
	bool bKnown{}, bClear{};
};

class FSimulationView
{
public:
	bool Set(FVec3 Position, const FCameraComponent& Camera, FViewRect Viewport)
	{
		bValid = false;
		if (!Finite(Position) || !Finite(Camera.Target) || !Finite(Camera.Up)
			|| !(Viewport.Width > 0 && Viewport.Height > 0 && Camera.FovYRadians > 0.01f
			&& Camera.FovYRadians < KPi - 0.01f && Camera.NearZ > 0 && Camera.FarZ > Camera.NearZ)
			|| !std::isfinite(Viewport.X + Viewport.Y + Viewport.Width + Viewport.Height + Camera.FarZ))
		{
			return false;
		}
		Eye = Position;
		Forward = (Camera.Target - Eye).Normalized();
		Right = Forward.Cross(Camera.Up).Normalized();
		Up = Right.Cross(Forward);
		if (!(Up.LengthSq() > KMathEpsilonSq) || !Finite(Up))
		{
			return false;
		}
		Rect = Viewport;
		Near = Camera.NearZ;
		Far = Camera.FarZ;
		const float Aspect = Rect.Width / Rect.Height;
		const auto Projection = FMat4::Perspective(Camera.FovYRadians, Aspect, Near, Far);
		ViewProjection = Projection * FMat4::LookAt(Eye, Camera.Target, Camera.Up);
		Vertical = std::tan(Camera.FovYRadians * 0.5f);
		Horizontal = Vertical * Aspect;
		for (float Value : ViewProjection.M)
		{
			if (!std::isfinite(Value))
			{
				return false;
			}
		}
		bValid = std::isfinite(Horizontal * Far) && Horizontal > 0 && std::isfinite(Vertical * Far);
		return bValid;
	}

	[[nodiscard]] FScreenPoint Project(FVec3 Point) const
	{
		FScreenPoint Result;
		if (!bValid || !Finite(Point))
		{
			return Result;
		}
		const auto Clip = ViewProjection * FVec4{ Point.X, Point.Y, Point.Z, 1 };
		Result.bValid = Finite(Clip);
		if (!Result.bValid || !(Clip.W > 0))
		{
			return Result;
		}
		Result.bInFront = true;
		Result.UV = ToUV(Clip);
		Result.Pixel = { Rect.X + Result.UV.X * Rect.Width, Rect.Y + Result.UV.Y * Rect.Height };
		Result.bValid = std::isfinite(Result.Pixel.X) && std::isfinite(Result.Pixel.Y);
		Result.bInView = Result.bValid && Outside(Clip) == 0;
		return Result;
	}

	/// Six faces clipped in homogeneous space (Sutherland-Hodgman). Reject by common
	/// outcode first. A clipped convex quad gains at most one vertex per clipping plane.
	[[nodiscard]] FScreenBounds ProjectBox(FVec3 Min, FVec3 Max) const
	{
		FScreenBounds Result;
		if (!bValid || !Finite(Min) || !Finite(Max) || !(Min.X <= Max.X && Min.Y <= Max.Y && Min.Z <= Max.Z))
		{
			return Result;
		}
		Result.bValid = true;
		auto Include = [&](FVec2 UV)
		{
			Result.bInView = true;
			Result.Min.X = (std::min)(Result.Min.X, UV.X);
			Result.Min.Y = (std::min)(Result.Min.Y, UV.Y);
			Result.Max.X = (std::max)(Result.Max.X, UV.X);
			Result.Max.Y = (std::max)(Result.Max.Y, UV.Y);
		};
		FVec4 Corners[8];
		unsigned Common = 63;
		for (unsigned I = 0; I < 8; ++I)
		{
			Corners[I] = ViewProjection * FVec4{ I & 1 ? Max.X : Min.X, I & 2 ? Max.Y : Min.Y,
				I & 4 ? Max.Z : Min.Z, 1 };
			if (!Finite(Corners[I]))
			{
				return {};
			}
			const auto Code = Outside(Corners[I]);
			Result.bClipped |= Code != 0;
			Common &= Code;
		}
		if (Common != 0)
		{
			return Result;
		}
		if (!Result.bClipped)
		{
			for (const auto& Corner : Corners)
			{
				Include(ToUV(Corner));
			}
			return Result;
		}
		constexpr unsigned Faces[][4] = { {0,1,3,2}, {4,5,7,6}, {0,1,5,4}, {2,3,7,6}, {0,2,6,4}, {1,3,7,5} };
		for (const auto& Face : Faces)
		{
			FVec4 Buffers[2][10];
			auto* In = Buffers[0];
			auto* Out = Buffers[1];
			unsigned Count = 0;
			for (auto Corner : Face)
			{
				In[Count++] = Corners[Corner];
			}
			for (unsigned Plane = 0; Plane < 6 && Count; ++Plane)
			{
				unsigned Written = 0;
				auto A = In[Count - 1];
				float DA = Distance(A, Plane);
				for (unsigned I = 0; I < Count; ++I)
				{
					const auto B = In[I];
					const float DB = Distance(B, Plane);
					if ((DA < 0 && DB > 0) || (DA > 0 && DB < 0))
					{
						Out[Written++] = A + (B - A) * (DA / (DA - DB));
					}
					if (DB >= 0)
					{
						Out[Written++] = B;
					}
					A = B;
					DA = DB;
				}
				std::swap(In, Out);
				Count = Written;
			}
			for (unsigned I = 0; I < Count; ++I)
			{
				if (In[I].W > 0)
				{
					Include(ToUV(In[I]));
				}
			}
		}
		// Frustum vertices enclosed by the volume need not lie on any box face.
		for (float D : { Near, Far })
		{
			for (float X : { -1.0f, 1.0f })
			{
				for (float Y : { -1.0f, 1.0f })
				{
					const auto Corner = Eye + (Forward + Right * (X * Horizontal) + Up * (Y * Vertical)) * D;
					if (Corner.X >= Min.X && Corner.X <= Max.X && Corner.Y >= Min.Y && Corner.Y <= Max.Y
						&& Corner.Z >= Min.Z && Corner.Z <= Max.Z)
					{
						Include({ (X + 1) * 0.5f, (1 - Y) * 0.5f });
					}
				}
			}
		}
		return Result;
	}

	[[nodiscard]] FScreenSight Sight(const FSpatialIndex& Index, FVec3 Point, FEntityGuid Target,
		FSpatialCounters* Counters = nullptr) const
	{
		FScreenSight SightResult;
		SightResult.Projection = Project(Point);
		if (SightResult.Projection.bInView)
		{
			FSpatialQuery Query;
			Query.Channel = KVisibilityChannel;
			Query.Ignore = Target;
			Query.Start = Eye;
			Query.End = Point;
			Query.Counters = Counters;
			const auto Hit = Index.Sweep(Query);
			SightResult.bKnown = Hit.bValid;
			SightResult.bClear = Hit.bValid && !Hit.bHit;
			SightResult.Blocker = Hit.Id;
		}
		return SightResult;
	}

	[[nodiscard]] FSpatialHit NearPlane(const FSpatialIndex& Index, const FSpatialQuery& Filter) const
	{
		return bValid ? Index.Rectangle(Eye + Forward * Near, Right * (Horizontal * Near),
			Up * (Vertical * Near), Filter) : FSpatialHit{};
	}

private:
	static bool Finite(FVec3 V) { return std::isfinite(V.X) && std::isfinite(V.Y) && std::isfinite(V.Z); }
	static bool Finite(FVec4 V) { return Finite(FVec3{ V.X, V.Y, V.Z }) && std::isfinite(V.W); }
	static FVec2 ToUV(FVec4 C) { return { (C.X / C.W + 1) * 0.5f, (C.Y / C.W + 1) * 0.5f }; }
	static float Distance(FVec4 C, unsigned Plane)
	{
		switch (Plane)
		{
		case 0: return C.X + C.W;
		case 1: return C.W - C.X;
		case 2: return C.Y + C.W;
		case 3: return C.W - C.Y;
		case 4: return C.Z;
		default: return C.W - C.Z;
		}
	}
	static unsigned Outside(FVec4 C)
	{
		unsigned Mask = 0;
		for (unsigned I = 0; I < 6; ++I)
		{
			Mask |= static_cast<unsigned>(Distance(C, I) < 0) << I;
		}
		return Mask;
	}

	FViewRect Rect;
	FMat4 ViewProjection{};
	FVec3 Eye{}, Forward{}, Right{}, Up{};
	float Near{}, Far{}, Vertical{}, Horizontal{};
	bool bValid = false;
};

struct FFollowCamera
{
	float Distance{}, Radius{}, Yaw{}, Pitch{}, Sensitivity{}, RecoverySpeed{};
	float Arm = 0;
	FVec3 Desired{}, Position{};
	FSpatialHit Probe, NearPlane;
	FSpatialCounters Counters;
	FSimulationView View;
	FViewRect PreviousRect{};

	[[nodiscard]] bool Valid() const
	{
		return std::isfinite(Distance + Radius + Yaw + Pitch + Sensitivity + RecoverySpeed)
			&& Distance > 0 && Radius > 0 && std::abs(Pitch) < KPi * 0.5f && Sensitivity >= 0 && RecoverySpeed > 0;
	}

	/// A cut invalidates arm history. Occlusion and near-plane intersection are separate
	/// measurements. A swept probe by itself cannot certify the corners of the near plane.
	bool Update(const FSpatialIndex& Index, FEntityGuid Target, FVec3 Pivot, FCameraComponent& Camera,
		FViewRect Rect, float Dt, bool bCut = false)
	{
		if (!Valid() || !(Dt > 0) || !std::isfinite(Dt))
		{
			return false;
		}
		Counters = {};
		const float Horizontal = std::cos(Pitch);
		const FVec3 Offset{ -std::sin(Yaw) * Horizontal, std::sin(Pitch), std::cos(Yaw) * Horizontal };
		Desired = Pivot + Offset * Distance;
		FSpatialQuery Filter;
		Filter.Channel = KCameraChannel;
		Filter.Start = Pivot;
		Filter.End = Desired;
		Filter.Radius = Radius;
		Filter.Ignore = Target;
		Filter.Counters = &Counters;
		Probe = Index.Sweep(Filter);
		if (!Probe.bValid || Probe.bStartPenetrating || Probe.Fraction <= 0)
		{
			return false;
		}
		const float Limit = Distance * Probe.Fraction;
		const bool NewViewport = Rect.Width != PreviousRect.Width || Rect.Height != PreviousRect.Height
			|| Rect.X != PreviousRect.X || Rect.Y != PreviousRect.Y;
		Arm = bCut || NewViewport || Arm <= 0 ? Limit : (std::min)(Limit, Arm + RecoverySpeed * Dt);
		PreviousRect = Rect;
		Position = Pivot + Offset * Arm;
		Camera.Target = Pivot;
		Camera.Up = { 0, 1, 0 };
		if (!View.Set(Position, Camera, Rect))
		{
			return false;
		}
		NearPlane = View.NearPlane(Index, Filter);
		return NearPlane.bValid;
	}
};

} // namespace Maho::Simulation
