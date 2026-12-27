#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

extern "C" {
#include <vgmstream.h>
}

namespace vgmb {

class IArchivePlugin;

// Creates a libvgmstream STREAMFILE backed by a mounted archive, optionally buffered for smoother reading.
STREAMFILE* CreateArchiveStreamFile(IArchivePlugin& archive,
                                    const std::string& virtualPath,
                                    bool buffered = true);

// Creates a libvgmstream STREAMFILE restricted to a byte range inside a file on disk (ideal for uncompressed ZIP entries).
STREAMFILE* CreateRangeStreamFile(const std::filesystem::path& filePath,
                                  uint64_t startOffset,
                                  uint64_t size,
                                  const std::string& virtualName,
                                  bool buffered = true);

// Creates a libvgmstream STREAMFILE backed by a shared in-memory byte buffer.
STREAMFILE* CreateMemoryStreamFile(std::shared_ptr<const std::vector<uint8_t>> buffer,
                                   const std::string& virtualName);

} // namespace vgmb
