#pragma once

#include "vgmb/AudioProber.hpp"
#include "vgmb/Manifest.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace vgmb {

class IArchivePlugin;

// Metadata for a single discovered audio stream inside a mounted archive.
struct RawTrackInfo {
    std::string virtualPath;     // Path inside the mounted archive
    std::string filename;        // Basename only (e.g., "bgm000.g1l")
    int subsong = 0;
    AudioMetadata metadata{};
};

// A single variant staged inside a curated song, along with its source path.
struct CuratedVariant {
    Variant meta{};              // Serialized into manifest.json
    std::string sourceVirtualPath; // Where to extract raw bytes from the archive
};

// A user-curated song composed of one or more variants ready to export as a .vgmb bundle.
struct CuratedSong {
    std::string title;
    PlayMode mode = PlayMode::Single;
    int sampleRate = 0;
    int64_t loopStart = 0;
    int64_t loopEnd = 0;
    std::vector<CuratedVariant> variants;
    std::vector<SequenceStep> defaultSequence;

    // Builds a ready-to-serialize v1 Manifest for this song.
    Manifest toManifest() const;
};

// Summary returned after batch-exporting curated songs.
struct ExportResult {
    size_t exportedCount = 0;
    size_t failedCount = 0;
    std::vector<std::filesystem::path> outputPaths;
    std::vector<std::string> errors;
};

using ScanProgressCallback = std::function<void(size_t current, size_t total, const std::string& path)>;

// Holds scanned raw tracks and staged curated songs, and exports them to .vgmb bundles.
class CurationSession {
public:
    // Creates an empty curation session.
    CurationSession() = default;

    // Scans a mounted archive for playable audio tracks without creating bundles.
    size_t scanArchive(IArchivePlugin& archive,
                       const std::filesystem::path& tempDir,
                       const ScanProgressCallback& onProgress = nullptr);

    // Returns all raw audio tracks found by the last scan.
    const std::vector<RawTrackInfo>& tracks() const { return tracks_; }
    // Returns a human-readable summary of Wwise cue parsing from the last scan.
    const std::string& wwiseScanSummary() const { return wwiseScanSummary_; }
    // Returns the filesystem path of the archive currently associated with this session.
    const std::string& archiveSourcePath() const { return archiveSourcePath_; }
    // Records the source filesystem path of the archive for workspace saving/reloading.
    void setArchiveSourcePath(const std::string& path) { archiveSourcePath_ = path; }

    // Finds other tracks sharing the exact same sample rate, length, and loop points.
    std::vector<size_t> findMatchingTracks(size_t trackIndex) const;

    // True if any staged song currently references `virtualPath` (and optional `subsong` if >= 0).
    bool isTrackAssigned(const std::string& virtualPath, int subsong = -1) const;

    // Returns the mutable list of staged songs.
    std::vector<CuratedSong>& songs() { return songs_; }
    // Returns the read-only list of staged songs.
    const std::vector<CuratedSong>& songs() const { return songs_; }

    // Creates a Single song referencing the given track.
    size_t createSongFromTrack(size_t trackIndex,
                               const std::string& title = "",
                               const std::string& variantId = "main");

    // Creates a composite song from 1 or more selected track indices (auto-picks Single / Layered / Switchable).
    size_t createSongFromSelection(const std::vector<size_t>& trackIndices,
                                   const std::string& title = "");

    // Adds a track as a new variant inside an existing song.
    bool addTrackToSong(size_t songIndex,
                        size_t trackIndex,
                        const std::string& variantId = "");

    // Removes a variant from a song (removes the song itself if it becomes empty).
    bool removeVariant(size_t songIndex, size_t variantIndex);

    // Removes a song by index.
    bool removeSong(size_t songIndex);

    // Merges all variants from `sourceSongIndex` into `targetSongIndex`, then removes the source.
    bool mergeSongs(size_t targetSongIndex, size_t sourceSongIndex, PlayMode newMode = PlayMode::Layered);

    // Splits one variant out of a song into its own new Single song.
    // Returns new song index, or npos on failure.
    size_t splitVariantToNewSong(size_t songIndex, size_t variantIndex);

    // Reorders variants within a song.
    bool moveVariant(size_t songIndex, size_t fromIndex, size_t toIndex);

    // Recomputes top-level sampleRate/loopStart/loopEnd from the first variant.
    void syncSongMetadata(size_t songIndex);

    // Populates one Single song per unassigned track (useful as a quick starting point).
    void createSingleSongsForAllTracks();

    // Clears tracks and songs.
    void clear();

    static constexpr size_t npos = static_cast<size_t>(-1);

    // Serializes the session's tracks and staged songs to a JSON string.
    std::string serialize() const;
    // Loads tracks and staged songs from a JSON string, returning false on failure.
    bool deserialize(const std::string& json);
    // Saves the curation workspace to a JSON file on disk.
    bool saveToFile(const std::filesystem::path& filePath) const;
    // Loads a curation workspace from a JSON file on disk.
    bool loadFromFile(const std::filesystem::path& filePath);

    // Exports one curated song to <outputDir>/<sanitizedTitle>.vgmb, deduplicating shared source files.
    bool exportSong(size_t songIndex,
                    IArchivePlugin& archive,
                    const std::filesystem::path& outputDir,
                    const std::filesystem::path& tempDir,
                    std::filesystem::path* outBundlePath = nullptr,
                    std::string* outError = nullptr) const;

    // Exports every curated song in the session and returns a summary of successes and errors.
    ExportResult exportAll(IArchivePlugin& archive,
                           const std::filesystem::path& outputDir,
                           const std::filesystem::path& tempDir) const;

private:
    std::string archiveSourcePath_;
    std::string wwiseScanSummary_;
    std::vector<RawTrackInfo> tracks_;
    std::vector<CuratedSong> songs_;
};

} // namespace vgmb
