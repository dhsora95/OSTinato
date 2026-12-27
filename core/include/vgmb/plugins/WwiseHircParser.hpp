#pragma once

#include "vgmb/AudioProber.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace vgmb {

class IArchivePlugin;

// Loop cue timing derived from a Wwise music segment for a specific audio source ID.
struct WwiseMusicCue {
    uint32_t sourceId = 0;
    uint32_t segmentId = 0;
    double loopStartMs = 0.0; // Position in the .wem file (ms)
    double loopEndMs = 0.0;   // Position in the .wem file (ms)
    bool loopsInfinitely = true;
};

// Describes a single audio clip placed on a Wwise music track timeline.
struct WwiseTrackClip {
    uint32_t trackIndex = 0;
    uint32_t sourceId = 0;
    uint32_t fileId = 0;
    double playAtMs = 0.0;
    double beginTrimMs = 0.0;
    double endTrimMs = 0.0;
    double srcDurationMs = 0.0;
};

// Parsed Wwise CAkMusicTrack object holding sub-tracks, clips, and switch mappings.
struct WwiseMusicTrack {
    uint32_t id = 0;
    uint32_t directParentId = 0;
    uint8_t trackType = 0; // 0=Normal, 1=Random, 2=Sequence, 3=Switch
    uint32_t numSubTracks = 0;
    std::vector<uint32_t> sourceIds;
    std::vector<WwiseTrackClip> clips;
    uint32_t switchGroupId = 0;
    uint32_t defaultSwitch = 0;
    std::vector<uint32_t> switchAssocs;
};

// A named timing marker inside a Wwise music segment (such as entry or exit cues).
struct WwiseMusicMarker {
    uint32_t id = 0;
    double posMs = 0.0;
    std::string name;
};

// Parsed Wwise CAkMusicSegment object linking child tracks with segment cue times.
struct WwiseMusicSegment {
    uint32_t id = 0;
    uint32_t directParentId = 0;
    std::vector<uint32_t> childTrackIds;
    double durationMs = 0.0;
    double entryCueMs = 0.0;
    double exitCueMs = 0.0;
    bool hasValidCues = false;
    std::vector<WwiseMusicMarker> markers;
};

// A node in a Wwise random/sequence playlist tree.
struct WwisePlaylistNode {
    uint32_t segmentId = 0;
    uint32_t playlistItemId = 0;
    uint32_t rsType = 0; // 0=ContinuousSequence, 1=StepSequence, 2=ContinuousRandom, 3=StepRandom
    int16_t loopCount = 1; // 0 = infinite loop
    uint32_t weight = 1000;
    std::vector<WwisePlaylistNode> children;
};

// Parsed Wwise CAkMusicRanSeqCntr container describing how segments sequence or loop.
struct WwiseMusicRanSeqCntr {
    uint32_t id = 0;
    uint32_t directParentId = 0;
    std::vector<uint32_t> childIds;
    std::vector<WwisePlaylistNode> playlistRoots;
};

// Maps a switch state key path to a target music node ID.
struct WwiseSwitchLeaf {
    std::vector<uint32_t> keyPath;
    uint32_t audioNodeId = 0;
};

// Parsed Wwise CAkMusicSwitchCntr container storing switch decision rules.
struct WwiseMusicSwitchCntr {
    uint32_t id = 0;
    uint32_t directParentId = 0;
    std::vector<uint32_t> childIds;
    std::vector<uint32_t> argGroups;
    std::vector<uint8_t> argGroupTypes;
    uint8_t mode = 0; // 0=BestMatch, 1=Weighted
    std::vector<WwiseSwitchLeaf> leaves;
};

// Counters summarizing how many Wwise banks, objects, and cues were parsed.
struct WwiseParseStats {
    size_t banksParsed = 0;
    uint32_t lastBankVersion = 0;
    size_t rawMusicTracks = 0;
    size_t parsedMusicTracks = 0;
    size_t rawMusicSegments = 0;
    size_t parsedMusicSegments = 0;
    size_t rawMusicRanSeqCntrs = 0;
    size_t parsedMusicRanSeqCntrs = 0;
    size_t rawMusicSwitchCntrs = 0;
    size_t parsedMusicSwitchCntrs = 0;
    size_t unknownVersionBanks = 0;
    size_t hircParseFailures = 0;
    size_t prefetchEntries = 0;
    size_t waiEntries = 0;
    size_t cuesExtracted = 0;
};

// Collects parsed Wwise .bnk music hierarchy data, prefetch signatures, and .wai stream indexes.
class WwiseCueDatabase {
public:
    // Parses a Wwise .bnk soundbank from an in-memory byte buffer.
    bool parseBankBytes(const uint8_t* data, size_t size);
    // Reads and parses a Wwise .bnk soundbank file from disk.
    bool parseBankFile(const std::filesystem::path& path);
    // Reads and parses a Wwise .bnk soundbank inside a mounted archive.
    bool parseBankFromArchive(IArchivePlugin& archive, const std::string& virtualPath);

