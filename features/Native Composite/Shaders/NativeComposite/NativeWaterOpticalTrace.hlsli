#ifndef NATIVE_WATER_OPTICAL_TRACE_HLSLI
#define NATIVE_WATER_OPTICAL_TRACE_HLSLI

// Include after the native secondary material implementation. The static
// and posed character TLAS retain their existing material-aware shading.
struct NativeWaterSecondaryContext
{
    uint instanceCount,characterEnabled,lightCount,foliage;
    uint materialControls,projectionRows,characterVertices,characterTriangles;
    uint characterParts,characterMovers,frame,quality;
    float4 sunDirection,sunRadiance;
};

bool TraceWaterOpaqueRadiance(RayDesc ray,uint2 receiver,uint lobe,
    NativeWaterSecondaryContext context,out float3 radiance,out float hitDistance)
{
    radiance=0;hitDistance=ray.TMax;
    if(!all(isfinite(ray.Origin))||!all(isfinite(ray.Direction))||dot(ray.Direction,ray.Direction)<1e-8)return false;
    RayQuery<RAY_FLAG_NONE> query;
    bool staticHit=false;
    float unknown=ray.TMax;
    if(context.instanceCount!=0u){
        query.TraceRayInline(Scene,RAY_FLAG_NONE,0xff,ray);
        while(query.Proceed()){
            if(query.CandidateType()==CANDIDATE_NON_OPAQUE_TRIANGLE){
                const uint alpha=NativeClassifyAlpha(query.CandidateInstanceID(),query.CandidatePrimitiveIndex(),
                    query.CandidateTriangleBarycentrics(),context.instanceCount);
                if(alpha==NativeAlphaAccepted)query.CommitNonOpaqueTriangleHit();
                else if(alpha==NativeAlphaUnknown)unknown=min(unknown,query.CandidateTriangleRayT());
            }
        }
        staticHit=query.CommittedStatus()==COMMITTED_TRIANGLE_HIT;
        if(staticHit)hitDistance=query.CommittedRayT();
    }
    if(context.characterEnabled!=0u&&hitDistance>ray.TMin){
        ray.TMax=hitDistance;
        RayQuery<RAY_FLAG_FORCE_OPAQUE> character;
        character.TraceRayInline(CharacterScene,RAY_FLAG_NONE,0xff,ray);
        while(character.Proceed()){}
        if(character.CommittedStatus()==COMMITTED_TRIANGLE_HIT){
            hitDistance=character.CommittedRayT();
            if(unknown<hitDistance)return false;
            return ShadeNativeCharacterSecondary(character.CommittedInstanceID(),character.CommittedPrimitiveIndex(),
                character.CommittedTriangleBarycentrics(),character.CommittedTriangleFrontFace(),
                (float3x3)character.CommittedWorldToObject3x4(),(float3x3)character.CommittedObjectToWorld3x4(),
                ray.Origin+ray.Direction*hitDistance,ray.Direction,hitDistance,0.0,receiver,lobe,context.frame,context.quality,
                context.instanceCount,context.characterEnabled,context.lightCount,context.sunDirection,context.sunRadiance,
                context.foliage,context.materialControls,context.characterVertices,context.characterTriangles,context.characterParts,
                context.characterMovers,radiance)&&all(isfinite(radiance));
        }
    }
    if(!staticHit||unknown<hitDistance)return false;
    return ShadeNativeSecondary(query.CommittedInstanceID(),query.CommittedPrimitiveIndex(),query.CommittedTriangleBarycentrics(),
        (float3x3)query.CommittedWorldToObject3x4(),(float3x3)query.CommittedObjectToWorld3x4(),query.CommittedTriangleFrontFace(),
        ray.Origin+ray.Direction*hitDistance,ray.Direction,hitDistance,0.0,receiver,lobe,context.frame,context.quality,
        context.instanceCount,context.characterEnabled,context.lightCount,context.sunDirection,context.sunRadiance,
        context.foliage,context.materialControls,context.projectionRows,radiance)&&all(isfinite(radiance));
}

RayDesc WaterOpticalRay(float3 position,float3 normal,float3 direction)
{
    RayDesc ray;
    ray.Origin=position+normal*0.5;
    ray.Direction=direction;
    ray.TMin=0.5;
    ray.TMax=3.402823e38;
    return ray;
}

#endif
