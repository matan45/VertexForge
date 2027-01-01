#pragma once
#include "navigation/NavmeshData.hpp"
#include <Recast.h>
#include <glm/glm.hpp>
#include <algorithm>
#include <cmath>
#include <vector>

namespace core
{
    // The geometry holds only the faces of a solid, so the ground inside a tall one looks like a room to Recast.
    // Call it before the erosion.
    inline void blockGroundInSolids(rcCompactHeightfield& field, const std::vector<navigation::NavmeshSolid>& solids)
    {
        const glm::vec3 origin(field.bmin[0], field.bmin[1], field.bmin[2]);
        const auto toCell = [&field](float distance, int cellCount)
        {
            return static_cast<int>(std::clamp(std::floor(distance / field.cs), -1.0f, static_cast<float>(cellCount)));
        };

        for (const auto& solid : solids)
        {
            const glm::mat4& shape = solid.shapeToWorld;
            const glm::vec3 half = glm::abs(glm::vec3(shape[0])) + glm::abs(glm::vec3(shape[1])) + glm::abs(glm::vec3(shape[2]));
            const glm::vec3 from = glm::vec3(shape[3]) - half - origin;
            const glm::vec3 to = glm::vec3(shape[3]) + half - origin;
            if (!std::isfinite(from.x + from.z) || !std::isfinite(to.x + to.z))
                continue;

            const int firstX = std::max(toCell(from.x, field.width), 0);
            const int lastX = std::min(toCell(to.x, field.width), field.width - 1);
            const int firstZ = std::max(toCell(from.z, field.height), 0);
            const int lastZ = std::min(toCell(to.z, field.height), field.height - 1);
            if (firstX > lastX || firstZ > lastZ)
                continue;

            const glm::mat4 worldToShape = glm::inverse(shape);
            for (int z = firstZ; z <= lastZ; ++z)
            {
                for (int x = firstX; x <= lastX; ++x)
                {
                    const rcCompactCell& cell = field.cells[x + z * field.width];
                    const unsigned int end = cell.index + cell.count;
                    for (unsigned int i = cell.index; i < end; ++i)
                    {
                        // One cell above the ground: the ground that a solid stands on is inside, its own top is not.
                        const glm::vec3 point = origin + glm::vec3((static_cast<float>(x) + 0.5f) * field.cs,
                                                                   static_cast<float>(field.spans[i].y + 1) * field.ch,
                                                                   (static_cast<float>(z) + 0.5f) * field.cs);
                        const glm::vec3 local = glm::abs(glm::vec3(worldToShape * glm::vec4(point, 1.0f)));
                        const bool isInside = local.y <= 1.0f &&
                            (solid.isCylinder ? local.x * local.x + local.z * local.z <= 1.0f
                                              : local.x <= 1.0f && local.z <= 1.0f);
                        if (isInside)
                            field.areas[i] = RC_NULL_AREA;
                    }
                }
            }
        }
    }
}
