#pragma once
#include "vgmb/Manifest.hpp"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <miniz.h>

namespace vgmb{
    // Writes uncompressed .vgmb bundle files (ZIP container with manifest.json and audio payloads).
    class BundleWriter{
    public:
        // Creates a closed BundleWriter.
        BundleWriter() = default;
        // Finalizes and closes the bundle if still open.
        ~BundleWriter();

        BundleWriter(const BundleWriter&) = delete;
        BundleWriter& operator=(const BundleWriter&) = delete;

        // Opens a new bundle file at outputPath for writing.
        bool open(const std::filesystem::path& outputPath);
        // Adds a file from disk to the bundle without compression.
        bool addFile(const std::string& archivePath, const std::filesystem::path& diskPath);
        // Adds an in-memory byte buffer to the bundle without compression.
        bool addMemory(const std::string& archivePath, const void* data, size_t size);
        // Adds a text string as a file entry inside the bundle.
        bool addText(const std::string& archivePath, const std::string& content);
        // Finishes writing the bundle directory and closes the file.
        bool finalize();

    private:
        mz_zip_archive archive_{};
        bool isOpen_ = false;
    };

    // Replaces manifest.json in an existing .vgmb bundle without modifying audio entries (close readers first on Windows).
    bool RewriteBundleManifest(const std::filesystem::path& bundlePath,
                               const Manifest& updatedManifest,
                               std::string* outError = nullptr);
}