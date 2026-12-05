#pragma once
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>

namespace DX12Native::WaterGeometry
{
    inline constexpr uint8_t kInstanceMask=0x80;
    inline constexpr double kCellSize=4096.0;
    struct CellWindow { int32_t minX,minY,maxX,maxY; bool operator==(const CellWindow&) const = default; };
    inline std::optional<CellWindow> Window(int64_t x,int64_t y,uint32_t size)
    {
        if(!size) return {};
        const double loX=std::floor((double(x)-1.0)*size/kCellSize);
        const double loY=std::floor((double(y)-1.0)*size/kCellSize);
        const double hiX=std::ceil((double(x)+2.0)*size/kCellSize)-1;
        const double hiY=std::ceil((double(y)+2.0)*size/kCellSize)-1;
        if(loX<INT32_MIN || loY<INT32_MIN || hiX>INT32_MAX || hiY>INT32_MAX ||
            loX>hiX || loY>hiY) return {};
        return CellWindow{int32_t(loX),int32_t(loY),int32_t(hiX),int32_t(hiY)};
    }
    inline std::optional<std::array<float,12>> PlaneTransform(int32_t x,int32_t y,uint32_t size,float height)
    {
        if(!size || !std::isfinite(height) || std::abs(height)>=50000.0f) return {};
        const float extent=float(double(size)*kCellSize);
        const float px=float(double(x)*kCellSize), py=float(double(y)*kCellSize);
        return std::array<float,12>{extent,0,0,px,0,extent,0,py,0,0,1,height};
    }
    constexpr bool IsWaterInstance(uint8_t mask) { return mask==kInstanceMask; }
}
