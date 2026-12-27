#include "VgmStreamFile.hpp"
#include "vgmb/IArchivePlugin.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>

namespace vgmb {

namespace {

// Copies a C++ string into a fixed-size C buffer and ensures null termination.
void copyStreamName(char* dst, size_t length, const std::string& src) {
    if (length == 0) return;
    std::strncpy(dst, src.c_str(), length - 1);
    dst[length - 1] = '\0';
}

// ---------------------------------------------------------------------------
// 1. ArchiveStreamFile (streams directly from an IArchivePlugin)
// ---------------------------------------------------------------------------
struct ArchiveStreamFile {
    STREAMFILE sf{}; // MUST be first member for C-style casting
    IArchivePlugin* archive = nullptr;
    std::string virtualPath;
    uint64_t fileSize = 0;
    offv_t lastOffset = 0;
};

STREAMFILE* makeArchiveStreamFileRaw(IArchivePlugin* archive, const std::string& virtualPath);

// Reads bytes from the archive starting at offset and updates the tracked position.
size_t archiveSfRead(STREAMFILE* sf, uint8_t* dst, offv_t offset, size_t length) {
    auto* asf = reinterpret_cast<ArchiveStreamFile*>(sf);
    if (offset < 0 || static_cast<uint64_t>(offset) >= asf->fileSize) return 0;
    size_t bytesRead = asf->archive->readFileRange(
        asf->virtualPath, static_cast<uint64_t>(offset), dst, length);
    asf->lastOffset = offset + static_cast<offv_t>(bytesRead);
    return bytesRead;
}

// Returns the total byte size of the archive file.
size_t archiveSfGetSize(STREAMFILE* sf) {
    auto* asf = reinterpret_cast<ArchiveStreamFile*>(sf);
    return static_cast<size_t>(asf->fileSize);
}

// Returns the byte offset reached by the most recent read.
offv_t archiveSfGetOffset(STREAMFILE* sf) {
    auto* asf = reinterpret_cast<ArchiveStreamFile*>(sf);
    return asf->lastOffset;
}

// Writes the file's virtual path into the provided buffer.
void archiveSfGetName(STREAMFILE* sf, char* name, size_t length) {
    auto* asf = reinterpret_cast<ArchiveStreamFile*>(sf);
    copyStreamName(name, length, asf->virtualPath);
}

// Opens a sibling file from the same archive if it exists.
STREAMFILE* archiveSfOpen(STREAMFILE* sf, const char* const filename, size_t /*buffersize*/) {
    auto* asf = reinterpret_cast<ArchiveStreamFile*>(sf);
    if (!filename || filename[0] == '\0') return nullptr;
    if (asf->archive->getFileSize(filename) == 0) return nullptr;
    return makeArchiveStreamFileRaw(asf->archive, filename);
}

// Frees an ArchiveStreamFile instance.
void archiveSfClose(STREAMFILE* sf) {
    delete reinterpret_cast<ArchiveStreamFile*>(sf);
}

// Allocates and wires up a raw STREAMFILE backed by an archive plugin.
STREAMFILE* makeArchiveStreamFileRaw(IArchivePlugin* archive, const std::string& virtualPath) {
    uint64_t sz = archive->getFileSize(virtualPath);
    if (sz == 0) return nullptr;

    auto* asf = new ArchiveStreamFile();
    asf->sf.read       = archiveSfRead;
    asf->sf.get_size   = archiveSfGetSize;
    asf->sf.get_offset = archiveSfGetOffset;
    asf->sf.get_name   = archiveSfGetName;
    asf->sf.open       = archiveSfOpen;
    asf->sf.close      = archiveSfClose;
    asf->archive       = archive;
    asf->virtualPath   = virtualPath;
    asf->fileSize      = sz;
    return &asf->sf;
}

// ---------------------------------------------------------------------------
// 2. RangeStreamFile (clamped byte range inside a file on disk, e.g. STORE ZIP)
// ---------------------------------------------------------------------------
struct RangeStreamFile {
    STREAMFILE sf{}; // MUST be first member for C-style casting
    std::filesystem::path filePath;
    std::ifstream file;
    uint64_t startOffset = 0;
    uint64_t size = 0;
    std::string virtualName;
    offv_t lastOffset = 0;
};

// Opens the backing file and builds a raw STREAMFILE restricted to a byte range.
STREAMFILE* makeRangeStreamFileRaw(const std::filesystem::path& filePath,
                                   uint64_t startOffset,
                                   uint64_t size,
                                   const std::string& virtualName);

// Reads bytes within the clamped file range and updates the tracked position.
size_t rangeSfRead(STREAMFILE* sf, uint8_t* dst, offv_t offset, size_t length) {
    auto* rsf = reinterpret_cast<RangeStreamFile*>(sf);
    if (offset < 0 || static_cast<uint64_t>(offset) >= rsf->size || length == 0) return 0;

    uint64_t avail = rsf->size - static_cast<uint64_t>(offset);
    size_t toRead = static_cast<size_t>(std::min<uint64_t>(length, avail));

    rsf->file.clear();
    rsf->file.seekg(static_cast<std::streamoff>(rsf->startOffset + static_cast<uint64_t>(offset)),
                    std::ios::beg);
    rsf->file.read(reinterpret_cast<char*>(dst), static_cast<std::streamsize>(toRead));
    size_t got = static_cast<size_t>(rsf->file.gcount());
    rsf->lastOffset = offset + static_cast<offv_t>(got);
    return got;
}

// Returns the size of the clamped byte range.
size_t rangeSfGetSize(STREAMFILE* sf) {
    auto* rsf = reinterpret_cast<RangeStreamFile*>(sf);
    return static_cast<size_t>(rsf->size);
}

// Returns the relative offset reached by the most recent read.
offv_t rangeSfGetOffset(STREAMFILE* sf) {
    auto* rsf = reinterpret_cast<RangeStreamFile*>(sf);
    return rsf->lastOffset;
}

// Writes the virtual entry name into the provided buffer.
void rangeSfGetName(STREAMFILE* sf, char* name, size_t length) {
    auto* rsf = reinterpret_cast<RangeStreamFile*>(sf);
    copyStreamName(name, length, rsf->virtualName);
}

// Re-opens the same clamped range when requested by vgmstream.
STREAMFILE* rangeSfOpen(STREAMFILE* sf, const char* const filename, size_t /*buffersize*/) {
    auto* rsf = reinterpret_cast<RangeStreamFile*>(sf);
    if (!filename || filename[0] == '\0') return nullptr;
    if (rsf->virtualName != filename) return nullptr;
    return makeRangeStreamFileRaw(rsf->filePath, rsf->startOffset, rsf->size, rsf->virtualName);
}

// Frees a RangeStreamFile instance and closes its file handle.
void rangeSfClose(STREAMFILE* sf) {
    delete reinterpret_cast<RangeStreamFile*>(sf);
}

// Opens the backing file and builds a raw STREAMFILE restricted to a byte range.
STREAMFILE* makeRangeStreamFileRaw(const std::filesystem::path& filePath,
                                   uint64_t startOffset,
                                   uint64_t size,
                                   const std::string& virtualName) {
    if (size == 0) return nullptr;
    auto* rsf = new RangeStreamFile();
    rsf->file.open(filePath, std::ios::binary);
    if (!rsf->file.is_open()) {
        delete rsf;
        return nullptr;
    }

    rsf->sf.read       = rangeSfRead;
    rsf->sf.get_size   = rangeSfGetSize;
    rsf->sf.get_offset = rangeSfGetOffset;
    rsf->sf.get_name   = rangeSfGetName;
    rsf->sf.open       = rangeSfOpen;
    rsf->sf.close      = rangeSfClose;
    rsf->filePath      = filePath;
    rsf->startOffset   = startOffset;
    rsf->size          = size;
    rsf->virtualName   = virtualName;
    return &rsf->sf;
}

// ---------------------------------------------------------------------------
// 3. MemoryStreamFile (reads from a shared in-memory byte buffer)
// ---------------------------------------------------------------------------
struct MemoryStreamFile {
    STREAMFILE sf{}; // MUST be first member for C-style casting
    std::shared_ptr<const std::vector<uint8_t>> buffer;
    std::string virtualName;
    offv_t lastOffset = 0;
};

// Allocates and wires up a raw STREAMFILE backed by a shared byte buffer.
STREAMFILE* makeMemoryStreamFileRaw(std::shared_ptr<const std::vector<uint8_t>> buffer,
                                    const std::string& virtualName);

// Copies bytes from the shared memory buffer and updates the tracked position.
size_t memSfRead(STREAMFILE* sf, uint8_t* dst, offv_t offset, size_t length) {
    auto* msf = reinterpret_cast<MemoryStreamFile*>(sf);
    if (offset < 0 || !msf->buffer || static_cast<uint64_t>(offset) >= msf->buffer->size()) {
        return 0;
    }
    size_t avail = msf->buffer->size() - static_cast<size_t>(offset);
    size_t toCopy = std::min(length, avail);
    std::memcpy(dst, msf->buffer->data() + offset, toCopy);
    msf->lastOffset = offset + static_cast<offv_t>(toCopy);
    return toCopy;
}

// Returns the byte length of the backing memory buffer.
size_t memSfGetSize(STREAMFILE* sf) {
    auto* msf = reinterpret_cast<MemoryStreamFile*>(sf);
    return msf->buffer ? msf->buffer->size() : 0;
}

// Returns the offset reached by the most recent read.
offv_t memSfGetOffset(STREAMFILE* sf) {
    auto* msf = reinterpret_cast<MemoryStreamFile*>(sf);
    return msf->lastOffset;
}

// Writes the virtual entry name into the provided buffer.
void memSfGetName(STREAMFILE* sf, char* name, size_t length) {
    auto* msf = reinterpret_cast<MemoryStreamFile*>(sf);
    copyStreamName(name, length, msf->virtualName);
}

// Re-opens the same in-memory buffer when requested by vgmstream.
STREAMFILE* memSfOpen(STREAMFILE* sf, const char* const filename, size_t /*buffersize*/) {
    auto* msf = reinterpret_cast<MemoryStreamFile*>(sf);
    if (!filename || filename[0] == '\0') return nullptr;
    if (msf->virtualName != filename) return nullptr;
    return makeMemoryStreamFileRaw(msf->buffer, msf->virtualName);
}

// Frees a MemoryStreamFile instance.
void memSfClose(STREAMFILE* sf) {
    delete reinterpret_cast<MemoryStreamFile*>(sf);
}

// Allocates and wires up a raw STREAMFILE backed by a shared byte buffer.
STREAMFILE* makeMemoryStreamFileRaw(std::shared_ptr<const std::vector<uint8_t>> buffer,
                                    const std::string& virtualName) {
    if (!buffer || buffer->empty()) return nullptr;
    auto* msf = new MemoryStreamFile();
    msf->sf.read       = memSfRead;
    msf->sf.get_size   = memSfGetSize;
    msf->sf.get_offset = memSfGetOffset;
    msf->sf.get_name   = memSfGetName;
    msf->sf.open       = memSfOpen;
    msf->sf.close      = memSfClose;
    msf->buffer        = std::move(buffer);
    msf->virtualName   = virtualName;
    return &msf->sf;
}

} // namespace

// Creates an archive-backed STREAMFILE, optionally wrapped with vgmstream's read buffer.
STREAMFILE* CreateArchiveStreamFile(IArchivePlugin& archive,
                                    const std::string& virtualPath,
                                    bool buffered) {
    STREAMFILE* raw = makeArchiveStreamFileRaw(&archive, virtualPath);
    if (!raw) return nullptr;
    return buffered ? open_buffer_streamfile_f(raw, 0) : raw;
}

// Creates a range-clamped disk STREAMFILE, optionally wrapped with vgmstream's read buffer.
STREAMFILE* CreateRangeStreamFile(const std::filesystem::path& filePath,
                                  uint64_t startOffset,
                                  uint64_t size,
                                  const std::string& virtualName,
                                  bool buffered) {
    STREAMFILE* raw = makeRangeStreamFileRaw(filePath, startOffset, size, virtualName);
    if (!raw) return nullptr;
    return buffered ? open_buffer_streamfile_f(raw, 0) : raw;
}

// Creates an in-memory STREAMFILE from a shared byte buffer.
STREAMFILE* CreateMemoryStreamFile(std::shared_ptr<const std::vector<uint8_t>> buffer,
                                   const std::string& virtualName) {
    return makeMemoryStreamFileRaw(std::move(buffer), virtualName);
}

} // namespace vgmb
