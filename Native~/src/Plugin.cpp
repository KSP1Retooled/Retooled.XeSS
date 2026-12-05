#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>

#include "Context.h"

#include "IUnityGraphics.h"
#include "IUnityInterface.h"
#include "IUnityLog.h"

namespace
{
    // Execute requests that pile up past this, because their events never ran, are dropped oldest first.
    constexpr size_t MaxQueuedExecutes = 4;

    enum Event
    {
        CreateEvent = 0,
        InitEvent = 1,
        PollEvent = 2,
        DumpEvent = 3,
        DestroyEvent = 4,
        ExecuteEvent = 5,
    };

    IUnityInterfaces* interfaces;
    IUnityGraphics* graphics;
    IUnityLog* unityLog;
    UnityGfxRenderer renderer = kUnityGfxRendererNull;
    xess_logging_level_t logLevel = XESS_LOGGING_LEVEL_WARNING;

    // Created with the first context, so that the SDK runtime is only loaded once a game asks for XeSS.
    std::unique_ptr<Backend> backend;
    bool backendTried;

    void Log(UnityLogType type, const std::string& message)
    {
        if (unityLog != nullptr)
            unityLog->Log(type, ("[XeSS] " + message).c_str(), "", 0);
    }
}

void PluginLog(int type, const std::string& message)
{
    Log(static_cast<UnityLogType>(type), message);
}

namespace
{

    // XeSS may call this from its own threads. Unity's log accepts messages from any thread.
    void OnXessLog(const char* message, xess_logging_level_t level)
    {
        UnityLogType type = level >= XESS_LOGGING_LEVEL_ERROR ? kUnityLogTypeError
            : level == XESS_LOGGING_LEVEL_WARNING ? kUnityLogTypeWarning
            : kUnityLogTypeLog;
        Log(type, message);
    }

    Backend* GetBackend()
    {
        if (backendTried)
            return backend.get();

        backendTried = true;
        if (renderer == kUnityGfxRendererD3D12)
            backend = CreateD3D12Backend(interfaces);
        else if (renderer == kUnityGfxRendererVulkan)
            backend = CreateVulkanBackend(interfaces);
        else if (renderer == kUnityGfxRendererD3D11)
            backend = CreateD3D11Backend(interfaces);
        if (backend != nullptr)
            backend->ConfigureExecuteEvent(ExecuteEvent);
        return backend.get();
    }

    void UNITY_INTERFACE_API OnGraphicsDeviceEvent(UnityGfxDeviceEventType type)
    {
        if (type == kUnityGfxDeviceEventInitialize)
        {
            renderer = graphics->GetRenderer();
        }
        else if (type == kUnityGfxDeviceEventShutdown)
        {
            renderer = kUnityGfxRendererNull;
            backend.reset();
            backendTried = false;
        }
    }

    void Create(Context& context)
    {
        Backend* api = GetBackend();
        if (api != nullptr)
        {
            CreateContext(context, *api, logLevel, OnXessLog);
            return;
        }

        bool unsupported = renderer != kUnityGfxRendererD3D12 && renderer != kUnityGfxRendererVulkan
            && renderer != kUnityGfxRendererD3D11;
        if (unsupported)
        {
            FailContext(context, &Status::createResult, XESS_RESULT_ERROR_UNSUPPORTED);
            return;
        }

        Log(kUnityLogTypeError, "cannot load the XeSS runtime or set up its device");
        FailContext(context, &Status::createResult, XESS_RESULT_ERROR_CANT_LOAD_LIBRARY);
    }

    void UNITY_INTERFACE_API OnRenderEvent(int event, void* data)
    {
        auto* context = static_cast<Context*>(data);
        if (event == DestroyEvent)
        {
            DestroyContext(context, backend.get());
            return;
        }
        if (event == CreateEvent)
        {
            Create(*context);
            return;
        }

        // Later requests on a context that failed, or was never created, have nothing to act on.
        if (context->handle == nullptr)
            return;

        switch (event)
        {
        case InitEvent:
            InitContext(*context, *backend);
            break;
        case PollEvent:
            PollContext(*context, *backend);
            break;
        case DumpEvent:
            DumpContext(*context, *backend);
            break;
        case ExecuteEvent:
            ExecuteContext(*context, *backend);
            break;
        default:
            break;
        }
    }
}

