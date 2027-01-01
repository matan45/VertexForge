#include "EditorTextureController.hpp"
#include "TextureController.hpp"
#include "resource/Types.hpp"

namespace controllers {

	std::unique_ptr<dto::EditorTexture> EditorTextureController::loadTexture(std::string_view path)
	{
		auto texture = TextureController::createTexture();
		if (!texture->loadTextureFromFile(path))
		{
			return nullptr;
		}
		return std::make_unique<dto::EditorTexture>(std::move(texture));
	}

	std::unique_ptr<dto::EditorTexture> EditorTextureController::loadTextureFromData(const resource::TextureData& textureData)
	{
		auto texture = TextureController::createTexture();
		if (!texture->loadTextureFromData(textureData))
		{
			return nullptr;
		}
		return std::make_unique<dto::EditorTexture>(std::move(texture));
	}

	std::unique_ptr<dto::EditorTexture> EditorTextureController::loadHdrTextureFromData(const resource::HDRData& hdrData)
	{
		auto texture = TextureController::createTexture();
		if (!texture->loadHDRFromData(hdrData, true))
		{
			return nullptr;
		}
		return std::make_unique<dto::EditorTexture>(std::move(texture));
	}
}
