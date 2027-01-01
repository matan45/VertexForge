#include "HLODWorldBaker.hpp"

#include "print/Log.hpp"
#include "resource/AtomicFileReplace.hpp"

#include <algorithm>
#include <filesystem>
#include <utility>

namespace services
{
    HLODWorldBaker::~HLODWorldBaker()
    {
        // A worker lambda captures `this` through the completed queue, so no job may outlive the
        // baker. Same discipline as MaterialPipelineWarmup::stop().
        if (cancellation)
            cancellation->cancel();
        waitForInFlight();

        // Anything that finished but was never drained left a temp file behind.
        std::lock_guard<std::mutex> lock(completedMutex);
        for (const auto& done : completed)
        {
            if (done.tempPath.empty())
                continue;

            std::error_code ec;
            std::filesystem::remove(done.tempPath, ec);
        }
        completed.clear();
    }

    std::string HLODWorldBaker::tempPathFor(const std::string& outputPath)
    {
        return outputPath + ".tmp";
    }

    size_t HLODWorldBaker::concurrencyLimit() const
    {
        return currentTier == 0 ? kMaxConcurrentTier0 : kMaxConcurrentCoarse;
    }

    bool HLODWorldBaker::begin(BakeRequest newRequest)
    {
        if (running)
            return false;
        if (newRequest.jobs.empty())
            return false;

        request = std::move(newRequest);
        cursor = 0;
        doneCount = 0;
        failedCount = 0;
        totalCount = static_cast<uint32_t>(request.jobs.size());
        currentTier = request.jobs.front().cell.tier;
        cancelled = false;
        running = true;
        cancellation = threading::CancellationToken::create();

        inFlight.clear();
        {
            std::lock_guard<std::mutex> lock(completedMutex);
            completed.clear();
        }

        vfLogInfo("HLOD bake started: {} cells", totalCount);

        submitReadyJobs();
        return true;
    }

    void HLODWorldBaker::cancel()
    {
        if (!running || cancelled)
            return;

        cancelled = true;
        if (cancellation)
            cancellation->cancel();

        // Stop feeding the queue; jobs already dispatched run to completion (enkiTS has no
        // preemption) and their results are discarded in drainCompleted().
        cursor = request.jobs.size();

        vfLogInfo("HLOD bake cancelled after {}/{} cells", doneCount, totalCount);
    }

    void HLODWorldBaker::submitReadyJobs()
    {
        if (cancelled)
            return;

        // Drop handles for jobs that have already finished so inFlight reflects live work only.
        std::erase_if(inFlight, [](const threading::JobHandle& h) { return h.isComplete(); });

        while (cursor < request.jobs.size() && inFlight.size() < concurrencyLimit())
        {
            const CellJob& job = request.jobs[cursor];

            // The jobs list is ordered by tier, so a tier change here also narrows the
            // concurrency limit for everything that follows.
            if (job.cell.tier != currentTier)
            {
                // Let the finer tier drain before widening/narrowing, so peak RAM never mixes a
                // batch of 1-sector cells with a batch of 16-sector ones.
                if (!inFlight.empty())
                    return;
                currentTier = job.cell.tier;
            }

            ++cursor;

            // Everything the worker touches is copied into the lambda. `this` is captured only for
            // the completed queue, which the destructor drains after waiting on every handle.
            auto handle = threading::JobSystem::instance().submitJob(
                [this,
                 cell = job.cell,
                 tierConfig = job.tierConfig,
                 memberFiles = job.memberSectorFiles,
                 outputPath = job.outputPath,
                 projectRoot = request.projectRoot,
                 token = cancellation]()
                {
                    CompletedBake result;
                    result.cell = cell;
                    result.outputPath = outputPath;
                    result.tempPath = tempPathFor(outputPath);

                    if (!memberFiles.empty() && (!token || !token->isCancelled()))
                    {
                        ::world::HLODGenerator generator;
                        result.result = generator.generateForCell(cell, memberFiles, projectRoot,
                                                                  tierConfig, result.tempPath);
                    }

                    std::lock_guard<std::mutex> lock(completedMutex);
                    completed.push_back(std::move(result));
                },
                cancellation,
                threading::JobPriority::LOW);

            inFlight.push_back(std::move(handle));
        }
    }

    void HLODWorldBaker::drainCompleted()
    {
        std::vector<CompletedBake> batch;
        {
            std::lock_guard<std::mutex> lock(completedMutex);
            batch.swap(completed);
        }

        for (auto& done : batch)
        {
            if (cancelled || done.result == ::world::HLODBakeResult::Failed)
            {
                // Nothing is published on failure or cancellation - the previous bake, if any,
                // stays valid because the generator only ever wrote the temp file.
                std::error_code ec;
                std::filesystem::remove(done.tempPath, ec);

                if (!cancelled)
                {
                    ++failedCount;
                    ++doneCount;
                    vfLogWarning("HLOD bake failed for cell [{},{},T{}]; an earlier bake is kept",
                                 done.cell.x, done.cell.z, done.cell.tier);
                }
                continue;
            }

            const bool hasFile = done.result == ::world::HLODBakeResult::Baked;

            // Renamed last, so a .vfHLOD only ever appears complete, and the old one stays when this fails.
            if (hasFile && !resource::replaceFileAtomically(done.tempPath, done.outputPath))
            {
                ++failedCount;
                ++doneCount;
                vfLogWarning("HLOD bake could not replace [{},{},T{}]; an earlier bake is kept",
                             done.cell.x, done.cell.z, done.cell.tier);
                std::error_code ec;
                std::filesystem::remove(done.tempPath, ec);
                continue;
            }

            ++doneCount;
            if (onCellBaked && !onCellBaked(done.cell, hasFile ? done.outputPath : std::string{}))
                ++failedCount;
        }
    }

    void HLODWorldBaker::update()
    {
        if (!running)
            return;

        drainCompleted();
        submitReadyJobs();

        std::erase_if(inFlight, [](const threading::JobHandle& h) { return h.isComplete(); });

        const bool queueDrained = cursor >= request.jobs.size();
        if (queueDrained && inFlight.empty())
        {
            // One last drain: a job may have finished between drainCompleted() and the handle
            // sweep above, leaving its result unpublished.
            drainCompleted();
            finish();
        }
    }

    void HLODWorldBaker::finish()
    {
        if (cancelled)
            vfLogInfo("HLOD bake stopped ({} of {} cells completed)", doneCount, totalCount);
        else
            vfLogInfo("HLOD bake complete: {} cells, {} failed", doneCount, failedCount);

        running = false;
        request.jobs.clear();
        inFlight.clear();
        cancellation.reset();
    }

    void HLODWorldBaker::waitForInFlight()
    {
        for (const auto& handle : inFlight)
            handle.wait();
        inFlight.clear();
    }

    ::events::world::hlod::HLODBakeProgress HLODWorldBaker::getProgress() const
    {
        ::events::world::hlod::HLODBakeProgress progress;
        progress.running = running;
        progress.cancelled = cancelled;
        progress.cellsDone = doneCount;
        progress.cellsTotal = totalCount;
        progress.cellsFailed = failedCount;
        progress.currentTier = currentTier;
        return progress;
    }
}
