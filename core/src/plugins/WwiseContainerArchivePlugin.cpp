#include "vgmb/plugins/WwiseContainerArchivePlugin.hpp"
#include "../InternalUtils.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <unordered_map>

namespace vgmb {

namespace {

using internal::readU16;
using internal::readU32;
using internal::readU64;
using internal::toLower;

// Formats a number as a zero-padded 3-digit string (e.g. 5 -> "005").
std::string zeroPadded3(size_t n) {
    std::ostringstream oss;
    oss << std::setw(3) << std::setfill('0') << n;
    return oss.str();
}

// Reads a null-terminated language name string (UTF-16 or ASCII/UTF-8) from a buffer.
std::string readLangString(const std::vector<uint8_t>& buf, size_t offset, bool bigEndian) {
    if (offset >= buf.size()) return {};
    // Detect UTF-16 vs ASCII/UTF-8
    bool looksUtf16 = false;
    if (offset + 2 <= buf.size()) {
        if (!bigEndian && buf[offset] != 0 && buf[offset + 1] == 0) {
            looksUtf16 = true;
        } else if (bigEndian && buf[offset] == 0 && buf[offset + 1] != 0) {
            looksUtf16 = true;
        }
    }

    std::string out;
    if (looksUtf16) {
        for (size_t i = offset; i + 1 < buf.size(); i += 2) {
            uint16_t ch = readU16(buf.data() + i, bigEndian);
            if (ch == 0) break;
            if (ch < 128) out.push_back(static_cast<char>(ch));
            else out.push_back('_');
        }
    } else {
        for (size_t i = offset; i < buf.size(); ++i) {
            if (buf[i] == 0) break;
            out.push_back(static_cast<char>(buf[i]));
        }
    }
    return out;
}

} // namespace

// Parses a Wwise AKPK (.pck) header and populates outEntries with embedded banks and streams.
bool ParseWwisePckIndex(const RangeReadCallback& readAt,
                        uint64_t totalSize,
                        std::vector<ContainerSliceEntry>& outEntries) {
    outEntries.clear();
    if (!readAt || totalSize < 0x18) return false;

    // Read the initial header and verify the AKPK signature.
    uint8_t hdr[0x1C]{};
    size_t hdrRead = std::min<uint64_t>(totalSize, sizeof(hdr));
    if (readAt(0, hdr, hdrRead) < 0x18) return false;
    if (std::memcmp(hdr, "AKPK", 4) != 0) return false;

    // Detect byte order from the version field (falling back to checking header size sanity).
    uint32_t verLE = readU32(hdr + 0x08, false);
    bool bigEndian = false;
    if (verLE == 1u) {
        bigEndian = false;
    } else if (verLE == 0x01000000u) {
        bigEndian = true;
    } else {
        // Fallback heuristic: check if headerSize looks plausible
        uint32_t hLE = readU32(hdr + 0x04, false);
        uint32_t hBE = readU32(hdr + 0x04, true);
        bigEndian = (hBE > 0 && hBE < totalSize && (hLE == 0 || hLE > totalSize));
    }

    // Read section sizes and check whether an optional 4th externals table is present.
    uint32_t headerSize = readU32(hdr + 0x04, bigEndian);
    uint32_t langMapSize = readU32(hdr + 0x0C, bigEndian);
    uint32_t bnkTableSize = readU32(hdr + 0x10, bigEndian);
    uint32_t wemTableSize = readU32(hdr + 0x14, bigEndian);

    uint64_t headerTotalBytes = 8ULL + static_cast<uint64_t>(headerSize);
    if (headerSize < 16 || headerTotalBytes > totalSize) return false;

    uint64_t sum3 = 16ULL + uint64_t(langMapSize) + uint64_t(bnkTableSize) + uint64_t(wemTableSize);
    uint32_t extTableSize = 0;
    size_t langMapOffset = 0x18;
    if (sum3 != headerSize) {
        if (hdrRead < 0x1C) return false;
        extTableSize = readU32(hdr + 0x18, bigEndian);
        langMapOffset = 0x1C;
        uint64_t sum4 = 20ULL + uint64_t(langMapSize) + uint64_t(bnkTableSize) +
                        uint64_t(wemTableSize) + uint64_t(extTableSize);
        if (sum4 > headerSize) return false;
    }

    std::vector<uint8_t> fullHeader(static_cast<size_t>(headerTotalBytes));
    if (readAt(0, fullHeader.data(), fullHeader.size()) != fullHeader.size()) return false;

    // Parse language ID -> name mappings so localized streams can be prefixed.
    std::unordered_map<uint32_t, std::string> langNames;
    if (langMapSize >= 4 && langMapOffset + langMapSize <= fullHeader.size()) {
        uint32_t langCount = readU32(fullHeader.data() + langMapOffset, bigEndian);
        size_t pos = langMapOffset + 4;
        for (uint32_t i = 0; i < langCount; ++i) {
            if (pos + 8 > langMapOffset + langMapSize) break;
            uint32_t strRel = readU32(fullHeader.data() + pos, bigEndian);
            uint32_t langId = readU32(fullHeader.data() + pos + 4, bigEndian);
            pos += 8;
            if (strRel < langMapSize) {
                std::string lname = readLangString(fullHeader, langMapOffset + strRel, bigEndian);
                if (!lname.empty()) {
                    langNames[langId] = std::move(lname);
                }
            }
        }
    }

    // Builds a unique virtual filename for each entry, prefixing non-SFX languages.
    std::unordered_map<std::string, int> usedNames;
    auto makeEntryName = [&](uint64_t id, uint32_t langId, const char* ext) {
        std::string prefix;
        auto lit = langNames.find(langId);
        if (lit != langNames.end() && !lit->second.empty() && toLower(lit->second) != "sfx") {
            prefix = lit->second + "_";
        }
        std::string base = prefix + std::to_string(id) + ext;
        int& count = usedNames[base];
        ++count;
        if (count == 1) return base;
        return prefix + std::to_string(id) + "_" + std::to_string(count) + ext;
    };

    // Parses a standard 20-byte-per-entry AKPK table (used for both .bnk and .wem sections).
    auto parseStandardTable = [&](size_t tblOff, uint32_t tblSize, const char* ext) {
        if (tblSize < 4 || tblOff + tblSize > fullHeader.size()) return;
        uint32_t count = readU32(fullHeader.data() + tblOff, bigEndian);
        size_t pos = tblOff + 4;
        for (uint32_t i = 0; i < count; ++i) {
            if (pos + 20 > tblOff + tblSize) break;
            const uint8_t* e = fullHeader.data() + pos;
            pos += 20;

            uint32_t id = readU32(e + 0, bigEndian);
            uint32_t blockSize = readU32(e + 4, bigEndian);
            uint32_t fileSize = readU32(e + 8, bigEndian);
            uint32_t offsetBlocks = readU32(e + 12, bigEndian);
            uint32_t langId = readU32(e + 16, bigEndian);

            uint64_t effBlock = blockSize > 0 ? static_cast<uint64_t>(blockSize) : 1ULL;
            uint64_t offset = static_cast<uint64_t>(offsetBlocks) * effBlock;
            if (fileSize == 0 || offset > totalSize || fileSize > totalSize - offset) continue;

            outEntries.push_back(ContainerSliceEntry{
                makeEntryName(id, langId, ext),
                offset,
                static_cast<uint64_t>(fileSize)
            });
        }
    };

    size_t bnkOff = langMapOffset + langMapSize;
    size_t wemOff = bnkOff + bnkTableSize;
    size_t extOff = wemOff + wemTableSize;

    // Extract entries from the bank, stream, and optional 64-bit-ID externals tables.
    parseStandardTable(bnkOff, bnkTableSize, ".bnk");

    parseStandardTable(wemOff, wemTableSize, ".wem");

    if (extTableSize >= 4 && extOff + extTableSize <= fullHeader.size()) {
        uint32_t count = readU32(fullHeader.data() + extOff, bigEndian);
        size_t pos = extOff + 4;
        for (uint32_t i = 0; i < count; ++i) {
            if (pos + 24 > extOff + extTableSize) break;
            const uint8_t* e = fullHeader.data() + pos;
            pos += 24;

            uint64_t id = readU64(e + 0, bigEndian);
            uint32_t blockSize = readU32(e + 8, bigEndian);
            uint32_t fileSize = readU32(e + 12, bigEndian);
            uint32_t offsetBlocks = readU32(e + 16, bigEndian);
            uint32_t langId = readU32(e + 20, bigEndian);

            uint64_t effBlock = blockSize > 0 ? static_cast<uint64_t>(blockSize) : 1ULL;
            uint64_t offset = static_cast<uint64_t>(offsetBlocks) * effBlock;
            if (fileSize == 0 || offset > totalSize || fileSize > totalSize - offset) continue;

            outEntries.push_back(ContainerSliceEntry{
                makeEntryName(id, langId, ".wem"),
                offset,
                static_cast<uint64_t>(fileSize)
            });
        }
    }

    return !outEntries.empty();
}

// Parses a PlatinumGames .wsp container (either AKPK-wrapped or concatenated RIFF/RIFX WAVE files).
bool ParsePlatinumWspIndex(const RangeReadCallback& readAt,
                           uint64_t totalSize,
                           const std::string& baseStem,
                           std::vector<ContainerSliceEntry>& outEntries) {
    outEntries.clear();
    if (!readAt || totalSize < 12) return false;

    // Delegate immediately if the .wsp file actually uses the AKPK header format.
    uint8_t first[12]{};
    if (readAt(0, first, sizeof(first)) != sizeof(first)) return false;

    if (std::memcmp(first, "AKPK", 4) == 0) {
        return ParseWwisePckIndex(readAt, totalSize, outEntries);
    }

    auto isRiffWave = [](const uint8_t* h, bool& outBigEndian) -> bool {
        if (std::memcmp(h, "RIFF", 4) == 0 && std::memcmp(h + 8, "WAVE", 4) == 0) {
            outBigEndian = false;
            return true;
        }
        if (std::memcmp(h, "RIFX", 4) == 0 && std::memcmp(h + 8, "WAVE", 4) == 0) {
            outBigEndian = true;
            return true;
        }
        return false;
    };

    bool firstBE = false;
    if (!isRiffWave(first, firstBE)) return false;

    // Walk consecutive RIFF/RIFX WAVE chunks, skipping any zero-padding between them.
    uint64_t offset = 0;
    size_t index = 0;
    std::vector<uint8_t> padBuf(4096);
    std::string stem = baseStem.empty() ? "stream" : baseStem;

    while (offset + 12 <= totalSize) {
        uint8_t hdr[12]{};
        if (readAt(offset, hdr, sizeof(hdr)) != sizeof(hdr)) break;

        bool bigEndian = false;
        if (!isRiffWave(hdr, bigEndian)) break;

        uint32_t riffSize = readU32(hdr + 4, bigEndian);
        uint64_t entrySize = 8ULL + static_cast<uint64_t>(riffSize);
        if (entrySize < 12 || entrySize > totalSize - offset) break;

        outEntries.push_back(ContainerSliceEntry{
            stem + "_" + zeroPadded3(index++) + ".wem",
            offset,
            entrySize
        });

        uint64_t next = offset + entrySize;
        // Skip arbitrary zero-padding between entries (e.g., 16-byte / 0x800 alignment)
        bool foundNonZero = false;
        while (next < totalSize) {
            size_t chunk = static_cast<size_t>(std::min<uint64_t>(padBuf.size(), totalSize - next));
            size_t got = readAt(next, padBuf.data(), chunk);
            if (got == 0) break;

            size_t nz = 0;
            while (nz < got && padBuf[nz] == 0) ++nz;
            if (nz < got) {
                next += nz;
                foundNonZero = true;
                break;
            }
            next += got;
        }

        if (!foundNonZero) break;
        offset = next;
    }

    return !outEntries.empty();
}

// Scans a Wwise .bnk file's DIDX and DATA chunks to list all embedded .wem audio streams.
bool ParseWwiseBnkIndex(const RangeReadCallback& readAt,
                        uint64_t totalSize,
                        std::vector<ContainerSliceEntry>& outEntries) {
    outEntries.clear();
    if (!readAt || totalSize < 16) return false;

    // Skip an optional 12-byte AKBK wrapper header if present.
    uint64_t pos = 0;
    uint8_t first[12]{};
    if (readAt(0, first, 4) != 4) return false;
    if (std::memcmp(first, "AKBK", 4) == 0) {
        if (totalSize < 24 || readAt(0, first, 12) != 12) return false;
        pos = 12;
    }

    bool foundBkhd = false;
    bool bigEndian = false;

    struct RawDidx {
        uint32_t sourceId = 0;
        uint32_t relOffset = 0;
        uint32_t size = 0;
    };
    std::vector<RawDidx> didxItems;
    uint64_t dataPayloadOffset = 0;
    uint64_t dataPayloadSize = 0;
    bool foundData = false;

    // Walk top-level RIFF-style chunks to detect endianness, read DIDX entries, and locate DATA.
    while (pos + 8 <= totalSize) {
        uint8_t hdr[8]{};
        if (readAt(pos, hdr, 8) != 8) break;

        if (!foundBkhd) {
            if (std::memcmp(hdr, "BKHD", 4) != 0) {
                return false;
            }
            uint32_t szLE = readU32(hdr + 4, false);
            uint32_t szBE = readU32(hdr + 4, true);
            if ((szLE > 0x1000000u && szBE < 0x1000000u) ||
                (uint64_t(szLE) > totalSize - (pos + 8) && uint64_t(szBE) <= totalSize - (pos + 8))) {
                bigEndian = true;
            }
            foundBkhd = true;
        }

        uint32_t chunkSize = readU32(hdr + 4, bigEndian);
        uint64_t payloadOffset = pos + 8;
        if (static_cast<uint64_t>(chunkSize) > totalSize - payloadOffset) break;

        if (std::memcmp(hdr, "DIDX", 4) == 0) {
            size_t count = chunkSize / 12;
            std::vector<uint8_t> buf(count * 12);
            if (count > 0 && readAt(payloadOffset, buf.data(), buf.size()) == buf.size()) {
                didxItems.reserve(didxItems.size() + count);
                for (size_t i = 0; i < count; ++i) {
                    const uint8_t* e = buf.data() + i * 12;
                    didxItems.push_back(RawDidx{
                        readU32(e + 0, bigEndian),
                        readU32(e + 4, bigEndian),
                        readU32(e + 8, bigEndian)
                    });
                }
            }
        } else if (std::memcmp(hdr, "DATA", 4) == 0) {
            dataPayloadOffset = payloadOffset;
            dataPayloadSize = chunkSize;
            foundData = true;
        }

        pos = payloadOffset + chunkSize;
    }

    if (!foundBkhd || !foundData || didxItems.empty()) return false;

    // Convert DIDX relative offsets into absolute slice entries with unique .wem filenames.
    std::unordered_map<std::string, int> usedNames;
    outEntries.reserve(didxItems.size());
    for (const auto& item : didxItems) {
        if (item.size == 0 || item.relOffset > dataPayloadSize ||
            item.size > dataPayloadSize - item.relOffset) {
            continue;
        }
        std::string base = std::to_string(item.sourceId) + ".wem";
        int& count = usedNames[base];
        ++count;
        std::string name = (count == 1)
                               ? base
                               : (std::to_string(item.sourceId) + "_" + std::to_string(count) + ".wem");
        outEntries.push_back(ContainerSliceEntry{
            std::move(name),
            dataPayloadOffset + static_cast<uint64_t>(item.relOffset),
            static_cast<uint64_t>(item.size)
        });
    }

    return !outEntries.empty();
}

// Internal file handle, mutex, and slice index for WwiseContainerArchivePlugin.
struct WwiseContainerArchivePlugin::Impl {
    mutable std::ifstream file;
    mutable std::mutex ioMutex;
    std::string archiveFilename;
    uint64_t fileSize = 0;
    std::vector<std::string> fileList;
    std::unordered_map<std::string, ContainerSliceEntry> entries;

