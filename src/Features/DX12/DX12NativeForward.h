#pragma once

#include "DX12FullNativeFinalColor.h"
#include "DX12NativeRasterCapture.h"
#include "GraphicsBackend.h"
#include "VideoMemoryBudget.h"
#include "GraphicsInterop.h"
#include "DX12NativeWorldFrame.h"
#include "Features/NativeCubemaps/NativeWaterSSR.h"
#include <array>
#include <memory>
#include <unordered_map>
#include <vector>

namespace DX12Native
{
    // Ordered raster radiance/transmission acquisition. Only ordinary affine
    // draws enter a group; a background-sampling draw is a separate boundary.
    class NativeForward
    {
    public:
        struct Frame
        {
            winrt::com_ptr<ID3D12Resource> color;
            winrt::com_ptr<ID3D12Fence> fence;
            uint64_t ready = 0;
            uint32_t frame = 0, width = 0, height = 0;
            // Color is valid even when individual forward contributions are unavailable.
            bool forwardComplete = false;
            size_t unresolvedBoundaries = 0;
        };
        struct DrawScope
        {
            DrawScope() = default;
            DrawScope(const DrawScope&) = delete;
            DrawScope& operator=(const DrawScope&) = delete;
            ~DrawScope();
            ID3D11DeviceContext* context = nullptr;
            std::array<winrt::com_ptr<ID3D11RenderTargetView>, 8> targets;
            winrt::com_ptr<ID3D11DepthStencilView> depth;
            winrt::com_ptr<ID3D11BlendState> blend;
            winrt::com_ptr<ID3D11Buffer> constants;
            float factors[4]{};
            UINT sampleMask = UINT_MAX, count = 0;
            bool changedBlend = false;
        };

        ~NativeForward();
        void Begin();
        void SealOpaque(std::shared_ptr<const FullNativeFinalColorFrame> opaque);
        void ObserveTargets(UINT count, ID3D11RenderTargetView* const* views);
        void ResetBindings() { mainBound = false; }
        void BeginDraw(DrawScope& scope, ID3D11DeviceContext* context) noexcept;
        uint32_t BeginWaterPass(const RE::BSRenderPass* pass);
        void EndWaterPass(uint32_t previous) { waterMaterial = previous; }
        std::shared_ptr<const Frame> Finish();
        bool Retain(const std::shared_ptr<const Frame>& frame, ID3D12Fence* fence, uint64_t value);
        void Abort();

    private:
        // Content-addressed authored material revisions; index zero is uncovered.
        struct WaterMaterial
        {
            std::array<float,4> shallowFresnel, deepAlpha, reflectionAmount, parameters, fog;
            bool operator==(const WaterMaterial&) const = default;
        };
        static_assert(sizeof(WaterMaterial)==80);
        struct Group
        {
            std::unique_ptr<WrappedResource> radiance, transmission, waterIdentity;
            bool linear = false, water = false;
        };
        enum class BoundaryKind : uint8_t { Water, BackgroundSampling, Unsupported };
        struct Boundary { size_t beforeGroup; BoundaryKind kind; };
        struct Slot
        {
            std::shared_ptr<Frame> frame;
            std::shared_ptr<const FullNativeFinalColorFrame> opaque;
            std::shared_ptr<const RasterFrame> raster;
            std::unique_ptr<WrappedResource> sky;
            std::shared_ptr<const NativeWorldFrame> world;
            std::shared_ptr<const DirectLightingFrame> waterLights;
            std::shared_ptr<const NativeCubemaps::WaterSSR::ReflectionFrame> waterReflection;
            std::shared_ptr<const EnvironmentFrame> waterEnvironment;
            std::shared_ptr<const EnvironmentCube> waterCube;
            winrt::com_ptr<ID3D12Resource> waterPrefix, waterMaterialBuffer;
            size_t waterMaterialCount=0;
            bool hasWater=false;
            std::vector<Group> groups;
            std::vector<Boundary> boundaries;
            size_t usedGroups = 0;
            bool groupOpen = false, sealed = false, failed = false, reverseDepth = false;
            bool linearLighting = false, aces = false, skyWritten = false;
            uint32_t engineFrame = 0, pluginFrame = 0, rasterWidth = 0, rasterHeight = 0;
            SharedFence fence;
            uint64_t lastUse = 0;
            winrt::com_ptr<ID3D12Device> device;
            winrt::com_ptr<ID3D12Resource> output;
            winrt::com_ptr<ID3D12RootSignature> root;
            winrt::com_ptr<ID3D12PipelineState> pipeline;
            winrt::com_ptr<ID3D12DescriptorHeap> descriptors;
            winrt::com_ptr<ID3D12CommandAllocator> allocator;
            winrt::com_ptr<ID3D12GraphicsCommandList> commands;
            std::vector<std::pair<winrt::com_ptr<ID3D12Fence>, uint64_t>> consumers;
        };
        struct BlendVariant
        {
            winrt::com_ptr<ID3D11BlendState> original, modified, waterCapture;
            uint32_t source = 0, destination = 0, enabled = 0;
            bool supported = false;
        };
        struct BlendConstants
        {
            uint32_t source, destination, enabled, pad;
            float factors[4];
        };

        void Initialize();
        std::unique_ptr<WrappedResource> MakeCapture(uint32_t width, uint32_t height, const char* name,
            DXGI_FORMAT format=DXGI_FORMAT_R16G16B16A16_FLOAT);
        Group& OpenGroup(bool linear, bool water=false);
        BlendVariant& GetBlend(ID3D11BlendState* original);
        BlendVariant& GetWaterBlend(ID3D11BlendState* original);
        void BoundaryAt(BoundaryKind kind);
        void SignalCapture(Slot& slot);
        void RecordComposite(Slot& slot);
        std::array<std::shared_ptr<Slot>, 3> slots;
        std::shared_ptr<Slot> active;
        GraphicsBackend backend;
        VideoMemoryBudget budget;
        winrt::com_ptr<ID3D12RootSignature> root;
        winrt::com_ptr<ID3D12PipelineState> pipeline;
        winrt::com_ptr<ID3D11Buffer> blendCB;
        std::unordered_map<ID3D11BlendState*, BlendVariant> blends;
        std::vector<WaterMaterial> waterMaterials{ WaterMaterial{} };
        uint32_t waterMaterial=0;
        ID3D11RenderTargetView* mainView = nullptr;
        bool mainBound = false, loggedFailure = false;
    };
}
