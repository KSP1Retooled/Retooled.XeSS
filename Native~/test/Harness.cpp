// Runs the plugin's context code through Context.h on a Direct3D 12 device that this program creates, without Unity.
//
//     XessHarness <case> [init flags]
//
// The cases:
//
//     normal          create, wait for the pipelines, init and destroy
//     early           create and destroy at once, while the pipelines are still building
//     early-direct    as early, but call xessDestroyContext directly, to compare how long the destroy blocks
//     removed         create, remove the device while the pipelines build, and destroy
//     removed-build   remove the device before the pipelines start building, and destroy
//     removed-direct  as removed, but call xessDestroyContext directly as the plugin did before it initialized first
//
// The exit code is zero when the case behaved as expected. removed-direct is expected to end the process if the build
// failed, so it is not part of build.ps1 -Test. libxess.dll must be next to the executable.

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include "Context.h"

using Microsoft::WRL::ComPtr;

namespace
{
    constexpr uint32_t Width = 1920;
    constexpr uint32_t Height = 1080;

    int leaks = 0;

    // Flags the driver has not built pipelines for yet show how long a build takes without its shader cache.
    uint32_t initFlags = XESS_INIT_FLAG_LDR_INPUT_COLOR;

    void OnXessLog(const char* message, xess_logging_level_t level)
    {
        std::printf("[xess %d] %s\n", static_cast<int>(level), message);
    }

    // The plugin's backend for Direct3D 12, on a device that is not Unity's.
    class HarnessBackend final : public Backend
    {
    public:
        HarnessBackend(const XessLibrary* xess, ComPtr<ID3D12Device5> device) : Backend(xess), device(std::move(device))
        {
        }

        bool removeBeforeBuild = false;

        xess_result_t Create(xess_context_handle_t* handle) override
        {
            return xess->D3D12CreateContext(device.Get(), handle);
        }

        xess_result_t BuildPipelines(xess_context_handle_t handle, uint32_t flags) override
        {
            if (removeBeforeBuild)
                device->RemoveDevice();
            return xess->D3D12BuildPipelines(handle, nullptr, false, flags);
        }

        xess_result_t Init(xess_context_handle_t handle, const InitRequest& request) override
        {
            xess_d3d12_init_params_t init{};
            init.outputResolution = {request.width, request.height};
            init.qualitySetting = static_cast<xess_quality_settings_t>(request.quality);
            init.initFlags = request.flags;
            return xess->D3D12Init(handle, &init);
        }

        xess_result_t Execute(xess_context_handle_t, const ExecuteRequest&) override
        {
            return XESS_RESULT_ERROR_UNSUPPORTED;
        }

        ComPtr<ID3D12Device5> device;
    };

    double Milliseconds(std::chrono::steady_clock::time_point start)
    {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    }

    Context* NewContext(HarnessBackend& backend)
    {
        auto* context = new Context();
        context->init = {Width, Height, XESS_QUALITY_SETTING_BALANCED, initFlags, 1.0f, 1.0f};
        CreateContext(*context, backend, XESS_LOGGING_LEVEL_WARNING, OnXessLog);
        std::printf("create: %d, build: %d\n", context->status.createResult, context->status.buildResult);
        return context;
    }

    int32_t PipelineStatus(Context& context, HarnessBackend& backend)
    {
        PollContext(context, backend);
        return context.status.pipelineResult;
    }

    // Returns how long the destroy took. The plugin logs a warning for each context it leaks.
    double Destroy(Context* context, HarnessBackend& backend)
    {
        auto start = std::chrono::steady_clock::now();
        DestroyContext(context, &backend);
        double elapsed = Milliseconds(start);
        std::printf("destroy: %.1f ms\n", elapsed);
        return elapsed;
    }

    bool Normal(HarnessBackend& backend)
    {
        Context* context = NewContext(backend);
        if (context->status.stage != Stage::Created)
            return false;

        auto start = std::chrono::steady_clock::now();
        while (PipelineStatus(*context, backend) == XESS_RESULT_ERROR_OPERATION_IN_PROGRESS)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        std::printf("pipelines: %d after %.1f ms\n", context->status.pipelineResult, Milliseconds(start));

        InitContext(*context, backend);
        std::printf("init: %d\n", context->status.initResult);
        bool initialized = context->status.stage == Stage::Initialized;
        Destroy(context, backend);
        return initialized && leaks == 0;
    }

    bool Early(HarnessBackend& backend, bool direct)
    {
        Context* context = NewContext(backend);
        std::printf("pipelines: %d\n", PipelineStatus(*context, backend));
        if (!direct)
        {
            Destroy(context, backend);
            return leaks == 0;
        }

        auto start = std::chrono::steady_clock::now();
        xess_result_t result = backend.xess->DestroyContext(context->handle);
        std::printf("xessDestroyContext: %d after %.1f ms\n", result, Milliseconds(start));
        delete context;
        return result == XESS_RESULT_SUCCESS;
    }

    bool Removed(HarnessBackend& backend, bool direct)
    {
        Context* context = NewContext(backend);
        if (!backend.removeBeforeBuild)
            backend.device->RemoveDevice();
        std::printf("device removed: 0x%08lX\n", static_cast<unsigned long>(backend.device->GetDeviceRemovedReason()));
        std::printf("pipelines: %d\n", PipelineStatus(*context, backend));

        if (direct)
        {
            std::printf("calling xessDestroyContext directly\n");
            std::fflush(stdout);
            xess_result_t result = backend.xess->DestroyContext(context->handle);
            std::printf("xessDestroyContext: %d\n", result);
            delete context;
            return true;
        }

        Destroy(context, backend);
        std::printf("leaked: %d\n", leaks);
        return true;
    }
}

void PluginLog(int type, const std::string& message)
{
    if (message.starts_with("leaking"))
        leaks++;
    std::printf("[plugin %d] %s\n", type, message.c_str());
}

int main(int argc, char** argv)
{
    if (argc < 2)
    {
        std::printf("usage: XessHarness normal|early|early-direct|removed|removed-build|removed-direct [init flags]\n");
        return 2;
    }

    std::string name = argv[1];
    if (argc > 2)
        initFlags = static_cast<uint32_t>(std::strtoul(argv[2], nullptr, 0));

    const XessLibrary* xess = LoadXessLibrary();
    if (xess == nullptr)
    {
        std::printf("cannot load libxess.dll\n");
        return 1;
    }

    ComPtr<ID3D12Device5> device;
    if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device))))
    {
        std::printf("cannot create a Direct3D 12 device\n");
        return 1;
    }

    DXGI_ADAPTER_DESC adapter{};
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> dxgiAdapter;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))
        && SUCCEEDED(factory->EnumAdapterByLuid(device->GetAdapterLuid(), IID_PPV_ARGS(&dxgiAdapter))))
        dxgiAdapter->GetDesc(&adapter);
    std::printf("case %s on %ls\n", name.c_str(), adapter.Description);

    HarnessBackend backend(xess, device);
    backend.removeBeforeBuild = name == "removed-build";
    bool passed = false;
    if (name == "normal")
        passed = Normal(backend);
    else if (name == "early" || name == "early-direct")
        passed = Early(backend, name == "early-direct");
    else if (name == "removed" || name == "removed-build")
        passed = Removed(backend, false);
    else if (name == "removed-direct")
        passed = Removed(backend, true);

    if (!passed)
    {
        std::printf("FAILED\n");
        return 1;
    }

    std::printf("PASSED\n");
    return 0;
}
