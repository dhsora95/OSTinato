#pragma once

#include "vgmb/Manifest.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace vgmb {

// Describes where an entry lives inside a .vgmb ZIP bundle.
struct BundleEntryLocation {
    uint64_t dataOffset = 0; // Absolute byte offset of file payload inside the .vgmb file (valid when isStored == true)
    uint64_t size = 0;
    bool isStored = false;   // True if entry uses STORE (MZ_NO_COMPRESSION) for zero-copy random access
};

// Reads manifests and audio entries from a .vgmb bundle file.
class BundleReader {
public:
    // Creates a closed BundleReader.
    BundleReader();
    // Closes the open bundle if needed.
    ~BundleReader();

    BundleReader(const BundleReader&) = delete;
    BundleReader& operator=(const BundleReader&) = delete;
    // Allows moving ownership of an open BundleReader.
    BundleReader(BundleReader&&) noexcept;
    BundleReader& operator=(BundleReader&&) noexcept;

    // Opens a .vgmb bundle file and parses its manifest.json.
    bool open(const std::filesystem::path& bundlePath);
    // Closes the open bundle and clears cached metadata.
    void close();
    // Returns true if a bundle is currently open.
    bool isOpen() const;

    // Returns the disk path of the open bundle.
    const std::filesystem::path& path() const;
    // Returns the parsed manifest metadata of the open bundle.
    const Manifest& manifest() const;

    // Lists all file paths stored in the bundle.
    std::vector<std::string> listEntries() const;
    // Returns true if the bundle contains the given entry path.
    bool hasEntry(const std::string& entryPath) const;
    // Returns size and raw offset info for an entry, if present.
    std::optional<BundleEntryLocation> getEntryLocation(const std::string& entryPath) const;

    // Reads a bundle entry as a UTF-8 text string.
    std::optional<std::string> readEntryText(const std::string& entryPath) const;
    // Reads a bundle entry's raw bytes into outBuf.
    bool readEntryToBuffer(const std::string& entryPath, std::vector<uint8_t>& outBuf) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace vgmb
