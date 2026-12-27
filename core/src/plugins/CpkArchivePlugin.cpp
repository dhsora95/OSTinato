#include "vgmb/plugins/CpkArchivePlugin.hpp"
#include "../InternalUtils.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <list>
#include <mutex>
#include <unordered_map>

namespace vgmb {

namespace {

using internal::readBE16;
using internal::readBE32;
using internal::readBE64;
using internal::readLE32;
using internal::readLE64;

// Combines a directory and filename into a clean forward-slash virtual path.
std::string normalizePath(const std::string& dir, const std::string& file) {
    std::string raw;
    if (!dir.empty() && dir != ".") {
        raw = dir + "/" + file;
    } else {
        raw = file;
    }
    for (char& c : raw) {
        if (c == '\\') c = '/';
    }
    while (!raw.empty() && raw.front() == '/') raw.erase(raw.begin());
    std::string out;
    out.reserve(raw.size());
    bool prevSlash = false;
    for (char c : raw) {
        if (c == '/') {
            if (!prevSlash) out.push_back(c);
            prevSlash = true;
        } else {
            out.push_back(c);
            prevSlash = false;
        }
    }
    return out;
}

// Decrypts an obfuscated CRI @UTF table buffer in place using its rolling XOR mask.
void decryptUtfInPlace(std::vector<uint8_t>& buf) {
    uint32_t m = 0x0000655fU;
    constexpr uint32_t t = 0x00004115U;
    for (uint8_t& b : buf) {
        b ^= static_cast<uint8_t>(m & 0xFFU);
        m *= t;
    }
}

// Generic value stored inside a single cell of a CRI @UTF table.
struct UtfValue {
    uint8_t type = 0;
    bool valid = false;
    uint64_t u64 = 0;
    int64_t s64 = 0;
    double f64 = 0.0;
    std::string str;
    std::vector<uint8_t> data;

    // Returns the cell value as an unsigned integer (clamping negative signed values to 0).
    uint64_t asUInt() const {
        if (!valid) return 0;
        if (type == 1 || type == 3 || type == 5 || type == 7) {
            return s64 >= 0 ? static_cast<uint64_t>(s64) : 0;
        }
        return u64;
    }

    // Returns the cell value as a string, or empty if unset.
    std::string asString() const {
        return valid ? str : std::string{};
    }
};

// Column schema entry for a CRI @UTF table.
struct UtfColumn {
    uint8_t flags = 0;
    uint8_t type = 0;
    std::string name;
    UtfValue constVal;
    size_t rowOffset = 0;
};

// Parsed CRI @UTF table supporting column lookup by name.
struct UtfTable {
    std::string name;
    std::vector<UtfColumn> columns;
    std::unordered_map<std::string, size_t> colIndex;
    std::vector<std::vector<UtfValue>> rows;

    // Looks up a cell value by row index and column name.
    const UtfValue* get(size_t row, const std::string& colName) const {
        if (row >= rows.size()) return nullptr;
        auto it = colIndex.find(colName);
        if (it == colIndex.end()) return nullptr;
        return &rows[row][it->second];
    }

    // Reads an unsigned integer cell, returning fallback if missing.
    uint64_t getUInt(size_t row, const std::string& colName, uint64_t fallback = 0) const {
        const UtfValue* v = get(row, colName);
        return (v && v->valid) ? v->asUInt() : fallback;
    }

