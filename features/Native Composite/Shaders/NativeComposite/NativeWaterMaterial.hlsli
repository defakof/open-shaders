#ifndef NATIVE_WATER_MATERIAL_HLSLI
#define NATIVE_WATER_MATERIAL_HLSLI
// NativePBR flat water appearance shared by reflection and composition.
static const float NativeWaterIOR=1.333;
static const float NativeWaterF0=((NativeWaterIOR-1.0)/(NativeWaterIOR+1.0))*
                                 ((NativeWaterIOR-1.0)/(NativeWaterIOR+1.0));
static const float NativeWaterSpecularPower=256.0;
static const float NativeWaterHalfTransmissionDistance=512.0;
float3 NativeWaterNormal(bool underwater)
{
    return float3(0.0,0.0,underwater?-1.0:1.0);
}
float NativeWaterFresnel(float3 n,float3 v)
{
    return NativeWaterF0+(1.0-NativeWaterF0)*pow(1.0-saturate(dot(n,v)),5.0);
}
float3 NativeWaterTransmission(float3 bottom,float opticalPath)
{
    return max(bottom,0.0)*exp2(-clamp(opticalPath/NativeWaterHalfTransmissionDistance,0.0,32.0));
}
#endif
