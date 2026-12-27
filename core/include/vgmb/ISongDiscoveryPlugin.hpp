#pragma once
#include <string>
#include <vector>
#include "vgmb/IArchivePlugin.hpp"
#include "vgmb/Manifest.hpp"

namespace vgmb {

// Points to the archive file and subsong backing one variant of a discovered song.
struct DiscoveredVariantSource {
    std::string id;          // e.g., "main", "quiet", "dynamic"
    std::string virtualPath; // Path inside the mounted IArchivePlugin
    int subsong = 0;
};

// Pairs a generated song manifest with the archive paths needed to pack its audio files.
struct DiscoveredSong {
    Manifest manifest; // Ready-to-serialize metadata (title, mode, sampleRate, loops, variants)
    std::vector<DiscoveredVariantSource> sources; // Where to pull the raw files from
};

// Common interface for plugins that automatically detect and group songs inside an archive.
class ISongDiscoveryPlugin {
public:
    // Virtual destructor for safe cleanup through base pointers.
    virtual ~ISongDiscoveryPlugin() = default;

    // Returns the plugin's display name.
    virtual std::string name() const = 0;

    // Returns true if this plugin recognizes the layout of the mounted archive.
    virtual bool canHandle(const IArchivePlugin& archive) const = 0;

    // Scans the archive and returns all discovered songs and their source locations.
    virtual std::vector<DiscoveredSong> discover(
        IArchivePlugin& archive,
        const std::filesystem::path& tempDir) = 0;
};

} // namespace vgmb