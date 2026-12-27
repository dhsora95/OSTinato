#pragma once

#include "vgmb/IArchivePlugin.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace vgmb {

// Represents one embedded .wem audio slice located inside a .pck, .wsp, or .bnk container.
struct ContainerSliceEntry {
    std::string name; // Relative virtual filename (e.g., "123456.wem" or "BGM_000.wem")
    uint64_t offset = 0;
    uint64_t size = 0;
};

using RangeReadCallback = std::function<size_t(uint64_t offset, uint8_t* dst, size_t length)>;

// Parses a Wwise AKPK (.pck) container index into embedded stream entries.
bool ParseWwisePckIndex(const RangeReadCallback& readAt,
                        uint64_t totalSize,
                        std::vector<ContainerSliceEntry>& outEntries);

// Parses a PlatinumGames .wsp container (AKPK-wrapped or concatenated RIFF/RIFX WAVE streams).
bool ParsePlatinumWspIndex(const RangeReadCallback& readAt,
                           uint64_t totalSize,
                           const std::string& baseStem,
                           std::vector<ContainerSliceEntry>& outEntries);

// Parses a Wwise .bnk soundbank's DIDX/DATA chunks to list embedded .wem audio streams.
bool ParseWwiseBnkIndex(const RangeReadCallback& readAt,
                        uint64_t totalSize,
                        std::vector<ContainerSliceEntry>& outEntries);

// Standalone archive plugin for Wwise .pck, PlatinumGames .wsp, and .bnk containers.
class WwiseContainerArchivePlugin : public IArchivePlugin {
public:
    // Creates an unmounted Wwise container plugin.
    WwiseContainerArchivePlugin();
    // Unmounts the container and releases its file handle.
    ~WwiseContainerArchivePlugin() override;

    WwiseContainerArchivePlugin(const WwiseContainerArchivePlugin&) = delete;
    WwiseContainerArchivePlugin& operator=(const WwiseContainerArchivePlugin&) = delete;

    // Returns the plugin's display name.
    std::string name() const override { return "Wwise PCK/WSP/BNK"; }
    // Returns true if inputPath is a .pck, .wsp, or .bnk file.
    bool canHandle(const std::filesystem::path& inputPath) const override;
    // Opens the container and parses its embedded stream index.
    bool mount(const std::filesystem::path& inputPath,
               const MountOptions& options = {}) override;
    // Lists the virtual filenames of all embedded audio slices.
    std::vector<std::string> listFiles() const override;
    // Extracts an embedded slice into tempDir.
    std::filesystem::path extractFile(const std::string& virtualPath,
                                      const std::filesystem::path& tempDir) override;
    // Closes the container file and clears the slice index.
    void unmount() override;

    // Reports that slices support direct byte-range reads.
    bool supportsRandomAccess() const override { return true; }
    // Returns the byte size of an embedded slice.
    uint64_t getFileSize(const std::string& virtualPath) const override;
    // Reads a range of bytes from an embedded slice.
    size_t readFileRange(const std::string& virtualPath,
                         uint64_t offset,
                         uint8_t* dst,
                         size_t length) override;
    // Returns the container filename and starting byte offset of an embedded slice.
    bool getContainerSliceInfo(const std::string& virtualPath,
                               std::string& outContainerFilename,
                               uint64_t& outSliceOffset) const override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace vgmb
