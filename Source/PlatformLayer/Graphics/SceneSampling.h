#pragma once
#include <cstdint>

namespace flare::rhi
{
inline constexpr std::uint32_t MaximumSceneTextureDimension=16384;

// 4× 是每轴 2 倍的几何采样；超出纹理尺寸上限时保留完整输出尺寸。
constexpr std::uint32_t SceneRasterScale(bool supersample4x,std::uint32_t width,std::uint32_t height)
{
    return supersample4x&&width<=MaximumSceneTextureDimension/2&&height<=MaximumSceneTextureDimension/2?2u:1u;
}

struct SceneRasterDimensions
{
    std::uint32_t width=1;
    std::uint32_t height=1;
    bool coverageActive=false;
    bool taauActive=false;
};

constexpr SceneRasterDimensions ComputeSceneRasterDimensions(
    bool supersample4x,bool taau,float renderScale,std::uint32_t width,std::uint32_t height) noexcept
{
    const std::uint32_t outW=width>0?width:1u;
    const std::uint32_t outH=height>0?height:1u;
    if(taau&&outW<=MaximumSceneTextureDimension&&outH<=MaximumSceneTextureDimension)
    {
        const float s=renderScale<0.5f?0.5f:(renderScale>1.0f?1.0f:renderScale);
        const auto rw=static_cast<std::uint32_t>(static_cast<float>(outW)*s+0.5f);
        const auto rh=static_cast<std::uint32_t>(static_cast<float>(outH)*s+0.5f);
        return {rw>0?rw:1u,rh>0?rh:1u,true,true};
    }
    const std::uint32_t scale=SceneRasterScale(supersample4x,outW,outH);
    return {outW*scale,outH*scale,scale>1u,false};
}
}
