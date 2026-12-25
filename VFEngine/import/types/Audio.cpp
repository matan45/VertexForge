#include "print/Log.hpp"
#include "Audio.hpp"
#include "ImportFileScope.hpp"
#include "VorbisEncoder.hpp"
#include "resource/AudioDownmix.hpp"
#include "resource/EndianUtils.hpp"
#include "resource/VfAudioHeader.hpp"
#include "resource/VorbisDecoder.hpp"

#include "cpumem/CpuMemoryManager.hpp"
#include "cpumem/CpuMemoryCategories.hpp"
#include "cpumem/ScopedCpuMemory.hpp"

#include <semaphore>
#include <stdexcept>
#include <vector>
#include <fstream>
#include <filesystem>

#define DR_MP3_IMPLEMENTATION
#include <dr_mp3.h>
#define DR_WAV_IMPLEMENTATION
#include <dr_wav.h>

namespace
{
    // Maximum number of concurrent heavy audio PCM decodes within the Import
    // module. Kept separate from the texture/mesh semaphore because audio decodes
    // run independently and their scratch size profile differs.
    constexpr int kAudioDecodeConcurrency = 2;
    std::counting_semaphore<kAudioDecodeConcurrency> gAudioDecodeSem{kAudioDecodeConcurrency};

    struct AudioDecodeLock
    {
        AudioDecodeLock()  { gAudioDecodeSem.acquire(); }
        ~AudioDecodeLock() { gAudioDecodeSem.release(); }
        AudioDecodeLock(const AudioDecodeLock&) = delete;
        AudioDecodeLock& operator=(const AudioDecodeLock&) = delete;
    };

    memory::CategoryId audioDecodeCategory()
    {
        static const memory::CategoryId id =
            memory::CpuMemoryManager::instance().registerCategory(
                memory::categories::ImportAudioDecode, memory::CategoryKind::Transient);
        return id;
    }
}


namespace types
{
    void Audio::loadFromFileWithType(const importConfig::ImportFiles& file, std::string_view fileName,
                                     std::string_view location, std::string_view fileType,
                                     AudioProgressCallback progressCallback) const
    {
        if (progressCallback) progressCallback(0.0f);

        // Acquire the concurrency slot BEFORE the decode call so the cap bounds the
        // actual PCM allocation. Compressed audio expands significantly: OGG/MP3
        // compressed files expand ~10-12× to PCM; ×12 is a safe upper bound.
        std::error_code sizeEc;
        const auto rawAudioBytes = std::filesystem::file_size(file.path.data(), sizeEc);
        const uint64_t decodeEstimate = (!sizeEc && rawAudioBytes > 0)
            ? static_cast<uint64_t>(rawAudioBytes) * 12u
            : 0u;
        AudioDecodeLock decodeLock;
        throwIfImportCancelled(); // the wait for the slot can be long
        memory::ScopedCpuMemory decodeGuard(audioDecodeCategory(), decodeEstimate);

        DecodedAudio decoded;

        if (fileType == "OGG")
            decoded = decodeOgg(file.path);
        else if (fileType == "WAV")
            decoded = decodeWav(file.path);
        else if (fileType == "MP3")
            decoded = decodeMp3(file.path);
        else
        {
            throw std::runtime_error("unsupported audio file type: " + std::string(fileType));
        }

        if (decoded.data.empty())
            throw std::runtime_error("could not read the audio of '" + file.path + "'");
        throwIfImportCancelled();

        // Force-mono downmix (opt-in). Done here, before both the Lossless-PCM and
        // Vorbis-encode branches, so every load type ends up mono. OpenAL only
        // spatializes mono buffers, so 3D clips need this; it also halves the data.
        if (file.config.audioConfig.forceMono && decoded.channels > 1)
        {
            decoded.data = resource::downmixToMono(decoded.data, decoded.channels);
            decoded.channels = 1;
            decoded.frames = static_cast<uint32_t>(decoded.data.size());
        }

        if (progressCallback) progressCallback(0.5f);

        resource::AudioData audioData;
        audioData.headerFileType = resource::FileType::AUDIO;
        audioData.sampleRate = decoded.sampleRate;
        audioData.channels = decoded.channels;
        audioData.frames = decoded.frames;
        audioData.totalDurationInSeconds = decoded.totalDurationInSeconds;

        const auto& audioConfig = file.config.audioConfig;

        // Determine compression format
        if (audioConfig.quality == importConfig::AudioCompressionQuality::Lossless)
        {
            audioData.compressionFormat = resource::AudioCompressionFormat::PCM;
            audioData.data = std::move(decoded.data);
        }
        else
        {
            // Encode to Vorbis
            throwIfImportCancelled();
            float vorbisQuality = VorbisEncoder::qualityToFloat(static_cast<int>(audioConfig.quality));
            auto compressed = VorbisEncoder::encode(decoded.data.data(),
                                                     decoded.data.size(),
                                                     decoded.channels,
                                                     decoded.sampleRate,
                                                     vorbisQuality);
            throwIfImportCancelled();
            if (compressed.empty())
            {
                vfLogWarning("Vorbis encoding failed, falling back to PCM");
                audioData.compressionFormat = resource::AudioCompressionFormat::PCM;
                audioData.data = std::move(decoded.data);
            }
            else
            {
                audioData.compressionFormat = resource::AudioCompressionFormat::Vorbis;
                audioData.compressedData = std::move(compressed);
                vfLogDebug("Vorbis compression: {} -> {} bytes ({:.1f}x)",
                          decoded.data.size() * sizeof(short),
                          audioData.compressedData.size(),
                          static_cast<float>(decoded.data.size() * sizeof(short)) /
                          static_cast<float>(audioData.compressedData.size()));
            }
        }

        if (progressCallback) progressCallback(0.7f);

        // Determine load type
        if (audioConfig.loadType == importConfig::AudioLoadType::Auto)
        {
            audioData.loadType = (decoded.totalDurationInSeconds < 10)
                ? resource::AudioLoadType::DecompressOnLoad
                : resource::AudioLoadType::Streaming;
        }
        else if (audioConfig.loadType == importConfig::AudioLoadType::DecompressOnLoad)
        {
            audioData.loadType = resource::AudioLoadType::DecompressOnLoad;
        }
        else
        {
            audioData.loadType = resource::AudioLoadType::Streaming;
        }

        saveToFile(location, fileName, audioData);

        if (progressCallback) progressCallback(1.0f);
    }

