#include <doctest.h>

#include <render/gpudriven/scene/TextureResidencyPlan.hpp>
#include <render/gpudriven/scene/TextureView.hpp>

#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <optional>
#include <random>
#include <vector>

// VK-1927: a texture near the camera stayed blurred, or was read, evicted and read again for ever, because reads and
// evictions followed two different rules. planResidency is the only rule now. It has to be a fixed point, and the
// streamer that carries it out in small steps has to come to rest.

namespace
{
    using namespace render::gpudriven;
    using Kind = ResidencyRequest::Kind;

    constexpr uint64_t MIB = 1024 * 1024;

    // Mips of 80, 15, 4 and 1 bytes.
    const std::vector<uint64_t> SMALL_CHAIN{100, 20, 5, 1, 0};

    ResidencyRequest request(Kind kind, uint32_t resident, uint32_t desired, uint32_t floorMip, uint64_t serial,
                             uint64_t lastUsed = 0)
    {
        ResidencyRequest result;
        result.kind = kind;
        result.bytesFrom = SMALL_CHAIN.data();
        result.floorMip = floorMip;
        result.residentMip = resident;
        result.desiredMip = desired;
        result.lastUsedUpdate = lastUsed;
        result.serial = serial;
        return result;
    }

    using Targets = std::vector<uint32_t>;

    // A square BC7 texture.
    std::vector<uint64_t> bc7Chain(uint32_t size)
    {
        resource::TextureStreamHeader header;
        for (uint32_t mip = size;; mip /= 2)
        {
            const uint32_t blocks = (mip + 3) / 4;
            resource::TextureMipFileInfo info{};
            info.width = mip;
            info.height = mip;
            info.dataSize = blocks * blocks * 16;
            header.mipInfos.push_back(info);
            if (mip == 1) break;
        }
        header.mipLevels = static_cast<uint32_t>(header.mipInfos.size());
        return mipBytesFrom(header);
    }

    // What TextureStreamManager::update does with the plan, without a GPU and without files.
    struct Streamer
    {
        static constexpr uint64_t MAX_BYTES = 8 * MIB;
        static constexpr size_t MAX_STEPS = 16;
        static constexpr size_t MAX_READS = 8;

        struct Texture
        {
            std::vector<uint64_t> bytesFrom;
            ResidencyRequest request;
            uint32_t target = 0;
            bool reading = false;
        };
        struct Read
        {
            size_t texture = 0;
            uint32_t first = 0;
            uint32_t end = 0;
        };

        std::vector<Texture> textures;
        std::deque<Read> reads; // each is ready one update after it began
        uint64_t budget = 0;

        explicit Streamer(uint64_t budgetBytes) : budget(budgetBytes)
        {
            std::mt19937 random(1927);
            textures.resize(200);
            for (size_t i = 0; i < textures.size(); ++i)
            {
                Texture& texture = textures[i];
                texture.bytesFrom = bc7Chain(256u << (random() % 4)); // 256 to 2048
                const uint32_t mips = static_cast<uint32_t>(texture.bytesFrom.size()) - 1;
                texture.request.floorMip = mips - 8; // 128 px
                texture.request.residentMip = texture.request.floorMip;
                texture.request.serial = i + 1;
                texture.request.lastUsedUpdate = random() % 50;
            }
            moveCamera(random);
        }

        void moveCamera(std::mt19937& random)
        {
            for (Texture& texture : textures)
            {
                const uint32_t mips = static_cast<uint32_t>(texture.bytesFrom.size()) - 1;
                const uint32_t kind = random() % 10;
                texture.request.kind = kind == 0 ? Kind::Fixed : kind < 3 ? Kind::Unused : Kind::Used;
                texture.request.desiredMip = texture.request.kind == Kind::Fixed
                    ? texture.request.floorMip
                    : desiredMip(static_cast<float>(random() % 2000), mips);
            }
        }

        Targets plan() const
        {
            std::vector<ResidencyRequest> requests;
            for (const Texture& texture : textures)
            {
                requests.push_back(texture.request);
                requests.back().bytesFrom = texture.bytesFrom.data();
            }
            return planResidency(requests, budget);
        }

        uint64_t residentBytes() const
        {
            uint64_t bytes = 0;
            for (const Texture& texture : textures) bytes += texture.bytesFrom[texture.request.residentMip];
            return bytes;
        }

