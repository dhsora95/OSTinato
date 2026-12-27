#include "vgmb/plugins/WiiUArchivePlugin.hpp"
#include "../InternalUtils.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <unordered_map>

extern "C" {
#include <aes.h>
}

namespace vgmb {

namespace {

using Key128 = std::array<uint8_t, 16>;
using internal::readBE16;
using internal::readBE24;
using internal::readBE32;
using internal::readLE32;
using internal::readLE64;

// Converts a single hex digit character to its 0..15 value, or -1 if invalid.
int hexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// Loads 128-bit AES keys from either a 16-byte binary file or a text keys file.
std::vector<Key128> loadKeys(const std::filesystem::path& keyPath) {
    std::vector<Key128> keys;
    if (keyPath.empty()) return keys;

    std::error_code ec;
    auto fileSize = std::filesystem::file_size(keyPath, ec);
    if (ec) return keys;

    // Handle raw 16-byte binary key files directly.
    if (fileSize == 16) {
        std::ifstream f(keyPath, std::ios::binary);
        Key128 k{};
        if (f.read(reinterpret_cast<char*>(k.data()), 16)) {
            keys.push_back(k);
        }
        return keys;
    }

    // Otherwise parse text lines containing 32 hex characters (ignoring # comments).
    std::ifstream f(keyPath);
    std::string line;
    while (std::getline(f, line)) {
        auto hashPos = line.find('#');
        if (hashPos != std::string::npos) line.resize(hashPos);

        std::string hex;
        for (char c : line) {
            if (std::isspace(static_cast<unsigned char>(c))) {
                if (!hex.empty()) break;
                continue;
            }
            if (hexVal(c) >= 0) {
                hex.push_back(c);
            } else {
                hex.clear();
                break;
            }
        }

        if (hex.size() == 32) {
            Key128 k{};
            for (size_t i = 0; i < 16; ++i) {
                k[i] = static_cast<uint8_t>((hexVal(hex[i * 2]) << 4) | hexVal(hex[i * 2 + 1]));
            }
            keys.push_back(k);
        }
    }

    return keys;
}

// Decrypts a buffer in place using AES-128-CBC.
void aes128CbcDecrypt(const Key128& key, const uint8_t iv[16], uint8_t* data, size_t size) {
    AES_ctx ctx;
    AES_init_ctx_iv(&ctx, key.data(), iv);
    AES_CBC_decrypt_buffer(&ctx, data, size);
}

// Describes one cluster inside a Wii U partition file system table (FST).
struct FstCluster {
    uint64_t offset = 0;
    uint64_t size = 0;
    bool isHashed = false;
};

// Describes one file entry inside a parsed Wii U FST.
struct FstFileEntry {
    uint64_t offset = 0;
    uint32_t size = 0;
    uint16_t flags = 0;
    uint16_t clusterIdx = 0;
};

// Holds the parsed clusters, file list, and lookup map for a Wii U partition FST.
struct ParsedFst {
    std::vector<FstCluster> clusters;
    std::vector<std::string> files;
    std::unordered_map<std::string, FstFileEntry> fileMap;
};

// Parses a decrypted Wii U FST buffer into clusters and virtual file paths.
bool parseFstBuffer(const std::vector<uint8_t>& fstBuf, ParsedFst& out) {
    if (fstBuf.size() < 0x40 || readBE32(fstBuf.data()) != 0x46535400) {
        return false;
    }

    // Read header parameters and locate the start of the entry array.
    uint32_t offsetFactor = readBE32(fstBuf.data() + 0x04);
    uint32_t clusterCount = readBE32(fstBuf.data() + 0x08);
    if (offsetFactor == 0 || clusterCount == 0) return false;

    size_t entriesStart = 0x20 + static_cast<size_t>(clusterCount) * 0x20;
    if (entriesStart + 0x10 > fstBuf.size()) return false;

    // Read cluster offset, size, and hash mode entries.
    out.clusters.resize(clusterCount);
    for (uint32_t i = 0; i < clusterCount; ++i) {
        size_t off = 0x20 + static_cast<size_t>(i) * 0x20;
        out.clusters[i].offset   = static_cast<uint64_t>(readBE32(fstBuf.data() + off)) * 0x8000ULL;
        out.clusters[i].size     = static_cast<uint64_t>(readBE32(fstBuf.data() + off + 4)) * 0x8000ULL;
        // Secondary header byte 0x14: hash mode (0x02 = Mode 2 hashed 0x400+0xFC00 blocks, 0x00/0x01 = Mode 1 unhashed)
        out.clusters[i].isHashed = (fstBuf[off + 0x14] == 0x02);
    }

    uint32_t totalEntries = readBE32(fstBuf.data() + entriesStart + 0x08);
    size_t nameTableStart = entriesStart + static_cast<size_t>(totalEntries) * 0x10;
    if (nameTableStart > fstBuf.size()) return false;

    // Walk directory and file entries to build full virtual paths and offsets.
    std::vector<std::pair<std::string, uint32_t>> dirStack;

    for (uint32_t i = 1; i < totalEntries; ++i) {
        while (!dirStack.empty() && i >= dirStack.back().second) {
            dirStack.pop_back();
        }

        const uint8_t* entry = fstBuf.data() + entriesStart + static_cast<size_t>(i) * 0x10;
        uint8_t type = entry[0];
        uint32_t nameOff = readBE24(entry + 1);
        uint32_t offsetOrParent = readBE32(entry + 4);
        uint32_t sizeOrNext = readBE32(entry + 8);
        uint16_t flags = readBE16(entry + 12);
        uint16_t clusterIdx = readBE16(entry + 14);

        if (nameTableStart + nameOff >= fstBuf.size()) continue;
        std::string entryName(reinterpret_cast<const char*>(fstBuf.data() + nameTableStart + nameOff));

        if (type & 0x01) {
            dirStack.push_back({entryName, sizeOrNext});
        } else if (!(type & 0x80)) {
            std::string fullPath;
            for (const auto& [dir, _] : dirStack) {
                fullPath += dir + "/";
            }
            fullPath += entryName;

            uint64_t fileOffset = static_cast<uint64_t>(offsetOrParent);
            if ((flags & 0x0004) == 0) {
                fileOffset *= offsetFactor;
            }

            out.files.push_back(fullPath);
            out.fileMap[fullPath] = FstFileEntry{
                fileOffset,
                sizeOrNext,
                flags,
                clusterIdx
            };
        }
    }

    return true;
}

} // namespace

// Internal state for reading, mapping, and decrypting Wii U WUD/WUX disc images.
struct WiiUArchivePlugin::Impl {
    std::ifstream file;
    bool isWux = false;
    uint32_t sectorSize = 0x8000;
    uint64_t uncompressedSize = 0;
    uint64_t wuxDataOffset = 0;
    std::vector<uint32_t> sectorTable;

