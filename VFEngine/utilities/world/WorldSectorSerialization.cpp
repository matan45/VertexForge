#include "WorldSectorSerialization.hpp"
#include "../serialization/SceneSerialization.hpp"
#include "../scene/Entity.hpp"
#include "../scene/EntityRegistry.hpp"
#include "../components/Components.hpp"
#include "../archive/VFPakFormat.hpp"
#include "../asset/AssetGUID.hpp"
#include "../resource/AtomicFileWriter.hpp"
#include "../resource/EndianUtils.hpp"
#include "../serialization/SerializationFileAccess.hpp"
#include "../print/Log.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace world
{
    namespace
    {
        // Bounds-checked little-endian cursor over an in-memory sector file. Every accessor
        // reports failure instead of over-reading, which is what the std::ifstream failbit used
        // to do for us before the reads moved off the filesystem.
        class ByteCursor
        {
        public:
            explicit ByteCursor(std::span<const uint8_t> bytes) noexcept : data(bytes) {}

            uint64_t remaining() const noexcept
            {
                return static_cast<uint64_t>(data.size() - offset);
            }

            template<typename T>
            bool read(T& outValue) noexcept
            {
                if (remaining() < sizeof(T))
                    return false;

                T raw{};
                std::memcpy(&raw, data.data() + offset, sizeof(T));
                offset += sizeof(T);
                outValue = resource::endian::fromLittleEndian(raw);
                return true;
            }

            bool take(uint64_t count, std::span<const uint8_t>& outBytes) noexcept
            {
                if (count > remaining())
                    return false;

                outBytes = data.subspan(offset, static_cast<size_t>(count));
                offset += static_cast<size_t>(count);
                return true;
            }

            std::span<const uint8_t> rest() const noexcept { return data.subspan(offset); }

        private:
            std::span<const uint8_t> data;
            size_t offset = 0;
        };

        // Removes the path that writeAssetRef puts beside each asset GUID. The GUID names the asset; the path is
        // absolute, so it differs on another machine and after the asset or the project moved.
        void eraseAssetPaths(json& value)
        {
            if (value.is_object())
            {
                std::vector<std::string> pathKeys;
                for (const auto& [key, member] : value.items())
                {
                    if (member.is_string() && asset::AssetGUID::isStrictHex16(member.get_ref<const std::string&>()) &&
                        asset::AssetGUID::fromString(member.get_ref<const std::string&>()).isValid())
                        pathKeys.push_back(key + "Path");
                }
                for (const std::string& key : pathKeys)
                    value.erase(key);
            }
            if (value.is_structured())
            {
                for (json& member : value)
                    eraseAssetPaths(member);
            }
        }

        // Removes the position of every entity on an active socket. Returns whether there was one.
        bool eraseSocketPositions(json& entityJson)
        {
            bool erased = false;
            const auto componentsJson = entityJson.find("components");
            const auto transform = entityJson.find("transform");
            if (componentsJson != entityJson.end() && transform != entityJson.end() && transform->is_object())
            {
                const auto attachment = componentsJson->find("socketAttachment");
                if (attachment != componentsJson->end() && attachment->is_object() &&
                    attachment->value("isActive", true))
                    erased = transform->erase("position") > 0;
            }

            if (const auto children = entityJson.find("children"); children != entityJson.end())
            {
                for (json& child : *children)
                    erased = eraseSocketPositions(child) || erased;
            }
            return erased;
        }

        // Whether each active attachment in the subtree has found its socket, so that the engine places the entity.
        bool socketsPlaceAttachments(const entt::registry& registry, entt::entity entity)
        {
            if (!registry.valid(entity))
                return true;

            const auto* attachment = registry.try_get<components::SocketAttachmentComponent>(entity);
            if (attachment && attachment->isActive &&
                (!registry.valid(attachment->parentEntity) || attachment->cachedSocketIndex < 0))
                return false;

            const auto* hierarchy = registry.try_get<components::ChildrenComponent>(entity);
            return !hierarchy || std::ranges::all_of(hierarchy->children, [&registry](entt::entity child)
            {
                return socketsPlaceAttachments(registry, child);
            });
        }
    }

    // ── Shared JSON builder ──────────────────────────────────────────────

    json WorldSectorSerialization::buildSectorJson(WorldSector& sector)
    {
        json sectorJson;
        sectorJson["version"] = "1.0";
        sectorJson["coord"] = {{"x", sector.coord.x}, {"z", sector.coord.z}};

        json entitiesJson = json::array();

        for (uint64_t uuid : sector.entityUUIDs)
        {
            auto entity = scene::EntityRegistry::findByUUID(uuid);
            if (entity != entt::null)
            {
                scene::Entity sceneEntity(entity);
                entitiesJson.push_back(serialization::SceneSerialization::serializeEntity(sceneEntity));
            }
        }

        sectorJson["entities"] = entitiesJson;
        return sectorJson;
    }

    // ── Unsaved content (VK-1845) ────────────────────────────────────────

    WorldSectorSerialization::EntityContentHash WorldSectorSerialization::entityContentHash(json entityJson)
    {
        const auto hashOf = [](const json& content)
        {
            const std::vector<uint8_t> bytes = json::to_msgpack(content);
            return archive::hashBytes(bytes.data(), bytes.size());
        };

        eraseAssetPaths(entityJson);
        EntityContentHash hash;
        hash.all = hashOf(entityJson);
        hash.withoutSocketPositions = eraseSocketPositions(entityJson) ? hashOf(entityJson) : hash.all;
        return hash;
    }

    std::optional<WorldSectorSerialization::EntityContentHash>
    WorldSectorSerialization::entityContentHash(entt::entity entity)
    {
        try
        {
            scene::Entity sceneEntity(entity);
            return entityContentHash(serialization::SceneSerialization::serializeEntity(sceneEntity));
        }
        catch (const std::exception& e)
        {
            vfLogError("Failed to read the content of an entity: {}", e.what());
            return std::nullopt;
        }
    }

    bool WorldSectorSerialization::entityContentDiffers(entt::entity entity, const EntityContentHash& saved)
    {
        const std::optional<EntityContentHash> now = entityContentHash(entity);
        if (!now)
            return true;
        if (now->all == saved.all)
            return false;
        // An entity whose socket was not found keeps the position the user gave it, so then every position counts.
        return now->withoutSocketPositions != saved.withoutSocketPositions ||
               !socketsPlaceAttachments(scene::EntityRegistry::getRegistry(), entity);
    }

    // ── AABB computation ─────────────────────────────────────────────────

    math::AABB WorldSectorSerialization::computeSectorAABB(WorldSector& sector)
    {
        math::AABB aabb;
        bool hasPoints = false;
        auto& registry = scene::EntityRegistry::getRegistry();

        for (uint64_t uuid : sector.entityUUIDs)
        {
            auto entity = scene::EntityRegistry::findByUUID(uuid);
            if (entity != entt::null && registry.any_of<components::TransformComponent>(entity))
            {
                const auto& transform = registry.get<components::TransformComponent>(entity);
                if (!hasPoints)
                {
                    aabb.min = transform.position;
                    aabb.max = transform.position;
                    hasPoints = true;
                }
                else
                {
                    aabb.expand(transform.position);
                }
            }
        }

        return aabb;
    }

    // VK-1598: the same bound over serialized nodes. Deliberately reads only the TOP-LEVEL
    // "transform"/"position" of each node, because computeSectorAABB above only ever sees the root
    // entities named by entityUUIDs - a nested child contributes to neither.
    math::AABB WorldSectorSerialization::computeEntityDataAABB(const std::vector<json>& entityData)
    {
        math::AABB aabb;
        bool hasPoints = false;

        for (const auto& entityJson : entityData)
        {
            if (!entityJson.is_object())
                continue;

            auto transform = entityJson.find("transform");
            if (transform == entityJson.end() || !transform->is_object())
                continue;

            auto position = transform->find("position");
            if (position == transform->end() || !position->is_array() || position->size() < 3)
                continue;

            glm::vec3 point{0.0f};
            for (int axis = 0; axis < 3; ++axis)
            {
                if ((*position)[axis].is_number())
                    point[axis] = (*position)[axis].get<float>();
            }

            if (!hasPoints)
            {
                aabb.min = point;
                aabb.max = point;
                hasPoints = true;
            }
            else
            {
                aabb.expand(point);
            }
        }

        return aabb;
    }

    // ── Header I/O ───────────────────────────────────────────────────────

    void WorldSectorSerialization::writeHeader(std::ostream& file, const SectorFileHeader& header)
    {
        file.write(header.magic.data(), 4);
        resource::endian::writeLE<uint32_t>(file, header.version);
        resource::endian::writeLE<uint32_t>(file, header.entityCount);
        resource::endian::writeLE<float>(file, header.aabbMinX);
        resource::endian::writeLE<float>(file, header.aabbMinY);
        resource::endian::writeLE<float>(file, header.aabbMinZ);
        resource::endian::writeLE<float>(file, header.aabbMaxX);
        resource::endian::writeLE<float>(file, header.aabbMaxY);
        resource::endian::writeLE<float>(file, header.aabbMaxZ);
        resource::endian::writeLE<uint64_t>(file, header.totalFileSize);
    }

    bool WorldSectorSerialization::parseHeader(std::span<const uint8_t> bytes,
                                               SectorFileHeader& outHeader)
    {
        if (bytes.size() < SECTOR_HEADER_SIZE)
            return false;

        ByteCursor cursor(bytes);

        std::span<const uint8_t> magic;
        if (!cursor.take(4, magic))
            return false;
        std::memcpy(outHeader.magic.data(), magic.data(), 4);

        if (outHeader.magic != SECTOR_MAGIC)
            return false;

        return cursor.read(outHeader.version)
            && cursor.read(outHeader.entityCount)
            && cursor.read(outHeader.aabbMinX)
            && cursor.read(outHeader.aabbMinY)
            && cursor.read(outHeader.aabbMinZ)
            && cursor.read(outHeader.aabbMaxX)
            && cursor.read(outHeader.aabbMaxY)
            && cursor.read(outHeader.aabbMaxZ)
            && cursor.read(outHeader.totalFileSize);
    }

    // ── Binary save ──────────────────────────────────────────────────────

    bool WorldSectorSerialization::writeSectorFile(const SectorCoord& coord, const json& sectorJson,
                                                    uint32_t entityCount, const math::AABB& aabb,
                                                    const SectorDataLayers& dataLayers,
                                                    const std::string& filePath,
                                                    SectorMetadata& outMetadata)
    {
        try
        {
            auto msgpackData = json::to_msgpack(sectorJson);

            // v3 sections (TLV after the entity blob)
            std::vector<uint8_t> dataLayerBlob;
            if (!dataLayers.empty())
            {
                json layersJson;
                for (const auto& [name, bytes] : dataLayers)
                    layersJson[name] = json::binary(bytes);
                dataLayerBlob = json::to_msgpack(layersJson);
            }
            uint32_t sectionCount = dataLayerBlob.empty() ? 0u : 1u;

            // VK-1845: a write that fails half way (a full disk) must leave the old file whole.
            resource::AtomicFileWriter writer{std::filesystem::path(filePath)};
            std::ostream& file = writer.stream();

            // v3 layout: header | u64 entityBlobSize | entity msgpack |
            //            u32 sectionCount | per section: u32 id, u64 size, bytes
            uint64_t totalSize = SECTOR_HEADER_SIZE + sizeof(uint64_t) + msgpackData.size()
                               + sizeof(uint32_t);
            if (sectionCount > 0)
                totalSize += sizeof(uint32_t) + sizeof(uint64_t) + dataLayerBlob.size();

            SectorFileHeader header;
            header.version = SECTOR_FORMAT_VERSION;
            header.entityCount = entityCount;
            header.aabbMinX = aabb.min.x;
            header.aabbMinY = aabb.min.y;
            header.aabbMinZ = aabb.min.z;
            header.aabbMaxX = aabb.max.x;
            header.aabbMaxY = aabb.max.y;
            header.aabbMaxZ = aabb.max.z;
            header.totalFileSize = totalSize;

            writeHeader(file, header);
            resource::endian::writeLE<uint64_t>(file, msgpackData.size());
            file.write(reinterpret_cast<const char*>(msgpackData.data()), msgpackData.size());
            resource::endian::writeLE<uint32_t>(file, sectionCount);
            if (sectionCount > 0)
            {
                resource::endian::writeLE<uint32_t>(file, SECTOR_SECTION_DATA_LAYERS);
                resource::endian::writeLE<uint64_t>(file, dataLayerBlob.size());
                file.write(reinterpret_cast<const char*>(dataLayerBlob.data()), dataLayerBlob.size());
            }
            if (!writer.commit())
            {
                vfLogError("Failed to save sector ({},{}): {}", coord.x, coord.z, writer.error());
                return false;
            }

            outMetadata.entityCount = header.entityCount;
            outMetadata.bounds = aabb;
            outMetadata.estimatedMemory = header.totalFileSize;
            outMetadata.valid = true;

            vfLogInfo("Sector ({},{}) saved as binary to: {}", coord.x, coord.z, filePath);
            return true;
        }
        catch (const std::exception& e)
        {
            vfLogError("Failed to save sector ({},{}) as binary to {}: {}", coord.x, coord.z, filePath, e.what());
            return false;
        }
    }

    bool WorldSectorSerialization::saveSectorBinary(WorldSector& sector,
                                                     const std::string& filePath)
    {
        json sectorJson;
        math::AABB aabb;
        try
        {
            sectorJson = buildSectorJson(sector);
            aabb = computeSectorAABB(sector);
        }
        catch (const std::exception& e)
        {
            vfLogError("Failed to serialize sector ({},{}): {}", sector.coord.x, sector.coord.z, e.what());
            return false;
        }

        SectorMetadata metadata;
        if (!writeSectorFile(sector.coord, sectorJson,
                             static_cast<uint32_t>(sector.entityUUIDs.size()), aabb,
                             sector.dataLayers, filePath, metadata))
            return false;

        sector.dirty = false;
        sector.filePath = filePath;
        sector.metadata = metadata;
        return true;
    }

    bool WorldSectorSerialization::saveSector(WorldSector& sector,
                                               const std::string& filePath)
    {
        return saveSectorBinary(sector, filePath);
    }

    bool WorldSectorSerialization::saveSectorFromEntityData(const SectorCoord& coord,
                                                             const std::vector<json>& entityData,
                                                             const SectorDataLayers& dataLayers,
                                                             const std::string& filePath)
    {
        json sectorJson;
        try
        {
            // Byte-for-byte the shape buildSectorJson produces, so a file written here is
            // indistinguishable from one the registry-side path wrote.
            sectorJson["version"] = "1.0";
            sectorJson["coord"] = {{"x", coord.x}, {"z", coord.z}};

            json entitiesJson = json::array();
            for (const auto& entityJson : entityData)
                entitiesJson.push_back(entityJson);
            sectorJson["entities"] = std::move(entitiesJson);
        }
        catch (const std::exception& e)
        {
            vfLogError("Failed to assemble sector ({},{}) from entity data: {}", coord.x, coord.z, e.what());
            return false;
        }

        SectorMetadata metadata;
        return writeSectorFile(coord, sectorJson, static_cast<uint32_t>(entityData.size()),
                               computeEntityDataAABB(entityData), dataLayers, filePath, metadata);
    }

    // ── JSON save (debug fallback) ───────────────────────────────────────

    bool WorldSectorSerialization::saveSectorJson(WorldSector& sector,
                                                   const std::string& filePath)
    {
        try
        {
            json sectorJson = buildSectorJson(sector);

            resource::AtomicFileWriter writer{std::filesystem::path(filePath)};
            if (writer.isOpen())
                writer.stream() << sectorJson.dump(2);
            if (!writer.commit())
            {
                vfLogError("Failed to save sector ({},{}): {}", sector.coord.x, sector.coord.z, writer.error());
                return false;
            }

            sector.dirty = false;
            sector.filePath = filePath;

            vfLogInfo("Sector ({},{}) saved as JSON to: {}", sector.coord.x, sector.coord.z, filePath);
            return true;
        }
        catch (const std::exception& e)
        {
            vfLogError("Failed to save sector ({},{}) as JSON to {}: {}", sector.coord.x, sector.coord.z, filePath,
                       e.what());
            return false;
        }
    }

    // ── Binary load (header already parsed by the caller) ────────────────

    bool WorldSectorSerialization::parseSectorPayload(std::span<const uint8_t> payload,
                                                      uint32_t version,
                                                      std::vector<json>& outEntityData,
                                                      SectorDataLayers* outDataLayers,
                                                      std::string_view sourceLabel)
    {
        try
        {
            ByteCursor cursor(payload);

            std::span<const uint8_t> msgpackData;
            if (version >= 3)
            {
                uint64_t entityBlobSize = 0;
                if (!cursor.read(entityBlobSize) || !cursor.take(entityBlobSize, msgpackData))
                {
                    vfLogError("Truncated v3 sector file: entity blob short read: {}", sourceLabel);
                    return false;
                }
            }
            else
            {
                // v2: the rest of the file is the entity MessagePack blob
                msgpackData = cursor.rest();
            }

            json sectorJson = json::from_msgpack(msgpackData.data(),
                                                 msgpackData.data() + msgpackData.size());

            if (!sectorJson.contains("entities") || !sectorJson["entities"].is_array())
            {
                vfLogError("Invalid binary sector file: missing entities array: {}", sourceLabel);
                return false;
            }

            outEntityData.clear();
            for (const auto& entityJson : sectorJson["entities"])
            {
                outEntityData.push_back(entityJson);
            }

            // v3 section table. VK-1845: every v3 file has the count, so one that ends before it, or inside a section
            // header, is cut off. Read as good, it would lose its data layers at the next save.
            if (version >= 3)
            {
                uint32_t sectionCount = 0;
                if (!cursor.read(sectionCount))
                {
                    vfLogError("Truncated v3 sector file: it ends before its section table: {}", sourceLabel);
                    return false;
                }

                for (uint32_t i = 0; i < sectionCount; ++i)
                {
                    uint32_t sectionId = 0;
                    uint64_t sectionSize = 0;
                    if (!cursor.read(sectionId) || !cursor.read(sectionSize))
                    {
                        vfLogError("Truncated v3 sector file: it ends inside the header of section {} of {}: {}", i + 1,
                                   sectionCount, sourceLabel);
                        return false;
                    }

                    // Bounds-check before touching the bytes: a corrupted size used to reach
                    // std::vector::resize and rely on catching bad_alloc.
                    std::span<const uint8_t> sectionBytes;
                    if (!cursor.take(sectionSize, sectionBytes))
                    {
                        vfLogError("Truncated v3 sector file: section {} declares {} bytes: {}",
                                   sectionId, sectionSize, sourceLabel);
                        return false;
                    }

                    // Unknown (or unwanted) sections are simply stepped over
                    if (sectionId == SECTOR_SECTION_DATA_LAYERS && outDataLayers)
                    {
                        json layersJson = json::from_msgpack(
                            sectionBytes.data(), sectionBytes.data() + sectionBytes.size());
                        for (const auto& [name, value] : layersJson.items())
                        {
                            if (value.is_binary())
                                (*outDataLayers)[name] = value.get_binary();
                        }
                    }
                }
            }

            return true;
        }
        catch (const std::exception& e)
        {
            vfLogError("Failed to load binary sector file {}: {}", sourceLabel, e.what());
            return false;
        }
    }

    // ── JSON load ────────────────────────────────────────────────────────

    bool WorldSectorSerialization::parseSectorJson(std::span<const uint8_t> bytes,
                                                   std::vector<json>& outEntityData,
                                                   std::string_view sourceLabel)
    {
        try
        {
            json sectorJson = json::parse(bytes.data(), bytes.data() + bytes.size());

            if (!sectorJson.contains("entities") || !sectorJson["entities"].is_array())
            {
                vfLogError("Invalid sector file: missing entities array: {}", sourceLabel);
                return false;
            }

            outEntityData.clear();
            for (const auto& entityJson : sectorJson["entities"])
            {
                outEntityData.push_back(entityJson);
            }

            return true;
        }
        catch (const json::parse_error& e)
        {
            vfLogError("JSON parse error in sector file {}: {}", sourceLabel, e.what());
            return false;
        }
        catch (const std::exception& e)
        {
            vfLogError("Failed to load sector file {}: {}", sourceLabel, e.what());
            return false;
        }
    }

    // ── Auto-detecting load (single read) ────────────────────────────────

    bool WorldSectorSerialization::loadSector(const std::string& filePath,
                                               std::vector<json>& outEntityData,
                                               SectorDataLayers* outDataLayers)
    {
        if (outDataLayers)
            outDataLayers->clear();

        // Read once through the bridge: a loose file in dev mode, a .vfpak entry in a shipped
        // game. The VFS lives in the exe, so a DLL must never reach for it directly.
        const auto bytes = serialization::readSerializationFileBytes(filePath);
        if (bytes.empty())
        {
            vfLogError("Failed to open sector file: {} (it is missing, empty or locked by another program)", filePath);
            return false;
        }

        return loadSectorFromMemory(bytes, outEntityData, outDataLayers, filePath);
    }

    bool WorldSectorSerialization::loadSectorFromMemory(std::span<const uint8_t> bytes,
                                                        std::vector<json>& outEntityData,
                                                        SectorDataLayers* outDataLayers,
                                                        std::string_view sourceLabel)
    {
        if (outDataLayers)
            outDataLayers->clear();

        SectorFileHeader header;
        if (parseHeader(bytes, header))
        {
            if (header.version < SECTOR_MIN_SUPPORTED_VERSION ||
                header.version > SECTOR_FORMAT_VERSION)
            {
                vfLogError("Unsupported sector format version {} in: {}", header.version, sourceLabel);
                return false;
            }

            if (header.totalFileSize < SECTOR_HEADER_SIZE)
            {
                vfLogError("Corrupted sector header (totalFileSize < header size): {}", sourceLabel);
                return false;
            }

            static constexpr uint64_t MAX_SECTOR_FILE_SIZE = 256ULL * 1024 * 1024; // 256 MB
            if (header.totalFileSize > MAX_SECTOR_FILE_SIZE)
            {
                vfLogError("Sector file exceeds maximum size ({} bytes): {}",
                           header.totalFileSize, sourceLabel);
                return false;
            }

            return parseSectorPayload(bytes.subspan(SECTOR_HEADER_SIZE), header.version,
                                      outEntityData, outDataLayers, sourceLabel);
        }

        // Not binary — the same bytes are the JSON debug format
        return parseSectorJson(bytes, outEntityData, sourceLabel);
    }

    // ── Metadata read (header only where the bytes are seekable) ─────────

    bool WorldSectorSerialization::readSectorMetadata(const std::string& filePath,
                                                       SectorMetadata& outMetadata)
    {
        // Loose files and uncompressed archive entries have a physical location, so the 44-byte
        // header is all that has to be read — loadWorld does this once per sector. A compressed
        // .vfpak entry has none and must be inflated whole.
        if (const auto location = serialization::locateSerializationFile(filePath))
        {
            if (location->size < SECTOR_HEADER_SIZE)
                return false;

            std::ifstream file(location->filePath, std::ios::binary);
            if (!file.is_open())
                return false;

            file.seekg(static_cast<std::streamoff>(location->baseOffset));
            std::array<uint8_t, SECTOR_HEADER_SIZE> headerBytes{};
            file.read(reinterpret_cast<char*>(headerBytes.data()),
                      static_cast<std::streamsize>(SECTOR_HEADER_SIZE));
            if (file.gcount() != static_cast<std::streamsize>(SECTOR_HEADER_SIZE))
                return false;

            return readSectorMetadataFromMemory(headerBytes, outMetadata);
        }

        const auto bytes = serialization::readSerializationFileBytes(filePath);
        if (bytes.empty())
            return false;

        return readSectorMetadataFromMemory(bytes, outMetadata);
    }

    bool WorldSectorSerialization::readSectorMetadataFromMemory(std::span<const uint8_t> bytes,
                                                                SectorMetadata& outMetadata)
    {
        SectorFileHeader header;
        if (!parseHeader(bytes, header))
            return false;

        outMetadata.entityCount = header.entityCount;
        outMetadata.bounds = math::AABB(
            glm::vec3(header.aabbMinX, header.aabbMinY, header.aabbMinZ),
            glm::vec3(header.aabbMaxX, header.aabbMaxY, header.aabbMaxZ));
        outMetadata.estimatedMemory = header.totalFileSize;
        outMetadata.valid = true;
        return true;
    }

    // ── Metadata JSON ────────────────────────────────────────────────────

    json WorldSectorSerialization::serializeSectorMetadata(const WorldSector& sector)
    {
        json meta;
        meta["coord"] = {{"x", sector.coord.x}, {"z", sector.coord.z}};
        meta["entityCount"] = sector.entityUUIDs.size();
        meta["filePath"] = sector.filePath;
        return meta;
    }

} // namespace world
