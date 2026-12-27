#pragma once

#include "vgmb/IArchivePlugin.hpp"

#include <memory>

namespace vgmb {

// Reads CRI Middleware CPK archives, including encrypted tables, TOC/ITOC layouts, and CRILAYLA compression.
class CpkArchivePlugin : public IArchivePlugin {
public:
    // Creates an unmounted CPK archive plugin.
    CpkArchivePlugin();
    // Unmounts the CPK and frees internal state.
    ~CpkArchivePlugin() override;

    CpkArchivePlugin(const CpkArchivePlugin&) = delete;
    CpkArchivePlugin& operator=(const CpkArchivePlugin&) = delete;

    // Returns the plugin's display name.
    std::string name() const override { return "CRI CPK"; }
    // Returns true if inputPath looks like a valid .cpk archive file.
    bool canHandle(const std::filesystem::path& inputPath) const override;
    // Opens the CPK archive and parses its file index tables.
    bool mount(const std::filesystem::path& inputPath,
               const MountOptions& options = {}) override;
    // Lists all virtual file paths inside the CPK.
    std::vector<std::string> listFiles() const override;
    // Extracts one file from the CPK into tempDir.
    std::filesystem::path extractFile(const std::string& virtualPath,
                                      const std::filesystem::path& tempDir) override;
    // Closes the CPK file handle and clears the index.
    void unmount() override;

    // Reports that CPK entries support direct byte-range reads.
    bool supportsRandomAccess() const override { return true; }
    // Returns the uncompressed byte size of a CPK entry.
    uint64_t getFileSize(const std::string& virtualPath) const override;
    // Reads a range of uncompressed bytes from a CPK entry.
    size_t readFileRange(const std::string& virtualPath,
                         uint64_t offset,
                         uint8_t* dst,
                         size_t length) override;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace vgmb