    // Reads up to length bytes from the container file while the caller holds ioMutex.
    size_t readRawAtLocked(uint64_t offset, uint8_t* dst, size_t length) const {
        if (!dst || length == 0 || offset >= fileSize) return 0;
        size_t toRead = static_cast<size_t>(std::min<uint64_t>(length, fileSize - offset));
        file.clear();
        file.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
        if (!file.good()) return 0;
        file.read(reinterpret_cast<char*>(dst), static_cast<std::streamsize>(toRead));
        return static_cast<size_t>(std::max<std::streamsize>(0, file.gcount()));
    }

    // Closes the open file handle and clears all indexed entries.
    void close() {
        std::lock_guard<std::mutex> lock(ioMutex);
        if (file.is_open()) file.close();
        archiveFilename.clear();
        fileSize = 0;
        fileList.clear();
        entries.clear();
    }
};

// Constructs an unmounted WwiseContainerArchivePlugin.
WwiseContainerArchivePlugin::WwiseContainerArchivePlugin() : impl_(std::make_unique<Impl>()) {}
// Closes the container file on destruction.
WwiseContainerArchivePlugin::~WwiseContainerArchivePlugin() { unmount(); }

// Returns true if inputPath is a .pck, .wsp, or .bnk file with a matching header signature.
bool WwiseContainerArchivePlugin::canHandle(const std::filesystem::path& inputPath) const {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(inputPath, ec)) return false;

