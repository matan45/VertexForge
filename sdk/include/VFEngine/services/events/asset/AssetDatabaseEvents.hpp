#pragma once
#include "../EventTypes.hpp"
#include "asset/AssetGUID.hpp"
#include "asset/PathMove.hpp"
#include "resource/AssetTypes.hpp"
#include <optional>
#include <string>
#include <vector>

namespace events::assetdb {

    // ============================================
    // COMMANDS
    // ============================================

    struct RegisterAssetCommand : ICommand<asset::AssetGUID> {
        std::string path;
        ::resource::AssetType type = ::resource::AssetType::COUNT;
        std::string importSource;

        std::string_view getName() const override { return "RegisterAsset"; }
    };

    struct UnregisterAssetCommand : ICommand<void> {
        asset::AssetGUID guid;

        std::string_view getName() const override { return "UnregisterAsset"; }
    };

    struct RebuildDatabaseCommand : ICommand<bool> {
        std::string_view getName() const override { return "RebuildDatabase"; }
    };

    struct RegenerateMetadataResult {
        uint32_t assetsScanned = 0;
        uint32_t metaFilesCreated = 0;
        uint32_t metaFilesRepaired = 0;
        uint32_t assetsRegistered = 0; // that the database did not know before
        std::vector<std::string> failures;
    };

    struct RegenerateMissingMetadataCommand : ICommand<RegenerateMetadataResult> {
        std::string_view getName() const override { return "RegenerateMissingMetadata"; }
    };

    // ============================================
    // QUERIES
    // ============================================

    struct GetAssetPathQuery : IQuery<std::optional<std::string>> {
        asset::AssetGUID guid;

        std::string_view getName() const override { return "GetAssetPath"; }
    };

    struct GetAssetGUIDQuery : IQuery<std::optional<asset::AssetGUID>> {
        std::string path;

        std::string_view getName() const override { return "GetAssetGUID"; }
    };

    struct GetAssetDependentsQuery : IQuery<std::vector<asset::AssetGUID>> {
        asset::AssetGUID guid;

        std::string_view getName() const override { return "GetAssetDependents"; }
    };

    struct GetAssetDependenciesQuery : IQuery<std::vector<asset::AssetGUID>> {
        asset::AssetGUID guid;

        std::string_view getName() const override { return "GetAssetDependencies"; }
    };

    struct GetAssetCountQuery : IQuery<size_t> {
        std::string_view getName() const override { return "GetAssetCount"; }
    };

    // Registered type for a path (absolute or project-relative); nullopt when
    // the asset is not in the database. Lets the content browser resolve types
    // without opening files.
    struct GetAssetTypeQuery : IQuery<std::optional<::resource::AssetType>> {
        std::string path;

        std::string_view getName() const override { return "GetAssetType"; }
    };

    // Lightweight projection of a database entry for enumeration queries.
    struct AssetEntryData {
        asset::AssetGUID guid;
        std::string path;
        ::resource::AssetType type = ::resource::AssetType::COUNT;
    };

    struct GetAllAssetsQuery : IQuery<std::vector<AssetEntryData>> {
        std::string_view getName() const override { return "GetAllAssets"; }
    };

    struct GetAssetsByTypeQuery : IQuery<std::vector<AssetEntryData>> {
        ::resource::AssetType type = ::resource::AssetType::COUNT;

        std::string_view getName() const override { return "GetAssetsByType"; }
    };

    // ============================================
    // NOTIFICATIONS
    // ============================================

    struct AssetRegisteredNotification : INotification {
        asset::AssetGUID guid;
        std::string path;
        ::resource::AssetType type = ::resource::AssetType::COUNT;

        std::string_view getName() const override { return "AssetRegistered"; }
    };

    // VK-1970: what moved on disk, for everybody who holds a path. On the main thread in the AssetLifecycle stage, when
    // no frame task runs, and after AssetRef::resolve() gives the new paths. FilesMovedNotification comes at once and
    // from any thread. One notification for each operation: a move and its undo are not one move.
    struct AssetPathsChangedNotification : INotification {
        std::vector<asset::PathMove> moves; // files and whole folders, for asset::PathMoveMap
        // Each asset, for a cache that is keyed by a path. The last notification of a stage has them all. A cache that
        // follows AssetReloadedNotification needs nothing here: a path that another asset had before is reloaded, and
        // the old paths get an AssetReleaseReadyNotification once the asset files do not name them any more.
        std::vector<asset::AssetPathChange> assets;

        std::string_view getName() const override { return "AssetPathsChanged"; }
    };

    struct AssetDatabaseRebuiltNotification : INotification {
        uint32_t assetCount = 0;

        std::string_view getName() const override { return "AssetDatabaseRebuilt"; }
    };

}
