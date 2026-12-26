#pragma once

#include "animator/AnimationEventTypes.hpp"
#include "../ImportExport.hpp"
#include <fstream>
#include <string>
#include <vector>

namespace types
{
    class VF_IMPORT_API AnimationEventWriter
    {
    public:
        static bool saveEventsToAnimation(const std::string& animPath,
                                           const std::vector<animator::AnimationEvent>& events);

        // The event block alone, at the stream's position: it is the end of a .vfAnim.
        static void writeEventBlock(std::ofstream& file, const std::vector<animator::AnimationEvent>& events);

    private:
        static void writeString(std::ofstream& file, const std::string& str);
    };
}
