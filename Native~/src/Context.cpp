#include "Context.h"

namespace
{
    // A pipeline build that failed in the background stores its exception, and xessDestroyContext rethrows it from a
    // destructor, which ends the process in std::terminate. Init waits for the build and returns its failure as a
    // result instead, so a context is only destroyed once init has succeeded.
    bool SafeToDestroy(Context& context, Backend& backend)
    {
        InitRequest init;
        {
            std::lock_guard lock(context.mutex);
            if (context.status.stage == Stage::Initialized || !backend.HasPipelineBuild())
                return true;

            init = context.init;
        }

        xess_result_t result = backend.Init(context.handle, init);
        if (result == XESS_RESULT_SUCCESS)
            return true;

        PluginLog(LogWarning, "leaking a context that cannot be initialized, because destroying it could end the "
            "process: init returned " + std::to_string(result));
        return false;
    }
}

void FailContext(Context& context, int32_t Status::*field, int32_t result)
{
    std::lock_guard lock(context.mutex);
    context.status.*field = result;
    context.status.stage = Stage::Failed;
}

void CreateContext(Context& context, Backend& backend, xess_logging_level_t logLevel, xess_app_log_callback_t log)
{
    xess_result_t result = backend.Create(&context.handle);
    if (result != XESS_RESULT_SUCCESS)
    {
        context.handle = nullptr;
        FailContext(context, &Status::createResult, result);
        return;
    }

    const XessLibrary* xess = backend.xess;
    xess->SetLoggingCallback(context.handle, logLevel, log);
    xess_result_t driver = xess->IsOptimalDriver(context.handle);
    xess_version_t xefx{};
    xess->GetIntelXeFXVersion(context.handle, &xefx);

    uint32_t flags;
    {
        std::lock_guard lock(context.mutex);
        flags = context.init.flags;
    }
    xess_result_t build = backend.BuildPipelines(context.handle, flags);

    std::lock_guard lock(context.mutex);
    context.status.createResult = result;
    context.status.driverResult = driver;
    context.status.buildResult = build;
    if (!backend.HasPipelineBuild())
        context.status.pipelineResult = XESS_RESULT_SUCCESS;
    context.status.xefxMajor = xefx.major;
    context.status.xefxMinor = xefx.minor;
    context.status.xefxPatch = xefx.patch;
    context.status.stage = Stage::Created;
    if (build < XESS_RESULT_SUCCESS)
        context.status.stage = Stage::Failed;
}

void InitContext(Context& context, Backend& backend)
{
    InitRequest init;
    {
        std::lock_guard lock(context.mutex);
        init = context.init;
    }

    xess_result_t result = backend.Init(context.handle, init);
    if (result != XESS_RESULT_SUCCESS)
    {
        FailContext(context, &Status::initResult, result);
        return;
    }

    const XessLibrary* xess = backend.xess;
    xess->SetVelocityScale(context.handle, init.velocityScaleX, init.velocityScaleY);
    context.profilingEnabled = (init.flags & XESS_DEBUG_ENABLE_PROFILING) != 0;
    int32_t profiling = NotRun;
    if (context.profilingEnabled)
    {
        xess_profiling_data_t* data = nullptr;
        profiling = xess->GetProfilingData(context.handle, &data);
        context.profilingEnabled = profiling == XESS_RESULT_SUCCESS;
    }

    std::lock_guard lock(context.mutex);
    context.status.initResult = result;
    context.status.profilingResult = profiling;
    context.status.stage = Stage::Initialized;
}

void PollContext(Context& context, Backend& backend)
{
    const XessLibrary* xess = backend.xess;

    // After init the SDK answers the pipeline query with a wrong call order error, so the last answer stands.
    bool building;
    {
        std::lock_guard lock(context.mutex);
        building = context.status.stage == Stage::Created && backend.HasPipelineBuild();
    }
    int32_t pipeline = NotRun;
    if (building)
        pipeline = xess->GetPipelineBuildStatus(context.handle);

    // Draining the profiling data every poll keeps the SDK's buffers from growing. Only the newest frame is kept.
    std::vector<ProfilingRecord> records;
    bool haveRecords = false;
    if (context.profilingEnabled)
    {
        xess_profiling_data_t* data = nullptr;
        if (xess->GetProfilingData(context.handle, &data) == XESS_RESULT_SUCCESS && data != nullptr
            && data->frame_count > 0)
        {
            const xess_profiled_frame_data_t& frame = data->frames[data->frame_count - 1];
            for (uint64_t i = 0; i < frame.gpu_duration_record_count; i++)
                records.push_back({frame.gpu_duration_names[i], frame.gpu_duration_values[i]});
            haveRecords = true;
        }
    }

    std::lock_guard lock(context.mutex);
    if (building)
        context.status.pipelineResult = pipeline;
    if (haveRecords)
        context.profiling = std::move(records);
}

void DumpContext(Context& context, Backend& backend)
{
    xess_dump_parameters_t dump;
    std::string path;
    {
        std::lock_guard lock(context.mutex);
        dump = context.dump;
        path = context.dumpPath;
    }
    dump.path = path.c_str();

    xess_result_t result = backend.xess->StartDump(context.handle, &dump);
    std::lock_guard lock(context.mutex);
    context.status.dumpResult = result;
}

void ExecuteContext(Context& context, Backend& backend)
{
    ExecuteRequest request;
    {
        std::lock_guard lock(context.mutex);
        if (context.executes.empty() || context.status.stage != Stage::Initialized)
            return;

        request = context.executes.front();
        context.executes.pop_front();
    }

    xess_result_t result = backend.Execute(context.handle, request);
    std::lock_guard lock(context.mutex);
    context.status.executeResult = result;
    context.status.executeCount++;
}

void DestroyContext(Context* context, Backend* backend)
{
    if (context->handle != nullptr && SafeToDestroy(*context, *backend))
    {
        backend->ForgetTextures();
        backend->xess->DestroyContext(context->handle);
    }

    delete context;
}