    // Reads a string cell, returning empty if missing.
    std::string getString(size_t row, const std::string& colName) const {
        const UtfValue* v = get(row, colName);
        return (v && v->valid) ? v->asString() : std::string{};
    }
};

// Reads a null-terminated string from buf at base + relOffset.
std::string readCStringAt(const std::vector<uint8_t>& buf, size_t base, uint32_t relOffset) {
    size_t pos = base + static_cast<size_t>(relOffset);
    if (pos >= buf.size()) return {};
    size_t end = pos;
    while (end < buf.size() && buf[end] != 0) ++end;
    return std::string(reinterpret_cast<const char*>(buf.data() + pos), end - pos);
}

// Returns the byte width of a CRI @UTF column value type.
size_t utfTypeSize(uint8_t type) {
    switch (type) {
        case 0: // u8
        case 1: // s8
            return 1;
        case 2: // u16
        case 3: // s16
            return 2;
        case 4: // u32
        case 5: // s32
        case 8: // f32
        case 0xA: // string offset
            return 4;
        case 6: // u64
        case 7: // s64
        case 9: // f64
        case 0xB: // data blob (offset + size)
            return 8;
        default:
            return 0;
    }
}

// Decodes a single typed cell from a @UTF buffer and advances pos.
bool readUtfValue(const std::vector<uint8_t>& buf,
                  size_t& pos,
                  size_t stringsBase,
                  size_t dataBase,
                  uint8_t type,
                  UtfValue& out) {
    size_t sz = utfTypeSize(type);
    if (sz == 0 || pos + sz > buf.size()) return false;

    out = UtfValue{};
    out.type = type;
    out.valid = true;

    const uint8_t* p = buf.data() + pos;
    switch (type) {
        case 0:
            out.u64 = p[0];
            out.s64 = static_cast<int64_t>(out.u64);
            break;
        case 1:
            out.s64 = static_cast<int8_t>(p[0]);
            out.u64 = static_cast<uint64_t>(out.s64);
            break;
        case 2:
            out.u64 = readBE16(p);
            out.s64 = static_cast<int64_t>(out.u64);
            break;
        case 3:
            out.s64 = static_cast<int16_t>(readBE16(p));
            out.u64 = static_cast<uint64_t>(out.s64);
            break;
        case 4:
            out.u64 = readBE32(p);
            out.s64 = static_cast<int64_t>(out.u64);
            break;
        case 5:
            out.s64 = static_cast<int32_t>(readBE32(p));
            out.u64 = static_cast<uint64_t>(out.s64);
            break;
        case 6:
            out.u64 = readBE64(p);
            out.s64 = static_cast<int64_t>(out.u64);
            break;
        case 7:
            out.s64 = static_cast<int64_t>(readBE64(p));
            out.u64 = static_cast<uint64_t>(out.s64);
            break;
        case 8: {
            uint32_t raw = readBE32(p);
            float f = 0.0f;
            std::memcpy(&f, &raw, sizeof(f));
            out.f64 = f;
            break;
        }
        case 9: {
            uint64_t raw = readBE64(p);
            double d = 0.0;
            std::memcpy(&d, &raw, sizeof(d));
            out.f64 = d;
            break;
        }
        case 0xA: {
            uint32_t rel = readBE32(p);
            out.u64 = rel;
            out.str = readCStringAt(buf, stringsBase, rel);
            break;
        }
        case 0xB: {
            uint32_t rel = readBE32(p);
            uint32_t len = readBE32(p + 4);
            size_t dPos = dataBase + static_cast<size_t>(rel);
            if (dPos <= buf.size() && static_cast<size_t>(len) <= buf.size() - dPos) {
                out.data.assign(buf.begin() + static_cast<std::ptrdiff_t>(dPos),
                                buf.begin() + static_cast<std::ptrdiff_t>(dPos + len));
            }
            break;
        }
        default:
            return false;
    }

    pos += sz;
    return true;
}

// Decrypts (if needed) and parses a CRI @UTF table into columns and rows.
bool parseUtfTable(std::vector<uint8_t> buf, UtfTable& out) {
    out = UtfTable{};
    if (buf.size() < 32) return false;

    // Decrypt the table in place if it does not already start with the "@UTF" marker.
    if (std::memcmp(buf.data(), "@UTF", 4) != 0) {
        decryptUtfInPlace(buf);
        if (std::memcmp(buf.data(), "@UTF", 4) != 0) return false;
    }

    // Parse the table header offsets and dimensions.
    uint32_t tableSize = readBE32(buf.data() + 4);
    uint32_t rowsRel = readBE32(buf.data() + 8);
    uint32_t stringsRel = readBE32(buf.data() + 12);
    uint32_t dataRel = readBE32(buf.data() + 16);
    uint32_t tableNameRel = readBE32(buf.data() + 20);
    uint16_t colCount = readBE16(buf.data() + 24);
    uint16_t rowWidth = readBE16(buf.data() + 26);
    uint32_t rowCount = readBE32(buf.data() + 28);

    size_t maxSize = std::min(buf.size(), static_cast<size_t>(tableSize) + 8);
    if (maxSize < 32) return false;

    size_t rowsBase = 8 + static_cast<size_t>(rowsRel);
    size_t stringsBase = 8 + static_cast<size_t>(stringsRel);
    size_t dataBase = 8 + static_cast<size_t>(dataRel);
    if (stringsBase > maxSize || rowsBase > maxSize || dataBase > maxSize) return false;

    out.name = readCStringAt(buf, stringsBase, tableNameRel);
    out.columns.reserve(colCount);

    // Read column definitions (names, constant values, and row byte offsets).
    size_t pos = 32;
    size_t rowOff = 0;
    for (uint16_t c = 0; c < colCount; ++c) {
        if (pos >= buf.size()) return false;
        uint8_t flagAndType = buf[pos++];
        UtfColumn col{};
        col.flags = static_cast<uint8_t>(flagAndType >> 4);
        col.type = static_cast<uint8_t>(flagAndType & 0x0F);

        if ((flagAndType & 0x10) != 0) {
            if (pos + 4 > buf.size()) return false;
            uint32_t nameRel = readBE32(buf.data() + pos);
            pos += 4;
            col.name = readCStringAt(buf, stringsBase, nameRel);
        }

        if ((flagAndType & 0x20) != 0) {
            if (!readUtfValue(buf, pos, stringsBase, dataBase, col.type, col.constVal)) {
                return false;
            }
        } else if ((flagAndType & 0x40) != 0) {
            col.rowOffset = rowOff;
            rowOff += utfTypeSize(col.type);
        }

        if (!col.name.empty()) {
            out.colIndex[col.name] = c;
        }
        out.columns.push_back(std::move(col));
    }

    // Populate every row from constant values and per-row data bytes.
    out.rows.reserve(rowCount);
    for (uint32_t r = 0; r < rowCount; ++r) {
        size_t rBase = rowsBase + static_cast<size_t>(r) * static_cast<size_t>(rowWidth);
        if (rBase + rowWidth > buf.size()) break;

        std::vector<UtfValue> vals(colCount);
        for (uint16_t c = 0; c < colCount; ++c) {
            const auto& col = out.columns[c];
            if ((col.flags & 0x2) != 0) {
                vals[c] = col.constVal;
            } else if ((col.flags & 0x4) != 0) {
                size_t cellPos = rBase + col.rowOffset;
                if (cellPos >= rBase + rowWidth ||
                    !readUtfValue(buf, cellPos, stringsBase, dataBase, col.type, vals[c])) {
                    vals[c] = UtfValue{};
                }
            } else {
                vals[c] = UtfValue{};
            }
        }
        out.rows.push_back(std::move(vals));
    }

    return true;
}

// Reads bits backward from the end of a byte buffer (used by CRILAYLA decompression).
class ReverseBitReader {
public:
    // Initializes the reader at the endInclusive byte, stopping at start.
    ReverseBitReader(const uint8_t* start, const uint8_t* endInclusive)
        : start_(start), cur_(endInclusive) {}