        // False when there was nothing to do.
        bool update()
        {
            const Targets targets = plan();
            bool busy = false;
            size_t steps = 0;
            for (size_t i = 0; i < textures.size(); ++i)
            {
                textures[i].target = targets[i];
                if (targets[i] <= textures[i].request.residentMip || steps >= MAX_STEPS) continue;
                textures[i].request.residentMip = targets[i];
                ++steps;
                busy = true;
            }

            uint64_t uploaded = 0;
            while (!reads.empty() && steps < MAX_STEPS && uploaded < MAX_BYTES)
            {
                const Read read = reads.front();
                reads.pop_front();
                busy = true;
                Texture& texture = textures[read.texture];
                texture.reading = false;
                const uint32_t first = std::max(read.first, texture.target);
                if (read.end != texture.request.residentMip || first >= read.end) continue;
                uploaded += texture.bytesFrom[first] - texture.bytesFrom[read.end];
                texture.request.residentMip = first;
                ++steps;
            }

            for (size_t i = 0; i < textures.size() && reads.size() < MAX_READS; ++i)
            {
                Texture& texture = textures[i];
                if (texture.reading || texture.target >= texture.request.residentMip) continue;
                reads.push_back({i, nextReadMip(texture.bytesFrom.data(), texture.request.residentMip, texture.target, MAX_BYTES),
                                 texture.request.residentMip});
                texture.reading = true;
                busy = true;
            }
            return busy;
        }

        // The number of updates until nothing was left to do, or nothing when that did not happen.
        std::optional<int> settle()
        {
            for (int updates = 0; updates < 1000; ++updates)
            {
                if (!update()) return updates;
            }
            return std::nullopt;
        }
    };

    struct Instance
    {
        glm::mat4 modelMatrix{1.0f};
    };

    glm::mat4 at(float x)
    {
        glm::mat4 matrix(1.0f);
        matrix[3] = glm::vec4(x, 0.0f, 0.0f, 1.0f);
        return matrix;
    }

    TextureView perspectiveView(float degrees, uint32_t pixels, float x, uint32_t mask = 0xFFFFFFFFu)
    {
        glm::mat4 projection = glm::perspective(glm::radians(degrees), 1.0f, 0.1f, 1000.0f);
        projection[1][1] *= -1.0f; // as the cameras do for Vulkan
        return textureView(projection, glm::vec3(x, 0.0f, 0.0f), pixels, mask);
    }
}

