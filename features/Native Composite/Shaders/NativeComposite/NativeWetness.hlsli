#ifndef NATIVE_WETNESS_HLSLI
#define NATIVE_WETNESS_HLSLI
#include "Common/BRDF.hlsli"
bool NativeWaterFilmValid(float4 film)
{
    return all(isfinite(film)) && film.w>0.0 && film.w<1.0 && dot(film.xyz,film.xyz)>1e-8;
}
void NativeApplyWaterFilmDirect(float4 film,float3 view,float3 light,float3 incident,float heightVisibility,
    inout float3 diffuse,inout float3 specular,inout float3 transmission)
{
    if(!NativeWaterFilmValid(film)) return;
    float3 n=normalize(film.xyz),hv=view+light;
    if(dot(hv,hv)<1e-8) return;
    float3 h=normalize(hv);
    float nl=saturate(dot(n,light));
    if(nl<=0.0) return;
    float nv=max(saturate(abs(dot(n,view))),1e-4);
    float3 f=BRDF::F_Schlick(0.02.xxx,saturate(dot(view,h)))*saturate(1.0-film.w);
    diffuse*=1.0-f; specular*=1.0-f; transmission*=1.0-f;
    specular+=BRDF::D_GGX(film.w,saturate(dot(n,h)))*BRDF::Vis_SmithJointApprox(film.w,nv,max(nl,1e-4))*f*nl*incident*heightVisibility;
}
float3 NativeWaterFilmIndirect(float4 film,float3 view)
{
    if(!NativeWaterFilmValid(film)) return 0.0;
    float2 brdf=BRDF::EnvBRDF(film.w,saturate(abs(dot(normalize(film.xyz),view))));
    return saturate(0.02*brdf.x+brdf.y)*saturate(1.0-film.w);
}
#endif
