#pragma once

#include "vgmb/IArchivePlugin.hpp"

#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace vgmb {

// Wraps a mounted archive to transparently expose files inside nested .cpk, .pck, and .wsp containers.
class NestedContainerArchive : public IArchivePlugin {
public:
    // Creates an empty wrapper archive.
    NestedContainerArchive();
    // Unmounts child containers and clears mappings on destruction.
    ~NestedContainerArchive() override;

    NestedContainerArchive(const NestedContainerArchive&) = delete;
    NestedContainerArchive& operator=(const NestedContainerArchive&) = delete;

    // Wraps an already-mounted archive (without taking ownership) and indexes nested containers.
    bool wrap(IArchivePlugin* inner, const std::filesystem::path& sourcePath = {});

    // Returns the wrapped archive's display name.
    std::string name() const override;
    // Always returns false because NestedContainerArchive wraps another mounted plugin.
    bool canHandle(const std::filesystem::path& inputPath) const override;
    // Always returns false; call wrap() instead.
    bool mount(const std::filesystem::path& inputPath,
               const MountOptions& options = {}) override;
    // Returns all virtual paths including expanded entries from nested containers.
    std::vector<std::string> listFiles() const override;
    // Extracts a passthrough file or nested container slice into tempDir.
    std::filesystem::path extractFile(const std::string& virtualPath,
                                      const std::filesystem::path& tempDir) override;
    // Unmounts all child containers and the wrapped inner archive.
    void unmount() override;

    // Returns true if the wrapped inner archive supports random-access byte reads.
    bool supportsRandomAccess() const override;
    // Returns the byte size of a passthrough file or nested container slice.
    uint64_t getFileSize(const std::string& virtualPath) const override;
    // Reads a range of bytes from a passthrough file or nested container slice.
    size_t readFileRange(const std::string& virtualPath,
                         uint64_t offset,
                         uint8_t* dst,
                         size_t length) override;
    // Returns the owning container filename and byte offset if virtualPath is a slice.
    bool getContainerSliceInfo(const std::string& virtualPath,
                               std::string& outContainerFilename,
                               uint64_t& outSliceOffset) const override;

private:
    struct MappedEntry {
        IArchivePlugin* owner = nullptr;
        std::string ownerVirtualPath;
        uint64_t sliceOffset = 0;
        uint64_t sliceSize = 0;
        bool isSlice = false;
    };

    void expandContainerOrPassthrough(IArchivePlugin* owner,
                                      const std::string& ownerVirtualPath,
                                      const std::string& exposedPrefix);

    IArchivePlugin* inner_ = nullptr;
    std::vector<std::unique_ptr<IArchivePlugin>> childArchives_;
    std::vector<std::string> fileList_;
    std::unordered_map<std::string, MappedEntry> entries_;
};

} // namespace vgmb
