#pragma once
#include <memory>
#include "vgmb/IArchivePlugin.hpp"

namespace vgmb {

// Archive plugin that reads standard ZIP files using miniz.
class ZipArchivePlugin : public IArchivePlugin {
public:
    // Creates an unmounted ZIP archive plugin.
    ZipArchivePlugin();
    // Closes the open ZIP archive on destruction.
    ~ZipArchivePlugin() override;

    // Returns the plugin's display name.
    std::string name() const override { return "ZIP (miniz)"; }
    // Returns true if inputPath is a .zip file.
    bool canHandle(const std::filesystem::path& inputPath) const override;
    // Opens the ZIP file and lists its file entries.
    bool mount(const std::filesystem::path& inputPath,
               const MountOptions& options = {}) override;
    // Returns the virtual paths of all non-directory entries in the ZIP.
    std::vector<std::string> listFiles() const override;
    // Extracts a single entry from the ZIP into tempDir.
    std::filesystem::path extractFile(const std::string& virtualPath,
                                      const std::filesystem::path& tempDir) override;
    // Closes the ZIP archive and clears the entry list.
    void unmount() override;

private:
    struct Impl; // Keeps <miniz.h> hidden inside the .cpp file
    std::unique_ptr<Impl> impl_;
};

} // namespace vgmb