#pragma once
#include "Entity.hpp"
#include "../types/PhysicsTypes.hpp"
#include "../types/AudioTypes.hpp"
#include "../types/RenderSettings.hpp"
#include <map>
#include <optional>
#include <string>

namespace scene {

	class SceneGraphSystem
	{
	private:
		Entity root;
		types::PhysicsSettings physicsSettings = types::PhysicsSettings::createDefault();
		types::AudioSettings audioSettings = types::AudioSettings::createDefault();
		types::RenderSettings renderSettings = types::RenderSettings::createDefault();
		std::optional<std::string> inputMappingPath;
		// VK-1365: per-scene plugin enable overrides (plugin name -> enabled).
		// Only explicit overrides are stored; unlisted plugins follow the global
		// .vfplugin flag. Empty map == no overrides (key omitted from .vfSettings).
		std::map<std::string, bool> pluginSettings;
	public:
		explicit SceneGraphSystem();
		~SceneGraphSystem() = default;

		entt::entity addChild(Entity& parent,Entity& child) const;
		void removeEntity(Entity& entity);
		void clearScene();

		void moveEntity(Entity& entity, Entity& newParent) const;
		// insertIndex = position among newParent's children after the move; -1 appends.
		// Returns false if the move would create a cycle (newParent inside entity's subtree).
		bool moveEntity(Entity& entity, Entity& newParent, int insertIndex) const;

		// The topmost in the hierarchy first, so an original comes before its copy.
		std::vector<Entity> findAllEntitiesByName(std::string_view name) const;

		void updateWorldTransforms();
		void updateCamera() const;
		void markTransformDirty(Entity& entity) const;

		Entity& GetRoot() {
			return root;
		}

		types::PhysicsSettings& getPhysicsSettings() {
			return physicsSettings;
		}

		const types::PhysicsSettings& getPhysicsSettings() const {
			return physicsSettings;
		}

		void setPhysicsSettings(const types::PhysicsSettings& settings) {
			physicsSettings = settings;
		}

		types::AudioSettings& getAudioSettings() {
			return audioSettings;
		}

		const types::AudioSettings& getAudioSettings() const {
			return audioSettings;
		}

		void setAudioSettings(const types::AudioSettings& settings) {
			audioSettings = settings;
		}

		types::RenderSettings& getRenderSettings() {
			return renderSettings;
		}

		const types::RenderSettings& getRenderSettings() const {
			return renderSettings;
		}

		void setRenderSettings(const types::RenderSettings& settings) {
			renderSettings = settings;
		}

		const std::map<std::string, bool>& getPluginSettings() const {
			return pluginSettings;
		}

		void setPluginSettings(std::map<std::string, bool> settings) {
			pluginSettings = std::move(settings);
		}

		const std::optional<std::string>& getInputMappingPath() const {
			return inputMappingPath;
		}

		void setInputMappingPath(std::optional<std::string> path) {
			inputMappingPath = std::move(path);
		}

	private:
		void updateChildWorldTransforms(Entity& parent, const glm::mat4& parentWorldTransform, bool parentDirty = false);
		bool isDescendant(scene::Entity& parent, scene::Entity& child) const;
	};

}