    std::string ext = toLower(inputPath.extension().string());
    if (ext != ".pck" && ext != ".wsp" && ext != ".bnk") return false;

    std::ifstream f(inputPath, std::ios::binary);
    if (!f.is_open()) return false;
    char magic[4]{};
    f.read(magic, 4);
    if (f.gcount() != 4) return false;

    if (ext == ".bnk") {
        return std::memcmp(magic, "BKHD", 4) == 0 ||
               std::memcmp(magic, "AKBK", 4) == 0;
    }

    return std::memcmp(magic, "AKPK", 4) == 0 ||
           std::memcmp(magic, "RIFF", 4) == 0 ||
           std::memcmp(magic, "RIFX", 4) == 0;
}

// Opens a .pck, .wsp, or .bnk file and indexes its embedded audio slices.
bool WwiseContainerArchivePlugin::mount(const std::filesystem::path& inputPath,
                                        const MountOptions& /*options*/) {
    unmount();

    std::error_code ec;
    if (!std::filesystem::is_regular_file(inputPath, ec)) return false;

    std::lock_guard<std::mutex> lock(impl_->ioMutex);
    impl_->fileSize = std::filesystem::file_size(inputPath, ec);
    if (ec || impl_->fileSize < 12) return false;

    impl_->file.open(inputPath, std::ios::binary);
    if (!impl_->file.is_open()) return false;

    RangeReadCallback readCb = [this](uint64_t off, uint8_t* dst, size_t len) -> size_t {
        return impl_->readRawAtLocked(off, dst, len);
    };

    std::string ext = toLower(inputPath.extension().string());
    std::vector<ContainerSliceEntry> parsed;
    bool ok = false;
    if (ext == ".pck") {
        ok = ParseWwisePckIndex(readCb, impl_->fileSize, parsed);
    } else if (ext == ".bnk") {
        ok = ParseWwiseBnkIndex(readCb, impl_->fileSize, parsed);
    } else {
        ok = ParsePlatinumWspIndex(readCb, impl_->fileSize, inputPath.stem().string(), parsed);
    }

    if (!ok || parsed.empty()) {
        impl_->file.close();
        impl_->fileSize = 0;
        return false;
    }

    impl_->fileList.reserve(parsed.size());
    impl_->archiveFilename = inputPath.filename().string();
    for (auto& e : parsed) {
        std::string name = e.name;
        impl_->fileList.push_back(name);
        impl_->entries.emplace(std::move(name), std::move(e));
    }
    return true;
}

