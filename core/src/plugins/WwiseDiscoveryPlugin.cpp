#include "vgmb/plugins/WwiseDiscoveryPlugin.hpp"
#include "vgmb/AudioProber.hpp"
#include "vgmb/plugins/WwiseHircParser.hpp"
#include "../InternalUtils.hpp"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <unordered_map>
#include <unordered_set>

namespace vgmb {

namespace {

using internal::sanitizeFilename;
using internal::toLower;

constexpr int64_t kSyncToleranceSamples = 512;

struct ProbedTrack {
    std::string virtualPath;
    std::string filename;
    int subsong = 0;
    AudioMetadata info{};
    std::optional<uint32_t> sourceId;
};

struct PlaylistStepRef {
    uint32_t segmentId = 0;
    int loopCount = 1; // <= 0 => infinite loop
};

// Returns base if unused, otherwise appends _2, _3, ... until a unique ID is found.
std::string makeUniqueId(std::unordered_set<std::string>& used, const std::string& base) {
    std::string candidate = base.empty() ? "item" : base;
    if (used.insert(candidate).second) return candidate;
    for (int n = 2; n < 100000; ++n) {
        std::string numbered = candidate + "_" + std::to_string(n);
        if (used.insert(numbered).second) return numbered;
    }
    return candidate + "_extra";
}

// Assigns a deduplicated raw/ archive path for a probed track, reusing paths for the same source file.
std::string makeUniqueArchiveFile(std::unordered_map<std::string, std::string>& sourceToEntry,
                                  std::unordered_set<std::string>& usedEntries,
                                  const ProbedTrack& tr) {
    auto it = sourceToEntry.find(tr.virtualPath);
    if (it != sourceToEntry.end()) return it->second;

    std::string base = "raw/" + sanitizeFilename(tr.filename);
    std::string entry = base;
    if (usedEntries.count(entry) > 0) {
        std::filesystem::path ep(base);
        std::string stem = ep.stem().string();
        std::string ext = ep.extension().string();
        for (int n = 2; n < 100000; ++n) {
            std::string cand = "raw/" + stem + "_" + std::to_string(n) + ext;
            if (usedEntries.count(cand) == 0) {
                entry = std::move(cand);
                break;
            }
        }
    }
    sourceToEntry.emplace(tr.virtualPath, entry);
    usedEntries.insert(entry);
    return entry;
}

// Returns true if two or more tracks share matching sample rate, length, and loop boundaries within tolerance.
bool areTracksTimelineSynced(const std::vector<size_t>& idxs,
                             const std::vector<ProbedTrack>& tracks) {
    if (idxs.size() < 2) return false;
    const auto& ref = tracks[idxs.front()].info;
    int64_t refLS = ref.hasLoop ? ref.loopStart : 0;
    int64_t refLE = ref.hasLoop ? ref.loopEnd : ref.numSamples;
    for (size_t i = 1; i < idxs.size(); ++i) {
        const auto& m = tracks[idxs[i]].info;
        int64_t mLS = m.hasLoop ? m.loopStart : 0;
        int64_t mLE = m.hasLoop ? m.loopEnd : m.numSamples;
        if (m.sampleRate != ref.sampleRate) return false;
        if (std::llabs(m.numSamples - ref.numSamples) > kSyncToleranceSamples) return false;
        if (std::llabs(mLS - refLS) > kSyncToleranceSamples) return false;
        if (std::llabs(mLE - refLE) > kSyncToleranceSamples) return false;
    }
    return true;
}

// Builds a DiscoveredSong manifest and source list from selected track indices and labels.
DiscoveredSong buildSongFromTracks(const std::string& title,
                                   PlayMode mode,
                                   const std::vector<std::pair<size_t, std::string>>& trackItems,
                                   const std::vector<ProbedTrack>& probed,
                                   const std::vector<SequenceStep>& sequence = {}) {
    DiscoveredSong song{};
    const auto& firstInfo = probed[trackItems.front().first].info;

    song.manifest.title = sanitizeFilename(title);
    song.manifest.mode = mode;
    song.manifest.sampleRate = firstInfo.sampleRate;
    song.manifest.loopStart = firstInfo.hasLoop ? firstInfo.loopStart : 0;
    song.manifest.loopEnd = firstInfo.hasLoop ? firstInfo.loopEnd : firstInfo.numSamples;
    song.manifest.defaultSequence = sequence;

    std::unordered_set<std::string> usedIds;
    std::unordered_map<std::string, std::string> sourceToEntry;
    std::unordered_set<std::string> usedEntries;

    for (const auto& item : trackItems) {
        const auto& tr = probed[item.first];
        std::string varId = makeUniqueId(usedIds, item.second);
        std::string archiveFile = makeUniqueArchiveFile(sourceToEntry, usedEntries, tr);

        Variant v{};
        v.id = varId;
        v.file = archiveFile;
        v.subsong = tr.subsong;
        v.totalChannels = tr.info.channels;
        v.numSamples = tr.info.numSamples;
        v.hasLoop = tr.info.hasLoop;
        v.loopStart = tr.info.hasLoop ? tr.info.loopStart : 0;
        v.loopEnd = tr.info.hasLoop ? tr.info.loopEnd : tr.info.numSamples;

        song.manifest.variants.push_back(std::move(v));
        song.sources.push_back(DiscoveredVariantSource{varId, tr.virtualPath, tr.subsong});
    }

    return song;
}

// Collects unclaimed probed track indices belonging to a Wwise music segment.
void collectSegmentTracks(const WwiseCueDatabase& db,
                          uint32_t segId,
                          const std::unordered_map<uint32_t, std::vector<uint32_t>>& tracksByParent,
                          const std::unordered_map<uint32_t, size_t>& sourceToTrack,
                          const std::vector<bool>& claimed,
                          std::unordered_set<size_t>& seenLocal,
                          std::vector<size_t>& outTrackIdxs) {
    auto sit = db.segments().find(segId);
    if (sit == db.segments().end()) return;

    std::vector<uint32_t> childIds = sit->second.childTrackIds;
    auto pit = tracksByParent.find(segId);
    if (pit != tracksByParent.end()) {
        for (uint32_t tid : pit->second) {
            if (std::find(childIds.begin(), childIds.end(), tid) == childIds.end()) {
                childIds.push_back(tid);
            }
        }
    }

    for (uint32_t tid : childIds) {
        auto tit = db.tracks().find(tid);
        if (tit == db.tracks().end()) continue;
        const auto& tr = tit->second;

        auto tryAdd = [&](uint32_t id) {
            if (id == 0) return;
            auto it = sourceToTrack.find(id);
            if (it == sourceToTrack.end()) return;
            size_t idx = it->second;
            if (!claimed[idx] && seenLocal.insert(idx).second) {
                outTrackIdxs.push_back(idx);
            }
        };

        for (const auto& clip : tr.clips) {
            tryAdd(clip.sourceId);
            if (clip.fileId != 0 && clip.fileId != clip.sourceId) {
                tryAdd(clip.fileId);
            }
        }
        for (uint32_t sid : tr.sourceIds) {
            tryAdd(sid);
        }
    }
}

// Flattens a Wwise playlist tree into an ordered list of segment IDs and loop counts.
void flattenPlaylist(const WwisePlaylistNode& node,
                     int parentLoopCount,
                     std::vector<PlaylistStepRef>& outSteps) {
    int effLoop = (node.loopCount == 0 || parentLoopCount == 0)
                      ? 0
                      : (node.loopCount > 0 ? static_cast<int>(node.loopCount) : 1);
    if (node.segmentId != 0) {
        outSteps.push_back(PlaylistStepRef{node.segmentId, effLoop});
    }
    for (const auto& child : node.children) {
        // Only treat a direct segment leaf as inheriting infinite loop if the parent is NOT
        // a sequence container whose children play in order (e.g., Intro[1] -> Main[0]).
        int passLoop = (node.rsType == 0 || node.rsType == 1) ? 1 : effLoop;
        if (node.children.size() == 1 && effLoop == 0) {
            passLoop = 0;
        }
        flattenPlaylist(child, passLoop, outSteps);
    }
}

// Recursively resolves any Wwise music node (segment, playlist, or switch) into probed track indices.
void resolveNodeToTracks(const WwiseCueDatabase& db,
                         uint32_t nodeId,
                         const std::unordered_map<uint32_t, std::vector<uint32_t>>& tracksByParent,
                         const std::unordered_map<uint32_t, size_t>& sourceToTrack,
                         const std::vector<bool>& claimed,
                         std::unordered_set<uint32_t>& visitedNodes,
                         std::unordered_set<size_t>& seenLocal,
                         std::vector<size_t>& outTrackIdxs) {
    if (nodeId == 0 || !visitedNodes.insert(nodeId).second) return;

    if (db.segments().count(nodeId) > 0) {
        collectSegmentTracks(db, nodeId, tracksByParent, sourceToTrack, claimed, seenLocal, outTrackIdxs);
        return;
    }

    auto rsIt = db.ranSeqCntrs().find(nodeId);
    if (rsIt != db.ranSeqCntrs().end()) {
        std::vector<PlaylistStepRef> steps;
        for (const auto& root : rsIt->second.playlistRoots) {
            flattenPlaylist(root, 1, steps);
        }
        if (!steps.empty()) {
            for (const auto& st : steps) {
                resolveNodeToTracks(db, st.segmentId, tracksByParent, sourceToTrack, claimed,
                                    visitedNodes, seenLocal, outTrackIdxs);
            }
        } else {
            for (uint32_t cid : rsIt->second.childIds) {
                resolveNodeToTracks(db, cid, tracksByParent, sourceToTrack, claimed,
                                    visitedNodes, seenLocal, outTrackIdxs);
            }
        }
        return;
    }

    auto swIt = db.switchCntrs().find(nodeId);
    if (swIt != db.switchCntrs().end()) {
        if (!swIt->second.leaves.empty()) {
            for (const auto& leaf : swIt->second.leaves) {
                resolveNodeToTracks(db, leaf.audioNodeId, tracksByParent, sourceToTrack, claimed,
                                    visitedNodes, seenLocal, outTrackIdxs);
            }
        } else {
            for (uint32_t cid : swIt->second.childIds) {
                resolveNodeToTracks(db, cid, tracksByParent, sourceToTrack, claimed,
                                    visitedNodes, seenLocal, outTrackIdxs);
            }
        }
    }
}

// Records every segment ID referenced inside a Wwise playlist tree.
void addPlaylistReferencedIds(const WwisePlaylistNode& node,
                              std::unordered_set<uint32_t>& outRefs) {
    if (node.segmentId != 0) outRefs.insert(node.segmentId);
    for (const auto& child : node.children) {
        addPlaylistReferencedIds(child, outRefs);
    }
}

} // namespace

// Constructs a WwiseDiscoveryPlugin storing the archive's original disk path.
WwiseDiscoveryPlugin::WwiseDiscoveryPlugin(std::filesystem::path sourcePath)
    : sourcePath_(std::move(sourcePath)) {}

// Returns true if the archive contains any Wwise soundbank, stream, or index files.
bool WwiseDiscoveryPlugin::canHandle(const IArchivePlugin& archive) const {
    for (const auto& vp : archive.listFiles()) {
        std::string ext = toLower(std::filesystem::path(vp).extension().string());
        if (ext == ".bnk" || ext == ".wem" || ext == ".pck" ||
            ext == ".wsp" || ext == ".wai") {
            return true;
        }
    }
    return false;
}

// Scans Wwise soundbanks and audio files, grouping them into structured songs with fallback to Single tracks.
std::vector<DiscoveredSong> WwiseDiscoveryPlugin::discover(
    IArchivePlugin& archive,
    const std::filesystem::path& tempDir) {
    std::vector<DiscoveredSong> songs;

    // Parse all available Wwise soundbanks (.bnk) and stream indexes (.wai).
    WwiseCueDatabase db;
    PopulateWwiseCues(archive, sourcePath_, db);
    const auto& ws = db.stats();
    if (ws.banksParsed > 0) {
        std::cout << "[WwiseDiscovery] Parsed " << ws.banksParsed << " .bnk (last v"
                  << ws.lastBankVersion << "): tracks=" << ws.parsedMusicTracks << "/"
                  << ws.rawMusicTracks << " segs=" << ws.parsedMusicSegments << "/"
                  << ws.rawMusicSegments << " ranSeq=" << ws.parsedMusicRanSeqCntrs << "/"
                  << ws.rawMusicRanSeqCntrs << " switch=" << ws.parsedMusicSwitchCntrs << "/"
                  << ws.rawMusicSwitchCntrs << " cues=" << ws.cuesExtracted
                  << " unknownVer=" << ws.unknownVersionBanks
                  << " hircErr=" << ws.hircParseFailures << "\n";
    }

    // Probe every supported audio file and resolve Wwise source IDs and loop cues.
    std::vector<ProbedTrack> probed;
    const auto& files = archive.listFiles();

    for (const auto& virtualPath : files) {
        std::filesystem::path vPath(virtualPath);
        if (!internal::shouldProbeAudioFile(vPath)) continue;

        std::string filename = vPath.filename().string();
        internal::probeArchiveFileSubsongs(
            archive, virtualPath, tempDir,
            [&](int subsong, AudioMetadata&& meta) {
                auto srcId = db.resolveSourceId(archive, virtualPath, subsong, meta);
                ApplyWwiseCueToTrack(archive, virtualPath, subsong, meta, db);
                probed.push_back(ProbedTrack{virtualPath, filename, subsong, std::move(meta), srcId});
            });
    }

    // Map each Wwise source ID to its longest probed track (preferring full streams over prefetch stubs).
    std::unordered_map<uint32_t, size_t> sourceToTrack;
    for (size_t i = 0; i < probed.size(); ++i) {
        if (!probed[i].sourceId) continue;
        uint32_t sid = *probed[i].sourceId;
        auto it = sourceToTrack.find(sid);
        if (it == sourceToTrack.end() ||
            probed[i].info.numSamples > probed[it->second].info.numSamples) {
            sourceToTrack[sid] = i;
        }
    }

    std::vector<bool> claimed(probed.size(), false);
    std::unordered_set<std::string> usedTitles;

    auto registerSongTitle = [&](DiscoveredSong& song) {
        song.manifest.title = makeUniqueId(usedTitles, song.manifest.title);
    };

    // Group songs using the parsed Wwise music hierarchy when available.
    if (db.hasMusicGraph() && !probed.empty()) {
        std::unordered_map<uint32_t, std::vector<uint32_t>> tracksByParent;
        for (const auto& kv : db.tracks()) {
            if (kv.second.directParentId != 0) {
                tracksByParent[kv.second.directParentId].push_back(kv.first);
            }
        }

        // Identify referenced child nodes so we start at top-level roots
        std::unordered_set<uint32_t> referenced;
        for (const auto& kv : db.switchCntrs()) {
            for (uint32_t cid : kv.second.childIds) referenced.insert(cid);
            for (const auto& leaf : kv.second.leaves) referenced.insert(leaf.audioNodeId);
        }
        for (const auto& kv : db.ranSeqCntrs()) {
            for (uint32_t cid : kv.second.childIds) referenced.insert(cid);
            for (const auto& root : kv.second.playlistRoots) {
                addPlaylistReferencedIds(root, referenced);
            }
        }

        // Emits a Sequential, Layered, Switchable, or Single song from a random/sequence container.
        auto emitRanSeqSong = [&](const WwiseMusicRanSeqCntr& rs) {
            std::vector<PlaylistStepRef> steps;
            for (const auto& root : rs.playlistRoots) {
                flattenPlaylist(root, 1, steps);
            }

            if (steps.size() >= 2) {
                std::vector<std::pair<size_t, std::string>> items;
                std::vector<SequenceStep> seq;
                std::unordered_set<size_t> seenLocal;

                for (size_t s = 0; s < steps.size(); ++s) {
                    std::vector<size_t> segTracks;
                    collectSegmentTracks(db, steps[s].segmentId, tracksByParent, sourceToTrack,
                                         claimed, seenLocal, segTracks);
                    if (segTracks.empty()) continue;

                    std::string baseLabel;
                    if (s == 0 && steps[s].loopCount == 1 && steps.size() >= 2) {
                        baseLabel = "intro";
                    } else if (steps[s].loopCount == 0) {
                        baseLabel = "main";
                    } else {
                        baseLabel = "seg_" + std::to_string(s + 1);
                    }

                    for (size_t k = 0; k < segTracks.size(); ++k) {
                        size_t idx = segTracks[k];
                        std::string label = segTracks.size() == 1
                                                ? baseLabel
                                                : (baseLabel + "_" + std::to_string(k + 1));
                        // If a sequential Intro step has loopCount == 1, don't force an infinite loop on it
                        if (steps[s].loopCount == 1 && steps.size() >= 2 &&
                            db.findCue(probed[idx].sourceId.value_or(0)) != nullptr) {
                            probed[idx].info.hasLoop = false;
                        }
                        items.emplace_back(idx, label);
                        if (k == 0) {
                            seq.push_back(SequenceStep{label, steps[s].loopCount, 0});
                        }
                        claimed[idx] = true;
                    }
                }

                if (items.size() >= 2 && seq.size() >= 2) {
                    std::string title = "music_" + std::to_string(rs.id);
                    DiscoveredSong song = buildSongFromTracks(title, PlayMode::Sequential, items, probed, seq);
                    // Ensure sequence step variantIds match the actual deduplicated variant IDs
                    std::vector<size_t> seqVarIndices;
                    seqVarIndices.reserve(seq.size());
                    size_t nextItem = 0;
                    for (size_t s = 0; s < seq.size() && nextItem < song.manifest.variants.size(); ++s) {
                        seqVarIndices.push_back(nextItem);
                        // Advance past any parallel tracks that belong to the same sequence step
                        while (nextItem + 1 < items.size() &&
                               nextItem + 1 < song.manifest.variants.size() &&
                               s + 1 < seq.size() &&
                               items[nextItem + 1].second != seq[s + 1].variantId) {
                            ++nextItem;
                        }
                        ++nextItem;
                    }
                    for (size_t s = 0; s < seqVarIndices.size(); ++s) {
                        song.manifest.defaultSequence[s].variantId =
                            song.manifest.variants[seqVarIndices[s]].id;
                    }
                    registerSongTitle(song);
                    songs.push_back(std::move(song));
                    return;
                } else if (items.size() == 1) {
                    std::string title = std::filesystem::path(probed[items.front().first].filename).stem().string();
                    DiscoveredSong song = buildSongFromTracks(title, PlayMode::Single, items, probed);
                    registerSongTitle(song);
                    songs.push_back(std::move(song));
                    return;
                }
            }

            // Fallback: treat container as a group of resolved tracks
            std::unordered_set<uint32_t> visitedNodes;
            std::unordered_set<size_t> seenLocal;
            std::vector<size_t> trackIdxs;
            resolveNodeToTracks(db, rs.id, tracksByParent, sourceToTrack, claimed,
                                visitedNodes, seenLocal, trackIdxs);
            if (trackIdxs.empty()) return;

            PlayMode mode = PlayMode::Single;
            if (trackIdxs.size() >= 2) {
                mode = areTracksTimelineSynced(trackIdxs, probed)
                           ? PlayMode::Layered
                           : PlayMode::Switchable;
            }
            std::vector<std::pair<size_t, std::string>> items;
            for (size_t k = 0; k < trackIdxs.size(); ++k) {
                claimed[trackIdxs[k]] = true;
                items.emplace_back(trackIdxs[k],
                                   trackIdxs.size() == 1 ? "main" : ("part_" + std::to_string(k + 1)));
            }
            std::string title = (trackIdxs.size() == 1)
                                    ? std::filesystem::path(probed[trackIdxs.front()].filename).stem().string()
                                    : ("music_" + std::to_string(rs.id));
            DiscoveredSong song = buildSongFromTracks(title, mode, items, probed);
            registerSongTitle(song);
            songs.push_back(std::move(song));
        };

        // Process top-level switch containers (state variants and synced vertical layers).
        std::vector<uint32_t> swIds;
        swIds.reserve(db.switchCntrs().size());
        for (const auto& kv : db.switchCntrs()) {
            if (referenced.count(kv.first) == 0) swIds.push_back(kv.first);
        }
        std::sort(swIds.begin(), swIds.end());

        for (uint32_t swId : swIds) {
            const auto& sw = db.switchCntrs().at(swId);

            // If this SwitchCntr points to a single child RanSeqCntr, preserve its Sequential structure
            std::unordered_set<uint32_t> distinctTargets;
            if (!sw.leaves.empty()) {
                for (const auto& leaf : sw.leaves) distinctTargets.insert(leaf.audioNodeId);
            } else {
                for (uint32_t cid : sw.childIds) distinctTargets.insert(cid);
            }
            if (distinctTargets.size() == 1) {
                uint32_t onlyTarget = *distinctTargets.begin();
                auto rsIt = db.ranSeqCntrs().find(onlyTarget);
                if (rsIt != db.ranSeqCntrs().end()) {
                    emitRanSeqSong(rsIt->second);
                    continue;
                }
            }

            std::vector<std::pair<size_t, std::string>> items;
            std::vector<size_t> rawIdxs;
            std::unordered_set<size_t> seenLocal;
            std::unordered_set<uint32_t> visitedNodes;

            if (!sw.leaves.empty()) {
                for (const auto& leaf : sw.leaves) {
                    std::vector<size_t> leafTracks;
                    resolveNodeToTracks(db, leaf.audioNodeId, tracksByParent, sourceToTrack, claimed,
                                        visitedNodes, seenLocal, leafTracks);
                    std::string label;
                    if (!leaf.keyPath.empty() && leaf.keyPath.back() != 0) {
                        label = "state_" + std::to_string(leaf.keyPath.back());
                    } else {
                        label = "default";
                    }
                    for (size_t k = 0; k < leafTracks.size(); ++k) {
                        size_t idx = leafTracks[k];
                        rawIdxs.push_back(idx);
                        items.emplace_back(idx, leafTracks.size() == 1
                                                    ? label
                                                    : (label + "_" + std::to_string(k + 1)));
                        claimed[idx] = true;
                    }
                }
            } else {
                for (uint32_t cid : sw.childIds) {
                    std::vector<size_t> childTracks;
                    resolveNodeToTracks(db, cid, tracksByParent, sourceToTrack, claimed,
                                        visitedNodes, seenLocal, childTracks);
                    for (size_t idx : childTracks) {
                        rawIdxs.push_back(idx);
                        items.emplace_back(idx, "layer_" + std::to_string(items.size() + 1));
                        claimed[idx] = true;
                    }
                }
            }

            if (items.empty()) continue;

            PlayMode mode = PlayMode::Single;
            if (items.size() >= 2) {
                mode = areTracksTimelineSynced(rawIdxs, probed)
                           ? PlayMode::Layered
                           : PlayMode::Switchable;
                if (mode == PlayMode::Layered) {
                    for (size_t i = 0; i < items.size(); ++i) {
                        items[i].second = "layer_" + std::to_string(i + 1);
                    }
                }
            } else {
                items[0].second = "main";
            }

            std::string title = (items.size() == 1)
                                    ? std::filesystem::path(probed[items.front().first].filename).stem().string()
                                    : ("music_" + std::to_string(swId));
            DiscoveredSong song = buildSongFromTracks(title, mode, items, probed);
            registerSongTitle(song);
            songs.push_back(std::move(song));
        }

        // Process any remaining top-level random/sequence containers.
        std::vector<uint32_t> rsIds;
        rsIds.reserve(db.ranSeqCntrs().size());
        for (const auto& kv : db.ranSeqCntrs()) {
            if (referenced.count(kv.first) == 0) rsIds.push_back(kv.first);
        }
        std::sort(rsIds.begin(), rsIds.end());

        for (uint32_t rsId : rsIds) {
            emitRanSeqSong(db.ranSeqCntrs().at(rsId));
        }

        // Process any remaining unclaimed standalone music segments.
        std::vector<uint32_t> segIds;
        segIds.reserve(db.segments().size());
        for (const auto& kv : db.segments()) {
            segIds.push_back(kv.first);
        }
        std::sort(segIds.begin(), segIds.end());

        for (uint32_t segId : segIds) {
            std::unordered_set<size_t> seenLocal;
            std::vector<size_t> segTracks;
            collectSegmentTracks(db, segId, tracksByParent, sourceToTrack, claimed, seenLocal, segTracks);
            if (segTracks.empty()) continue;

            PlayMode mode = PlayMode::Single;
            if (segTracks.size() >= 2) {
                mode = areTracksTimelineSynced(segTracks, probed)
                           ? PlayMode::Layered
                           : PlayMode::Switchable;
            }
            std::vector<std::pair<size_t, std::string>> items;
            for (size_t k = 0; k < segTracks.size(); ++k) {
                claimed[segTracks[k]] = true;
                items.emplace_back(segTracks[k],
                                   segTracks.size() == 1 ? "main" : ("layer_" + std::to_string(k + 1)));
            }
            std::string title = (segTracks.size() == 1)
                                    ? std::filesystem::path(probed[segTracks.front()].filename).stem().string()
                                    : ("segment_" + std::to_string(segId));
            DiscoveredSong song = buildSongFromTracks(title, mode, items, probed);
            registerSongTitle(song);
            songs.push_back(std::move(song));
        }
    }

    // Emit any unclaimed audio track as its own Single song as a fallback.
    for (size_t i = 0; i < probed.size(); ++i) {
        if (claimed[i]) continue;
        const auto& tr = probed[i];
        std::string title = std::filesystem::path(tr.filename).stem().string();
        if (tr.subsong > 0) {
            std::string subLabel = !tr.info.streamName.empty()
                                       ? sanitizeFilename(tr.info.streamName)
                                       : ("#" + std::to_string(tr.subsong));
            title += "_" + subLabel;
        }
        DiscoveredSong song = buildSongFromTracks(title, PlayMode::Single, {{i, "main"}}, probed);
        registerSongTitle(song);
        songs.push_back(std::move(song));
    }

    return songs;
}

} // namespace vgmb
