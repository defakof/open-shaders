#ifndef NATIVE_TERRAIN_DISPLACEMENT_HLSLI
#define NATIVE_TERRAIN_DISPLACEMENT_HLSLI

// Shared immutable material rows supply descriptor, addressing, height channel
// and scale. A missing authored resource is not an authored flat layer.
struct NativeTerrainField
{
    uint index[8], mode[8], channel[8];
    float scale[8];
    bool complete;
};
NativeTerrainField NativeEmptyTerrainField()
{
    NativeTerrainField f=(NativeTerrainField)0;
    f.complete=true;
    [unroll] for(uint i=0u;i<8u;++i) f.index[i]=0xffffffffu;
    return f;
}
void NativeTerrainSetLayer(inout NativeTerrainField f,uint i,MaterialRecord m,uint policy,float curvatureScale)
{
    bool legacy=(m.controls.y&(1u<<9u))!=0u;
    bool explicitHeight=(m.controls.y&(1u<<20u))!=0u;
    bool legacyAlpha=legacy&&!explicitHeight&&(policy&4u)!=0u;
    bool redHeight=explicitHeight&&(legacy?(policy&5u)!=0u:(policy&1u)!=0u);
    if(!legacyAlpha&&!redHeight) return;
    if(!isfinite(m.base.z)) { f.complete=false; return; }
    if(m.base.z<=0.0 || curvatureScale<=0.0) return;
    uint tex=redHeight?m.textures[2].x:m.textures[0].x;
    if(tex>=NativeTextureIndexLimit) { f.complete=false; return; }
    f.index[i]=tex; f.mode[i]=m.properties.z; f.channel[i]=legacyAlpha?3u:0u;
    f.scale[i]=m.base.z*curvatureScale;
}
float NativeTerrainHeightTap(uint index,float2 uv,uint mode,float mip,uint channel,float4 variation,float tapWeight)
{
    float a=TexLevel(index,uv+(tapWeight>=0.0?variation.xy:0.0.xx),mode,mip)[channel];
    if(tapWeight<0.0) return a;
    float b=TexLevel(index,uv+variation.zw,mode,mip)[channel];
    float wa=tapWeight*(1.0+0.3*a),wb=(1.0-tapWeight)*(1.0+0.3*b);
    return lerp(b,a,wa/max(wa+wb,1e-8));
}
// Preserve the six engine layers' total share beside borrowed seam layers.
// All eight layers contribute to the same signed field.
float NativeTerrainEvaluate(NativeTerrainField f,float2 uv,float mip,float4 variation,float tapWeight,
    float inputWeights[8],float blendFactor,out float weights[8],out bool valid)
{
    float h[8]; float engineShare=0.0,engineSum=0.0;
    float hMin=1e20,hMax=-1e20;
    valid=f.complete;
    [loop] for(uint i=0u;i<8u;++i) {
        float w=inputWeights[i];
        h[i]=0.0; weights[i]=w;
        if(w>1e-6 && f.index[i]!=0xffffffffu) {
            float value=NativeTerrainHeightTap(f.index[i],uv,f.mode[i],mip,f.channel[i],variation,tapWeight);
            if(!isfinite(value)) valid=false;
            else h[i]=(value-0.5)*f.scale[i];
        }
        if(i<6u) {
            engineShare+=w;
            hMin=min(hMin,h[i]); hMax=max(hMax,h[i]);
        }
    }
    if(blendFactor>0.0 && engineShare>1e-6 && hMax-hMin>1e-3) {
        [unroll] for(uint j=0u;j<6u;++j) {
            weights[j]=lerp(inputWeights[j],smoothstep(0.0,1.0,inputWeights[j]),blendFactor);
            engineSum+=weights[j];
        }
        float sharpen=1.0+2.0*blendFactor;
        float sum=0.0;
        [unroll] for(uint j=0u;j<6u;++j) {
            float w=weights[j]/max(engineSum,1e-6);
            weights[j]=w>0.0?min(100.0,exp2(sharpen*(log2(w)+8.0*h[j]*log2(sharpen)))):0.0;
            sum+=weights[j];
        }
        [unroll] for(uint k=0u;k<6u;++k)
            weights[k]=sum>1e-6?weights[k]*engineShare/sum:inputWeights[k];
    }
    float height=0.0;
    [unroll] for(uint j=0u;j<8u;++j) height+=h[j]*weights[j];
    valid=valid&&isfinite(height);
    return height;
}
float NativeTerrainMaxWeightedScale(NativeTerrainField f,float weights[8])
{
    float scale=0.0;
    [unroll] for(uint i=0u;i<8u;++i) scale=max(scale,f.scale[i]*weights[i]);
    return scale;
}
float NativeTerrainBaseMip(uint index,float2 dx,float2 dy,float bias)
{
    if(index>=NativeTextureIndexLimit) return 0.0;
    uint w,h,l,m;
    Textures[NonUniformResourceIndex(index)].GetDimensions(0u,w,h,l,m);
    float2 x=dx*float2(w,h),y=dy*float2(w,h);
    float footprint=min(dot(x,x),dot(y,y));
    return isfinite(footprint)?floor(max(0.5*log2(max(footprint,1.0))+bias,0.0)):0.0;
}
float2 NativeTerrainMarchWithContact(NativeTerrainField f,float2 uv,float3 viewTS,float distance,float mip,
    float flatten,float curvatureScale,float4 variation,float tapWeight,float inputWeights[8],
    bool legacyOnly,bool blendEnabled,out float weights[8],out bool valid,out float2 contactEvidence)
{
    contactEvidence=float2(0.5,0.0);
    [unroll] for(uint i=0u;i<8u;++i) weights[i]=inputWeights[i];
    valid=f.complete;
    if(!valid) return uv;
    float fade=smoothstep(1024.0*1024.0,2048.0*2048.0,distance*distance);
    float blend=blendEnabled?sqrt(saturate(1.0-fade)):0.0;
    float maxWeighted=NativeTerrainMaxWeightedScale(f,inputWeights);
    float scale=legacyOnly?curvatureScale:maxWeighted;
    float2 result=uv;
    if(maxWeighted>0.01 && scale>1e-4 && fade<1.0 && all(isfinite(viewTS)) && viewTS.z>0.0) {
        uint steps=(uint(clamp(16.0*(1.0-fade),4.0,max(4.0,min(scale*16.0,16.0)))+0.5)+2u)&~3u;
        float2 travel=viewTS.xy/max(viewTS.z*0.7+0.3+flatten,0.001)*(0.1*scale);
        float prev=1.0,prevH=1.0,bound=1.0,h=1.0;
        bool hit=false;
        float temporary[8];
        [loop] for(uint k=1u;k<=steps;++k) {
            bound=1.0-float(k)/float(steps);
            h=NativeTerrainEvaluate(f,uv+travel*(bound-0.5),mip,variation,tapWeight,inputWeights,blend,temporary,valid)/max(scale,1e-4)+0.5;
            if(!valid) return uv;
            if(h>=bound) { hit=true; break; }
            prev=bound; prevH=h;
        }
        if(hit) {
            float start=prev;
            [loop] for(uint k=1u;k<=steps;++k) {
                bound=start-float(k)/float(steps*steps);
                h=NativeTerrainEvaluate(f,uv+travel*(bound-0.5),mip,variation,tapWeight,inputWeights,blend,temporary,valid)/max(scale,1e-4)+0.5;
                if(!valid) return uv;
                if(h>=bound) break;
                prev=bound; prevH=h;
            }
            float d0=prev-prevH,d1=bound-h;
            float contact=abs(d0-d1)>1e-6?lerp(prev,bound,saturate(d0/(d0-d1))):bound;
            result=lerp(uv+travel*(saturate(contact)-0.5),uv,fade*fade);
            // Contact uses the same normalized bound as the resolved march.
            // Fade its influence with the displacement, not shadow admission.
            if(isfinite(contact) && all(isfinite(result)))
                contactEvidence=float2(saturate(contact),(1.0-fade*fade)*smoothstep(0.0,0.01,maxWeighted));
        }
    }
    if(blend>0.0 && maxWeighted>0.0) NativeTerrainEvaluate(f,result,mip,variation,tapWeight,inputWeights,blend,weights,valid);
    if(!valid || !all(isfinite(result))) {
        contactEvidence=float2(0.5,0.0);
        return uv;
    }
    return result;
}
// Keep existing callers source-compatible; only the material consumer needs contact.
float2 NativeTerrainMarch(NativeTerrainField f,float2 uv,float3 viewTS,float distance,float mip,
    float flatten,float curvatureScale,float4 variation,float tapWeight,float inputWeights[8],
    bool legacyOnly,bool blendEnabled,out float weights[8],out bool valid)
{
    float2 unusedContact;
    return NativeTerrainMarchWithContact(f,uv,viewTS,distance,mip,flatten,curvatureScale,variation,tapWeight,
        inputWeights,legacyOnly,blendEnabled,weights,valid,unusedContact);
}
#endif
