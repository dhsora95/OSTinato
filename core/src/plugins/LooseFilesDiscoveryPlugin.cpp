#include "vgmb/plugins/LooseFilesDiscoveryPlugin.hpp"
#include "vgmb/AudioProber.hpp"
#include "../InternalUtils.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <unordered_map>

namespace vgmb {

namespace {

// Wraps a single playable audio file or subsong into a Single-mode DiscoveredSong.
DiscoveredSong makeSingleSong(const std::string& virtualPath,
                              const std::string& filename,
                              int subsong,
                              const AudioMetadata& info) {
    DiscoveredSong song{};

    std::string title = std::filesystem::path(filename).stem().string();
    if (subsong > 0) {
        std::string subLabel = !info.streamName.empty()
                                   ? internal::sanitizeFilename(info.streamName)
                                   : ("#" + std::to_string(subsong));
        title += "_" + subLabel;
    }

    song.manifest.title      = title;
    song.manifest.mode       = PlayMode::Single;
    song.manifest.sampleRate = info.sampleRate;
    song.manifest.loopStart  = info.hasLoop ? info.loopStart : 0;
    song.manifest.loopEnd    = info.hasLoop ? info.loopEnd : info.numSamples;

    std::string archiveAudioPath = "raw/" + filename;
    Variant v{};
    v.id            = "main";
    v.file          = archiveAudioPath;
    v.subsong       = subsong;
    v.totalChannels = info.channels;
    v.numSamples    = info.numSamples;
    v.hasLoop       = info.hasLoop;
    v.loopStart     = info.hasLoop ? info.loopStart : 0;
    v.loopEnd       = info.hasLoop ? info.loopEnd : info.numSamples;
    song.manifest.variants.push_back(std::move(v));
    song.sources.push_back(DiscoveredVariantSource{"main", virtualPath, subsong});

    return song;
}

} // namespace

// Returns true whenever the mounted archive contains at least one file.
bool LooseFilesDiscoveryPlugin::canHandle(const IArchivePlugin& archive) const {
    return !archive.listFiles().empty();
}

// Scans all files with supported audio extensions and creates one Single song per playable subsong.
std::vector<DiscoveredSong> LooseFilesDiscoveryPlugin::discover(
    IArchivePlugin& archive,
    const std::filesystem::path& tempDir) {
    std::vector<DiscoveredSong> songs;
    std::unordered_map<std::string, size_t> extCounts;

    const auto& files = archive.listFiles();
    size_t candidates = 0;

    std::cout << "[Discovery] libvgmstream formats loaded: "
              << GetSupportedAudioExtensions().size() << "\n";

    // Iterate through every file, count extensions, and probe candidate audio files.
    for (const auto& virtualPath : files) {
        std::filesystem::path vPath(virtualPath);
        std::string ext = internal::toLower(vPath.extension().string());
        extCounts[ext.empty() ? "(none)" : ext]++;

        if (!internal::shouldProbeAudioFile(vPath)) {
            continue;
        }

        ++candidates;

        // Print the first 5 candidate headers to verify decryption & magic bytes
        if (candidates <= 5 && archive.supportsRandomAccess()) {
            uint8_t hdr[16]{};
            size_t got = archive.readFileRange(virtualPath, 0, hdr, sizeof(hdr));
            std::cout << "  [Probe #" << candidates << "] " << virtualPath
                      << " (size=" << archive.getFileSize(virtualPath)
                      << ", read=" << got << ") hex=";
            for (size_t i = 0; i < got; ++i) {
                std::cout << std::hex << std::setw(2) << std::setfill('0')
                          << static_cast<int>(hdr[i]);
            }
            std::cout << std::dec << " ascii=\"";
            for (size_t i = 0; i < got; ++i) {
                char c = static_cast<char>(hdr[i]);
                std::cout << (std::isprint(static_cast<unsigned char>(c)) ? c : '.');
            }
            std::cout << "\"\n";
        }

        // Probe all playable subsongs and emit each as a standalone song.
        std::string filename = vPath.filename().string();
        internal::probeArchiveFileSubsongs(
            archive, virtualPath, tempDir,
            [&](int subsong, AudioMetadata&& meta) {
                songs.push_back(makeSingleSong(virtualPath, filename, subsong, meta));
            });
    }

    std::cout << "[Discovery] Probed " << candidates << " candidate(s) out of "
              << files.size() << " file(s).\n";

    // Print the 10 most common file extensions to help diagnose unexpected archives.
    std::vector<std::pair<std::string, size_t>> sortedExts(extCounts.begin(), extCounts.end());
    std::sort(sortedExts.begin(), sortedExts.end(),
              [](const auto& a, const auto& b) { return a.second > b.second; });
    std::cout << "[Discovery] Top extensions in archive:";
    for (size_t i = 0; i < std::min<size_t>(10, sortedExts.size()); ++i) {
        std::cout << " " << sortedExts[i].first << "(" << sortedExts[i].second << ")";
    }
    std::cout << "\n";

    return songs;
}

} // namespace vgmb
