// Deliberately no include guard: instantiate once per texture access model.
// The includer supplies NATIVE_MESH_MARCH_NAME, NATIVE_MESH_MARCH_ARGUMENTS
// and NATIVE_MESH_MARCH_SAMPLE(uv,mip). Both FXC and DXIL use this exact march.
float2 NATIVE_MESH_MARCH_NAME(float2 coords,float3 viewTS,float scale,float mip,float flattenAmount,
    float heightMultiplier, NATIVE_MESH_MARCH_ARGUMENTS
#ifdef NATIVE_MESH_MARCH_CONTACT
    , out float2 contactEvidence
#endif
    )
{
#ifdef NATIVE_MESH_MARCH_CONTACT
    contactEvidence=float2(0.5,0.0);
#endif
    if(!all(isfinite(coords)) || !isfinite(scale) || scale<=0.0 ||
        !all(isfinite(viewTS)) || dot(viewTS,viewTS)<=1e-12) return coords;
    viewTS=normalize(viewTS);
    float denominator=viewTS.z*0.7+0.3+flattenAmount;
    if(!isfinite(denominator) || abs(denominator)<1e-5) return coords;
    float2 travel=viewTS.xy/denominator*(0.1*scale);
    if(!all(isfinite(travel))) return coords;
    uint steps=(uint(clamp(scale*16.0,4.0,16.0))+2u)&~3u;
    float stepSize=rcp(float(steps));
    float prev=1.0,prevHeight=1.0,bound=1.0,height=1.0;
    bool hit=false;
    [loop] for(uint k=1u;k<=steps;++k) {
        bound=1.0-float(k)*stepSize;
        float2 sampleUV=coords+travel*(bound-0.5);
        height=NATIVE_MESH_MARCH_SAMPLE(sampleUV,mip)*heightMultiplier;
        if(!isfinite(height)) return coords;
        if(height>=bound) { hit=true; break; }
        prev=bound; prevHeight=height;
    }
    if(!hit) return coords;
    float start=prev, fineStep=stepSize/float(steps);
    [loop] for(uint k=1u;k<=steps;++k) {
        bound=start-float(k)*fineStep;
        float2 sampleUV=coords+travel*(bound-0.5);
        height=NATIVE_MESH_MARCH_SAMPLE(sampleUV,mip)*heightMultiplier;
        if(!isfinite(height)) return coords;
        if(height>=bound) break;
        prev=bound; prevHeight=height;
    }
    float d0=prev-prevHeight,d1=bound-height;
    float contact=abs(d0-d1)>1e-6?lerp(prev,bound,saturate(d0/(d0-d1))):bound;
    float2 displaced=coords+travel*(saturate(contact)-0.5);
    #ifdef NATIVE_MESH_MARCH_CONTACT
    if(all(isfinite(displaced)) && isfinite(contact))
        contactEvidence=float2(saturate(contact),smoothstep(0.0,0.01,scale));
    #endif
    return all(isfinite(displaced))?displaced:coords;
}
#undef NATIVE_MESH_MARCH_NAME
#undef NATIVE_MESH_MARCH_ARGUMENTS
#undef NATIVE_MESH_MARCH_SAMPLE
#undef NATIVE_MESH_MARCH_CONTACT