    // Reads count bits moving backward through the buffer, MSB first within each byte.
    uint32_t readBits(int count) {
        uint32_t result = 0;
        while (count > 0) {
            if (bitsLeft_ == 0) {
                if (cur_ < start_) return result << count;
                pool_ = *cur_--;
                bitsLeft_ = 8;
            }
            int take = std::min(count, bitsLeft_);
            int shift = bitsLeft_ - take;
            uint32_t mask = (1u << take) - 1u;
            result = (result << take) | ((static_cast<uint32_t>(pool_) >> shift) & mask);
            bitsLeft_ -= take;
            count -= take;
        }
        return result;
    }

private:
    const uint8_t* start_ = nullptr;
    const uint8_t* cur_ = nullptr;
    uint8_t pool_ = 0;
    int bitsLeft_ = 0;
};

// Decompresses a CRILAYLA-compressed CPK entry into out.
bool decompressCrilayla(const std::vector<uint8_t>& src, std::vector<uint8_t>& out) {
    if (src.size() < 16 || std::memcmp(src.data(), "CRILAYLA", 8) != 0) return false;

    // Read the output size and locate the trailing uncompressed 256-byte header.
    uint32_t uncompressedSize = readLE32(src.data() + 8);
    uint32_t headerRelOffset = readLE32(src.data() + 12);

    size_t headerOffset = 0x10 + static_cast<size_t>(headerRelOffset);
    if (headerOffset < 0x10 || headerOffset + 0x100 > src.size()) return false;

    size_t totalOut = 0x100 + static_cast<size_t>(uncompressedSize);
    out.assign(totalOut, 0);

    // Copy the uncompressed 0x100-byte header to the beginning of the output
    std::memcpy(out.data(), src.data() + headerOffset, 0x100);

    if (uncompressedSize == 0) return true;

    // Decode the LZ-style bitstream backward from the end of the output buffer.
    ReverseBitReader br(src.data() + 0x10, src.data() + headerOffset - 1);
    const size_t outputEnd = totalOut - 1;
    size_t bytesOutput = 0;

    static constexpr int kVleLens[4] = {2, 3, 5, 8};

    while (bytesOutput < uncompressedSize) {
        if (br.readBits(1) == 1) {
            uint32_t backOffset = br.readBits(13) + 3;
            uint32_t backLen = 3;
            bool more = true;
            for (int lv = 0; lv < 4; ++lv) {
                uint32_t chunk = br.readBits(kVleLens[lv]);
                backLen += chunk;
                if (chunk != ((1u << kVleLens[lv]) - 1u)) {
                    more = false;
                    break;
                }
            }
            while (more) {
                uint32_t chunk = br.readBits(8);
                backLen += chunk;
                if (chunk != 255u) break;
            }

            for (uint32_t k = 0; k < backLen && bytesOutput < uncompressedSize; ++k) {
                size_t writeIdx = outputEnd - bytesOutput;
                size_t readIdx = writeIdx + static_cast<size_t>(backOffset);
                if (readIdx >= out.size()) return false;
                out[writeIdx] = out[readIdx];
                ++bytesOutput;
            }
        } else {
            out[outputEnd - bytesOutput] = static_cast<uint8_t>(br.readBits(8));
            ++bytesOutput;
        }
    }

    return true;
}

// Rounds value up to the next multiple of alignment.
uint64_t alignUp(uint64_t value, uint64_t alignment) {
    if (alignment <= 1) return value;
    uint64_t rem = value % alignment;
    return rem == 0 ? value : (value + (alignment - rem));
}

// Index metadata for a single file stored inside a CPK archive.
struct CpkEntry {
    std::string virtualPath;
    uint64_t offset = 0;
    uint64_t storedSize = 0;
    uint64_t uncompressedSize = 0;
    bool isCompressed = false;
};

// One decompressed CPK entry stored in the small LRU cache.
struct CachedEntry {
    std::string key;
    std::vector<uint8_t> data;
};

} // namespace

// Internal file handle, index, mutex, and decompression cache for CpkArchivePlugin.
struct CpkArchivePlugin::Impl {
    std::filesystem::path archivePath;
    uint64_t archiveSize = 0;
    mutable std::ifstream file;
    mutable std::mutex ioMutex;

