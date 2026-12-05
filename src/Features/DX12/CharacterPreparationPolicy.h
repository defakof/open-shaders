#pragma once
#include <cstdint>
#include <cmath>

namespace DX12Native
{
    // Update frequency is a request cadence, not a promise of same-frame
    // asynchronous deformation. Delayed poses are explicitly approximate.
    inline constexpr uint32_t kActorAsyncFrameAllowance = 8;
    inline constexpr uint32_t kMaxActorRefits = 16;
    inline bool ActorSkinInfluenceAccepted(float weight, uint32_t bone, uint32_t boneCount)
    {
        return std::isfinite(weight) && weight > 0.0f && bone < boneCount;
    }
    inline constexpr bool ActorSkinTriangleAccepted(uint32_t a, uint32_t b, uint32_t c, uint32_t count)
    {
        return a < count && b < count && c < count && a != b && b != c && a != c;
    }
    inline constexpr bool ActorRefitAllowed(uint32_t refits, bool sameVertexCount, bool sameTopology)
    {
        return refits < kMaxActorRefits && sameVertexCount && sameTopology;
    }
    inline constexpr uint32_t ActorCaptureInterval(uint32_t interval)
    {
        return interval == 2u ? 2u : 1u;
    }
    inline constexpr uint32_t ActorMaxPoseAge(uint32_t interval)
    {
        return kActorAsyncFrameAllowance + ActorCaptureInterval(interval) - 1u;
    }
    inline constexpr bool ActorPoseAgeAllowed(uint32_t now, uint32_t captured, uint32_t interval)
    {
        return now - captured <= ActorMaxPoseAge(interval);
    }
    inline constexpr bool ActorCaptureDue(uint32_t now, uint32_t previous, uint32_t interval, bool hasPrevious)
    {
        return !hasPrevious || now - previous >= ActorCaptureInterval(interval);
    }
    inline constexpr bool ActorRequestCompatible(uint32_t scope, uint32_t interval, uint32_t requestedScope, uint32_t requestedInterval)
    {
        return scope == requestedScope && ActorCaptureInterval(interval) == ActorCaptureInterval(requestedInterval);
    }
}
