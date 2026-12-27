#pragma once

#include "vgmb/ISongDiscoveryPlugin.hpp"

#include <filesystem>

namespace vgmb {

// Discovers Wwise interactive music tracks using HIRC metadata, falling back to generic probing when unavailable.
class WwiseDiscoveryPlugin : public ISongDiscoveryPlugin {
public:
    // Stores the original archive path on disk so sibling .bnk/.wai files can also be located.
    explicit WwiseDiscoveryPlugin(std::filesystem::path sourcePath = {});

    // Returns the plugin's display name.
    std::string name() const override { return "Wwise Interactive Music"; }

    // Returns true if the archive contains Wwise soundbanks or stream files.
    bool canHandle(const IArchivePlugin& archive) const override;

    // Parses Wwise music hierarchy data and groups audio files into playable songs.
    std::vector<DiscoveredSong> discover(
        IArchivePlugin& archive,
        const std::filesystem::path& tempDir) override;

private:
    std::filesystem::path sourcePath_;
};

} // namespace vgmb
