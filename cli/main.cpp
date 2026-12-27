#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

#include "vgmb/BundleWriter.hpp"
#include "vgmb/IArchivePlugin.hpp"
#include "vgmb/ISongDiscoveryPlugin.hpp"
#include "vgmb/Manifest.hpp"
#include "vgmb/plugins/CpkArchivePlugin.hpp"
#include "vgmb/plugins/FolderArchivePlugin.hpp"
#include "vgmb/plugins/LooseFilesDiscoveryPlugin.hpp"
#include "vgmb/plugins/NestedContainerArchive.hpp"
#include "vgmb/plugins/WiiUArchivePlugin.hpp"
#include "vgmb/plugins/WwiseContainerArchivePlugin.hpp"
#include "vgmb/plugins/WwiseDiscoveryPlugin.hpp"
#include "vgmb/plugins/ZipArchivePlugin.hpp"

namespace {

// Converts a PlayMode enum value to its display string.
const char* modeToString(vgmb::PlayMode mode) {
    switch (mode) {
        case vgmb::PlayMode::Single:     return "single";
        case vgmb::PlayMode::Layered:    return "layered";
        case vgmb::PlayMode::Sequential: return "sequential";
        case vgmb::PlayMode::Switchable: return "switchable";
    }
    return "unknown";
}

// Deletes the temporary extraction folder automatically when leaving scope.
struct TempDirGuard {
    std::filesystem::path path;
    // Removes the temp directory and all its contents on destruction.
    ~TempDirGuard() {
        if (!path.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    }
};

} // namespace

// Entry point: mounts an input folder/archive, discovers songs, and packs each into a .vgmb bundle.
int main(int argc, char* argv[]) {
    try{
    std::filesystem::path inputPath;
    std::filesystem::path outputDir = "vgmb_out";
    vgmb::MountOptions mountOpts;

    // Parse: vgmb_cli <input> [output_dir] [--keys <key_file>]
    int positional = 0;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--keys" && i + 1 < argc) {
            mountOpts.keyFilePath = argv[++i];
        } else if (positional == 0) {
            inputPath = arg;
            ++positional;
        } else if (positional == 1) {
            outputDir = arg;
            ++positional;
        }
    }

    if (inputPath.empty()) {
        std::cerr << "Usage: vgmb_cli <input_folder_or_archive> [output_dir] [--keys <keys.txt>]\n";
        return 1;
    }

    // Register available archive plugins and pick the first one that supports the input.
    std::vector<std::unique_ptr<vgmb::IArchivePlugin>> archivePlugins;
    archivePlugins.push_back(std::make_unique<vgmb::FolderArchivePlugin>());
    archivePlugins.push_back(std::make_unique<vgmb::ZipArchivePlugin>());
    archivePlugins.push_back(std::make_unique<vgmb::CpkArchivePlugin>());
    archivePlugins.push_back(std::make_unique<vgmb::WwiseContainerArchivePlugin>());
    archivePlugins.push_back(std::make_unique<vgmb::WiiUArchivePlugin>());

    vgmb::IArchivePlugin* archive = nullptr;
    for (auto& plugin : archivePlugins) {
        if (plugin->canHandle(inputPath)) {
            archive = plugin.get();
            break;
        }
    }

    if (!archive) {
        std::cerr << "Error: No archive plugin supports: " << inputPath << "\n";
        return 1;
    }

    // Mount the selected archive with any provided decryption key options.
    std::cout << "Mounting with [" << archive->name() << "]: " << inputPath << "\n";
    if (!archive->mount(inputPath, mountOpts)) {
        std::cerr << "Error: Failed to mount: " << inputPath << "\n";
        return 1;
    }

    // Expand nested containers (.cpk, .pck, .wsp) found inside the mounted archive.
    vgmb::NestedContainerArchive nestedArchive;
    nestedArchive.wrap(archive, inputPath);

    // Prepare a clean temporary folder for extracting files when needed.
    TempDirGuard tempGuard{std::filesystem::temp_directory_path() / "vgmb_cli_work"};
    std::error_code ec;
    std::filesystem::remove_all(tempGuard.path, ec);
    std::filesystem::create_directories(tempGuard.path, ec);

    // Register song discovery plugins and pick the first one that recognizes this archive.
    std::vector<std::unique_ptr<vgmb::ISongDiscoveryPlugin>> discoveryPlugins;
    discoveryPlugins.push_back(std::make_unique<vgmb::WwiseDiscoveryPlugin>(inputPath));
    discoveryPlugins.push_back(std::make_unique<vgmb::LooseFilesDiscoveryPlugin>());

    vgmb::ISongDiscoveryPlugin* discovery = nullptr;
    for (auto& plugin : discoveryPlugins) {
        if (plugin->canHandle(nestedArchive)) {
            discovery = plugin.get();
            break;
        }
    }

    if (!discovery) {
        std::cerr << "Error: No discovery plugin could scan this archive.\n";
        // Unmount the archive and print the final summary.
    nestedArchive.unmount();
        return 1;
    }

    // Run discovery to find all songs in the archive.
    std::cout << "Scanning with [" << discovery->name() << "]...\n";
    auto songs = discovery->discover(nestedArchive, tempGuard.path);
    std::cout << "Discovered " << songs.size() << " song(s).\n";

    if (songs.empty()) {
        // Unmount the archive and print the final summary.
    nestedArchive.unmount();
        return 0;
    }

    // Pack each discovered song and its manifest into a separate .vgmb bundle file.
    std::filesystem::create_directories(outputDir, ec);
    int packedCount = 0;

    for (const auto& song : songs) {
        std::filesystem::path bundlePath = outputDir / (song.manifest.title + ".vgmb");
        std::string manifestJson = vgmb::SerializeManifest(song.manifest);

        vgmb::BundleWriter writer;
        if (!writer.open(bundlePath)) {
            std::cerr << "Error: Could not create " << bundlePath << "\n";
            continue;
        }

        // Write manifest.json and each unique referenced audio file into the bundle.
        bool ok = writer.addText("manifest.json", manifestJson);
        std::unordered_set<std::string> packedFiles;
        for (size_t i = 0; ok && i < song.sources.size(); ++i) {
            const std::string& entryName = song.manifest.variants[i].file;
            if (!packedFiles.insert(entryName).second) {
                continue; // Already packed (e.g., multiple subsongs from one .bnk)
            }
            auto diskPath = nestedArchive.extractFile(song.sources[i].virtualPath, tempGuard.path);
            if (diskPath.empty()) {
                ok = false;
                break;
            }
            ok = writer.addFile(entryName, diskPath);
        }

        if (ok && writer.finalize()) {
            std::cout << "  Packed: " << bundlePath.filename().string()
                      << " (" << modeToString(song.manifest.mode)
                      << ", " << song.manifest.variants.size() << " variant(s))\n";
            ++packedCount;
        } else {
            std::cerr << "  Failed: " << bundlePath.filename().string() << "\n";
        }
    }

    // Unmount the archive and print the final summary.
    nestedArchive.unmount();
    std::cout << "Done. Packed " << packedCount << "/" << songs.size() << " bundle(s) into "
              << outputDir << "\n";
    return 0;

    } catch (const std::exception& e) {
        std::cerr << "\n[CRASH] Uncaught exception: " << e.what() << "\n";
        return 1;
    }
}