    DecodedAudio Audio::decodeOgg(std::string_view path) const
    {
        DecodedAudio result;

        // Read the file into memory, then use VorbisDecoder
        std::ifstream inFile(path.data(), std::ios::binary | std::ios::ate);
        if (!inFile)
        {
            vfLogError("Failed to open Ogg Vorbis file: {}", path);
            return result;
        }

        auto fileSize = inFile.tellg();
        inFile.seekg(0, std::ios::beg);

        std::vector<uint8_t> fileData(static_cast<size_t>(fileSize));
        inFile.read(reinterpret_cast<char*>(fileData.data()), fileSize);
        inFile.close();

        uint32_t channels = 0, sampleRate = 0;
        if (!resource::VorbisDecoder::decode(fileData.data(), fileData.size(),
                                              result.data, channels, sampleRate))
        {
            vfLogError("Failed to decode Ogg Vorbis file: {}", path);
            return result;
        }

        result.sampleRate = sampleRate;
        result.channels = channels;
        result.frames = static_cast<uint32_t>(result.data.size() / channels);
        result.totalDurationInSeconds = (sampleRate > 0)
            ? static_cast<uint32_t>(result.frames / sampleRate)
            : 0;

        return result;
    }

    DecodedAudio Audio::decodeWav(std::string_view path) const
    {
        DecodedAudio result;

        drwav wav;
        if (!drwav_init_file(&wav, path.data(), nullptr))
        {
            vfLogError("Failed to load WAV file: {}", path);
            return result;
        }

        result.sampleRate = wav.sampleRate;
        result.channels = wav.channels;
        result.frames = static_cast<uint32_t>(wav.totalPCMFrameCount);
        result.totalDurationInSeconds = static_cast<uint32_t>(wav.totalPCMFrameCount / wav.sampleRate);

        result.data.resize(wav.totalPCMFrameCount * wav.channels);
        drwav_read_pcm_frames_s16(&wav, wav.totalPCMFrameCount, result.data.data());

        drwav_uninit(&wav);
        return result;
    }

    DecodedAudio Audio::decodeMp3(std::string_view path) const
    {
        DecodedAudio result;

        drmp3 mp3;
        if (!drmp3_init_file(&mp3, path.data(), nullptr))
        {
            vfLogError("Failed to load MP3 file: {}", path);
            return result;
        }

        result.sampleRate = mp3.sampleRate;
        result.channels = mp3.channels;

        drmp3_uint64 totalFrames = drmp3_get_pcm_frame_count(&mp3);
        result.frames = static_cast<uint32_t>(totalFrames);
        result.totalDurationInSeconds = static_cast<uint32_t>(totalFrames / mp3.sampleRate);

        result.data.resize(totalFrames * mp3.channels);
        drmp3_read_pcm_frames_s16(&mp3, totalFrames, result.data.data());

        drmp3_uninit(&mp3);
        return result;
    }

    void Audio::saveToFile(std::string_view location, std::string_view fileName,
                           const resource::AudioData& audioData) const
    {
        std::filesystem::path newFileLocation = std::filesystem::path(location) / (std::string(fileName) + "." +
            FileExtension::audio);
        resource::AtomicFileWriter writer = openOutput(newFileLocation);
        std::ofstream& outFile = writer.stream();

        const bool isVorbis = (audioData.compressionFormat == resource::AudioCompressionFormat::Vorbis);

        resource::VfAudioHeader header;
        header.fileType = static_cast<uint8_t>(audioData.headerFileType);
        header.versionMajor = AssetFormatVersion::major;
        header.versionMinor = AssetFormatVersion::minor;
        header.versionPatch = AssetFormatVersion::patch;
        header.compressionFormat = static_cast<uint8_t>(audioData.compressionFormat);
        header.loadType = static_cast<uint8_t>(audioData.loadType);
        header.sampleRate = audioData.sampleRate;
        header.channels = audioData.channels;
        header.frames = audioData.frames;
        header.totalDurationSeconds = audioData.totalDurationInSeconds;
        header.dataSize = isVorbis
            ? static_cast<uint32_t>(audioData.compressedData.size())
            : static_cast<uint32_t>(audioData.data.size() * sizeof(short));

        resource::writeVfAudioHeader(outFile, header);

        if (isVorbis)
        {
            // Write compressed Vorbis data as raw bytes (opaque blob)
            outFile.write(reinterpret_cast<const char*>(audioData.compressedData.data()), header.dataSize);
        }
        else
        {
            // Write PCM data with endian conversion
            resource::endian::writeVectorLE<short>(outFile, audioData.data);
        }

        finishOutput(std::move(writer));
    }
}