    std::vector<std::string> fileList;
    std::unordered_map<std::string, CpkEntry> entries;

    // Small LRU cache (max 2 entries) for CRILAYLA-compressed entries
    mutable std::list<CachedEntry> decompCache;
    static constexpr size_t kMaxCacheEntries = 2;

    // Reads exact bytes from the CPK file at offset.
    bool readRawAt(uint64_t offset, uint8_t* dst, size_t length) const {
        if (length == 0) return true;
        if (offset > archiveSize || length > archiveSize - offset) return false;
        file.clear();
        file.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
        if (!file.good()) return false;
        file.read(reinterpret_cast<char*>(dst), static_cast<std::streamsize>(length));
        return file.gcount() == static_cast<std::streamsize>(length);
    }

    // Reads a named CPK chunk (e.g., "CPK ", "TOC ", "ITOC") and parses its @UTF payload.
    bool readUtfChunk(uint64_t chunkOffset, const char expectedTag[4], UtfTable& outTable) const {
        uint8_t hdr[16]{};
        if (!readRawAt(chunkOffset, hdr, sizeof(hdr))) return false;
        if (std::memcmp(hdr, expectedTag, 4) != 0) return false;
        uint64_t payloadSize = readLE64(hdr + 8);
        if (payloadSize == 0 || payloadSize > (1ULL << 30)) return false;
        std::vector<uint8_t> payload(static_cast<size_t>(payloadSize));
        if (!readRawAt(chunkOffset + 16, payload.data(), payload.size())) return false;
        return parseUtfTable(std::move(payload), outTable);
    }

