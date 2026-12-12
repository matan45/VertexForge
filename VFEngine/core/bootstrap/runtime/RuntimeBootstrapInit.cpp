#include "RuntimeBootstrap.hpp"
#include "scene/EntityRegistry.hpp"
#include "scene/ComponentPoolWarmup.hpp"
#include "../../controllers/CoreInterface.hpp"
#include "../../controllers/OffScreen.hpp"
#include "../../adapters/render/OffScreenAdapter.hpp"
#include "../../adapters/audio/AudioAdapter.hpp"
#include "../../adapters/scripting/ScriptingAdapter.hpp"
#include "../../adapters/physics/PhysicsAdapter.hpp"
#include "../../adapters/navmesh/NavmeshAdapter.hpp"
#include "../../adapters/physics/SocketAdapter.hpp"
#include "../../adapters/animation/AnimatorAdapter.hpp"
#include "../../adapters/physics/IKAdapter.hpp"
#include "../../adapters/vfx/VFXRuntimeAdapter.hpp"
#include "../../adapters/render/PostProcessAdapter.hpp"
#include "../../adapters/terrain/TerrainRenderAdapter.hpp"
#include "../../adapters/terrain/OceanRenderAdapter.hpp"
#include "../../adapters/render/RenderTextureAdapter.hpp"
#include "../../adapters/render/DebugDrawAdapter.hpp"
#include "../../adapters/render/BillboardRenderAdapter.hpp"
#include "../../adapters/render/DecalRenderAdapter.hpp"
#include "../../adapters/ai/BehaviorTreeAdapter.hpp"
#include "../../adapters/ai/EQSAdapter.hpp"
#include "../../adapters/volumetric/VolumetricNavAdapter.hpp"
#include "../../adapters/input/RuntimePickerAdapter.hpp"
#include "../../adapters/render/PluginTextureAdapter.hpp"
#include "../../adapters/render/PipelineWarmupAdapter.hpp"

namespace core
{
    RuntimeBootstrap::RuntimeBootstrap()
        : coreInterface(std::make_unique<::controllers::CoreInterface>(false))
          , offScreen(std::make_unique<::controllers::OffScreen>())
    {
    }

    RuntimeBootstrap::~RuntimeBootstrap() = default;

    void RuntimeBootstrap::init()
    {
        scene::EntityRegistry::init();
        // VK-1825: every engine pool exists before any frame task or the render thread touches the registry.
        scene::warmComponentPools(scene::EntityRegistry::getRegistry());
        coreInterface->init();

        offScreenAdapter = std::make_unique<OffScreenAdapter>(offScreen.get());
        audioAdapter = std::make_unique<AudioAdapter>();
        scriptingAdapter = std::make_unique<ScriptingAdapter>();
        physicsAdapter = std::make_unique<PhysicsAdapter>();
        navmeshAdapter = std::make_unique<NavmeshAdapter>();
        socketAdapter = std::make_unique<SocketAdapter>();
        animatorAdapter = std::make_unique<AnimatorAdapter>();
        ikAdapter = std::make_unique<IKAdapter>();
        vfxRuntimeAdapter = std::make_unique<VFXRuntimeAdapter>();
        postProcessAdapter = std::make_unique<PostProcessAdapter>(offScreen.get());
        terrainRenderAdapter = std::make_unique<TerrainRenderAdapter>();
        oceanRenderAdapter = std::make_unique<OceanRenderAdapter>();
        renderTextureAdapter = std::make_unique<RenderTextureAdapter>(offScreen.get());
        debugDrawAdapter = std::make_unique<DebugDrawAdapter>();
        billboardRenderAdapter = std::make_unique<adapters::BillboardRenderAdapter>();
        decalRenderAdapter = std::make_unique<adapters::DecalRenderAdapter>();
        behaviorTreeAdapter = std::make_unique<BehaviorTreeAdapter>(scriptingAdapter.get());
        // VK-1660: EQS and volumetric navigation existed but were never constructed.
        eqsAdapter = std::make_unique<EQSAdapter>(physicsAdapter.get(), navmeshAdapter.get());
        volumetricNavAdapter = std::make_unique<VolumetricNavAdapter>();
        runtimePickerAdapter = std::make_unique<RuntimePickerAdapter>();
        pluginTextureAdapter = std::make_unique<PluginTextureAdapter>(offScreen.get());
        pipelineWarmupAdapter = std::make_unique<PipelineWarmupAdapter>(offScreen.get());

        offScreen->init();

        billboardRenderAdapter->setOffScreenController(offScreen.get());
        decalRenderAdapter->setOffScreenController(offScreen.get());

        // Disable editor-only visual aids in runtime
        offScreen->setShowGrid(false);
        offScreen->setShowDebugRendering(false);
        offScreen->setShowBillboardIcons(false);

        audioAdapter->init();
        scriptingAdapter->init();
        physicsAdapter->init();
        navmeshAdapter->init();

        // Wire VFX runtime provider to offscreen renderer
        offScreenAdapter->setVFXRuntimeProvider(vfxRuntimeAdapter.get());

        // Wire terrain render provider to offscreen renderer
        offScreenAdapter->setTerrainRenderProvider(terrainRenderAdapter.get());

        // Wire ocean render provider to offscreen renderer
        offScreenAdapter->setOceanRenderProvider(oceanRenderAdapter.get());

        // Set up resize callback to recreate offscreen resources (Hi-Z, etc.)
        coreInterface->setResizeCallback([this]()
        {
            offScreen->recreate();
        });

        // Set up blit source provider so the swapchain present blits the offscreen result
        coreInterface->setBlitSourceProvider([this](uint32_t imageIndex) -> void*
        {
            return offScreen->getColorImage(imageIndex);
        });
    }
}
