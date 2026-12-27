#include "vgmb/CurationSession.hpp"
#include "vgmb/BundleWriter.hpp"
#include "vgmb/IArchivePlugin.hpp"
#include "vgmb/plugins/WwiseHircParser.hpp"
#include "InternalUtils.hpp"

#include <algorithm>
#include <fstream>
#include <nlohmann/json.hpp>
#include <unordered_set>

namespace vgmb {

namespace {

// Returns baseId if unused in song, otherwise appends _2, _3, ... until unique.
std::string makeUniqueVariantId(const CuratedSong& song, const std::string& baseId) {
    std::string candidate = baseId.empty() ? "variant" : baseId;
    auto exists = [&](const std::string& id) {
        for (const auto& v : song.variants) {
            if (v.meta.id == id) return true;
        }
        return false;
    };
    if (!exists(candidate)) return candidate;
    for (int n = 2; n < 10000; ++n) {
        std::string numbered = candidate + "_" + std::to_string(n);
        if (!exists(numbered)) return numbered;
    }
    return candidate + "_extra";
}

// Builds a Variant metadata struct from a scanned RawTrackInfo.
Variant variantFromTrack(const RawTrackInfo& track,
                         const std::string& variantId) {
    const int totalCh = std::max(1, track.metadata.channels);
    Variant v{};
    v.id            = variantId;
    v.file          = "raw/" + track.filename;
    v.subsong       = track.subsong;
    v.totalChannels = totalCh;
    v.numSamples    = track.metadata.numSamples;
    v.hasLoop       = track.metadata.hasLoop;
    v.loopStart     = track.metadata.hasLoop ? track.metadata.loopStart : 0;
    v.loopEnd       = track.metadata.hasLoop ? track.metadata.loopEnd : track.metadata.numSamples;
    return v;
}

// Converts AudioMetadata into a JSON object for workspace saving.
nlohmann::json metadataToJson(const AudioMetadata& m) {
    return nlohmann::json{
        {"sampleRate", m.sampleRate},
        {"channels", m.channels},
        {"numSamples", m.numSamples},
        {"hasLoop", m.hasLoop},
        {"loopStart", m.loopStart},
        {"loopEnd", m.loopEnd},
        {"subsongCount", m.subsongCount},
        {"streamName", m.streamName}
    };
}

// Reads AudioMetadata back from a JSON object with safe defaults.
AudioMetadata metadataFromJson(const nlohmann::json& j) {
    AudioMetadata m{};
    m.sampleRate   = j.value("sampleRate", 0);
    m.channels     = j.value("channels", 0);
    m.numSamples   = j.value("numSamples", int64_t{0});
    m.hasLoop      = j.value("hasLoop", false);
    m.loopStart    = j.value("loopStart", int64_t{0});
    m.loopEnd      = j.value("loopEnd", int64_t{0});
    m.subsongCount = j.value("subsongCount", 1);
    m.streamName   = j.value("streamName", "");
    return m;
}

// Converts a PlayMode enum value to its JSON string name.
nlohmann::json playModeToJson(PlayMode mode) {
    switch (mode) {
        case PlayMode::Single:     return "single";
        case PlayMode::Layered:    return "layered";
        case PlayMode::Sequential: return "sequential";
        case PlayMode::Switchable: return "switchable";
    }
    return "single";
}

// Parses a PlayMode enum value from a JSON string, defaulting to Single.
PlayMode playModeFromJson(const std::string& s) {
    if (s == "layered")    return PlayMode::Layered;
    if (s == "sequential") return PlayMode::Sequential;
    if (s == "switchable") return PlayMode::Switchable;
    return PlayMode::Single;
}

} // namespace

// Builds a serializable v1 Manifest from this curated song.
Manifest CuratedSong::toManifest() const {
    Manifest m{};
    m.schemaVersion   = 1;
    m.title           = title;
    m.mode            = mode;
    m.sampleRate      = sampleRate;
    m.loopStart       = loopStart;
    m.loopEnd         = loopEnd;
    m.defaultSequence = defaultSequence;
    m.variants.reserve(variants.size());
    for (const auto& cv : variants) {
        m.variants.push_back(cv.meta);
    }
    return m;
}

// Scans a mounted archive for playable audio tracks and enriches them with Wwise loop cues when available.
size_t CurationSession::scanArchive(IArchivePlugin& archive,
                                    const std::filesystem::path& tempDir,
                                    const ScanProgressCallback& onProgress) {
    tracks_.clear();
    wwiseScanSummary_.clear();

    // Load any Wwise soundbanks (.bnk) and stream indexes (.wai) to recover missing loop points.
    WwiseCueDatabase wwiseDb;
    PopulateWwiseCues(archive, std::filesystem::path(archiveSourcePath_), wwiseDb);
    size_t wwiseMatches = 0;

    // Collect all files with supported audio extensions before probing.
    const auto& files = archive.listFiles();
    std::vector<std::string> candidates;
    for (const auto& vPath : files) {
        if (internal::shouldProbeAudioFile(std::filesystem::path(vPath))) {
            candidates.push_back(vPath);
        }
    }

    // Probe each candidate file and every playable subsong inside it.
    const size_t total = candidates.size();
    for (size_t i = 0; i < total; ++i) {
        const std::string& virtualPath = candidates[i];
        if (onProgress) onProgress(i + 1, total, virtualPath);

        std::string baseName = std::filesystem::path(virtualPath).filename().string();
        internal::probeArchiveFileSubsongs(
            archive, virtualPath, tempDir,
            [&](int subsong, AudioMetadata&& meta) {
                if (ApplyWwiseCueToTrack(archive, virtualPath, subsong, meta, wwiseDb)) {
                    ++wwiseMatches;
                }
                RawTrackInfo track{};
                track.virtualPath = virtualPath;
                track.filename    = baseName;
                track.subsong     = subsong;
                track.metadata    = std::move(meta);
                tracks_.push_back(std::move(track));
            });
    }

    // Format a compact summary of Wwise parsing results for display in the UI.
    const auto& ws = wwiseDb.stats();
    if (ws.banksParsed > 0) {
        wwiseScanSummary_ = "Wwise: " + std::to_string(ws.banksParsed) + " .bnk (v" +
                            std::to_string(ws.lastBankVersion) + "), tracks " +
                            std::to_string(ws.parsedMusicTracks) + "/" +
                            std::to_string(ws.rawMusicTracks) + ", segs " +
                            std::to_string(ws.parsedMusicSegments) + "/" +
                            std::to_string(ws.rawMusicSegments) + ", ranSeq " +
                            std::to_string(ws.parsedMusicRanSeqCntrs) + "/" +
                            std::to_string(ws.rawMusicRanSeqCntrs) + ", switch " +
                            std::to_string(ws.parsedMusicSwitchCntrs) + "/" +
                            std::to_string(ws.rawMusicSwitchCntrs) + ", cues " +
                            std::to_string(ws.cuesExtracted) + ", prefetch " +
                            std::to_string(ws.prefetchEntries) +
                            (ws.waiEntries > 0 ? (", wai " + std::to_string(ws.waiEntries)) : "") +
                            (ws.unknownVersionBanks > 0 ? (", unknownVer " + std::to_string(ws.unknownVersionBanks)) : "") +
                            (ws.hircParseFailures > 0 ? (", hircErr " + std::to_string(ws.hircParseFailures)) : "") +
                            ", matched " + std::to_string(wwiseMatches);
    }

    return tracks_.size();
}

// Finds other tracks sharing the exact same sample rate, length, and loop boundaries.
std::vector<size_t> CurationSession::findMatchingTracks(size_t trackIndex) const {
    std::vector<size_t> matches;
    if (trackIndex >= tracks_.size()) return matches;

    const auto& ref = tracks_[trackIndex].metadata;
    for (size_t i = 0; i < tracks_.size(); ++i) {
        if (i == trackIndex) continue;
        const auto& other = tracks_[i].metadata;
        if (other.sampleRate == ref.sampleRate &&
            other.numSamples == ref.numSamples &&
            other.loopStart  == ref.loopStart &&
            other.loopEnd    == ref.loopEnd) {
            matches.push_back(i);
        }
    }
    return matches;
}

// Returns true if any curated song currently uses the given archive path (and optional subsong).
bool CurationSession::isTrackAssigned(const std::string& virtualPath, int subsong) const {
    for (const auto& s : songs_) {
        for (const auto& cv : s.variants) {
            if (cv.sourceVirtualPath == virtualPath &&
                (subsong < 0 || cv.meta.subsong == subsong)) {
                return true;
            }
        }
    }
    return false;
}

// Creates a new Single-mode song containing the specified scanned track.
size_t CurationSession::createSongFromTrack(size_t trackIndex,
                                            const std::string& title,
                                            const std::string& variantId) {
    if (trackIndex >= tracks_.size()) return npos;
    const auto& track = tracks_[trackIndex];

    std::string defaultTitle = std::filesystem::path(track.filename).stem().string();
    if (track.subsong > 0) {
        std::string subLabel = !track.metadata.streamName.empty()
                                   ? internal::sanitizeFilename(track.metadata.streamName)
                                   : ("#" + std::to_string(track.subsong));
        defaultTitle += "_" + subLabel;
    }

    CuratedSong song{};
    song.title = title.empty() ? defaultTitle : title;
    song.mode       = PlayMode::Single;
    song.sampleRate = track.metadata.sampleRate;
    song.loopStart  = track.metadata.hasLoop ? track.metadata.loopStart : 0;
    song.loopEnd    = track.metadata.hasLoop ? track.metadata.loopEnd : track.metadata.numSamples;

    CuratedVariant cv{};
    cv.meta = variantFromTrack(track, variantId.empty() ? "main" : variantId);
    cv.sourceVirtualPath = track.virtualPath;
    song.variants.push_back(std::move(cv));

    songs_.push_back(std::move(song));
    return songs_.size() - 1;
}

// Creates a song from one or more selected tracks and auto-picks Single, Layered, Sequential, or Switchable mode.
size_t CurationSession::createSongFromSelection(const std::vector<size_t>& trackIndices,
                                                const std::string& title) {
    std::vector<size_t> valid;
    for (size_t idx : trackIndices) {
        if (idx < tracks_.size()) valid.push_back(idx);
    }
    if (valid.empty()) return npos;

    if (valid.size() == 1) {
        return createSongFromTrack(valid[0], title, "main");
    }

    // Start the song with the first selected track, then add the rest while checking timeline alignment.
    size_t songIdx = createSongFromTrack(
        valid[0],
        title,
        std::filesystem::path(tracks_[valid[0]].filename).stem().string());

    bool allSameTimeline = true;
    const auto& ref = tracks_[valid[0]].metadata;

    for (size_t i = 1; i < valid.size(); ++i) {
        size_t tIdx = valid[i];
        const auto& m = tracks_[tIdx].metadata;
        if (m.sampleRate != ref.sampleRate ||
            m.numSamples != ref.numSamples ||
            m.loopStart  != ref.loopStart ||
            m.loopEnd    != ref.loopEnd) {
            allSameTimeline = false;
        }
        addTrackToSong(songIdx, tIdx, "");
    }

    // Pick Layered if all tracks align identically, Sequential if unlooped, otherwise Switchable.
    if (allSameTimeline) {
        songs_[songIdx].mode = PlayMode::Layered;
    } else if (!ref.hasLoop) {
        songs_[songIdx].mode = PlayMode::Sequential;
    } else {
        songs_[songIdx].mode = PlayMode::Switchable;
    }
    return songIdx;
}

// Appends a scanned track as a new variant inside an existing song and updates play mode if needed.
bool CurationSession::addTrackToSong(size_t songIndex,
                                     size_t trackIndex,
                                     const std::string& variantId) {
    if (songIndex >= songs_.size() || trackIndex >= tracks_.size()) return false;
    auto& song = songs_[songIndex];
    const auto& track = tracks_[trackIndex];

    std::string baseId = variantId.empty()
                             ? std::filesystem::path(track.filename).stem().string()
                             : variantId;
    std::string uniqueId = makeUniqueVariantId(song, baseId);

    CuratedVariant cv{};
    cv.meta = variantFromTrack(track, uniqueId);
    cv.sourceVirtualPath = track.virtualPath;
    song.variants.push_back(std::move(cv));

    if (song.variants.size() == 1) {
        syncSongMetadata(songIndex);
    } else if (song.mode == PlayMode::Single) {
        const auto& a = song.variants.front().meta;
        const auto& b = song.variants.back().meta;
        bool synced = (a.numSamples == b.numSamples &&
                       a.loopStart  == b.loopStart &&
                       a.loopEnd    == b.loopEnd);
        song.mode = synced ? PlayMode::Layered : (!a.hasLoop ? PlayMode::Sequential : PlayMode::Switchable);
    }
    return true;
}

// Removes a variant (and any sequence steps referencing it), deleting the song if empty.
bool CurationSession::removeVariant(size_t songIndex, size_t variantIndex) {
    if (songIndex >= songs_.size()) return false;
    auto& song = songs_[songIndex];
    if (variantIndex >= song.variants.size()) return false;

    std::string removedId = song.variants[variantIndex].meta.id;
    song.variants.erase(song.variants.begin() + static_cast<std::ptrdiff_t>(variantIndex));
    song.defaultSequence.erase(
        std::remove_if(song.defaultSequence.begin(), song.defaultSequence.end(),
                       [&](const SequenceStep& s) { return s.variantId == removedId; }),
        song.defaultSequence.end());

    if (song.variants.empty()) {
        songs_.erase(songs_.begin() + static_cast<std::ptrdiff_t>(songIndex));
    } else {
        if (song.variants.size() == 1) song.mode = PlayMode::Single;
        syncSongMetadata(songIndex);
    }
    return true;
}

// Deletes the curated song at songIndex.
bool CurationSession::removeSong(size_t songIndex) {
    if (songIndex >= songs_.size()) return false;
    songs_.erase(songs_.begin() + static_cast<std::ptrdiff_t>(songIndex));
    return true;
}

// Moves all variants from sourceSongIndex into targetSongIndex and removes the source song.
bool CurationSession::mergeSongs(size_t targetSongIndex, size_t sourceSongIndex, PlayMode newMode) {
    if (targetSongIndex >= songs_.size() || sourceSongIndex >= songs_.size() ||
        targetSongIndex == sourceSongIndex) {
        return false;
    }

    auto& target = songs_[targetSongIndex];
    auto& source = songs_[sourceSongIndex];

    for (auto& cv : source.variants) {
        cv.meta.id = makeUniqueVariantId(target, cv.meta.id);
        target.variants.push_back(std::move(cv));
    }
    target.mode = newMode;
    syncSongMetadata(targetSongIndex);

    songs_.erase(songs_.begin() + static_cast<std::ptrdiff_t>(sourceSongIndex));
    return true;
}

// Splits a variant out of its song into a brand-new Single song.
size_t CurationSession::splitVariantToNewSong(size_t songIndex, size_t variantIndex) {
    if (songIndex >= songs_.size()) return npos;
    auto& song = songs_[songIndex];
    if (variantIndex >= song.variants.size()) return npos;

    CuratedVariant extracted = song.variants[variantIndex];
    std::string newTitle = std::filesystem::path(extracted.meta.file).stem().string();

    removeVariant(songIndex, variantIndex);

    CuratedSong newSong{};
    newSong.title      = newTitle;
    newSong.mode       = PlayMode::Single;
    newSong.sampleRate = songIndex < songs_.size() ? songs_[songIndex].sampleRate : 0;
    newSong.loopStart  = extracted.meta.loopStart;
    newSong.loopEnd    = extracted.meta.loopEnd;
    newSong.variants.push_back(std::move(extracted));

    songs_.push_back(std::move(newSong));
    size_t newIdx = songs_.size() - 1;
    // Try to recover exact sampleRate from scanned track list
    for (const auto& t : tracks_) {
        if (t.virtualPath == songs_[newIdx].variants.front().sourceVirtualPath &&
            t.subsong == songs_[newIdx].variants.front().meta.subsong) {
            songs_[newIdx].sampleRate = t.metadata.sampleRate;
            break;
        }
    }
    return newIdx;
}

// Moves a variant to a new position inside its song and refreshes song metadata.
bool CurationSession::moveVariant(size_t songIndex, size_t fromIndex, size_t toIndex) {
    if (songIndex >= songs_.size()) return false;
    auto& vars = songs_[songIndex].variants;
    if (fromIndex >= vars.size() || toIndex >= vars.size()) return false;
    if (fromIndex == toIndex) return true;

    CuratedVariant moved = std::move(vars[fromIndex]);
    vars.erase(vars.begin() + static_cast<std::ptrdiff_t>(fromIndex));
    vars.insert(vars.begin() + static_cast<std::ptrdiff_t>(toIndex), std::move(moved));
    syncSongMetadata(songIndex);
    return true;
}

// Updates the song's top-level sample rate and loop points to match its first variant.
void CurationSession::syncSongMetadata(size_t songIndex) {
    if (songIndex >= songs_.size()) return;
    auto& song = songs_[songIndex];
    if (song.variants.empty()) return;

    const auto& first = song.variants.front().meta;
    song.loopStart = first.hasLoop ? first.loopStart : 0;
    song.loopEnd   = first.hasLoop ? first.loopEnd : first.numSamples;

    for (const auto& t : tracks_) {
        if (t.virtualPath == song.variants.front().sourceVirtualPath &&
            t.subsong == song.variants.front().meta.subsong) {
            song.sampleRate = t.metadata.sampleRate;
            break;
        }
    }
}

// Replaces staged songs with one Single song per scanned track.
void CurationSession::createSingleSongsForAllTracks() {
    songs_.clear();
    songs_.reserve(tracks_.size());
    for (size_t i = 0; i < tracks_.size(); ++i) {
        createSongFromTrack(i);
    }
}

// Clears all scanned tracks, staged songs, and scan summary text.
void CurationSession::clear() {
    tracks_.clear();
    songs_.clear();
    wwiseScanSummary_.clear();
}

// Serializes the entire curation session (tracks and songs) to formatted JSON.
std::string CurationSession::serialize() const {
    nlohmann::json root;
    root["sessionVersion"]    = 1;
    root["archiveSourcePath"] = archiveSourcePath_;

    // Serialize all scanned raw tracks and their metadata.
    nlohmann::json tracksJson = nlohmann::json::array();
    for (const auto& t : tracks_) {
        tracksJson.push_back(nlohmann::json{
            {"virtualPath", t.virtualPath},
            {"filename", t.filename},
            {"subsong", t.subsong},
            {"metadata", metadataToJson(t.metadata)}
        });
    }
    root["tracks"] = std::move(tracksJson);

    // Serialize all curated songs, variants, and default sequences.
    nlohmann::json songsJson = nlohmann::json::array();
    for (const auto& s : songs_) {
        nlohmann::json varsJson = nlohmann::json::array();
        for (const auto& cv : s.variants) {
            varsJson.push_back(nlohmann::json{
                {"sourceVirtualPath", cv.sourceVirtualPath},
                {"id", cv.meta.id},
                {"file", cv.meta.file},
                {"subsong", cv.meta.subsong},
                {"totalChannels", cv.meta.totalChannels},
                {"channelNames", cv.meta.channelNames},
                {"numSamples", cv.meta.numSamples},
                {"hasLoop", cv.meta.hasLoop},
                {"loopStart", cv.meta.loopStart},
                {"loopEnd", cv.meta.loopEnd}
            });
        }

        nlohmann::json seqJson = nlohmann::json::array();
        for (const auto& step : s.defaultSequence) {
            seqJson.push_back(nlohmann::json{
                {"variantId", step.variantId},
                {"loopCount", step.loopCount},
                {"crossfadeMs", step.crossfadeMs}
            });
        }

        songsJson.push_back(nlohmann::json{
            {"title", s.title},
            {"mode", playModeToJson(s.mode)},
            {"sampleRate", s.sampleRate},
            {"loopStart", s.loopStart},
            {"loopEnd", s.loopEnd},
            {"variants", std::move(varsJson)},
            {"defaultSequence", std::move(seqJson)}
        });
    }
    root["songs"] = std::move(songsJson);

    return root.dump(2);
}

// Restores a curation session from a JSON string, returning false if parsing fails.
bool CurationSession::deserialize(const std::string& json) {
    try {
        nlohmann::json root = nlohmann::json::parse(json);
        clear();
        archiveSourcePath_ = root.value("archiveSourcePath", "");

        // Restore the scanned raw track list.
        if (root.contains("tracks") && root["tracks"].is_array()) {
            for (const auto& tj : root["tracks"]) {
                RawTrackInfo t{};
                t.virtualPath = tj.value("virtualPath", "");
                t.filename    = tj.value("filename", "");
                t.subsong     = tj.value("subsong", 0);
                if (tj.contains("metadata") && tj["metadata"].is_object()) {
                    t.metadata = metadataFromJson(tj["metadata"]);
                }
                tracks_.push_back(std::move(t));
            }
        }

        // Restore curated songs, their variants, and any default sequence steps.
        if (root.contains("songs") && root["songs"].is_array()) {
            for (const auto& sj : root["songs"]) {
                CuratedSong s{};
                s.title      = sj.value("title", "");
                s.mode       = playModeFromJson(sj.value("mode", "single"));
                s.sampleRate = sj.value("sampleRate", 0);
                s.loopStart  = sj.value("loopStart", int64_t{0});
                s.loopEnd    = sj.value("loopEnd", int64_t{0});

                if (sj.contains("variants") && sj["variants"].is_array()) {
                    for (const auto& vj : sj["variants"]) {
                        CuratedVariant cv{};
                        cv.sourceVirtualPath = vj.value("sourceVirtualPath", "");
                        cv.meta.id            = vj.value("id", "");
                        cv.meta.file          = vj.value("file", "");
                        cv.meta.subsong       = vj.value("subsong", 0);
                        cv.meta.totalChannels = vj.value("totalChannels", 0);
                        if (vj.contains("channelNames") && vj["channelNames"].is_array()) {
                            cv.meta.channelNames = vj["channelNames"].get<std::vector<std::string>>();
                        }
                        cv.meta.numSamples    = vj.value("numSamples", int64_t{0});
                        cv.meta.hasLoop       = vj.value("hasLoop", false);
                        cv.meta.loopStart     = vj.value("loopStart", int64_t{0});
                        cv.meta.loopEnd       = vj.value("loopEnd", int64_t{0});
                        s.variants.push_back(std::move(cv));
                    }
                }

                if (sj.contains("defaultSequence") && sj["defaultSequence"].is_array()) {
                    for (const auto& qj : sj["defaultSequence"]) {
                        SequenceStep step{};
                        step.variantId   = qj.value("variantId", "");
                        step.loopCount   = qj.value("loopCount", 1);
                        step.crossfadeMs = qj.value("crossfadeMs", 0);
                        s.defaultSequence.push_back(std::move(step));
                    }
                }

                songs_.push_back(std::move(s));
            }
        }
        return true;
    } catch (...) {
        return false;
    }
}

// Writes the serialized curation workspace to a JSON file on disk.
bool CurationSession::saveToFile(const std::filesystem::path& filePath) const {
    std::error_code ec;
    if (filePath.has_parent_path()) {
        std::filesystem::create_directories(filePath.parent_path(), ec);
    }
    std::ofstream out(filePath, std::ios::binary);
    if (!out.is_open()) return false;
    std::string text = serialize();
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    return static_cast<bool>(out);
}

// Loads a curation workspace from a JSON file on disk.
bool CurationSession::loadFromFile(const std::filesystem::path& filePath) {
    std::ifstream in(filePath, std::ios::binary);
    if (!in.is_open()) return false;
    std::string text((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
    return deserialize(text);
}

// Packs one curated song and its manifest.json into an uncompressed .vgmb bundle.
bool CurationSession::exportSong(size_t songIndex,
                                 IArchivePlugin& archive,
                                 const std::filesystem::path& outputDir,
                                 const std::filesystem::path& tempDir,
                                 std::filesystem::path* outBundlePath,
                                 std::string* outError) const {
    if (songIndex >= songs_.size()) {
        if (outError) *outError = "Invalid song index";
        return false;
    }

    const auto& song = songs_[songIndex];
    if (song.variants.empty()) {
        if (outError) *outError = "Song has no variants";
        return false;
    }

    std::error_code ec;
    std::filesystem::create_directories(outputDir, ec);
    std::filesystem::path bundlePath = outputDir / (internal::sanitizeFilename(song.title) + ".vgmb");

    BundleWriter writer;
    if (!writer.open(bundlePath)) {
        if (outError) *outError = "Could not open output bundle: " + bundlePath.string();
        return false;
    }

    // Deduplicate raw files by sourceVirtualPath (e.g., multiple subsongs from one .bnk or
    // multi-channel stems sharing one .g1l file). Disambiguate colliding basenames from different sources.
    Manifest exportManifest = song.toManifest();
    std::unordered_map<std::string, std::string> sourceToEntry;
    std::unordered_set<std::string> usedEntryNames;
    std::vector<std::filesystem::path> extractedTempFiles;

    bool ok = true;
    for (size_t i = 0; i < song.variants.size(); ++i) {
        const auto& cv = song.variants[i];
        auto existingIt = sourceToEntry.find(cv.sourceVirtualPath);
        if (existingIt != sourceToEntry.end()) {
            exportManifest.variants[i].file = existingIt->second;
            continue;
        }

        std::string entryName = cv.meta.file;
        if (usedEntryNames.count(entryName) > 0) {
            std::filesystem::path ep(entryName);
            std::string parent = ep.parent_path().generic_string();
            std::string stem = ep.stem().string();
            std::string ext = ep.extension().string();
            for (int n = 2; n < 10000; ++n) {
                std::string cand = (parent.empty() ? "" : (parent + "/")) +
                                   stem + "_" + std::to_string(n) + ext;
                if (usedEntryNames.count(cand) == 0) {
                    entryName = std::move(cand);
                    break;
                }
            }
        }

        auto diskPath = archive.extractFile(cv.sourceVirtualPath, tempDir);
        if (diskPath.empty()) {
            if (outError) *outError = "Failed to extract: " + cv.sourceVirtualPath;
            ok = false;
            break;
        }
        extractedTempFiles.push_back(diskPath);

        if (!writer.addFile(entryName, diskPath)) {
            if (outError) *outError = "Failed to pack: " + entryName;
            ok = false;
            break;
        }
        sourceToEntry.emplace(cv.sourceVirtualPath, entryName);
        usedEntryNames.insert(entryName);
        exportManifest.variants[i].file = entryName;
    }

    // Write manifest.json into the bundle once all audio files are packed.
    if (ok) {
        std::string manifestJson = SerializeManifest(exportManifest);
        if (!writer.addText("manifest.json", manifestJson)) {
            if (outError) *outError = "Failed to write manifest.json";
            ok = false;
        }
    }

    // Finalize the ZIP central directory so the bundle is readable.
    if (ok) {
        ok = writer.finalize();
        if (!ok && outError) *outError = "Failed to finalize bundle: " + bundlePath.string();
    }

    // Best-effort cleanup of temp files for this song
    for (const auto& tmp : extractedTempFiles) {
        std::filesystem::remove(tmp, ec);
    }

    if (ok && outBundlePath) {
        *outBundlePath = bundlePath;
    }
    return ok;
}

// Exports every curated song in the session and collects counts and any error messages.
ExportResult CurationSession::exportAll(IArchivePlugin& archive,
                                        const std::filesystem::path& outputDir,
                                        const std::filesystem::path& tempDir) const {
    ExportResult result{};
    for (size_t i = 0; i < songs_.size(); ++i) {
        std::filesystem::path outPath;
        std::string err;
        if (exportSong(i, archive, outputDir, tempDir, &outPath, &err)) {
            ++result.exportedCount;
            result.outputPaths.push_back(std::move(outPath));
        } else {
            ++result.failedCount;
            result.errors.push_back(songs_[i].title + ": " + err);
        }
    }
    return result;
}

} // namespace vgmb
