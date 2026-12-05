#pragma once
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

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
    struct CellRectangle
    {
        int32_t x,y;
        uint32_t width,height;
        bool operator==(const CellRectangle&) const = default;
    };
    // Rectangles remain disjoint. Subtract an attached cell without expanding
    // the entire coarse tile into individual cells.
    inline void RemoveCell(std::vector<CellRectangle>& rectangles,int32_t x,int32_t y)
    {
        for(size_t i=0;i<rectangles.size();++i) {
            const auto r=rectangles[i];
            const int64_t right=int64_t(r.x)+r.width, top=int64_t(r.y)+r.height;
            if(x<r.x || y<r.y || x>=right || y>=top) continue;
            rectangles.erase(rectangles.begin()+i);
            if(y>r.y) rectangles.push_back({r.x,r.y,r.width,uint32_t(int64_t(y)-r.y)});
            if(int64_t(y)+1<top) rectangles.push_back({r.x,int32_t(int64_t(y)+1),r.width,uint32_t(top-y-1)});
            if(x>r.x) rectangles.push_back({r.x,y,uint32_t(int64_t(x)-r.x),1});
            if(int64_t(x)+1<right) rectangles.push_back({int32_t(int64_t(x)+1),y,uint32_t(right-x-1),1});
            return;
        }
    }
    inline std::optional<std::array<float,12>> PlaneTransform(CellRectangle rect,float height)
    {
        if(!rect.width || !rect.height || !std::isfinite(height) || std::abs(height)>=50000.0f) return {};
        const float sx=float(double(rect.width)*kCellSize),sy=float(double(rect.height)*kCellSize);
        const float px=float(double(rect.x)*kCellSize),py=float(double(rect.y)*kCellSize);
        return std::array<float,12>{sx,0,0,px,0,sy,0,py,0,0,1,height};
    }
    inline std::optional<std::array<float,12>> PlaneTransform(int32_t x,int32_t y,uint32_t size,float height)
    {
        return PlaneTransform({x,y,size,size},height);
    }
    constexpr bool IsWaterInstance(uint8_t mask) { return mask==kInstanceMask; }
}
