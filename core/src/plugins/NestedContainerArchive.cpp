#include "vgmb/plugins/NestedContainerArchive.hpp"
#include "vgmb/plugins/CpkArchivePlugin.hpp"
#include "vgmb/plugins/WwiseContainerArchivePlugin.hpp"
#include "../InternalUtils.hpp"

#include <algorithm>

namespace vgmb {

// Constructs an empty NestedContainerArchive.
NestedContainerArchive::NestedContainerArchive() = default;
// Unmounts all nested containers and clears entry mappings.
NestedContainerArchive::~NestedContainerArchive() { unmount(); }

// If ownerVirtualPath is a .pck or .wsp container, exposes its inner slices; otherwise maps it directly.
void NestedContainerArchive::expandContainerOrPassthrough(IArchivePlugin* owner,
                                                          const std::string& ownerVirtualPath,
                                                          const std::string& exposedPrefix) {
    std::filesystem::path vp(ownerVirtualPath);
    std::string ext = internal::toLower(vp.extension().string());

    // Try parsing .pck/.wsp containers via random-access reads and register each slice.
    if ((ext == ".pck" || ext == ".wsp") && owner->supportsRandomAccess()) {
        uint64_t totalSize = owner->getFileSize(ownerVirtualPath);
        if (totalSize >= 12) {
            RangeReadCallback readCb = [owner, &ownerVirtualPath](uint64_t off, uint8_t* dst, size_t len) -> size_t {
                return owner->readFileRange(ownerVirtualPath, off, dst, len);
            };

            std::vector<ContainerSliceEntry> slices;
            bool ok = false;
            if (ext == ".pck") {
                ok = ParseWwisePckIndex(readCb, totalSize, slices);
            } else {
                ok = ParsePlatinumWspIndex(readCb, totalSize, vp.stem().string(), slices);
            }

            if (ok && !slices.empty()) {
                for (const auto& s : slices) {
                    std::string exposed = exposedPrefix + "/" + s.name;
                    fileList_.push_back(exposed);
                    entries_.emplace(std::move(exposed), MappedEntry{
                        owner,
                        ownerVirtualPath,
                        s.offset,
                        s.size,
                        true
                    });
                }
                return;
            }
        }
    }

    // Register the file unchanged when it is not a recognized nested container.
    fileList_.push_back(exposedPrefix);
    entries_.emplace(exposedPrefix, MappedEntry{
        owner,
        ownerVirtualPath,
        0,
        0,
        false
    });
}

// Wraps an already-mounted archive and expands nested .cpk, .pck, and .wsp files inside it.
bool NestedContainerArchive::wrap(IArchivePlugin* inner, const std::filesystem::path& sourcePath) {
    unmount();
    inner_ = inner;
    if (!inner_) return false;

    std::error_code ec;
    bool sourceIsDir = !sourcePath.empty() && std::filesystem::is_directory(sourcePath, ec);

    // Mount any .cpk files found in a folder source and expand all nested .pck/.wsp containers.
    const auto innerFiles = inner_->listFiles();
    for (const auto& vp : innerFiles) {
        std::string ext = internal::toLower(std::filesystem::path(vp).extension().string());

        if (sourceIsDir && ext == ".cpk") {
            std::filesystem::path diskCpk = sourcePath / std::filesystem::path(vp);
            auto cpk = std::make_unique<CpkArchivePlugin>();
            if (cpk->canHandle(diskCpk) && cpk->mount(diskCpk)) {
                IArchivePlugin* cpkPtr = cpk.get();
                childArchives_.push_back(std::move(cpk));
                for (const auto& childFile : cpkPtr->listFiles()) {
                    expandContainerOrPassthrough(cpkPtr, childFile, vp + "/" + childFile);
                }
                continue;
            }
        }

        expandContainerOrPassthrough(inner_, vp, vp);
    }

    return true;
}

// Returns the wrapped archive's display name.
std::string NestedContainerArchive::name() const {
    return inner_ ? inner_->name() : "NestedContainerArchive";
}

// Always returns false because this wrapper is initialized via wrap().
bool NestedContainerArchive::canHandle(const std::filesystem::path& /*inputPath*/) const {
    return false;
}

// Always returns false because this wrapper is initialized via wrap().
bool NestedContainerArchive::mount(const std::filesystem::path& /*inputPath*/,
                                   const MountOptions& /*options*/) {
    return false;
}

// Returns all exposed virtual file paths, including sliced entries from nested containers.
std::vector<std::string> NestedContainerArchive::listFiles() const {
    return fileList_;
}

// Extracts either a passthrough file or a sliced byte range into tempDir.
std::filesystem::path NestedContainerArchive::extractFile(const std::string& virtualPath,
                                                          const std::filesystem::path& tempDir) {
    auto it = entries_.find(virtualPath);
    if (it == entries_.end() || !it->second.owner) return {};

    const MappedEntry& entry = it->second;
    if (!entry.isSlice) {
        return entry.owner->extractFile(entry.ownerVirtualPath, tempDir);
    }

    return internal::extractRangeToTempFile(
        virtualPath, tempDir, "nest_", entry.sliceSize,
        [&entry](uint64_t off, uint8_t* dst, size_t len) {
            return entry.owner->readFileRange(entry.ownerVirtualPath,
                                              entry.sliceOffset + off, dst, len);
        });
}

// Unmounts all nested child archives and the wrapped inner archive.
void NestedContainerArchive::unmount() {
    entries_.clear();
    fileList_.clear();
    for (auto& child : childArchives_) {
        if (child) child->unmount();
    }
    childArchives_.clear();
    if (inner_) {
        inner_->unmount();
        inner_ = nullptr;
    }
}

// Returns true when the wrapped inner archive supports random-access reads.
bool NestedContainerArchive::supportsRandomAccess() const {
    return inner_ && inner_->supportsRandomAccess();
}

// Returns the byte size of the requested file or nested container slice.
uint64_t NestedContainerArchive::getFileSize(const std::string& virtualPath) const {
    auto it = entries_.find(virtualPath);
    if (it == entries_.end() || !it->second.owner) return 0;
    const MappedEntry& entry = it->second;
    if (entry.isSlice) return entry.sliceSize;
    return entry.owner->getFileSize(entry.ownerVirtualPath);
}

// Reads a range of bytes from the owning archive, shifted by the slice offset when applicable.
size_t NestedContainerArchive::readFileRange(const std::string& virtualPath,
                                             uint64_t offset,
                                             uint8_t* dst,
                                             size_t length) {
    if (!dst || length == 0) return 0;
    auto it = entries_.find(virtualPath);
    if (it == entries_.end() || !it->second.owner) return 0;

    const MappedEntry& entry = it->second;
    if (!entry.isSlice) {
        return entry.owner->readFileRange(entry.ownerVirtualPath, offset, dst, length);
    }

    if (offset >= entry.sliceSize) return 0;
    size_t toRead = static_cast<size_t>(std::min<uint64_t>(length, entry.sliceSize - offset));
    return entry.owner->readFileRange(entry.ownerVirtualPath,
                                      entry.sliceOffset + offset,
                                      dst,
                                      toRead);
}

// Reports the parent container filename and byte offset if virtualPath refers to a slice.
bool NestedContainerArchive::getContainerSliceInfo(const std::string& virtualPath,
                                                   std::string& outContainerFilename,
                                                   uint64_t& outSliceOffset) const {
    auto it = entries_.find(virtualPath);
    if (it == entries_.end() || !it->second.isSlice) return false;
    outContainerFilename = std::filesystem::path(it->second.ownerVirtualPath).filename().string();
    outSliceOffset = it->second.sliceOffset;
    return true;
}

} // namespace vgmb
