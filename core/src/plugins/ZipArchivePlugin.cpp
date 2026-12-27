#include "vgmb/plugins/ZipArchivePlugin.hpp"
#include "../InternalUtils.hpp"

#include <miniz.h>

namespace vgmb {

// Internal state holding the miniz archive handle and file list.
struct ZipArchivePlugin::Impl {
    mz_zip_archive archive{};
    bool isOpen = false;
    std::vector<std::string> files;
};

// Creates an unmounted ZipArchivePlugin.
ZipArchivePlugin::ZipArchivePlugin() : impl_(std::make_unique<Impl>()) {}

// Closes the open ZIP file on destruction.
ZipArchivePlugin::~ZipArchivePlugin() {
    unmount();
}

// Returns true if inputPath is a regular .zip, .pk3, or .vgmb file.
bool ZipArchivePlugin::canHandle(const std::filesystem::path& inputPath) const {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(inputPath, ec)) {
        return false;
    }

    std::string ext = internal::toLower(inputPath.extension().string());

    return ext == ".zip" || ext == ".pk3" || ext == ".vgmb";
}

// Opens the ZIP file with miniz and collects the names of all non-directory entries.
bool ZipArchivePlugin::mount(const std::filesystem::path& inputPath,
                             const MountOptions& /*options*/) {
    unmount();

    if (!mz_zip_reader_init_file(&impl_->archive, inputPath.string().c_str(), 0)) {
        return false;
    }

    impl_->isOpen = true;
    mz_uint numFiles = mz_zip_reader_get_num_files(&impl_->archive);

    for (mz_uint i = 0; i < numFiles; ++i) {
        if (mz_zip_reader_is_file_a_directory(&impl_->archive, i)) {
            continue;
        }

        char filename[512];
        mz_uint len = mz_zip_reader_get_filename(&impl_->archive, i, filename, sizeof(filename));
        if (len > 0) {
            impl_->files.emplace_back(filename);
        }
    }

    return true;
}

// Returns the list of file paths inside the open ZIP.
std::vector<std::string> ZipArchivePlugin::listFiles() const {
    return impl_->files;
}

// Extracts one entry from the ZIP into tempDir and returns its disk path.
std::filesystem::path ZipArchivePlugin::extractFile(
    const std::string& virtualPath,
    const std::filesystem::path& tempDir) {
    if (!impl_->isOpen) {
        return {};
    }

    std::filesystem::path outPath = tempDir / std::filesystem::path(virtualPath);
    std::error_code ec;
    std::filesystem::create_directories(outPath.parent_path(), ec);

    if (!mz_zip_reader_extract_file_to_file(&impl_->archive,
                                            virtualPath.c_str(),
                                            outPath.string().c_str(),
                                            0)) {
        return {};
    }

    return outPath;
}

// Closes the miniz reader and clears the indexed file list.
void ZipArchivePlugin::unmount() {
    if (impl_ && impl_->isOpen) {
        mz_zip_reader_end(&impl_->archive);
        impl_->isOpen = false;
    }
    if (impl_) {
        impl_->files.clear();
    }
}

} // namespace vgmb