    std::vector<Key128> candidateKeys;
    Key128 discKey{};
    Key128 gmKey{};
    bool hasDiscKey = false;

    uint64_t gmPartOffset = 0;
    uint64_t gmFstOffset = 0;
    ParsedFst gmFst;

    // 1-block decrypted cache for fast random-access header probing
    uint64_t cachedClusterBase = std::numeric_limits<uint64_t>::max();
    uint64_t cachedBlockIdx = std::numeric_limits<uint64_t>::max();
    std::vector<uint8_t> cachedBlockData;

    // Reads logical disc bytes, translating WUX sector indices into physical file offsets when needed.
    bool readLogical(uint64_t offset, uint8_t* out, size_t size) {
        if (!file.is_open()) return false;
        file.clear();

        if (!isWux) {
            file.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
            return static_cast<bool>(file.read(reinterpret_cast<char*>(out), size));
        }

        size_t remaining = size;
        uint64_t curOffset = offset;
        uint8_t* dst = out;

        while (remaining > 0) {
            uint64_t sectorIdx = curOffset / sectorSize;
            uint64_t inSectorOffset = curOffset % sectorSize;
            if (sectorIdx >= sectorTable.size()) return false;

            size_t chunk = std::min<size_t>(remaining, sectorSize - inSectorOffset);
            uint64_t physOffset = wuxDataOffset +
                                  static_cast<uint64_t>(sectorTable[sectorIdx]) * sectorSize +
                                  inSectorOffset;

            file.seekg(static_cast<std::streamoff>(physOffset), std::ios::beg);
            if (!file.read(reinterpret_cast<char*>(dst), chunk)) return false;

            dst += chunk;
            curOffset += chunk;
            remaining -= chunk;
        }
        return true;
    }

