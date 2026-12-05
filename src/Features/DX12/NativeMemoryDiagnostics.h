#pragma once

#include <Windows.h>
#include <Psapi.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <winrt/base.h>
#include <spdlog/spdlog.h>
#include <mutex>
#include <memory>

namespace DX12::MemoryDiagnostics
{
    // Boot-only environment overrides; never mutate saved settings.
    inline bool Flag(const wchar_t* name, bool fallback)
    {
        wchar_t value[2]{};
        const auto count = GetEnvironmentVariableW(name, value, 2);
        return count == 1 && (value[0] == L'0' || value[0] == L'1') ? value[0] == L'1' : fallback;
    }
    inline bool DisableSubstitution()
    {
        static const bool enabled = Flag(L"OS_VOL2_D01", true);
        return enabled;
    }
    inline bool DisableUpscaling()
    {
        static const bool enabled = Flag(L"OS_VOL2_D02", false);
        return enabled;
    }
    inline bool DisableFrameGeneration()
    {
        static const bool enabled = Flag(L"OS_VOL2_D03", false);
        return enabled;
    }
    inline bool Enabled()
    {
        static const bool enabled = Flag(L"OS_VOL2_MEMORY", true);
        return enabled;
    }

    struct Sampler
    {
        std::shared_ptr<spdlog::logger> log;
        std::mutex adapterMutex, sampleMutex;
        winrt::com_ptr<IDXGIAdapter3> adapter;
        PTP_TIMER timer = nullptr;
    };
    inline Sampler& State()
    {
        // Process-lifetime diagnostic state, independent of engine teardown.
        static auto* state = new Sampler;
        return *state;
    }
    inline void SetAdapter(IDXGIAdapter* source)
    {
        if (!Enabled() || !source) return;
        winrt::com_ptr<IDXGIAdapter3> adapter;
        if (FAILED(source->QueryInterface(IID_PPV_ARGS(adapter.put())))) return;
        auto& state = State();
        std::scoped_lock lock(state.adapterMutex);
        state.adapter = std::move(adapter);
    }
    inline void SetDevice(ID3D11Device* device)
    {
        if (!Enabled() || !device) return;
        winrt::com_ptr<IDXGIDevice> dxgi;
        winrt::com_ptr<IDXGIAdapter> adapter;
        if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(dxgi.put()))) &&
            SUCCEEDED(dxgi->GetAdapter(adapter.put()))) SetAdapter(adapter.get());
    }

    inline void CALLBACK Sample(PTP_CALLBACK_INSTANCE, PVOID context, PTP_TIMER) noexcept
    {
        try {
            auto& state = *static_cast<Sampler*>(context);
            std::unique_lock sample(state.sampleMutex, std::try_to_lock);
            if (!sample.owns_lock()) return;
            PROCESS_MEMORY_COUNTERS_EX process{};
            process.cb = sizeof(process);
            PERFORMANCE_INFORMATION system{};
            system.cb = sizeof(system);
            const bool processOk = K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&process), sizeof(process));
            const bool systemOk = K32GetPerformanceInfo(&system, sizeof(system));
            winrt::com_ptr<IDXGIAdapter3> adapter;
            {
                std::scoped_lock lock(state.adapterMutex);
                adapter = state.adapter;
            }
            DXGI_QUERY_VIDEO_MEMORY_INFO local{}, nonlocal{};
            const bool localOk = adapter && SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local));
            const bool nonlocalOk = adapter && SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nonlocal));
            state.log->info("[NativeMemoryAsync] processValid={} systemValid={} privateBytes={} workingSetBytes={} systemCommitBytes={} systemCommitLimitBytes={} localValid={} localUsage={} localBudget={} nonLocalValid={} nonLocalUsage={} nonLocalBudget={}",
                processOk, systemOk, uint64_t(process.PrivateUsage), uint64_t(process.WorkingSetSize),
                uint64_t(system.CommitTotal) * system.PageSize, uint64_t(system.CommitLimit) * system.PageSize,
                localOk, local.CurrentUsage, local.Budget, nonlocalOk, nonlocal.CurrentUsage, nonlocal.Budget);
            state.log->flush();
        } catch (...) {}
    }

    inline void Start()
    {
        if (!Enabled()) return;
        auto& state = State();
        if (state.timer) return;
        state.log = spdlog::default_logger();
        if (!state.log) return;
        // The timer is process-lifetime; pin its callback module against DLL unload.
        HMODULE module = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                reinterpret_cast<LPCWSTR>(&Sample), &module)) {
            state.log->warn("[NativeMemoryAsync] could not pin diagnostic module");
            return;
        }
        state.timer = CreateThreadpoolTimer(&Sample, &state, nullptr);
        if (!state.timer) {
            state.log->warn("[NativeMemoryAsync] timer creation failed");
            return;
        }
        Sample(nullptr, &state, state.timer);
        ULARGE_INTEGER due{};
        due.QuadPart = static_cast<ULONGLONG>(-10000000LL);
        FILETIME when{ due.LowPart, due.HighPart };
        SetThreadpoolTimer(state.timer, &when, 1000, 0);
    }
}
