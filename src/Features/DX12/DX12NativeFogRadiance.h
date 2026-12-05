#pragma once
#include "GraphicsBackend.h"
#include "GraphicsInterop.h"
#include "../../../package/Shaders/Common/Vol2NativeFogRadiance.hlsli"
#include <atomic>
#include <memory>

namespace NativeLLF { struct DirectInputFrame; }
namespace DX12Native {
    struct TopLevel;
    struct CharacterCasterFrame;
    struct FogRadianceGrid {
        uint32_t width = 0, height = 0, depth = 0;
        float4 slices{};
        float phase = 0.0f;
    };
    struct FogRadianceInputs {
        std::shared_ptr<const NativeLLF::DirectInputFrame> inventory;
        std::shared_ptr<const TopLevel> scene;
        std::shared_ptr<const CharacterCasterFrame> characters;
        Matrix clipToWorld, viewProjection, view;
        float4 eye, cameraData;
        uint32_t frame = 0;
        bool reverseZ = false;
    };
    // GPU-completed publications only; DX11 never waits for the fog producer.
    class NativeFogRadiance {
    public:
        ~NativeFogRadiance();
        ID3D11ShaderResourceView* Begin(ID3D11Device* device, ID3D11DeviceContext* context,
            const FogRadianceGrid& grid, const FogRadianceInputs& inputs);
        void End();
        void Reset();
        json GetStatus() const;
    private:
        struct State;
        struct Slot;
        std::atomic<std::shared_ptr<State>> state{};
        std::shared_ptr<State> activeState;
        std::shared_ptr<Slot> active;
    };
}