    // Reads and AES-decrypts a byte range from a file inside an FST (handling both plain and hashed clusters).
    size_t readFstFileRange(uint64_t partBaseOffset,
                            const Key128& key,
                            const ParsedFst& fst,
                            const FstFileEntry& fe,
                            uint64_t offset,
                            uint8_t* dst,
                            size_t length) {
        if (fe.clusterIdx >= fst.clusters.size() || offset >= fe.size || length == 0) {
            return 0;
        }

        uint64_t avail = fe.size - offset;
        size_t toRead = static_cast<size_t>(std::min<uint64_t>(length, avail));
        const auto& cluster = fst.clusters[fe.clusterIdx];
        uint64_t clusterBase = partBaseOffset + cluster.offset;
        bool isHashed = cluster.isHashed;
        const uint8_t zeroIv[16]{};

        if (!isHashed) {
            uint64_t absPos = fe.offset + offset;
            uint64_t alignedStart = (absPos / 16) * 16;
            uint64_t leadSkip = absPos - alignedStart;
            uint64_t readSize = ((leadSkip + toRead + 15) / 16) * 16;

            uint8_t iv[16]{};
            if (alignedStart >= 16) {
                if (!readLogical(clusterBase + alignedStart - 16, iv, 16)) return 0;
            } else {
                iv[0] = static_cast<uint8_t>((fe.clusterIdx >> 8) & 0xFF);
                iv[1] = static_cast<uint8_t>(fe.clusterIdx & 0xFF);
            }

            std::vector<uint8_t> tmp(static_cast<size_t>(readSize));
            if (!readLogical(clusterBase + alignedStart, tmp.data(), tmp.size())) return 0;

            aes128CbcDecrypt(key, iv, tmp.data(), tmp.size());
            std::memcpy(dst, tmp.data() + leadSkip, toRead);
            return toRead;
        }

        // Hashed (Mode 2): 0x10000-byte blocks = 0x400 hash table + 0xFC00 data
        constexpr uint64_t kDataPerBlock = 0xFC00;
        uint64_t remaining = toRead;
        uint64_t filePos = fe.offset + offset;
        size_t dstOff = 0;
        std::vector<uint8_t> rawBlock(0x10000);

        while (remaining > 0) {
            uint64_t blockIdx = filePos / kDataPerBlock;
            uint64_t inBlockOff = filePos % kDataPerBlock;
            uint64_t toCopy = std::min<uint64_t>(remaining, kDataPerBlock - inBlockOff);

            if (cachedClusterBase != clusterBase || cachedBlockIdx != blockIdx) {
                if (!readLogical(clusterBase + blockIdx * 0x10000ULL, rawBlock.data(), rawBlock.size())) {
                    return dstOff;
                }
                aes128CbcDecrypt(key, zeroIv, rawBlock.data(), 0x400);
                const uint8_t* h0Iv = rawBlock.data() + (blockIdx % 16) * 20;
                aes128CbcDecrypt(key, h0Iv, rawBlock.data() + 0x400, kDataPerBlock);

                cachedBlockData.assign(rawBlock.begin() + 0x400, rawBlock.end());
                cachedClusterBase = clusterBase;
                cachedBlockIdx = blockIdx;
            }

            std::memcpy(dst + dstOff,
                        cachedBlockData.data() + inBlockOff,
                        static_cast<size_t>(toCopy));
            dstOff += static_cast<size_t>(toCopy);
            filePos += toCopy;
            remaining -= toCopy;
        }

        return dstOff;
    }

