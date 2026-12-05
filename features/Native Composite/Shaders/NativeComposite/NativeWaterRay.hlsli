#ifndef NATIVE_WATER_RAY_HLSLI
#define NATIVE_WATER_RAY_HLSLI

// Water has its own TLAS and cannot occlude legacy opaque visibility.
static const uint NativeWaterInstanceMask=0x80u;
bool TraceNativeWater(RaytracingAccelerationStructure water,RayDesc ray,out float distance)
{
    distance=ray.TMax;
    if(!all(isfinite(ray.Origin))||!all(isfinite(ray.Direction))||
        !isfinite(ray.TMin)||!isfinite(ray.TMax)||ray.TMax<=ray.TMin) return false;
    RayQuery<RAY_FLAG_FORCE_OPAQUE> q;
    q.TraceRayInline(water,RAY_FLAG_NONE,NativeWaterInstanceMask,ray);
    while(q.Proceed()) {}
    if(q.CommittedStatus()!=COMMITTED_TRIANGLE_HIT) return false;
    distance=q.CommittedRayT();
    return isfinite(distance)&&distance>=ray.TMin&&distance<=ray.TMax;
}

bool NativeWaterCameraRay(float3 eye,float3 samplePosition,float3 nearPosition,float3 farPosition,
    bool hasFar,float3 opaquePosition,bool hasOpaque,out RayDesc ray)
{
    ray.Origin=eye;
    float lengthSquared=dot(samplePosition,samplePosition);
    ray.Direction=lengthSquared>1e-10?samplePosition*rsqrt(lengthSquared):float3(0,0,0);
    ray.TMin=max(dot(nearPosition,ray.Direction),0.01);
    ray.TMax=hasFar?dot(farPosition,ray.Direction):3.402823e38;
    if(hasOpaque) ray.TMax=min(ray.TMax,dot(opaquePosition,ray.Direction)-0.01);
    return all(isfinite(ray.Direction))&&lengthSquared>1e-10&&ray.TMax>ray.TMin;
}
#endif
