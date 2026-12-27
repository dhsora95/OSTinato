#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace vgmb {

// Optional settings passed when mounting an archive (such as a decryption key file).
struct MountOptions {
    std::filesystem::path keyFilePath;
};

// Common interface implemented by all archive/container readers.
class IArchivePlugin {
public:
    // Virtual destructor for safe cleanup through base pointers.
    virtual ~IArchivePlugin() = default;

    // Returns the plugin's display name.
    virtual std::string name() const = 0;
    // Returns true if this plugin can open the given file or folder path.
    virtual bool canHandle(const std::filesystem::path& inputPath) const = 0;
    // Opens the archive at inputPath so its contents can be listed and read.
    virtual bool mount(const std::filesystem::path& inputPath,
                       const MountOptions& options = {}) = 0;
    // Returns the virtual paths of all files inside the mounted archive.
    virtual std::vector<std::string> listFiles() const = 0;
    // Extracts a single file to tempDir and returns its path on disk.
    virtual std::filesystem::path extractFile(const std::string& virtualPath,
                                              const std::filesystem::path& tempDir) = 0;
    // Closes the archive and releases any open resources.
    virtual void unmount() = 0;

    // Returns true if this plugin supports reading byte ranges without extracting whole files.
    virtual bool supportsRandomAccess() const { return false; }

    // Returns the byte size of a virtual file (0 if unsupported or missing).
    virtual uint64_t getFileSize(const std::string& /*virtualPath*/) const {
        return 0;
    }

    // Reads up to length bytes from a virtual file starting at offset into dst.
    virtual size_t readFileRange(const std::string& /*virtualPath*/,
                                 uint64_t /*offset*/,
                                 uint8_t* /*dst*/,
                                 size_t /*length*/) {
        return 0;
    }

    // Returns the parent container filename and byte offset if this entry is a slice inside another file.
    virtual bool getContainerSliceInfo(const std::string& /*virtualPath*/,
                                       std::string& /*outContainerFilename*/,
                                       uint64_t& /*outSliceOffset*/) const {
        return false;
    }
};

} // namespace vgmb