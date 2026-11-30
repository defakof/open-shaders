#pragma once
#include "Features/DX12/DX12NativeEnvironment.h"
#include "Features/DX12/DX12NativeWorldFrame.h"
#include <array>
#include <memory>

namespace DX12Native { struct FullNativeFinalColorFrame; struct DirectLightingFrame; }

namespace NativeCubemaps
{
    // Native execution for the engine's existing water reflection image-space pass.
    // FXC only publishes its raster inputs and copies the computed result.
    class WaterSSR
    {
    public:
        // Immutable, same-frame reflection signal (RGB in encoding, alpha source tag).
        // The aliasing shared_ptr leases the underlying slot. Consumers must keep
        // it alive until their GPU work retires and wait on readyFence before
        // transitioning color, using the producer queue to serialize transitions.
        struct ReflectionFrame
        {
            winrt::com_ptr<ID3D12Resource> color;
            winrt::com_ptr<ID3D12Fence> readyFence;
            winrt::com_ptr<ID3D12CommandQueue> queue;
            uint64_t readyValue=0;
            uint32_t engineFrame=0,pluginFrame=0,width=0,height=0;
            DX12Native::EnvironmentEncoding encoding{};
        };
        std::shared_ptr<const ReflectionFrame> GetReflection(uint32_t engineFrame,uint32_t pluginFrame) const;
        ~WaterSSR();
        void Poll();
        void Draw(const GraphicsBackend&, const DX12Native::NativeWorldFrame&, std::shared_ptr<const DX12Native::EnvironmentFrame>,
            std::shared_ptr<const DX12Native::DirectLightingFrame>, std::shared_ptr<const DX12Native::FullNativeFinalColorFrame>, DX12Native::EnvironmentEncoding,
            bool skyVisible, uint32_t quality, float emitterRadius, ID3D11PixelShader* expected);
        void End();
        void ResetHistory() { latest.reset(); }
        json Diagnostics() const;
    private:
        struct Slot;
        void Initialize(const GraphicsBackend&);
        GraphicsBackend owner;
        DX12Native::VideoMemoryBudget budget;
        SharedFence inputFence, outputFence, consumedFence;
        winrt::com_ptr<ID3D12RootSignature> root;
        winrt::com_ptr<ID3D12PipelineState> pipeline;
        winrt::com_ptr<ID3D11ComputeShader> capture;
        winrt::com_ptr<ID3D11PixelShader> returnShader;
        winrt::com_ptr<ID3D11Buffer> captureCB;
        std::array<std::shared_ptr<Slot>,3> slots;
        std::shared_ptr<Slot> active,latest;
        winrt::com_ptr<ID3D11PixelShader> previousShader;
        winrt::com_ptr<ID3D11ShaderResourceView> previousView;
        uint64_t submissions=0, rejected=0, historySubmissions=0;
        uint64_t missingMaterial=0,missingStatic=0,missingCharacters=0,missingDirect=0,missingEnvironment=0,unavailableSources=0;
        std::string failure;
    };
}
