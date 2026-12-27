#include "vgmb/BundleWriter.hpp"
#include "vgmb/BundleReader.hpp"

#include <vector>

namespace vgmb {
    // Automatically finalizes and closes the bundle if it is still open on destruction.
    BundleWriter::~BundleWriter(){
        if(isOpen_){
            finalize();
        }
    }

    // Opens a new uncompressed ZIP-based .vgmb bundle file for writing.
    bool BundleWriter::open(const std::filesystem::path& outputPath){
        if(isOpen_){
            return false;
        }

        archive_ = {};
        if(!mz_zip_writer_init_file(&archive_, outputPath.string().c_str(), 0)){
            return false;
        }

        isOpen_ = true;
        return true;
    }

    // Copies an existing file from disk into the bundle without compression.
    bool BundleWriter::addFile(const std::string& archivePath, const std::filesystem::path& diskPath){
        if(!isOpen_){
            return false;
        }
        return mz_zip_writer_add_file(&archive_, archivePath.c_str(), diskPath.string().c_str(), nullptr, 0, MZ_NO_COMPRESSION);
    }

    // Writes a raw in-memory byte buffer as an uncompressed entry in the bundle.
    bool BundleWriter::addMemory(const std::string& archivePath, const void* data, size_t size){
        if(!isOpen_){
            return false;
        }
        return mz_zip_writer_add_mem(&archive_, archivePath.c_str(), data, size, MZ_NO_COMPRESSION);
    }

    // Writes a text string as an uncompressed entry in the bundle.
    bool BundleWriter::addText(const std::string& archivePath, const std::string& content){
        return addMemory(archivePath, content.data(), content.size());
    }

    // Writes the ZIP central directory and closes the bundle file.
    bool BundleWriter::finalize(){
        if(!isOpen_){
            return false;
        }

        bool finalized = mz_zip_writer_finalize_archive(&archive_);
        bool ended = mz_zip_writer_end(&archive_);
        isOpen_ = false;

        return finalized && ended;
    }

    // Rewrites an existing .vgmb bundle with a new manifest.json while keeping all audio payloads intact.
    bool RewriteBundleManifest(const std::filesystem::path& bundlePath,
                               const Manifest& updatedManifest,
                               std::string* outError) {
        struct RawEntry {
            std::string name;
            std::vector<uint8_t> bytes;
        };
        std::vector<RawEntry> rawEntries;

        // Read all existing non-manifest entries into memory before overwriting the file.
        {
            BundleReader reader;
            if (!reader.open(bundlePath)) {
                if (outError) *outError = "Could not open existing .vgmb bundle for reading.";
                return false;
            }
            for (const auto& entry : reader.listEntries()) {
                if (entry == "manifest.json") continue;
                RawEntry re{entry, {}};
                if (!reader.readEntryToBuffer(entry, re.bytes)) {
                    if (outError) *outError = "Failed to read existing payload: " + entry;
                    return false;
                }
                rawEntries.push_back(std::move(re));
            }
            reader.close();
        }

        // Write the updated manifest and preserved payloads into a temporary sibling file.
        std::filesystem::path tmpPath = bundlePath;
        tmpPath += ".tmp";

        {
            BundleWriter writer;
            if (!writer.open(tmpPath)) {
                if (outError) *outError = "Could not create temporary bundle file.";
                return false;
            }
            if (!writer.addText("manifest.json", SerializeManifest(updatedManifest))) {
                if (outError) *outError = "Failed to serialize updated manifest.json.";
                return false;
            }
            for (const auto& re : rawEntries) {
                if (!writer.addMemory(re.name, re.bytes.data(), re.bytes.size())) {
                    if (outError) *outError = "Failed to copy payload: " + re.name;
                    return false;
                }
            }
            if (!writer.finalize()) {
                if (outError) *outError = "Failed to finalize temporary bundle.";
                return false;
            }
        }

        // Replace the original bundle file with the completed temporary file.
        std::error_code ec;
        std::filesystem::remove(bundlePath, ec);
        std::filesystem::rename(tmpPath, bundlePath, ec);
        if (ec) {
            if (outError) *outError = "Failed to replace .vgmb file: " + ec.message();
            return false;
        }
        return true;
    }
}