// Returns the list of virtual slice filenames inside the container.
std::vector<std::string> WwiseContainerArchivePlugin::listFiles() const {
    return impl_->fileList;
}

// Extracts one embedded audio slice into tempDir.
std::filesystem::path WwiseContainerArchivePlugin::extractFile(
    const std::string& virtualPath,
    const std::filesystem::path& tempDir) {
    auto it = impl_->entries.find(virtualPath);
    if (it == impl_->entries.end()) return {};

    return internal::extractRangeToTempFile(
        virtualPath, tempDir, "wwise_", it->second.size,
        [this, &virtualPath](uint64_t off, uint8_t* dst, size_t len) {
            return readFileRange(virtualPath, off, dst, len);
        });
}

// Closes the container file and clears its index.
void WwiseContainerArchivePlugin::unmount() {
    impl_->close();
}

// Returns the byte size of an embedded slice.
uint64_t WwiseContainerArchivePlugin::getFileSize(const std::string& virtualPath) const {
    auto it = impl_->entries.find(virtualPath);
    if (it == impl_->entries.end()) return 0;
    return it->second.size;
}

// Reads up to length bytes from an embedded slice starting at offset.
size_t WwiseContainerArchivePlugin::readFileRange(const std::string& virtualPath,
                                                  uint64_t offset,
                                                  uint8_t* dst,
                                                  size_t length) {
    if (!dst || length == 0) return 0;

    std::lock_guard<std::mutex> lock(impl_->ioMutex);
    auto it = impl_->entries.find(virtualPath);
    if (it == impl_->entries.end()) return 0;

    const auto& entry = it->second;
    if (offset >= entry.size) return 0;
    size_t toRead = static_cast<size_t>(std::min<uint64_t>(length, entry.size - offset));
    return impl_->readRawAtLocked(entry.offset + offset, dst, toRead);
}

// Returns the owning container filename and starting byte offset for a slice.
bool WwiseContainerArchivePlugin::getContainerSliceInfo(const std::string& virtualPath,
                                                        std::string& outContainerFilename,
                                                        uint64_t& outSliceOffset) const {
    auto it = impl_->entries.find(virtualPath);
    if (it == impl_->entries.end()) return false;
    outContainerFilename = impl_->archiveFilename;
    outSliceOffset = it->second.offset;
    return true;
}

} // namespace vgmb
