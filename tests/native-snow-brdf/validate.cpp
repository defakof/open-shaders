#include "NativeSnowBRDF.hlsli"
#include <array>
#include <algorithm>
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
using namespace NativeSnowBRDF;
struct V { double x,y,z; };
V add(V a,V b){return {a.x+b.x,a.y+b.y,a.z+b.z};}
V mul(V a,double b){return {a.x*b,a.y*b,a.z*b};}
double dot(V a,V b){return a.x*b.x+a.y*b.y+a.z*b.z;}
V cross(V a,V b){return {a.y*b.z-a.z*b.y,a.z*b.x-a.x*b.z,a.x*b.y-a.y*b.x};}
V unit(V a){return mul(a,1/std::sqrt(dot(a,a)));}
double radical(uint32_t n){n=(n<<16)|(n>>16);n=((n&0x55555555)<<1)|((n&0xAAAAAAAA)>>1);n=((n&0x33333333)<<2)|((n&0xCCCCCCCC)>>2);n=((n&0x0F0F0F0F)<<4)|((n&0xF0F0F0F0)>>4);n=((n&0x00FF00FF)<<8)|((n&0xFF00FF00)>>8);return double(n)/4294967296.;}
Response eval(V l,V v,double rho,double rough){auto h=unit(add(l,v));return Evaluate(float(l.z),float(v.z),float(h.z),float(dot(v,h)),float(l.x*v.x+l.y*v.y),float(rho),float(rough));}
int main(){
 double worst=0, worstRho=0,worstR=0,worstMu=0,maxDiff=0,maxRecip=0;size_t count=0;
 constexpr uint32_t N=65536;
 for(double r:{.045,.08,.2,.4,.6,.8,1.0})for(double mu:{.001,.01,.03,.1,.2,.4,.6,.8,1.0}){
  V v={std::sqrt(1-mu*mu),0,mu};double a=Roughness(r)*Roughness(r);
  V vh=unit({a*v.x,a*v.y,v.z});V t1=vh.x*vh.x+vh.y*vh.y>0?unit({-vh.y,vh.x,0}):V{1,0,0};V t2=cross(vh,t1);
  double spec=0,diff=0;
  for(uint32_t k=0;k<N;k++){
   double u=(k+.5)/N,w=radical(k);double phi=2*Pi*w,rr=std::sqrt(u);
   V l={rr*std::cos(phi),rr*std::sin(phi),std::sqrt(1-u)};
   auto x=eval(l,v,1,r),y=eval(v,l,1,r);
   assert(std::isfinite(x.diffuse)&&std::isfinite(x.specular)&&x.diffuse>=0&&x.specular>=0);
   maxRecip=std::max(maxRecip,std::abs(double(x.diffuse-y.diffuse)));
   maxRecip=std::max(maxRecip,std::abs(double(x.specular-y.specular))/std::max(1.,double(x.specular)));
   diff+=x.diffuse*Pi/N;
   // Visible-normal GGX importance sampling.
   double p1=rr*std::cos(phi),p2=rr*std::sin(phi),s=.5*(1+vh.z);
   p2=(1-s)*std::sqrt(std::max(0.,1-p1*p1))+s*p2;
   V nh=add(add(mul(t1,p1),mul(t2,p2)),mul(vh,std::sqrt(std::max(0.,1-p1*p1-p2*p2))));
   V h=unit({a*nh.x,a*nh.y,std::max(0.,nh.z)});
   V reflected=add(mul(h,2*dot(v,h)),mul(v,-1));
   if(reflected.z>0){
     auto brdf=Evaluate(float(reflected.z),float(mu),float(h.z),float(dot(v,h)),float(reflected.x*v.x+reflected.y*v.y),1.0f,float(r));
     double pdf=Distribution(float(h.z),float(a))*G1(float(mu),float(a))/(4*mu);
     assert(std::isfinite(brdf.specular)&&brdf.specular>=0&&pdf>0);
     // Compute ratio using correlated Smith visibility; same as f*mu/pdf,
     // avoiding precision loss in reconstructing very narrow half vectors.
     double t=reflected.z;
     double den=t*std::sqrt(a*a+(1-a*a)*mu*mu)+mu*std::sqrt(a*a+(1-a*a)*t*t);
     double weight=Fresnel(float(dot(v,h)))*2*mu*t/(den*G1(float(mu),float(a)));
     double measured=brdf.specular*t/pdf;
     assert(std::abs(measured-weight)<2e-5);
     spec+=measured/N;
   }
   ++count;
  }
  maxDiff=std::max(maxDiff,std::abs(diff-ConstantEnvironmentDiffuse(mu,1,r)));
  for(double rho:{.88,1.0}){
    double e=diff*rho+spec;
    if(e>worst){worst=e;worstRho=rho;worstR=r;worstMu=mu;}
  }
 }
 std::printf("samples=%zu maxEnergy=%.9f rho=%.2f r=%.3f mu=%.3f maxReciprocityError=%.9g maxDiffuseIntegralError=%.9g\n",count,worst,worstRho,worstR,worstMu,maxRecip,maxDiff);
 assert(worst<=1.001&&maxRecip<1e-5&&maxDiff<1e-4);
}
