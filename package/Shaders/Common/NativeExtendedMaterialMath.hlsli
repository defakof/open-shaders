#ifndef NATIVE_EXTENDED_MATERIAL_MATH_HLSLI
#define NATIVE_EXTENDED_MATERIAL_MATH_HLSLI

// Pure functions shared by the original input-only coverage shader and native
// material evaluation. No legacy feature state or renderer dependency.
namespace NativeExtendedMaterialMath
{
    static const float MaskEpsilon=4.0/255.0;
    bool IsComplexMask(float4 coarse)
    {
        if(!all(isfinite(coarse))) return false;
        bool gray=abs(coarse.x-coarse.y)<MaskEpsilon &&
            abs(coarse.x-coarse.z)<MaskEpsilon && abs(coarse.y-coarse.z)<MaskEpsilon;
        bool heightOnly=all(coarse.xyz<MaskEpsilon) &&
            coarse.a>MaskEpsilon && coarse.a<1.0-MaskEpsilon;
        return coarse.a<1.0-MaskEpsilon && (!gray||heightOnly);
    }
    bool HasLocalHeight(float h)
    {
        return isfinite(h)&&h>MaskEpsilon&&h<1.0-MaskEpsilon;
    }
    float2 Hash(float2 cell)
    {
        cell=frac(cell*float2(1271.5151,3337.8237));
        cell+=dot(cell,cell.yx+19.19);
        return frac((cell.xx+cell.yy)*cell.yx);
    }
    void Swap(inout float2 a,inout float wa,inout float2 b,inout float wb)
    {
        if(wb>wa) { float2 cell=a; a=b; b=cell; float w=wa; wa=wb; wb=w; }
    }
    // Per-receiver variant of the baseline triangular lattice. Unlike
    // derivative-quad reads this is reproducible by both FXC and compute.
    void Variation(float2 uv,float scale,out float2 offset1,out float2 offset2,out float weight)
    {
        float2 skew=mul(float2x2(1.0,0.0,-0.57735027,1.15470054),uv*scale);
        float2 cell=floor(skew),f=frac(skew);
        float z=1.0-f.x-f.y;
        float2 a,b,c; float wa,wb,wc;
        if(z>0.0) {
            a=cell; wa=z; b=cell+float2(0,1); wb=f.y; c=cell+float2(1,0); wc=f.x;
        } else {
            a=cell+1.0; wa=-z; b=cell+float2(1,0); wb=1.0-f.y; c=cell+float2(0,1); wc=1.0-f.x;
        }
        Swap(a,wa,b,wb); Swap(a,wa,c,wc); Swap(b,wb,c,wc);
        float fade=lerp(1.0,smoothstep(0.0,0.1,wb-wc),smoothstep(0.0,0.02,wa-wb));
        float w1=wa*wa,w2=wb*wb*fade;
        offset1=Hash(a); offset2=Hash(b); weight=w1/max(w1+w2,1e-8);
    }
    // Baseline CM uses half-resolution dimensions then adds one mip.
    float BaseMip(float2 dx,float2 dy,float2 dimensions,float bias,bool complexHeight)
    {
        float2 size=dimensions*(complexHeight?0.5:1.0);
        float2 x=dx*size,y=dy*size;
        float footprint=min(dot(x,x),dot(y,y));
        return floor(max((isfinite(footprint)?max(0.5*log2(max(footprint,1.0)),0.0):0.0)
            +(complexHeight?1.0:0.0)+bias,0.0));
    }
    float ObjectFlatten(float3 n,float3 nx,float3 ny,float3 dx,float3 dy,float3 view)
    {
        float size=length(max(abs(dx),abs(dy)));
        float3 flat=-cross(dx,dy);
        if(!isfinite(size)||size<=0.0||!all(isfinite(flat))||dot(flat,flat)<=1e-12||
            !all(isfinite(n))||!all(isfinite(nx))||!all(isfinite(ny))||!all(isfinite(view))) return 0.0;
        float bend=saturate(saturate(1.0-dot(n,normalize(flat)))+length(max(abs(nx-n),abs(ny-n)))/size);
        float facing=saturate(dot(n,view));
        return saturate(saturate(1.0-2.0*facing)*bend/max(facing,0.0625));
    }
    float HeightBlend(float a,float b,float weight)
    {
        float wa=weight*(1.0+0.3*a),wb=(1.0-weight)*(1.0+0.3*b);
        return lerp(b,a,wa/max(wa+wb,1e-8));
    }
}
#endif