    // Returns decompressed bytes for an entry from the LRU cache, decompressing it on a miss.
    const std::vector<uint8_t>* getDecompressedLocked(const CpkEntry& entry) const {
        for (auto it = decompCache.begin(); it != decompCache.end(); ++it) {
            if (it->key == entry.virtualPath) {
                decompCache.splice(decompCache.begin(), decompCache, it);
                return &decompCache.front().data;
            }
        }

        std::vector<uint8_t> compressed(static_cast<size_t>(entry.storedSize));
        if (!readRawAt(entry.offset, compressed.data(), compressed.size())) return nullptr;

        std::vector<uint8_t> decompressed;
        if (!decompressCrilayla(compressed, decompressed)) return nullptr;

        if (decompCache.size() >= kMaxCacheEntries) {
            decompCache.pop_back();
        }
        decompCache.push_front(CachedEntry{entry.virtualPath, std::move(decompressed)});
        return &decompCache.front().data;
    }

    // Checks whether an entry starts with CRILAYLA and records its uncompressed size.
    void finalizeEntry(CpkEntry& e) {
        e.uncompressedSize = e.storedSize;
        e.isCompressed = false;
        if (e.storedSize >= 16) {
            uint8_t magic[16]{};
            if (readRawAt(e.offset, magic, sizeof(magic)) &&
                std::memcmp(magic, "CRILAYLA", 8) == 0) {
                uint32_t uncomp = readLE32(magic + 8);
                e.uncompressedSize = 0x100ULL + static_cast<uint64_t>(uncomp);
                e.isCompressed = true;
            }
        }
    }

    // Closes the CPK file handle and clears all indexed entries and cached data.
    void close() {
        std::lock_guard<std::mutex> lock(ioMutex);
        if (file.is_open()) file.close();
        archivePath.clear();
        archiveSize = 0;
        fileList.clear();
        entries.clear();
        decompCache.clear();
    }
};

// Constructs an unmounted CpkArchivePlugin.
CpkArchivePlugin::CpkArchivePlugin() : impl_(std::make_unique<Impl>()) {}
// Closes the CPK file handle on destruction.
CpkArchivePlugin::~CpkArchivePlugin() { unmount(); }

// Returns true if inputPath is a .cpk file starting with the "CPK " magic bytes.
bool CpkArchivePlugin::canHandle(const std::filesystem::path& inputPath) const {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(inputPath, ec)) return false;
    if (internal::toLower(inputPath.extension().string()) != ".cpk") return false;

