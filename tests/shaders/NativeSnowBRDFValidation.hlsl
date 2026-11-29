#include "NativeSnowBRDF.hlsli"
RWStructuredBuffer<uint> Failures : register(u0);
[numthreads(1,1,1)]
void main(uint3 id:SV_DispatchThreadID)
{
    uint failures=0u;
    [loop] for(uint r=0u;r<=20u;++r) {
        [loop] for(uint i=1u;i<=20u;++i) {
            [loop] for(uint j=1u;j<=20u;++j) {
                float rough=float(r)/20.0;
                float muL=float(i)/20.0,muV=float(j)/20.0;
                float3 l=float3(sqrt(max(0.0,1.0-muL*muL)),0.0,muL);
                float3 v=float3(0.0,sqrt(max(0.0,1.0-muV*muV)),muV);
                float3 h=normalize(l+v);
                NativeSnowBRDF::Response a=NativeSnowBRDF::Evaluate(muL,muV,h.z,dot(v,h),dot(l.xy,v.xy),0.88,rough);
                NativeSnowBRDF::Response b=NativeSnowBRDF::Evaluate(muV,muL,h.z,dot(l,h),dot(l.xy,v.xy),0.88,rough);
                if(!all(isfinite(float2(a.diffuse,a.specular))) || min(a.diffuse,a.specular)<0.0) failures|=1u;
                if(abs(a.diffuse-b.diffuse)>1e-5 || abs(a.specular-b.specular)>1e-4*max(1.0,a.specular)) failures|=2u;
                float env=NativeSnowBRDF::ConstantEnvironmentDiffuse(muV,0.88,rough);
                if(!isfinite(env)||env<0.0||env>0.88) failures|=4u;
            }
        }
    }
    Failures[0]=failures;
}
