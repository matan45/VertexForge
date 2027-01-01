#pragma once
#include "components/Components.hpp"
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <array>

namespace services
{
    // Where a navmesh obstacle stands in the world. The bake and the tracker that has its tiles built again share it.
    struct ObstaclePlacement
    {
        glm::mat4 model{1.0f};           // of the shape around its own center
        glm::vec3 center{0.0f};
        glm::vec3 half{0.0f};            // of the box around it, along the world axes
        std::array<glm::vec3, 3> axes{}; // the same center and axes: the same shape in the same place
    };

    inline ObstaclePlacement placeObstacle(const glm::mat4& entityMatrix,
                                           const components::NavmeshObstacleComponent& obstacle)
    {
        ObstaclePlacement result;
        result.model = glm::translate(entityMatrix, obstacle.offset);
        result.center = glm::vec3(result.model[3]);

        const bool isBox = obstacle.shape == components::NavmeshObstacleShape::Box;
        const glm::vec3 localHalf = isBox
            ? obstacle.size * 0.5f
            : glm::vec3(obstacle.size.x, obstacle.size.y * 0.5f, obstacle.size.x);
        const glm::vec3 x = glm::vec3(result.model[0]) * localHalf.x;
        const glm::vec3 y = glm::vec3(result.model[1]) * localHalf.y;
        const glm::vec3 z = glm::vec3(result.model[2]) * localHalf.z;

        if (isBox)
        {
            result.half = glm::abs(x) + glm::abs(y) + glm::abs(z);
            result.axes = {x, y, z};
        }
        else
        {
            // The reach of the round side. It stays the same while the cylinder turns around its own axis.
            const glm::vec3 radial = glm::sqrt(x * x + z * z);
            result.half = glm::abs(y) + radial;
            result.axes = {y, radial, glm::vec3(0.0f)};
        }
        return result;
    }
}
