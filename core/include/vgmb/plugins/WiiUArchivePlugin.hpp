#pragma once

#include "vgmb/IArchivePlugin.hpp"

#include <memory>

namespace vgmb {

// Reads encrypted Wii U disc images (.wud and compressed .wux) using external title/common keys.
class WiiUArchivePlugin : public IArchivePlugin {
public:
    // Creates an unmounted Wii U archive plugin.
    WiiUArchivePlugin();
    // Unmounts the disc image and releases internal state.
    ~WiiUArchivePlugin() override;

    // Returns the plugin's display name.
    std::string name() const override { return "Wii U (WUD/WUX)"; }
    // Returns true if inputPath has a .wud or .wux extension.
    bool canHandle(const std::filesystem::path& inputPath) const override;
    // Opens the disc image, decrypts its partition table, and indexes game files.
    bool mount(const std::filesystem::path& inputPath,
               const MountOptions& options = {}) override;
    // Lists all virtual paths found inside the disc image's partitions.
    std::vector<std::string> listFiles() const override;
    // Decrypts and writes a virtual file from the disc image into tempDir.
    std::filesystem::path extractFile(const std::string& virtualPath,
                                      const std::filesystem::path& tempDir) override;
    // Closes the disc image and clears cached decryption state.
    void unmount() override;

    // Reports that disc image entries support direct byte-range decryption/reading.
    bool supportsRandomAccess() const override { return true; }
    // Returns the byte size of a file inside the disc image.
    uint64_t getFileSize(const std::string& virtualPath) const override;
    // Reads and decrypts a range of bytes from a file inside the disc image.
    size_t readFileRange(const std::string& virtualPath,
                         uint64_t offset,
                         uint8_t* dst,
                         size_t length) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace vgmb