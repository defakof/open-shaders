// Standalone DXIL validation fixture. Dispatch main once and read failures
// from u0. This file is not an in-game shader or evidence of a passing test.
#include "NativeSnowMaterial.hlsli"
RWStructuredBuffer<uint> Failures : register(u0);
[numthreads(1,1,1)]
void main(uint3 id:SV_DispatchThreadID)
{
    uint failures=0u;
    const float3 p=float3(-17.25,19.5,7.125);
    const float3 n=float3(0,0,1);
    NativeSnowSurface a,b,c,d;
    bool av=NativeEvaluateSnowSurface(0.4,p,n,0.01,1.0.xxx,true,a);
    bool bv=NativeEvaluateSnowSurface(0.4,p,n,0.01,1.0.xxx,true,b);
    bool cv=NativeEvaluateSnowSurface(0.4,p,n,64.0,1.0.xxx,true,c);
    bool dv=NativeEvaluateSnowSurface(0.0,p,n,0.0,1.0.xxx,true,d);
    if (!av || !bv || !cv || !dv || a.coverage!=0.4 || d.coverage!=0.0) failures|=1u;
    if (any(a.diffuseReflectance!=b.diffuseReflectance) || any(a.normal!=b.normal)) failures|=2u;
    if (any(c.octaveWeights!=0.0) || any(c.normal!=n)) failures|=4u;
    if (!all(isfinite(a.normal)) || abs(dot(a.normal,a.normal)-1.0)>1e-5 || dot(a.normal,n)<=0.0) failures|=8u;
    if (abs(a.dielectricF0-0.018009)>0.0001 || a.roughness<0.045 || a.roughness>1.0) failures|=16u;
    const float e=0.001;
    float3 numeric=float3(
        NativeSnowValueGradient(p+float3(e,0,0)).value-NativeSnowValueGradient(p-float3(e,0,0)).value,
        NativeSnowValueGradient(p+float3(0,e,0)).value-NativeSnowValueGradient(p-float3(0,e,0)).value,
        NativeSnowValueGradient(p+float3(0,0,e)).value-NativeSnowValueGradient(p-float3(0,0,e)).value)/(2.0*e);
    if (any(abs(numeric-NativeSnowValueGradient(p).gradient)>0.01)) failures|=32u;
    if (any(NativeMixSnowResponse(1.0.xxx,0.0.xxx,0.0)!=1.0) ||
        any(NativeMixSnowResponse(1.0.xxx,0.0.xxx,1.0)!=0.0) ||
        any(abs(NativeMixSnowResponse(1.0.xxx,0.0.xxx,0.4)-0.6)>1e-6)) failures|=64u;
    if (NativeEvaluateSnowSurface(-0.1,p,n,0.01,1.0.xxx,true,d)) failures|=128u;
    Failures[0]=failures;
}
