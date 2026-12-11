#include "rdg_gpu_benchmarks.h"

#include <benchmark/benchmark_api.h>
#include <benchmark/state.h>
#include <benchmark/types.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <ratio>
#include <utility>

#include <radray/gpu/types.h>
#include <radray/logger.h>
#include <radray/types.h>
#include <radray/profiler.h>
#include <radray/runtime/frame_pipeline.h>
#include <radray/runtime/frame_scheduler.h>
#include <radray/runtime/frame_slot.h>
#include <radray/runtime/gpu_device.h>
#include <radray/runtime/gpu_env.h>
#include <radray/runtime/gpu_resource.h>
#include <radray/runtime/rdg.h>
#include <radray/runtime/dynamic_buffer_arena.h>
#include <radray/runtime/staging_buffer_pool.h>

namespace {
using namespace radray;
using namespace radray::gpu;
using Clock = std::chrono::steady_clock;

class WaitPipeline final : public FramePipeline {
public:
    void Extract(FrameSlot&) noexcept override {}
    void Prepare(FrameSlot&) noexcept override {}
    void Record(FrameSlot&) noexcept override {}
    bool Submit(FrameSlot&) noexcept override { return true; }
    void Wait(FrameSlot& slot) noexcept override { slot.GetQueue().Wait(); }
};

struct Sample {
    double PrepareUs, RecordUs, GpuUs;
};

double Microseconds(Clock::time_point begin, Clock::time_point end) {
    return std::chrono::duration<double, std::micro>(end - begin).count();
}

double Percentile(vector<double> values, double fraction) {
    std::sort(values.begin(), values.end());
    return values[static_cast<size_t>(fraction * (values.size() - 1))];
}

// Time only command recording on a real device. No queue submission, resource setup or pool reset is timed.
void RunBarriers(benchmark::State& state, GpuBackend backend, uint32_t warmup, bool& failed) {
    const auto fail = [&](const char* message) {
        state.SkipWithError(message);
        failed = true;
    };
    auto environment = Environment::Create(backend, false, "Ordinary barrier benchmark");
    if (!environment) return fail("environment creation failed");
    auto context = DeviceContext::Create(*environment);
    if (!context) return fail("device creation failed");
    auto& device = context->GetDevice();
    vector<unique_ptr<Buffer>> buffers;
    vector<unique_ptr<Texture>> images;
    vector<ResourceBarrierDescriptor> initialize, read, write;
    for (int64_t i = 0; i < state.range(0); ++i) {
        if (i % 2 == 0) {
            auto buffer = device.CreateBuffer({.Size = 4096, .Usage = BufferUse::CopyDestination | BufferUse::CopySource});
            if (!buffer) return fail("buffer creation failed");
            initialize.emplace_back(MakeBufferBarrier(buffer.Get(), BufferSyncState::Undefined(), BufferSyncState::CopyDest()));
            read.emplace_back(MakeBufferBarrier(buffer.Get(), BufferSyncState::CopyDest(), BufferSyncState::CopySource()));
            write.emplace_back(MakeBufferBarrier(buffer.Get(), BufferSyncState::CopySource(), BufferSyncState::CopyDest()));
            buffers.push_back(buffer.Release());
        } else {
            auto image = device.CreateTexture({.Dim = TextureDimension::Dim2D, .Width = 16, .Height = 16, .DepthOrArraySize = 1, .MipLevels = 1, .SampleCount = 1, .Format = TextureFormat::RGBA8_UNORM, .Usage = TextureUse::CopyDestination | TextureUse::CopySource});
            if (!image) return fail("texture creation failed");
            initialize.emplace_back(MakeTextureBarrier(image.Get(), TextureSyncState::Undefined(), TextureSyncState::CopyDest()));
            read.emplace_back(MakeTextureBarrier(image.Get(), TextureSyncState::CopyDest(), TextureSyncState::CopySource()));
            write.emplace_back(MakeTextureBarrier(image.Get(), TextureSyncState::CopySource(), TextureSyncState::CopyDest()));
            images.push_back(image.Release());
        }
    }
    auto allocator = device.CreateCommandAllocator(&context->GetQueue());
    if (!allocator) return fail("allocator creation failed");
    auto command = device.CreateCommandBuffer(allocator.Get());
    if (!command) return fail("command creation failed");

    constexpr uint32_t cycles = 128;
    const auto record = [&] {
        allocator->Reset();
        command->Begin();
        command->ResourceBarrier(initialize);
        const auto start = Clock::now();
        for (uint32_t i = 0; i < cycles; ++i) {
            command->ResourceBarrier(read);
            command->ResourceBarrier(write);
        }
        const auto end = Clock::now();
        command->End();
        return std::chrono::duration<double>(end - start).count();
    };
    for (uint32_t i = 0; i < warmup; ++i) record();
    double total = 0;
    for (auto _ : state) {
        const double elapsed = record();
        total += elapsed;
        state.SetIterationTime(elapsed);
    }
    if (device.IsDeviceLost()) return fail("device lost");
    const auto calls = state.iterations() * (2 * cycles);
    state.counters["ns_per_batch"] = total * 1e9 / static_cast<double>(calls);
    state.SetItemsProcessed(calls * state.range(0));
}

void RunUpload(benchmark::State& state, GpuBackend backend, uint32_t warmup, const char* rawPath, bool& failed) {
    const auto fail = [&](const char* message) { state.SkipWithError(message); failed = true; };
    auto environment = Environment::Create(backend, false, "RDG upload GPU benchmark");
    if (!environment) return fail("environment creation failed");
    auto context = DeviceContext::Create(*environment);
    if (!context) return fail("device creation failed");
    auto& device = context->GetDevice();
    auto& queue = context->GetQueue();
    auto buffer = GpuBuffer::Create(device, {.Size = 2048, .Usage = BufferUse::CopySource});
    auto texture = GpuTexture::Create(device, {.Width = 32, .Height = 16, .Format = TextureFormat::RGBA8_UNORM});
    auto observed = device.CreateBuffer({.Size = 2048, .Memory = MemoryType::HostReadBack, .Usage = BufferUse::CopyDestination | BufferUse::MapRead});
    auto queries = device.CreateQueryPool({.Count = 2});
    auto timestamps = device.CreateBuffer({.Size = 16, .Memory = MemoryType::HostReadBack, .Usage = BufferUse::CopyDestination | BufferUse::MapRead});
    if (!buffer || !texture || !observed || !queries || !timestamps) return fail("resource creation failed");
    const auto calibration = queries->GetTimestampCalibration(&queue);
    if (calibration.TickPeriodNs <= 0) return fail("timestamps unavailable");
    RDGTransientResourcePool pool{device};
    StagingBufferPool staging{device};
    DynamicBufferArena uploads{device};
    auto scheduler = FrameScheduler::Create(*context, make_unique<WaitPipeline>(), 1).Unwrap();
    vector<Sample> samples;
    samples.reserve(static_cast<size_t>(state.max_iterations));
    const array<byte, 4> pixel{byte{19}, byte{29}, byte{37}, byte{255}};
    const auto execute = [&](Sample& sample) {
        auto& slot = scheduler->BeginFrame();
        pool.BeginFrame();
        staging.BeginFrame();
        uploads.BeginFrame();
        RDGBuilder graph{slot, context->GetRDGConstraints(), {.FullValidation = true}};
        const auto dst = graph.ImportPersistentBorrowed(*buffer);
        const auto image = graph.ImportPersistentBorrowed(*texture);
        const auto out = graph.ImportBuffer(observed.Get(), BufferSyncState::HostRead(), BufferSyncState::HostRead());
        for (uint32_t i = 0; i < 512; ++i) {
            graph.UploadBuffer(dst, i * 4, RDGUploadSource::BorrowedBytes(pixel));
            graph.UploadTexture(image, {.X = i % 32, .Y = i / 32, .Width = 1, .Height = 1}, RDGTextureUploadSource::BorrowedBytes(pixel, 4));
            if (i == 255) {
                struct Copy {
                    RDGBufferHandle Source, Destination;
                };
                graph.AddCopyPass("middle consumer", Copy{dst, out}, +[](const Copy& data, RDGCopyPassContext& ctx) noexcept {
                    const auto source = ctx.ResolveBuffer(data.Source), destination = ctx.ResolveBuffer(data.Destination);
                    ctx.GetCommandBuffer().CopyBufferToBuffer(destination.Buffer.Get(), 0, source.Buffer.Get(), 0, 1024);
                    return true; }).ReadBuffer(dst).WriteBuffer(out).NeverCull();
            }
        }
        graph.MarkOutput(dst);
        graph.MarkOutput(image);
        const auto compiled = graph.Compile();
        if (!compiled) return false;
        const auto prepareBegin = Clock::now();
        const bool prepared = compiled->Prepare(slot, pool, staging, uploads);
        const auto prepareEnd = Clock::now();
        if (!prepared) return false;
        auto command = slot.AcquireCommandBuffer();
        if (!command) return false;
        command->Begin();
        command->ResetQueryPool(queries.Get(), 0, 2);
        const ResourceBarrierDescriptor begin = MakeBufferBarrier(timestamps.Get(), BufferSyncState::HostRead(), BufferSyncState::CopyDest());
        command->ResourceBarrier(std::span{&begin, 1});
        command->WriteTimestamp({queries.Get(), QueryPipelineStage::Bottom, 0});
        command->PushDebugGroup("RDG benchmark frame");
        const auto recordBegin = Clock::now();
        const bool recorded = compiled->Record(*command);
        const auto recordEnd = Clock::now();
        command->PopDebugGroup();
        command->WriteTimestamp({queries.Get(), QueryPipelineStage::Bottom, 1});
        command->ResolveQueryData({queries.Get(), 0, 2, timestamps.Get(), 0});
        const ResourceBarrierDescriptor end = MakeBufferBarrier(timestamps.Get(), BufferSyncState::CopyDest(), BufferSyncState::HostRead());
        command->ResourceBarrier(std::span{&end, 1});
        command->End();
        if (!recorded) return false;
        auto* raw = command.Get();
        queue.Submit({.CmdBuffers = std::span{&raw, 1}});
        compiled->CommitSubmittedStates();
        scheduler->RunFrame();
        queue.Wait();
        auto* mapped = timestamps->GetMappedData().Get();
        if (!mapped) return false;
        if (!timestamps->InvalidateMappedRange({0, 16})) return false;
        array<uint64_t, 2> ticks{};
        std::memcpy(ticks.data(), mapped, 16);
        if (ticks[1] <= ticks[0]) return false;
        sample = {Microseconds(prepareBegin, prepareEnd), Microseconds(recordBegin, recordEnd),
                  static_cast<double>(ticks[1] - ticks[0]) * calibration.TickPeriodNs / 1000.0};
        RADRAY_PROFILE_FRAME();
        return true;
    };
    for (uint32_t i = 0; i < warmup; ++i) {
        Sample sample{};
        if (!execute(sample)) return fail("warmup failed");
    }
    for (auto _ : state) {
        Sample sample{};
        if (!execute(sample)) {
            fail("frame failed");
            break;
        }
        samples.push_back(sample);
        state.SetIterationTime(sample.GpuUs / 1e6);
    }
    scheduler->WaitIdle();
    if (failed || samples.empty()) return;
    vector<double> prepare, record, gpu;
    for (const auto& sample : samples) {
        prepare.push_back(sample.PrepareUs);
        record.push_back(sample.RecordUs);
        gpu.push_back(sample.GpuUs);
    }
    for (const auto& [name, fraction] : array{std::pair{"p50", 0.50}, std::pair{"p95", 0.95}, std::pair{"p99", 0.99}}) {
        state.counters[format("prepare_{}_us", name).c_str()] = Percentile(prepare, fraction);
        state.counters[format("record_{}_us", name).c_str()] = Percentile(record, fraction);
        state.counters[format("gpu_{}_us", name).c_str()] = Percentile(gpu, fraction);
    }
    state.counters["uploads"] = 1024;
    state.counters["upload_bytes"] = 4096;
    state.counters["outer_timestamp_writes"] = 2;
    state.counters["outer_query_resolves"] = 1;
    if (*rawPath) {
        std::ofstream output{rawPath};
        output << "prepare_us,record_us,gpu_us\n";
        for (const auto& sample : samples) output << format("{},{},{}\n", sample.PrepareUs, sample.RecordUs, sample.GpuUs).c_str();
        if (!output) fail("raw sample output failed");
    }
}
}  // namespace

namespace radray {

bool RunRDGGpuBenchmarks(const RDGGpuBenchmarkOptions& options) {
    bool failed = false;
    if (options.BarriersOnly) {
        benchmark::RegisterBenchmark("OrdinaryBarrier", [&](benchmark::State& state) {
            RunBarriers(state, options.Backend, options.Warmup, failed);
        })->Arg(1)
            ->Arg(8)
            ->Arg(16)
            ->Iterations(options.Samples)
            ->UseManualTime()
            ->Unit(benchmark::kMicrosecond);
    } else {
        benchmark::RegisterBenchmark("RDGUploadGpu", [&](benchmark::State& state) {
            RunUpload(state, options.Backend, options.Warmup, options.RawPath, failed);
        })->Iterations(options.Samples)
            ->UseManualTime()
            ->Unit(benchmark::kMicrosecond);
    }
    benchmark::RunSpecifiedBenchmarks();
    benchmark::Shutdown();
    return !failed;
}

}  // namespace radray
