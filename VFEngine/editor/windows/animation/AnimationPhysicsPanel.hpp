#pragma once

#include "providers/animation/IAnimationPreviewProvider.hpp"
#include "types/PhysicsAnimationTypes.hpp"
#include <glm/glm.hpp>
#include <vector>
#include <string>
#include <unordered_map>

namespace windows::animation
{
    class AnimationPhysicsPanel
    {
    public:
        // globalInverseTransform: the mesh's SkeletonData::globalInverseTransform, which the evaluated bones lack.
        bool draw(types::PhysicsAnimationConfig& config,
                  int& selectedChannel,
                  const std::vector<services::EvaluatedBoneInfo>& evaluatedBones,
                  const std::unordered_map<std::string, size_t>& boneNameToIndex,
                  const glm::mat4& globalInverseTransform,
                  bool& showColliderOverlay,
                  std::string& configPath);

    private:
        void drawFileBar(types::PhysicsAnimationConfig& config, std::string& configPath);
        bool drawGlobalConfig(types::PhysicsAnimationConfig& config, bool& showColliderOverlay);
        bool drawMotorConfig(types::PhysicsAnimationConfig& config);
        bool drawHitReactionConfig(types::PhysicsAnimationConfig& config);
        bool drawSelectedBoneMapping(types::PhysicsAnimationConfig& config,
                                     int selectedChannel,
                                     const std::vector<services::EvaluatedBoneInfo>& evaluatedBones);
        bool drawSelectedBoneJointLimits(types::PhysicsAnimationConfig& config,
                                         int selectedChannel,
                                         const std::vector<services::EvaluatedBoneInfo>& evaluatedBones);
        bool drawSelectedBoneMotor(types::PhysicsAnimationConfig& config,
                                   int selectedChannel,
                                   const std::vector<services::EvaluatedBoneInfo>& evaluatedBones);
        bool drawMappingFields(types::BoneBodyMapping& mapping);
        bool drawJointLimitFields(types::JointConstraintLimits& limits);
        bool drawLayerCombo(const char* id, uint8_t& layerValue);
        void drawAllMappingsSummary(const types::PhysicsAnimationConfig& config,
                                    int& selectedChannel,
                                    const std::unordered_map<std::string, size_t>& boneNameToIndex);

        // "Generate Bodies from Skeleton" — mirrors UE5 "Generate Bodies" / Godot
        // "Create Physical Skeleton" / Unity Ragdoll Wizard. Auto-creates a default
        // capsule body (aligned bone->child) plus a joint limit for every bone in the
        // loaded skeleton, keyed by the skeleton's actual bone names.
        bool drawGenerateFromSkeleton(types::PhysicsAnimationConfig& config,
                                      const std::vector<services::EvaluatedBoneInfo>& evaluatedBones,
                                      const glm::mat4& globalInverseTransform);
        bool generateBodiesFromSkeleton(types::PhysicsAnimationConfig& config,
                                        const std::vector<services::EvaluatedBoneInfo>& evaluatedBones,
                                        const glm::mat4& globalInverseTransform);
    };
}
