#include "MeshAuthoredData.hpp"

#include "print/Log.hpp"
#include "resource/MeshStreamHandle.hpp"

#include <system_error>

namespace types
{
    // Everything is logged as an error: a Release editor prints no warnings, and authored data must not vanish without
    // a word.
    void keepAuthoredData(const std::filesystem::path& meshPath, ExtractedSkeleton& skeleton)
    {
        resource::SkeletonData old;
        std::error_code ec;
        if (std::filesystem::exists(meshPath, ec))
        {
            const auto stream = resource::MeshStreamResource::openStream(meshPath.string());
            const bool wasRead = stream && (stream->hasSkeletonData() ? stream->readSkeleton(old)
                                                                      : stream->readSockets(old));
            if (!wasRead)
            {
                vfLogError("Reimport of '{}': the old file cannot be read, so any sockets and IK chains in it are lost",
                           meshPath.filename().string());
            }
        }

        for (const std::string& problem : carryOverAuthoredData(std::move(old), skeleton))
            vfLogError("Reimport of '{}': {}", meshPath.filename().string(), problem);
    }
}