    // Parses a PlatinumGames .wai index file from an in-memory byte buffer.
    bool parseWaiBytes(const uint8_t* data, size_t size);
    // Reads and parses a PlatinumGames .wai index file from disk.
    bool parseWaiFile(const std::filesystem::path& path);
    // Reads and parses a PlatinumGames .wai index file inside a mounted archive.
    bool parseWaiFromArchive(IArchivePlugin& archive, const std::string& virtualPath);

    // Returns true if no loop cues have been extracted yet.
    bool empty() const { return cues_.empty(); }
    // Returns true if any music hierarchy objects were parsed from soundbanks.
    bool hasMusicGraph() const {
        return !segments_.empty() || !tracks_.empty() ||
               !ranSeqCntrs_.empty() || !switchCntrs_.empty();
    }
    // Returns the number of extracted loop cues.
    size_t cueCount() const { return cues_.size(); }
    // Returns the number of indexed DIDX/DATA prefetch entries.
    size_t prefetchCount() const { return prefetchEntryCount_; }
    // Returns parsing statistics collected across all loaded banks and indexes.
    const WwiseParseStats& stats() const { return stats_; }

    // Returns all parsed CAkMusicTrack objects keyed by ID.
    const std::unordered_map<uint32_t, WwiseMusicTrack>& tracks() const { return tracks_; }
    // Returns all parsed CAkMusicSegment objects keyed by ID.
    const std::unordered_map<uint32_t, WwiseMusicSegment>& segments() const { return segments_; }
    // Returns all parsed CAkMusicRanSeqCntr objects keyed by ID.
    const std::unordered_map<uint32_t, WwiseMusicRanSeqCntr>& ranSeqCntrs() const { return ranSeqCntrs_; }
    // Returns all parsed CAkMusicSwitchCntr objects keyed by ID.
    const std::unordered_map<uint32_t, WwiseMusicSwitchCntr>& switchCntrs() const { return switchCntrs_; }

    // Resolves a Wwise sourceID from a container filename + byte offset using parsed .wai indexes.
    std::optional<uint32_t> findWaiSourceId(const std::string& containerFilename, uint64_t sliceOffset) const;

    // Resolves a Wwise sourceID from embedded prefetch bytes (e.g., for .wsp streams).
    std::optional<uint32_t> matchPrefetchBytes(const uint8_t* prefix, size_t prefixLen) const;

    // Shared 4-tier sourceID resolution: subsong streamName -> filename numeric ID -> .wai -> DIDX/DATA prefetch.
    std::optional<uint32_t> resolveSourceId(IArchivePlugin& archive,
                                            const std::string& virtualPath,
                                            int subsong,
                                            const AudioMetadata& meta) const;

    // Looks up loop cue timing for a Wwise sourceID.
    const WwiseMusicCue* findCue(uint32_t sourceId) const;

private:
    void rebuildDerivedCues();

    struct WemSignature {
        std::vector<uint8_t> fmtBytes;
        std::vector<uint8_t> dataHead;
    };

    struct PrefetchEntry {
        uint32_t sourceId = 0;
        WemSignature sig;
    };

    std::unordered_map<uint64_t, std::vector<PrefetchEntry>> prefetchBuckets_;
    std::unordered_map<std::string, uint32_t> waiLookup_;

    std::unordered_map<uint32_t, WwiseMusicTrack> tracks_;
    std::unordered_map<uint32_t, WwiseMusicSegment> segments_;
    std::unordered_map<uint32_t, WwiseMusicRanSeqCntr> ranSeqCntrs_;
    std::unordered_map<uint32_t, WwiseMusicSwitchCntr> switchCntrs_;

    std::unordered_map<uint32_t, WwiseMusicCue> cues_;
    std::unordered_map<uint32_t, std::pair<int, double>> cueScores_;
    size_t prefetchEntryCount_ = 0;
    WwiseParseStats stats_{};
};

// Loads all .bnk/.wai files found in the archive and nearby folders on disk into db.
void PopulateWwiseCues(IArchivePlugin& archive,
                       const std::filesystem::path& sourcePath,
                       WwiseCueDatabase& db);

// Applies a matching Wwise loop cue to meta if the audio file has no embedded loop points and loops infinitely.
bool ApplyWwiseCueToTrack(IArchivePlugin& archive,
                          const std::string& virtualPath,
                          int subsong,
                          AudioMetadata& meta,
                          const WwiseCueDatabase& db);

} // namespace vgmb
