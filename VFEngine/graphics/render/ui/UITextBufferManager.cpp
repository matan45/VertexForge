#include "UITextBufferManager.hpp"

namespace render::ui
{
    UITextBufferManager::UITextBufferManager(core::Device& device)
        : QuadBufferManager{device}
    {
    }

    void UITextBufferManager::init()
    {
        createQuadBuffers(QUAD_VERTICES, QUAD_INDICES);
    }

    void UITextBufferManager::cleanUp()
    {
        cleanUpQuadAndInstanceBuffers();
    }
}
