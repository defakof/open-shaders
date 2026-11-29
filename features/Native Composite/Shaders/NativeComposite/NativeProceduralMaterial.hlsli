#ifndef NATIVE_PROCEDURAL_MATERIAL_HLSLI
#define NATIVE_PROCEDURAL_MATERIAL_HLSLI
struct NativeSnowNoiseSample
{
    float value;
    float3 gradient;
};

uint NativeSnowHash(uint3 cell)
{
    uint h = cell.x*0x8da6b343u ^ cell.y*0xd8163841u ^ cell.z*0xcb1ab31fu;
    h ^= h >> 16u;
    h *= 0x7feb352du;
    h ^= h >> 15u;
    h *= 0x846ca68bu;
    return h ^ (h >> 16u);
}

float NativeSnowLattice(int3 cell)
{
    return float(NativeSnowHash(asuint(cell)) >> 8u) * (1.0/16777216.0);
}

// Quintic interpolated value noise and its analytic gradient in lattice space.
// The derivative is continuous across lattice boundaries.
NativeSnowNoiseSample NativeSnowValueGradient(float3 p)
{
    NativeSnowNoiseSample s = (NativeSnowNoiseSample)0;
    float3 floorP = floor(p);
    int3 i = int3(floorP);
    float3 f = p-floorP;
    float3 u = f*f*f*(f*(f*6.0-15.0)+10.0);
    float3 du = 30.0*f*f*(f-1.0)*(f-1.0);
    float a = NativeSnowLattice(i);
    float b = NativeSnowLattice(i+int3(1,0,0));
    float c = NativeSnowLattice(i+int3(0,1,0));
    float d = NativeSnowLattice(i+int3(1,1,0));
    float e = NativeSnowLattice(i+int3(0,0,1));
    float g = NativeSnowLattice(i+int3(1,0,1));
    float h = NativeSnowLattice(i+int3(0,1,1));
    float j = NativeSnowLattice(i+int3(1,1,1));
    float x00 = lerp(a,b,u.x), x10 = lerp(c,d,u.x);
    float x01 = lerp(e,g,u.x), x11 = lerp(h,j,u.x);
    float y0 = lerp(x00,x10,u.y), y1 = lerp(x01,x11,u.y);
    s.value = lerp(y0,y1,u.z)*2.0-1.0;
    s.gradient = 2.0*du*float3(
        lerp(lerp(b-a,d-c,u.y),lerp(g-e,j-h,u.y),u.z),
        lerp(x10-x00,x11-x01,u.z),y1-y0);
    return s;
}

float NativeSnowOctaveWeight(float footprint,float frequency)
{
    // Fade before the Nyquist limit. No temporal history is required.
    return 1.0-smoothstep(0.25,0.5,footprint*frequency);
}


float3 NativeProceduralNormal(float3 n,float3 gradient,float strength)
{
    float3 bumped=n-strength*(gradient-n*dot(n,gradient));
    float n2=dot(bumped,bumped);
    return all(isfinite(bumped)) && isfinite(n2) && n2>1e-8 ? bumped*rsqrt(n2) : n;
}
float NativeProceduralPrecision(float3 p)
{
    return 1.0-smoothstep(131072.0,262144.0,max(abs(p.x),max(abs(p.y),abs(p.z))));
}
float NativeProceduralFootprint(float3 dx,float3 dy)
{
    return all(isfinite(dx)) && all(isfinite(dy)) &&
        dot(dx,dx)>0.0 && dot(dy,dy)>0.0 ? max(length(dx),length(dy)) : 0.0;
}
#endif
