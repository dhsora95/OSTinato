#include "vgmb/plugins/FolderArchivePlugin.hpp"

#include <fstream>

namespace vgmb {

// Returns true if inputPath is an existing directory on disk.
bool FolderArchivePlugin::canHandle(const std::filesystem::path& inputPath) const {
    std::error_code ec;
    return std::filesystem::is_directory(inputPath, ec);
}

// Recursively scans the folder and records relative paths for all regular files.
bool FolderArchivePlugin::mount(const std::filesystem::path& inputPath,
                                const MountOptions& /*options*/) {
    unmount();

    std::error_code ec;
    if (!std::filesystem::is_directory(inputPath, ec)) {
        return false;
    }

    rootPath_ = inputPath;

    for (const auto& entry : std::filesystem::recursive_directory_iterator(rootPath_, ec)) {
        if (ec) break;
        if (entry.is_regular_file(ec)) {
            auto rel = std::filesystem::relative(entry.path(), rootPath_, ec);
            if (!ec) {
                files_.push_back(rel.generic_string());
            }
        }
    }

    return true;
}

// Returns the list of relative file paths found in the mounted folder.
std::vector<std::string> FolderArchivePlugin::listFiles() const {
    return files_;
}

// Returns the full path to the file on disk without copying it to tempDir.
std::filesystem::path FolderArchivePlugin::extractFile(
    const std::string& virtualPath,
    const std::filesystem::path& /*tempDir*/) {
    std::filesystem::path fullPath = rootPath_ / std::filesystem::path(virtualPath);
    std::error_code ec;
    if (!std::filesystem::is_regular_file(fullPath, ec)) {
        return {};
    }
    return fullPath;
}

// Returns the byte size of the specified file inside the mounted folder.
uint64_t FolderArchivePlugin::getFileSize(const std::string& virtualPath) const {
    std::error_code ec;
    auto sz = std::filesystem::file_size(rootPath_ / std::filesystem::path(virtualPath), ec);
    return ec ? 0 : static_cast<uint64_t>(sz);
}

// Reads up to length bytes directly from the file on disk starting at offset.
size_t FolderArchivePlugin::readFileRange(const std::string& virtualPath,
                                          uint64_t offset,
                                          uint8_t* dst,
                                          size_t length) {
    std::ifstream f(rootPath_ / std::filesystem::path(virtualPath), std::ios::binary);
    if (!f.is_open()) return 0;
    f.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    f.read(reinterpret_cast<char*>(dst), static_cast<std::streamsize>(length));
    return static_cast<size_t>(f.gcount());
}

// Clears the mounted root path and indexed file list.
void FolderArchivePlugin::unmount() {
    rootPath_.clear();
    files_.clear();
}

} // namespace vgmb