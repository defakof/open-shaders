#include "NativeIceMaterial.hlsli"
RWStructuredBuffer<uint> Failures : register(u0);
[numthreads(1,1,1)]
void main(uint3 id:SV_DispatchThreadID)
{
    uint failures=0u;
    if(any(NativeIceAbsorption(0.0)!=1.0) || any(NativeIceAbsorption(8.0)>NativeIceAbsorption(2.0))) failures|=1u;
    for(uint profile=NativeIceClear;profile<=NativeIceFractured;++profile) {
        NativeIceSurface a,b,c;
        if(!NativeEvaluateIceSurface(profile,float3(-18.25,19.5,7.125),float3(0,0,1),0.01,a) ||
           !NativeEvaluateIceSurface(profile,float3(-18.25,19.5,7.125),float3(0,0,1),0.01,b) ||
           !NativeEvaluateIceSurface(profile,float3(-18.25,19.5,7.125),float3(0,0,1),128.0,c)) failures|=2u;
        if(any(a.normal!=b.normal)||any(a.diffuseReflectance!=b.diffuseReflectance)) failures|=4u;
        if(!all(isfinite(a.normal))||dot(a.normal,float3(0,0,1))<=0.0||
           a.roughness<0.045||a.roughness>1.0||any(a.diffuseReflectance<0.0)||any(a.diffuseReflectance>1.0)) failures|=8u;
        if(abs(c.fracture-0.08)>1e-5) failures|=16u;
    }
    NativeIceSurface unknown;
    if(NativeEvaluateIceSurface(0u,0.0, float3(0,0,1),1.0,unknown)) failures|=32u;
    Failures[0]=failures;
}