TEST_SUITE("TextureResidency")
{
    TEST_CASE("VK-1927: each doubling of the distance costs one mip")
    {
        CHECK(desiredMip(0.0f, 13) == 0);
        CHECK(desiredMip(-1.0f, 13) == 0);
        CHECK(desiredMip(99.0f, 13) == 0);
        CHECK(desiredMip(100.0f, 13) == 1);
        CHECK(desiredMip(299.0f, 13) == 1);
        CHECK(desiredMip(300.0f, 13) == 2);
        CHECK(desiredMip(10000.0f, 13) == 6);
        CHECK(desiredMip(10000.0f, 4) == 3);
        CHECK(desiredMip(10000.0f, 1) == 0);
    }

    TEST_CASE("VK-1927: every texture gets the mip its distance needs while the budget lasts")
    {
        const std::vector<ResidencyRequest> textures{
            request(Kind::Used, 3, 0, 2, 1),   // near, and only its coarsest mip is there
            request(Kind::Used, 3, 3, 2, 2),   // far, but the floor is finer
            request(Kind::Used, 0, 1, 2, 3),   // finer than needed: it may stay
            request(Kind::Unused, 1, 0, 2, 4), // nobody draws it: it may stay, but gets no more
        };
        CHECK((planResidency(textures, 225) == Targets{0, 2, 0, 1})); // 100 + 5 + 100 + 20
    }

    TEST_CASE("VK-1927: over the budget, textures nobody draws go first, the longest unused before the others")
    {
        const std::vector<ResidencyRequest> textures{
            request(Kind::Unused, 0, 0, 2, 1, 5),
            request(Kind::Unused, 0, 0, 2, 2, 3),
            request(Kind::Used, 0, 0, 2, 3, 9),
        };
        CHECK((planResidency(textures, 300) == Targets{0, 0, 0}));
        CHECK((planResidency(textures, 210) == Targets{0, 2, 0})); // 205
        CHECK((planResidency(textures, 200) == Targets{2, 2, 0})); // 110
    }

    TEST_CASE("VK-1927: then what is finer than needed goes, then everybody gives one mip, the farthest first")
    {
        const std::vector<ResidencyRequest> textures{
            request(Kind::Used, 0, 0, 3, 1),
            request(Kind::Used, 0, 1, 3, 2),
            request(Kind::Used, 0, 1, 3, 3),
        };
        CHECK((planResidency(textures, 250) == Targets{0, 1, 0})); // 220
        CHECK((planResidency(textures, 150) == Targets{0, 1, 1})); // 140
        CHECK((planResidency(textures, 130) == Targets{0, 2, 1})); // 125
        CHECK((planResidency(textures, 50) == Targets{1, 2, 2}));  // 30
    }

    TEST_CASE("VK-1927: pinned and tail-only textures keep their mips, and the floor is never crossed")
    {
        const std::vector<ResidencyRequest> textures{
            request(Kind::Fixed, 3, 0, 2, 1), // terrain
            request(Kind::Fixed, 0, 2, 2, 2), // paged by SVT
            request(Kind::Used, 0, 0, 2, 3),
            request(Kind::Unused, 0, 0, 1, 4),
        };
        CHECK((planResidency(textures, 0) == Targets{0, 2, 2, 1}));
        CHECK(planResidency({}, 0).empty());
    }

    TEST_CASE("VK-1927: pinned textures leave the others at least half of the budget")
    {
        std::vector<ResidencyRequest> textures{
            request(Kind::Fixed, 0, 0, 2, 1),
            request(Kind::Used, 2, 0, 2, 2),
            request(Kind::Used, 2, 0, 2, 3),
        };
        CHECK(fixedBytes(textures) == 100);
        CHECK((planResidency(textures, 300) == Targets{0, 0, 0})); // 200 are left
        CHECK((planResidency(textures, 299) == Targets{0, 1, 0}));

        // A terrain that is larger than the whole budget. The mesh textures still share 120.
        const std::vector<uint64_t> terrain{10000, 20, 5, 1, 0};
        textures[0].bytesFrom = terrain.data();
        CHECK(fixedBytes(textures) == 10000);
        CHECK((planResidency(textures, 240) == Targets{0, 1, 0}));

        // Whether its mips are there already does not change the plan.
        textures[0].residentMip = 3;
        CHECK((planResidency(textures, 240) == Targets{0, 1, 0}));
    }

    TEST_CASE("VK-1927: a plan that was carried out gives the same plan again")
    {
        for (const uint64_t budget : {0 * MIB, 5 * MIB, 20 * MIB, 60 * MIB, 150 * MIB, 1000 * MIB})
        {
            CAPTURE(budget);
            Streamer streamer(budget);
            std::mt19937 random(7);
            for (int move = 0; move < 20; ++move)
            {
                const Targets first = streamer.plan();
                for (size_t i = 0; i < first.size(); ++i) streamer.textures[i].request.residentMip = first[i];
                CHECK((streamer.plan() == first));
                streamer.moveCamera(random);
            }
        }
    }

    TEST_CASE("VK-1927: the streamer comes to rest, within the budget, also after the camera moved")
    {
        for (const uint64_t budget : {20 * MIB, 60 * MIB, 150 * MIB, 1000 * MIB})
        {
            CAPTURE(budget);
            Streamer streamer(budget);
            std::mt19937 random(11);
            for (int move = 0; move < 5; ++move)
            {
                const std::optional<int> updates = streamer.settle();
                REQUIRE(updates.has_value());
                CHECK(*updates > 0);
                CHECK(streamer.residentBytes() <= budget);
                const Targets targets = streamer.plan();
                for (size_t i = 0; i < targets.size(); ++i)
                    CHECK(streamer.textures[i].request.residentMip == targets[i]);
                streamer.moveCamera(random);
            }
        }
    }

    TEST_CASE("VK-1927: one read brings as many mips as fit, but at least one")
    {
        const uint64_t* bytes = SMALL_CHAIN.data();
        CHECK(nextReadMip(bytes, 3, 0, 1) == 2); // 4 bytes
        CHECK(nextReadMip(bytes, 3, 0, 18) == 2);
        CHECK(nextReadMip(bytes, 3, 0, 19) == 1);
        CHECK(nextReadMip(bytes, 3, 0, 99) == 0);
        CHECK(nextReadMip(bytes, 3, 1, 1000) == 1);
        CHECK(nextReadMip(bytes, 1, 0, 1) == 0);
    }

    TEST_CASE("VK-1927: the bytes of a mip count all coarser ones too")
    {
        resource::TextureStreamHeader header;
        header.mipInfos.resize(4);
        header.mipInfos[0].dataSize = 80;
        header.mipInfos[1].dataSize = 15;
        header.mipInfos[2].dataSize = 4;
        header.mipInfos[3].dataSize = 1;
        CHECK((mipBytesFrom(header) == SMALL_CHAIN));
    }

    TEST_CASE("VK-1927: an instanced draw is as near as its nearest instance")
    {
        const glm::vec3 camera(1000.0f, 0.0f, 0.0f);
        const std::vector<Instance> none;
        CHECK(nearestDistance(at(400.0f), none, camera) == doctest::Approx(600.0f));

        // Its own matrix stays identity, 1000 m away.
        const std::vector<Instance> instances{{at(0.0f)}, {at(700.0f)}, {at(2000.0f)}};
        CHECK(nearestDistance(glm::mat4(1.0f), instances, camera) == doctest::Approx(300.0f));
    }

    TEST_CASE("VK-1927: the foliage of a terrain tile is as near as the tile")
    {
        const glm::vec2 corner(32.0f, 64.0f);
        CHECK(distanceToSquare({40.0f, 70.0f}, corner, 32.0f) == 0.0f);
        CHECK(distanceToSquare({22.0f, 70.0f}, corner, 32.0f) == doctest::Approx(10.0f));
        CHECK(distanceToSquare({67.0f, 100.0f}, corner, 32.0f) == doctest::Approx(5.0f)); // 3 and 4 from the corner
    }

    TEST_CASE("VK-1962: a view asks for mips by its size and its zoom")
    {
        CHECK(perspectiveView(90.0f, 1080, 0.0f).detailScale == doctest::Approx(1.0f)); // the main view
        CHECK(textureView(glm::perspective(glm::radians(90.0f), 1.0f, 0.1f, 10.0f), glm::vec3(0.0f), 1080, 1u)
                  .detailScale == doctest::Approx(1.0f)); // without the flip
        CHECK(perspectiveView(90.0f, 256, 0.0f).detailScale == doctest::Approx(4.21875f));
        CHECK(perspectiveView(10.0f, 1024, 0.0f).detailScale == doctest::Approx(0.0923f).epsilon(0.01));

        const TextureView small = perspectiveView(90.0f, 256, 0.0f);
        CHECK_FALSE(small.orthographic);
        CHECK(detailDistance(small, 80.0f) == doctest::Approx(337.5f));

        // 1024 pixels over 200 m, the same at every distance.
        const TextureView map = textureView(glm::ortho(-100.0f, 100.0f, -100.0f, 100.0f, 0.1f, 1000.0f),
                                            glm::vec3(0.0f), 1024, 1u);
        CHECK(map.orthographic);
        CHECK(detailDistance(map, 1.0f) == doctest::Approx(105.46875f));
        CHECK(detailDistance(map, 900.0f) == detailDistance(map, 1.0f));

        // A camera that nobody has set up yet.
        CHECK(textureView(glm::mat4(0.0f), glm::vec3(0.0f), 256, 1u).detailScale < std::numeric_limits<float>::max());
    }

    TEST_CASE("VK-1962: a view counts only for the layers that it draws")
    {
        TextureView view;
        view.cullingMask = 0x80000001u;
        CHECK(drawsLayer(view, 0));
        CHECK_FALSE(drawsLayer(view, 1));
        CHECK(drawsLayer(view, 31));
        view.cullingMask = 0u;
        CHECK_FALSE(drawsLayer(view, 0));
    }

    TEST_CASE("VK-1962: an object that only a render texture sees up close gets its mips")
    {
        const std::vector<Instance> single;
        const glm::vec3 player(0.0f);
        const glm::mat4 wall = at(5000.0f);
        CHECK(nearestDetailDistance(wall, single, 0, player, {}) == doctest::Approx(5000.0f));

        const std::vector<TextureView> monitor{perspectiveView(90.0f, 1080, 4950.0f, 1u)};
        CHECK(nearestDetailDistance(wall, single, 0, player, monitor) == doctest::Approx(50.0f));
        CHECK(nearestDetailDistance(wall, single, 3, player, monitor) == doctest::Approx(5000.0f)); // not its layer
        CHECK(nearestDetailDistance(at(20.0f), single, 0, player, monitor) == doctest::Approx(20.0f)); // the player is nearer

        // Several views: the one that needs the finest mips.
        const std::vector<TextureView> views{perspectiveView(90.0f, 256, 4950.0f), perspectiveView(90.0f, 1080, 4880.0f)};
        CHECK(nearestDetailDistance(wall, single, 0, player, views) == doctest::Approx(120.0f));
    }

    TEST_CASE("VK-1962: a small view does not stop at an instance that is near only in metres")
    {
        const std::vector<Instance> instances{{at(99.0f)}, {at(10.0f)}};
        const glm::vec3 player(10000.0f, 0.0f, 0.0f);
        const std::vector<TextureView> small{perspectiveView(90.0f, 256, 0.0f)};
        CHECK(nearestDetailDistance(glm::mat4(1.0f), instances, 0, player, small) == doctest::Approx(42.1875f));
    }
}