    // Reads and decrypts an entire FST file into outBuf.
    bool readFstFileToBuffer(uint64_t partBaseOffset,
                             const Key128& key,
                             const ParsedFst& fst,
                             const FstFileEntry& fe,
                             std::vector<uint8_t>& outBuf) {
        outBuf.resize(fe.size);
        if (fe.size == 0) return true;
        return readFstFileRange(partBaseOffset, key, fst, fe, 0, outBuf.data(), fe.size) == fe.size;
    }

    // Reads, decrypts (resizing if larger than 32 KB), and parses a partition's FST.
    bool loadAndParseFst(uint64_t fstOffset, const Key128& key, ParsedFst& out) {
        const uint8_t zeroIv[16]{};
        std::vector<uint8_t> fstBuf(0x8000);
        if (!readLogical(fstOffset, fstBuf.data(), fstBuf.size())) return false;
        aes128CbcDecrypt(key, zeroIv, fstBuf.data(), fstBuf.size());

        if (readBE32(fstBuf.data()) != 0x46535400) return false;

        uint32_t clusterCount = readBE32(fstBuf.data() + 0x08);
        size_t entriesStart = 0x20 + static_cast<size_t>(clusterCount) * 0x20;

        uint64_t fstFullSize = static_cast<uint64_t>(readBE32(fstBuf.data() + 0x20 + 0x04)) * 0x8000ULL;
        if (fstFullSize > 64 * 1024 * 1024) fstFullSize = 0;

        // Fallback: compute size directly from totalEntries if Cluster 0 size is 0 or too small
        if (entriesStart + 0x10 <= fstBuf.size()) {
            uint32_t totalEntries = readBE32(fstBuf.data() + entriesStart + 0x08);
            uint64_t minNeeded = entriesStart +
                                 static_cast<uint64_t>(totalEntries) * 0x10 +
                                 static_cast<uint64_t>(totalEntries) * 64;
            minNeeded = ((minNeeded + 0x7FFF) / 0x8000) * 0x8000;
            if (minNeeded > fstFullSize && minNeeded <= 64 * 1024 * 1024) {
                fstFullSize = minNeeded;
            }
        }

        if (fstFullSize > fstBuf.size()) {
            fstBuf.resize(static_cast<size_t>(fstFullSize));
            if (!readLogical(fstOffset, fstBuf.data(), fstBuf.size())) return false;
            aes128CbcDecrypt(key, zeroIv, fstBuf.data(), fstBuf.size());
        }

        return parseFstBuffer(fstBuf, out);
    }
};

// Constructs an unmounted WiiUArchivePlugin.
WiiUArchivePlugin::WiiUArchivePlugin() : impl_(std::make_unique<Impl>()) {}
// Closes the disc image and releases cached decryption state.
WiiUArchivePlugin::~WiiUArchivePlugin() { unmount(); }

// Returns true if inputPath is a regular .wux or .wud disc image file.
bool WiiUArchivePlugin::canHandle(const std::filesystem::path& inputPath) const {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(inputPath, ec)) return false;

    std::string ext = internal::toLower(inputPath.extension().string());
    return ext == ".wux" || ext == ".wud";
}

