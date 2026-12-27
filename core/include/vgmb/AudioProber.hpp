#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <unordered_set>

namespace vgmb {

class IArchivePlugin;

// Basic technical info extracted from an audio file or subsong.
struct AudioMetadata {
    int sampleRate = 0;
    int channels = 0;
    int64_t numSamples = 0;
    bool hasLoop = false;
    int64_t loopStart = 0;
    int64_t loopEnd = 0;
    int subsongCount = 1;
    std::string streamName;
};

// Probes an audio file on disk using libvgmstream.
std::optional<AudioMetadata> ProbeAudio(const std::filesystem::path& filePath,
                                        int subsong = 0);

// Probes an audio file directly inside a mounted archive without writing a temp file.
std::optional<AudioMetadata> ProbeAudio(IArchivePlugin& archive,
                                        const std::string& virtualPath,
                                        int subsong = 0);

// Returns all lowercase file extensions (with leading dots) supported by libvgmstream.
const std::unordered_set<std::string>& GetSupportedAudioExtensions();

} // namespace vgmb