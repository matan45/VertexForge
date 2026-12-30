#include "CoreTools.hpp"

namespace mcp::tools
{
    void registerCoreTools(ToolRegistry& registry, MainThreadQueue& queue)
    {
        const ToolContext context{queue};
        registerEditorTools(registry, context);
        registerSceneTools(registry, context);
        registerEntityTools(registry, context);
        registerComponentTools(registry, context);
        registerMaterialTools(registry, context);
        registerScriptTools(registry, context);
        registerAssetTools(registry, context);
        registerPlayModeTools(registry, context);
        registerLogTools(registry, context);
        registerUndoTools(registry, context);
        registerViewTools(registry, context);
        registerPluginComponentTools(registry, context);
        registerExportTools(registry, context);
        registerTerrainTools(registry, context);
        registerEnvironmentTools(registry, context);
        registerRenderSettingsTools(registry, context);
        registerAnimationTools(registry, context);
        registerAnimationIkTools(registry, context);
        registerAnimationSocketTools(registry, context);
        registerVFXTools(registry, context);
        registerWaterTools(registry, context);
        registerUITools(registry, context);
        registerBehaviorTreeTools(registry, context);
        registerEQSTools(registry, context);
        registerNavigationTools(registry, context);
        registerVolumetricTools(registry, context);
        registerRenderStatsTools(registry, context);
        registerProfilerTools(registry, context);
        registerMemoryTools(registry, context);
        registerSubsystemDebugTools(registry, context);
        registerDiagnosticsTools(registry, context);
        registerDebugViewTools(registry, context);
        registerDestructionTools(registry, context);
        registerWorldTools(registry, context);
    }
}