    std::ifstream f(inputPath, std::ios::binary);
    if (!f.is_open()) return false;
    char magic[4]{};
    f.read(magic, 4);
    return f.gcount() == 4 && std::memcmp(magic, "CPK ", 4) == 0;
}

// Opens a CPK file and indexes its entries from either the TOC or ITOC table.
bool CpkArchivePlugin::mount(const std::filesystem::path& inputPath,
                             const MountOptions& /*options*/) {
    unmount();

    std::error_code ec;
    if (!std::filesystem::is_regular_file(inputPath, ec)) return false;

    std::lock_guard<std::mutex> lock(impl_->ioMutex);
    impl_->archiveSize = std::filesystem::file_size(inputPath, ec);
    if (ec || impl_->archiveSize < 16) return false;

    impl_->file.open(inputPath, std::ios::binary);
    if (!impl_->file.is_open()) return false;
    impl_->archivePath = inputPath;

    auto failMount = [this]() {
        impl_->file.close();
        impl_->archivePath.clear();
        impl_->archiveSize = 0;
        return false;
    };

    // Parse the root CPK header table to find TOC, ITOC, and content offsets.
    UtfTable headerTable;
    if (!impl_->readUtfChunk(0, "CPK ", headerTable) || headerTable.rows.empty()) {
        return failMount();
    }

    uint64_t tocOffset = headerTable.getUInt(0, "TocOffset", 0);
    uint64_t contentOffset = headerTable.getUInt(0, "ContentOffset", 0);
    uint64_t itocOffset = headerTable.getUInt(0, "ItocOffset", 0);
    uint64_t align = headerTable.getUInt(0, "Align", 0x800);
    if (align == 0) align = 0x800;

    // Index named files from the TOC table when present.
    if (tocOffset > 0) {
        UtfTable tocTable;
        if (!impl_->readUtfChunk(tocOffset, "TOC ", tocTable)) {
            return failMount();
        }

        uint64_t addOffset = (contentOffset != 0 && contentOffset < tocOffset)
                                 ? contentOffset
                                 : tocOffset;

        impl_->fileList.reserve(tocTable.rows.size());
        for (size_t r = 0; r < tocTable.rows.size(); ++r) {
            std::string dirName = tocTable.getString(r, "DirName");
            std::string fileName = tocTable.getString(r, "FileName");
            uint64_t relOff = tocTable.getUInt(r, "FileOffset", 0);
            uint64_t fileSize = tocTable.getUInt(r, "FileSize", 0);
            uint64_t id = tocTable.getUInt(r, "ID", r);

            if (fileName.empty()) {
                fileName = std::to_string(id);
            }
            std::string vPath = normalizePath(dirName, fileName);
            uint64_t absOffset = relOff + addOffset;
            if (fileSize == 0 || absOffset > impl_->archiveSize ||
                fileSize > impl_->archiveSize - absOffset) {
                continue;
            }

            // Disambiguate duplicate virtual paths if present
            std::string uniquePath = vPath;
            int suffix = 2;
            while (impl_->entries.count(uniquePath) > 0) {
                uniquePath = vPath + "_" + std::to_string(suffix++);
            }

            CpkEntry entry{};
            entry.virtualPath = uniquePath;
            entry.offset = absOffset;
            entry.storedSize = fileSize;
            impl_->finalizeEntry(entry);

            impl_->fileList.push_back(uniquePath);
            impl_->entries.emplace(std::move(uniquePath), std::move(entry));
        }
        return true;
    }

    // Otherwise fall back to indexing ID-based files from the ITOC table.
    if (itocOffset > 0) {
        UtfTable itocTable;
        if (!impl_->readUtfChunk(itocOffset, "ITOC", itocTable) || itocTable.rows.empty()) {
            return failMount();
        }

        struct ItocItem {
            uint64_t id = 0;
            uint64_t fileSize = 0;
        };
        std::vector<ItocItem> items;

        auto collectItocBlob = [&](const std::string& blobCol) {
            const UtfValue* val = itocTable.get(0, blobCol);
            if (!val || !val->valid || val->data.empty()) return;
            UtfTable sub;
            if (!parseUtfTable(val->data, sub)) return;
            for (size_t r = 0; r < sub.rows.size(); ++r) {
                uint64_t id = sub.getUInt(r, "ID", r);
                uint64_t fSize = sub.getUInt(r, "FileSize", 0);
                if (fSize > 0) {
                    items.push_back(ItocItem{id, fSize});
                }
            }
        };

        collectItocBlob("DataL");
        collectItocBlob("DataH");

        std::sort(items.begin(), items.end(),
                  [](const ItocItem& a, const ItocItem& b) { return a.id < b.id; });

        uint64_t curOffset = contentOffset;
        impl_->fileList.reserve(items.size());
        for (const auto& item : items) {
            curOffset = alignUp(curOffset, align);
            if (curOffset > impl_->archiveSize || item.fileSize > impl_->archiveSize - curOffset) {
                break;
            }

            std::string vPath = "id_" + std::to_string(item.id) + ".bin";
            CpkEntry entry{};
            entry.virtualPath = vPath;
            entry.offset = curOffset;
            entry.storedSize = item.fileSize;
            impl_->finalizeEntry(entry);

            impl_->fileList.push_back(vPath);
            impl_->entries.emplace(std::move(vPath), std::move(entry));
            curOffset += item.fileSize;
        }
        return true;
    }

    return failMount();
}

