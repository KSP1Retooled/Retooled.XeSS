#pragma once

#include <climits>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include "Backend.h"

// A result that has not been produced yet. It is outside the range of xess_result_t.
constexpr int32_t NotRun = INT32_MAX;

enum class Stage : int32_t
{
    Pending = 0,
    Created = 1,
    Initialized = 2,
    Failed = -1,
};

// Shared with C# as XessNative.Status, field for field.
struct Status
{
    Stage stage = Stage::Pending;
    int32_t createResult = NotRun;
    int32_t buildResult = NotRun;
    int32_t pipelineResult = NotRun;
    int32_t initResult = NotRun;
    int32_t driverResult = NotRun;
    int32_t profilingResult = NotRun;
    int32_t dumpResult = NotRun;
    int32_t executeResult = NotRun;
    int32_t executeCount = 0;
    int32_t xefxMajor = 0;
    int32_t xefxMinor = 0;
    int32_t xefxPatch = 0;
};

struct ProfilingRecord
{
    std::string name;
    double seconds;
};

// The main thread sets the requests and reads the status under the mutex. Only the render thread uses the handle.
struct Context
{
    std::mutex mutex;
    Status status;
    InitRequest init{};
    std::deque<ExecuteRequest> executes;
    std::string dumpPath;
    xess_dump_parameters_t dump{};
    std::vector<ProfilingRecord> profiling;

    xess_context_handle_t handle = nullptr;
    bool profilingEnabled = false;
};

// Each runs on the render thread.
void FailContext(Context& context, int32_t Status::*field, int32_t result);
void CreateContext(Context& context, Backend& backend, xess_logging_level_t logLevel, xess_app_log_callback_t log);
void InitContext(Context& context, Backend& backend);
void PollContext(Context& context, Backend& backend);
void DumpContext(Context& context, Backend& backend);
void ExecuteContext(Context& context, Backend& backend);

// Frees the context. backend may be null if the context has no handle.
void DestroyContext(Context* context, Backend* backend);