extern "C"
{
    UNITY_INTERFACE_EXPORT void UNITY_INTERFACE_API UnityPluginLoad(IUnityInterfaces* unityInterfaces)
    {
        interfaces = unityInterfaces;
        graphics = UNITY_GET_INTERFACE(interfaces, IUnityGraphics);
        unityLog = UNITY_GET_INTERFACE(interfaces, IUnityLog);
        graphics->RegisterDeviceEventCallback(OnGraphicsDeviceEvent);
        InterceptVulkanInitialization(interfaces);

        // A plugin loaded after the device was created misses the initialize event.
        OnGraphicsDeviceEvent(kUnityGfxDeviceEventInitialize);
    }

    UNITY_INTERFACE_EXPORT void UNITY_INTERFACE_API UnityPluginUnload()
    {
        graphics->UnregisterDeviceEventCallback(OnGraphicsDeviceEvent);
    }

    UNITY_INTERFACE_EXPORT int RetooledXeSS_GetRenderer()
    {
        return renderer;
    }

    UNITY_INTERFACE_EXPORT int RetooledXeSS_GetSdkVersion(int* major, int* minor, int* patch)
    {
        const XessLibrary* xess = LoadXessLibrary();
        if (xess == nullptr)
            return XESS_RESULT_ERROR_CANT_LOAD_LIBRARY;

        xess_version_t version{};
        xess_result_t result = xess->GetVersion(&version);
        *major = version.major;
        *minor = version.minor;
        *patch = version.patch;
        return result;
    }

    // Applies to contexts created afterwards.
    UNITY_INTERFACE_EXPORT void RetooledXeSS_SetLogLevel(int level)
    {
        logLevel = static_cast<xess_logging_level_t>(level);
    }

    UNITY_INTERFACE_EXPORT UnityRenderingEventAndData RetooledXeSS_GetEventFunction()
    {
        return OnRenderEvent;
    }

    // The context is freed by its destroy event on the render thread.
    UNITY_INTERFACE_EXPORT Context* RetooledXeSS_NewContext()
    {
        return new Context();
    }

    UNITY_INTERFACE_EXPORT void RetooledXeSS_SetInitParams(
        Context* context, uint32_t width, uint32_t height, int quality, uint32_t flags, float velocityScaleX,
        float velocityScaleY)
    {
        std::lock_guard lock(context->mutex);
        context->init = {width, height, quality, flags, velocityScaleX, velocityScaleY};
    }

    // Each execute event takes the oldest queued request, so queue exactly one per event that will run.
    UNITY_INTERFACE_EXPORT void RetooledXeSS_QueueExecute(Context* context, const ExecuteRequest* request)
    {
        std::lock_guard lock(context->mutex);
        context->executes.push_back(*request);
        while (context->executes.size() > MaxQueuedExecutes)
            context->executes.pop_front();
    }

    UNITY_INTERFACE_EXPORT void RetooledXeSS_SetDumpParams(
        Context* context, const char* path, uint32_t firstFrame, uint32_t frameCount, uint32_t elements)
    {
        std::lock_guard lock(context->mutex);
        context->dumpPath = path;
        context->dump = {};
        context->dump.frame_idx = firstFrame;
        context->dump.frame_count = frameCount;
        context->dump.dump_elements_mask = elements;
    }

    UNITY_INTERFACE_EXPORT void RetooledXeSS_GetStatus(Context* context, Status* status)
    {
        std::lock_guard lock(context->mutex);
        *status = context->status;
    }

    // Returns the number of records from the newest profiled frame. The name is truncated to fit the buffer.
    UNITY_INTERFACE_EXPORT int RetooledXeSS_GetProfilingRecord(
        Context* context, int index, char* name, int nameCapacity, double* seconds)
    {
        std::lock_guard lock(context->mutex);
        int count = static_cast<int>(context->profiling.size());
        if (index < 0 || index >= count || nameCapacity <= 0)
            return count;

        const ProfilingRecord& record = context->profiling[index];
        size_t length = std::min(record.name.size(), static_cast<size_t>(nameCapacity - 1));
        std::memcpy(name, record.name.data(), length);
        name[length] = '\0';
        *seconds = record.seconds;
        return count;
    }
}
