#pragma once
#include "vgmb/ISongDiscoveryPlugin.hpp"

namespace vgmb {

// Generic fallback discovery plugin that treats every playable audio file/subsong as a song.
class LooseFilesDiscoveryPlugin : public ISongDiscoveryPlugin {
public:
    // Returns the plugin's display name.
    std::string name() const override { return "Loose Files (Generic)"; }

    // Always returns true because this plugin works on any mounted archive.
    bool canHandle(const IArchivePlugin& archive) const override;

    // Scans all supported audio files and returns one discovered song per playable track.
    std::vector<DiscoveredSong> discover(
        IArchivePlugin& archive,
        const std::filesystem::path& tempDir) override;
};

} // namespace vgmb