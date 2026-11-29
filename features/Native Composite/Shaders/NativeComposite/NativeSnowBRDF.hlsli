#ifndef NATIVE_SNOW_BRDF_HLSLI
#define NATIVE_SNOW_BRDF_HLSLI
// Standalone scalar reference shared by HLSL and CPU numerical tests.
// Not yet selected by any production material discriminator.
#ifdef __cplusplus
#include <cmath>
namespace NativeSnowBRDF {
inline float SnowSqrt(float x) { return std::sqrt(x); }
inline float SnowClamp(float x,float lo,float hi) { return x<lo?lo:(x>hi?hi:x); }
#else
namespace NativeSnowBRDF {
float SnowSqrt(float x) { return sqrt(x); }
float SnowClamp(float x,float lo,float hi) { return clamp(x,lo,hi); }
#endif
static const float Pi=3.14159265358979323846f;
static const float F0=(0.31f/2.31f)*(0.31f/2.31f);
struct Response { float diffuse; float specular; };
inline float SnowPow5(float x) { float x2=x*x; return x2*x2*x; }
inline float Fresnel(float cosine) { return F0+(1.0f-F0)*SnowPow5(1.0f-SnowClamp(cosine,0.0f,1.0f)); }
inline float Roughness(float r) { return SnowClamp(r,0.045f,1.0f); }
inline float G1(float mu,float a)
{
    if(mu<=0.0f) return 0.0f;
    return 2.0f*mu/(mu+SnowSqrt(a*a+(1.0f-a*a)*mu*mu));
}
inline float Distribution(float nh,float a)
{
    float a2=a*a;
    // Stable at the smooth normal-incidence limit.
    float d=(1.0f-nh*nh)+nh*nh*a2;
    return a2/(Pi*d*d);
}
inline Response Evaluate(float muL,float muV,float nh,float vh,float tangentDot,
    float reflectance,float roughness)
{
    Response result;
    result.diffuse=0.0f; result.specular=0.0f;
    if(muL<=0.0f || muV<=0.0f) return result;
    muL=SnowClamp(muL,0.0f,1.0f); muV=SnowClamp(muV,0.0f,1.0f);
    nh=SnowClamp(nh,0.0f,1.0f);
    float r=Roughness(roughness), a=r*r;
    // Reciprocal zero-mean angular redistribution of Lambertian energy.
    // The centered cosine and tangential correlation both integrate to zero
    // under cosine-weighted hemispherical measure. This is a bounded
    // phenomenological rough-grain approximation, not measured transport.
    float gL=1.0f-1.5f*muL, gV=1.0f-1.5f*muV;
    float redistribution=1.0f+a*(0.5f*gL*gV+0.25f*SnowClamp(tangentDot,-1.0f,1.0f));
    result.diffuse=SnowClamp(reflectance,0.0f,1.0f)*
        (1.0f-Fresnel(muL))*(1.0f-Fresnel(muV))*redistribution/Pi;
    // Correlated Smith GGX; no emission, transmission or extra ray.
    float lambdaV=muL*SnowSqrt(a*a+(1.0f-a*a)*muV*muV);
    float lambdaL=muV*SnowSqrt(a*a+(1.0f-a*a)*muL*muL);
    result.specular=Distribution(nh,a)*Fresnel(vh)*0.5f/(lambdaV+lambdaL);
    return result;
}
// Analytic cosine-weighted diffuse response for a constant environment.
// The tangent correlation integrates to zero. An actual nonconstant
// environment requires a compatible directional approximation/convolution.
inline float ConstantEnvironmentDiffuse(float muV,float reflectance,float roughness)
{
    if(muV<=0.0f) return 0.0f;
    muV=SnowClamp(muV,0.0f,1.0f);
    float r=Roughness(roughness), gV=1.0f-1.5f*muV;
    return SnowClamp(reflectance,0.0f,1.0f)*(1.0f-Fresnel(muV))*
        (1.0f-F0)*(20.0f/21.0f-0.5f*r*r*gV*(5.0f/168.0f));
}
}
#endif
