#pragma once

#include "vgmb/IArchivePlugin.hpp"

namespace vgmb {

// Archive plugin that exposes a regular folder on disk as a virtual archive.
class FolderArchivePlugin : public IArchivePlugin {
public:
    // Returns the plugin's display name.
    std::string name() const override { return "Folder"; }
    // Returns true if inputPath is an existing directory.
    bool canHandle(const std::filesystem::path& inputPath) const override;
    // Recursively indexes all files inside the directory.
    bool mount(const std::filesystem::path& inputPath,
               const MountOptions& options = {}) override;
    // Returns relative paths of all files found in the folder.
    std::vector<std::string> listFiles() const override;
    // Returns the direct path on disk for the requested file (no copy needed).
    std::filesystem::path extractFile(const std::string& virtualPath,
                                      const std::filesystem::path& tempDir) override;
    // Clears the mounted root path and indexed file list.
    void unmount() override;

    // Reports that folder files can be read directly at arbitrary byte offsets.
    bool supportsRandomAccess() const override { return true; }
    // Returns the byte size of the file on disk.
    uint64_t getFileSize(const std::string& virtualPath) const override;
    // Reads a range of bytes directly from the file on disk.
    size_t readFileRange(const std::string& virtualPath,
                         uint64_t offset,
                         uint8_t* dst,
                         size_t length) override;

private:
    std::filesystem::path rootPath_;
    std::vector<std::string> files_;
};

} // namespace vgmb