// Lists all virtual paths indexed inside the CPK.
std::vector<std::string> CpkArchivePlugin::listFiles() const {
    return impl_->fileList;
}

// Extracts (and decompresses if needed) a CPK entry into tempDir.
std::filesystem::path CpkArchivePlugin::extractFile(const std::string& virtualPath,
                                                    const std::filesystem::path& tempDir) {
    auto it = impl_->entries.find(virtualPath);
    if (it == impl_->entries.end()) return {};

    return internal::extractRangeToTempFile(
        virtualPath, tempDir, "cpk_", it->second.uncompressedSize,
        [this, &virtualPath](uint64_t off, uint8_t* dst, size_t len) {
            return readFileRange(virtualPath, off, dst, len);
        });
}

// Closes the CPK archive and frees cached data.
void CpkArchivePlugin::unmount() {
    impl_->close();
}

// Returns the uncompressed byte size of a CPK entry.
uint64_t CpkArchivePlugin::getFileSize(const std::string& virtualPath) const {
    auto it = impl_->entries.find(virtualPath);
    if (it == impl_->entries.end()) return 0;
    return it->second.uncompressedSize;
}

// Reads up to length uncompressed bytes from a CPK entry starting at offset.
size_t CpkArchivePlugin::readFileRange(const std::string& virtualPath,
                                       uint64_t offset,
                                       uint8_t* dst,
                                       size_t length) {
    if (!dst || length == 0) return 0;

    std::lock_guard<std::mutex> lock(impl_->ioMutex);
    auto it = impl_->entries.find(virtualPath);
    if (it == impl_->entries.end()) return 0;

    const CpkEntry& entry = it->second;
    if (offset >= entry.uncompressedSize) return 0;
    size_t toRead = static_cast<size_t>(std::min<uint64_t>(length, entry.uncompressedSize - offset));

    if (!entry.isCompressed) {
        if (!impl_->readRawAt(entry.offset + offset, dst, toRead)) return 0;
        return toRead;
    }

    const std::vector<uint8_t>* data = impl_->getDecompressedLocked(entry);
    if (!data || offset >= data->size()) return 0;
    size_t avail = static_cast<size_t>(std::min<uint64_t>(toRead, data->size() - offset));
    std::memcpy(dst, data->data() + offset, avail);
    return avail;
}

} // namespace vgmb
