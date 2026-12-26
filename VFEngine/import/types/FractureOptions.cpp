#include "FractureOptions.hpp"

namespace types
{
    void resolveFractureOptions(OptionValues& options, importConfig::FractureImportConfig& config)
    {
        resolveBool(options, "generateFractureData", config.generateFractureData);
        resolveUInt(options, "fractureFragmentCount", config.fragmentCount, fracturerange::fragmentCount);
        resolveEnum(options, "fractureSeedDistribution", config.seedDistribution,
                    importConfig::FractureSeedDistribution::Clustered);
        resolveSeed(options, "fractureRandomSeed", config.randomSeed);
        resolveFloat(options, "fractureInnerUVScale", config.innerUVScale, fracturerange::innerUVScale);
        resolveBool(options, "fractureConvexHulls", config.generateConvexHulls);
        resolveUInt(options, "fractureClusterCount", config.clusterCount, fracturerange::clusterCount);
        resolveFloat(options, "fractureClusterRadius", config.clusterRadius, fracturerange::clusterRadius);
    }
}