// Mounts a WUD/WUX disc image, finds matching keys, decrypts the game partition, and indexes its files.
bool WiiUArchivePlugin::mount(const std::filesystem::path& inputPath,
                              const MountOptions& options) {
    unmount();

    impl_->file.open(inputPath, std::ios::binary);
    if (!impl_->file.is_open()) return false;

    // Check for the WUX0 compressed header and load its sector lookup table if present.
    uint8_t header[32]{};
    if (!impl_->file.read(reinterpret_cast<char*>(header), sizeof(header))) return false;

    uint32_t magic0 = readLE32(header + 0x00);
    uint32_t magic1 = readLE32(header + 0x04);
    if (magic0 == 0x30585557 && magic1 == 0x1099d02e) {
        impl_->isWux = true;
        impl_->sectorSize = readLE32(header + 0x08);
        impl_->uncompressedSize = readLE64(header + 0x10);

        uint64_t sectorCount = (impl_->uncompressedSize + impl_->sectorSize - 1) / impl_->sectorSize;
        impl_->sectorTable.resize(static_cast<size_t>(sectorCount));

        if (!impl_->file.read(reinterpret_cast<char*>(impl_->sectorTable.data()),
                              sectorCount * sizeof(uint32_t))) {
            return false;
        }

        uint64_t tableEnd = 0x20 + sectorCount * sizeof(uint32_t);
        impl_->wuxDataOffset = ((tableEnd + impl_->sectorSize - 1) / impl_->sectorSize) * impl_->sectorSize;
    } else {
        impl_->isWux = false;
        impl_->sectorSize = 0x8000;
    }

    // Load candidate decryption keys from the supplied key file.
    impl_->candidateKeys = loadKeys(options.keyFilePath);
    if (impl_->candidateKeys.empty()) {
        std::cerr << "[WiiU] No keys loaded. Pass --keys <keys.txt>\n";
        return false;
    }

    // Try each candidate key on the disc TOC at 0x18000 until the expected magic matches.
    std::vector<uint8_t> encToc(0x8000);
    if (!impl_->readLogical(0x18000, encToc.data(), encToc.size())) return false;

    std::vector<uint8_t> decToc(0x8000);
    const uint8_t zeroIv[16]{};

    for (const auto& key : impl_->candidateKeys) {
        decToc = encToc;
        aes128CbcDecrypt(key, zeroIv, decToc.data(), decToc.size());
        if (readBE32(decToc.data()) == 0xCCA6E67B) {
            impl_->discKey = key;
            impl_->hasDiscKey = true;
            break;
        }
    }

    if (!impl_->hasDiscKey) {
        std::cerr << "[WiiU] None of the " << impl_->candidateKeys.size()
                  << " loaded key(s) matched this disc.\n";
        return false;
    }

    // Locate the SI (system/ticket) and main GM (game data) partitions in the TOC.
    uint32_t partCount = readBE32(decToc.data() + 0x1C);
    std::cout << "[WiiU] Disc key matched! Found " << partCount << " partition(s):\n";

    uint64_t siPartOffset = 0;
    uint64_t gmPartOffset = 0;
    std::string gmPartName;

    for (uint32_t i = 0; i < partCount; ++i) {
        size_t entryOff = 0x800 + static_cast<size_t>(i) * 0x80;
        if (entryOff + 0x80 > decToc.size()) break;

        char nameBuf[26]{};
        std::memcpy(nameBuf, decToc.data() + entryOff, 25);
        uint64_t partOffset = static_cast<uint64_t>(readBE32(decToc.data() + entryOff + 0x20)) * 0x8000ULL;

        std::cout << "  - " << nameBuf << " @ 0x" << std::hex << partOffset << std::dec << "\n";

        if (std::string(nameBuf) == "SI") siPartOffset = partOffset;
        if (gmPartOffset == 0 && std::string(nameBuf).rfind("GM00050000", 0) == 0) {
            gmPartOffset = partOffset;
            gmPartName = nameBuf;
        }
    }

    if (siPartOffset == 0 || gmPartOffset == 0) {
        std::cerr << "[WiiU] Missing SI or main GM00050000 partition.\n";
        return false;
    }

    impl_->gmPartOffset = gmPartOffset;

    // Extract 8-byte Title ID from "GM00050000XXXXXXXX..."
    std::array<uint8_t, 8> targetTitleId{};
    if (gmPartName.size() >= 18) {
        for (size_t i = 0; i < 8; ++i) {
            targetTitleId[i] = static_cast<uint8_t>(
                (hexVal(gmPartName[2 + i * 2]) << 4) | hexVal(gmPartName[3 + i * 2]));
        }
    }

    // Parse the SI partition's file table so we can read tickets (.tik) and metadata (.tmd).
    uint64_t siFstOffset = siPartOffset + 0x8000ULL;
    ParsedFst siFst;
    if (!impl_->loadAndParseFst(siFstOffset, impl_->discKey, siFst)) {
        std::cerr << "[WiiU] Failed to parse SI partition FST.\n";
        return false;
    }

    // Search SI for the .tik (encrypted title key) and .tmd (content hash flags) matching the game ID.
    Key128 encTitleKey{};
    uint8_t tikIv[16]{};
    bool foundTik = false;
    std::vector<uint8_t> gmTmdBuf;

    for (const auto& path : siFst.files) {
        if (path.size() >= 4 && path.compare(path.size() - 4, 4, ".tik") == 0 && !foundTik) {
            std::vector<uint8_t> tikBuf;
            if (!impl_->readFstFileToBuffer(siPartOffset, impl_->discKey, siFst, siFst.fileMap[path], tikBuf)) {
                continue;
            }
            if (tikBuf.size() < 0x1E4) continue;

            if (std::memcmp(tikBuf.data() + 0x1DC, targetTitleId.data(), 8) == 0) {
                std::memcpy(encTitleKey.data(), tikBuf.data() + 0x1BF, 16);
                std::memcpy(tikIv, targetTitleId.data(), 8);
                foundTik = true;
                std::cout << "[WiiU] Found matching ticket: " << path << "\n";
            }
        } else if (path.size() >= 4 && path.compare(path.size() - 4, 4, ".tmd") == 0 && gmTmdBuf.empty()) {
            std::vector<uint8_t> tmdBuf;
            if (!impl_->readFstFileToBuffer(siPartOffset, impl_->discKey, siFst, siFst.fileMap[path], tmdBuf)) {
                continue;
            }
            if (tmdBuf.size() < 0xB04) continue;

            if (std::memcmp(tmdBuf.data() + 0x18C, targetTitleId.data(), 8) == 0) {
                gmTmdBuf = std::move(tmdBuf);
                std::cout << "[WiiU] Found matching TMD: " << path << "\n";
            }
        }
    }

    if (!foundTik) {
        std::cerr << "[WiiU] Could not locate matching .tik in SI partition.\n";
        return false;
    }

    // Try each candidate key as the Wii U Common Key to decrypt the title key and find the game FST.
    bool foundGmFst = false;
    for (uint64_t relOff = 0x8000; relOff <= 0x80000 && !foundGmFst; relOff += 0x8000) {
        uint8_t encProbe[16]{};
        if (!impl_->readLogical(gmPartOffset + relOff, encProbe, 16)) break;

        for (const auto& commonKey : impl_->candidateKeys) {
            Key128 testGmKey = encTitleKey;
            aes128CbcDecrypt(commonKey, tikIv, testGmKey.data(), 16);

            uint8_t decProbe[16]{};
            std::memcpy(decProbe, encProbe, 16);
            aes128CbcDecrypt(testGmKey, zeroIv, decProbe, 16);

            if (readBE32(decProbe) == 0x46535400 && readBE32(decProbe + 4) == 0x20) {
                impl_->gmKey = testGmKey;
                impl_->gmFstOffset = gmPartOffset + relOff;
                foundGmFst = true;
                break;
            }
        }
    }

    if (!foundGmFst) {
        std::cerr << "[WiiU] Could not decrypt GM FST. Make sure keys.txt includes the Wii U Common Key.\n";
        return false;
    }

    if (!impl_->loadAndParseFst(impl_->gmFstOffset, impl_->gmKey, impl_->gmFst)) {
        std::cerr << "[WiiU] Failed to parse GM FST.\n";
        return false;
    }

    // Apply authoritative per-cluster hash mode from TMD v1 content records (bit 0x0002 = H3 hashed)
    if (gmTmdBuf.size() >= 0xB04) {
        uint16_t contentCount = readBE16(gmTmdBuf.data() + 0x1DE);
        for (uint16_t i = 0; i < contentCount; ++i) {
            size_t recOff = 0xB04 + static_cast<size_t>(i) * 0x30;
            if (recOff + 0x30 > gmTmdBuf.size()) break;
            uint16_t cIdx  = readBE16(gmTmdBuf.data() + recOff + 0x04);
            uint16_t cType = readBE16(gmTmdBuf.data() + recOff + 0x06);
            if (cIdx < impl_->gmFst.clusters.size()) {
                impl_->gmFst.clusters[cIdx].isHashed = (cType & 0x0002) != 0;
            }
        }
    }

    std::cout << "[WiiU] Decrypted GM FST! " << impl_->gmFst.files.size() << " file(s) found.\n";

    return true;
}

