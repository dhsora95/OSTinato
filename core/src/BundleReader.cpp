#include "vgmb/BundleReader.hpp"
#include "InternalUtils.hpp"

#include <cstring>
#include <fstream>
#include <memory>
#include <miniz.h>
#include <unordered_map>

namespace vgmb {

namespace {

struct EntryInfo {
    mz_uint fileIndex = 0;
    BundleEntryLocation loc{};
};

} // namespace

// Internal state held behind BundleReader's pimpl pointer.
struct BundleReader::Impl {
    std::filesystem::path bundlePath;
    mz_zip_archive archive{};
    bool isOpen = false;
    Manifest manifest{};
    std::vector<std::string> entryNames;
    std::unordered_map<std::string, EntryInfo> entries;
};

// Constructs an empty, closed BundleReader.
BundleReader::BundleReader() : impl_(std::make_unique<Impl>()) {}
// Closes any open bundle on destruction.
BundleReader::~BundleReader() { close(); }
// Supports moving a BundleReader handle.
BundleReader::BundleReader(BundleReader&&) noexcept = default;
BundleReader& BundleReader::operator=(BundleReader&&) noexcept = default;

// Opens a .vgmb bundle, indexes its entries (recording raw offsets for uncompressed files), and parses manifest.json.
bool BundleReader::open(const std::filesystem::path& bundlePath) {
    close();

    // Initialize the miniz ZIP reader for the bundle file.
    if (!mz_zip_reader_init_file(&impl_->archive, bundlePath.string().c_str(), 0)) {
        return false;
    }

    impl_->isOpen = true;
    impl_->bundlePath = bundlePath;

    // Index every file entry and locate raw byte offsets for uncompressed (STORE) entries.
    std::ifstream rawFile(bundlePath, std::ios::binary);
    mz_uint count = mz_zip_reader_get_num_files(&impl_->archive);

    for (mz_uint i = 0; i < count; ++i) {
        mz_zip_archive_file_stat st{};
        if (!mz_zip_reader_file_stat(&impl_->archive, i, &st)) {
            continue;
        }
        if (st.m_is_directory) continue;

        std::string name = st.m_filename;
        EntryInfo info{};
        info.fileIndex = i;
        info.loc.size = st.m_uncomp_size;
        info.loc.isStored = (st.m_method == 0);

        // Compute exact payload offset inside the ZIP by reading the 30-byte local file header.
        if (info.loc.isStored && rawFile.is_open()) {
            uint8_t lfh[30]{};
            rawFile.clear();
            rawFile.seekg(static_cast<std::streamoff>(st.m_local_header_ofs), std::ios::beg);
            if (rawFile.read(reinterpret_cast<char*>(lfh), sizeof(lfh)) &&
                internal::readLE32(lfh) == 0x04034B50u) {
                uint16_t nameLen = internal::readLE16(lfh + 26);
                uint16_t extraLen = internal::readLE16(lfh + 28);
                info.loc.dataOffset = st.m_local_header_ofs + 30u + nameLen + extraLen;
            } else {
                info.loc.isStored = false;
            }
        }

        impl_->entryNames.push_back(name);
        impl_->entries.emplace(std::move(name), info);
    }

    // Read and parse manifest.json; close the bundle if missing or invalid.
    auto manifestText = readEntryText("manifest.json");
    if (!manifestText) {
        close();
        return false;
    }

    try {
        impl_->manifest = DeserializeManifest(*manifestText);
    } catch (...) {
        close();
        return false;
    }

    return true;
}

// Closes the ZIP reader and resets all cached bundle metadata.
void BundleReader::close() {
    if (!impl_) return;
    if (impl_->isOpen) {
        mz_zip_reader_end(&impl_->archive);
        impl_->isOpen = false;
    }
    impl_->archive = {};
    impl_->bundlePath.clear();
    impl_->manifest = {};
    impl_->entryNames.clear();
    impl_->entries.clear();
}

// Returns true if a bundle is currently open.
bool BundleReader::isOpen() const {
    return impl_ && impl_->isOpen;
}

// Returns the disk path of the currently open bundle.
const std::filesystem::path& BundleReader::path() const {
    return impl_->bundlePath;
}

// Returns the parsed manifest from the currently open bundle.
const Manifest& BundleReader::manifest() const {
    return impl_->manifest;
}

// Returns a list of all entry paths contained in the bundle.
std::vector<std::string> BundleReader::listEntries() const {
    return impl_->entryNames;
}

// Returns true if the given entry path exists in the bundle.
bool BundleReader::hasEntry(const std::string& entryPath) const {
    return impl_->entries.find(entryPath) != impl_->entries.end();
}

// Returns size and raw offset info for an entry, or std::nullopt if not found.
std::optional<BundleEntryLocation> BundleReader::getEntryLocation(const std::string& entryPath) const {
    auto it = impl_->entries.find(entryPath);
    if (it == impl_->entries.end()) return std::nullopt;
    return it->second.loc;
}

// Reads a bundle entry and returns its bytes as a string, or std::nullopt on failure.
std::optional<std::string> BundleReader::readEntryText(const std::string& entryPath) const {
    std::vector<uint8_t> buf;
    if (!readEntryToBuffer(entryPath, buf)) return std::nullopt;
    return std::string(reinterpret_cast<const char*>(buf.data()), buf.size());
}

// Reads a bundle entry's full bytes into outBuf, using a direct file read for uncompressed entries.
bool BundleReader::readEntryToBuffer(const std::string& entryPath, std::vector<uint8_t>& outBuf) const {
    if (!impl_->isOpen) return false;
    auto it = impl_->entries.find(entryPath);
    if (it == impl_->entries.end()) return false;

    const auto& info = it->second;
    outBuf.resize(static_cast<size_t>(info.loc.size));
    if (outBuf.empty()) return true;

    // Fast path for STORE entries: read directly from disk offset.
    if (info.loc.isStored) {
        std::ifstream f(impl_->bundlePath, std::ios::binary);
        if (!f.is_open()) return false;
        f.seekg(static_cast<std::streamoff>(info.loc.dataOffset), std::ios::beg);
        return static_cast<bool>(f.read(reinterpret_cast<char*>(outBuf.data()),
                                        static_cast<std::streamsize>(outBuf.size())));
    }

    return mz_zip_reader_extract_to_mem_no_alloc(
               &impl_->archive,
               info.fileIndex,
               outBuf.data(),
               outBuf.size(),
               0,
               nullptr,
               0) != 0;
}

} // namespace vgmb