// Lists all virtual paths indexed from the game partition.
std::vector<std::string> WiiUArchivePlugin::listFiles() const {
    return impl_->gmFst.files;
}

// Decrypts a file from the game partition and writes it to tempDir.
std::filesystem::path WiiUArchivePlugin::extractFile(
    const std::string& virtualPath,
    const std::filesystem::path& tempDir) {
    auto it = impl_->gmFst.fileMap.find(virtualPath);
    if (it == impl_->gmFst.fileMap.end()) return {};

    std::vector<uint8_t> data;
    if (!impl_->readFstFileToBuffer(impl_->gmPartOffset, impl_->gmKey, impl_->gmFst, it->second, data)) {
        return {};
    }

    std::filesystem::path outPath = tempDir / std::filesystem::path(virtualPath);
    std::error_code ec;
    std::filesystem::create_directories(outPath.parent_path(), ec);

    std::ofstream out(outPath, std::ios::binary);
    if (!out.is_open()) return {};
    out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    return outPath;
}

// Returns the byte size of a file inside the game partition.
uint64_t WiiUArchivePlugin::getFileSize(const std::string& virtualPath) const {
    auto it = impl_->gmFst.fileMap.find(virtualPath);
    return (it != impl_->gmFst.fileMap.end()) ? it->second.size : 0;
}

// Reads and decrypts up to length bytes from a game partition file starting at offset.
size_t WiiUArchivePlugin::readFileRange(const std::string& virtualPath,
                                        uint64_t offset,
                                        uint8_t* dst,
                                        size_t length) {
    auto it = impl_->gmFst.fileMap.find(virtualPath);
    if (it == impl_->gmFst.fileMap.end()) return 0;
    return impl_->readFstFileRange(impl_->gmPartOffset, impl_->gmKey, impl_->gmFst,
                                   it->second, offset, dst, length);
}

// Closes the disc image file and resets all keys, tables, and block caches.
void WiiUArchivePlugin::unmount() {
    if (impl_) {
        if (impl_->file.is_open()) impl_->file.close();
        impl_->sectorTable.clear();
        impl_->candidateKeys.clear();
        impl_->gmFst = {};
        impl_->gmPartOffset = 0;
        impl_->gmFstOffset = 0;
        impl_->hasDiscKey = false;
        impl_->cachedClusterBase = std::numeric_limits<uint64_t>::max();
        impl_->cachedBlockIdx = std::numeric_limits<uint64_t>::max();
        impl_->cachedBlockData.clear();
    }
}

} // namespace vgmb