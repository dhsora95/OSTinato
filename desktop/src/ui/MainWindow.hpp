#pragma once

#include "../AudioPlayer.hpp"
#include "vgmb/BundleReader.hpp"
#include "vgmb/CurationSession.hpp"
#include "vgmb/IArchivePlugin.hpp"
#include "vgmb/plugins/NestedContainerArchive.hpp"
#include "vgmb/Manifest.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace vgmb::ui {

// Main ImGui window hosting the Unpack & Bundle workflow and the .vgmb Player & Inspector.
class MainWindow {
public:
    // Registers archive plugins and prepares the temporary extraction folder.
    MainWindow();
    // Stops audio playback, joins any running scan thread, unmounts archives, and cleans up temp files.
    ~MainWindow();

    MainWindow(const MainWindow&) = delete;
    MainWindow& operator=(const MainWindow&) = delete;

    // Draws one complete frame of the application window.
    void render();

private:
    enum class AppTab { UnpackAndBundle, VgmbPlayer };
    enum class UnpackPhase { SelectSource, Scanning, CurateAndBundle };
    enum class PlaybackOrigin { None, RawTrackPreview, StagedSongPreview, LoadedVgmbBundle };

    // Draws the top tab bar and status message banner.
    void renderTopBar();
    // Draws the currently active phase of the Unpack & Bundle tab.
    void renderUnpackTab(float contentHeight);
    // Draws the source archive, key file, and output folder selection card.
    void renderSelectSourcePhase();
    // Draws the scan progress bar while indexing runs on a background thread.
    void renderScanningPhase();
    // Draws the two-column track curation and bundle staging workspace.
    void renderCuratePhase(float contentHeight);
    // Draws the left column showing scanned audio tracks and raw channel toggles.
    void renderRawTracksPanel();
    // Draws the right column showing staged .vgmb bundles and the selected song editor.
    void renderStagedSongsPanel();
    // Draws the .vgmb library browser and live manifest/channel inspector tab.
    void renderVgmbPlayerTab(float contentHeight);
    // Draws the in-memory song version playlist tester shared by both tabs.
    void renderPlaylistTestPanel(const std::vector<Variant>& variants,
                                 bool isPlayingThisSong,
                                 const std::function<void()>& ensurePlayingCallback);
    // Draws the persistent bottom playback controls and seek bar with loop markers.
    void renderTransportBar();

    // Launches archive mounting and scanning on a background thread.
    void startAsyncScan();
    // Checks whether the background scan finished and populates the UI track tables.
    void checkScanCompletion();
    // Starts live audio playback of a single scanned track using its raw channel toggles.
    void previewRawTrack(size_t trackIndex);
    // Starts live audio playback of a staged song directly from the mounted archive.
    void previewStagedSong(size_t songIndex);
    // Stages checked (or selected) tracks either as one combined song or separate songs.
    void registerCheckedOrActiveTracks(bool asSingleCombinedSong);
    // Adds checked (or selected) tracks as new variants inside the active staged song.
    void addCheckedOrActiveToCurrentSong();
    // Exports a single staged song into the configured output folder as a .vgmb bundle.
    void exportSingleStagedSong(size_t songIndex);
    // Exports every staged song into the configured output folder as .vgmb bundles.
    void exportAllStagedSongs();

    // Adds a single .vgmb file to the library (if missing) and loads it.
    void openSingleVgmbFile(const std::filesystem::path& path);
    // Scans a folder for .vgmb bundles, populates the library list, and loads the first one.
    void openVgmbFolder(const std::filesystem::path& dir);
    // Opens the .vgmb bundle at the given library index for inspection and playback.
    void loadBundleAtIndex(size_t idx);
    // Rewrites the active .vgmb file's manifest.json with edited metadata and restores playback.
    void saveEditedBundleManifest();

    // Updates the top status bar message and error styling.
    void setStatus(const std::string& msg, bool isError = false);
    // Unmounts the currently open archive wrapper or plugin.
    void unmountActiveArchive();
    // Sets the volume of all variants to 1.0 when starting Layered playback.
    void enableAllLayeredVariants(size_t count);
    // Returns all checked track indices, or the currently selected row if none are checked.
    std::vector<size_t> collectCheckedOrSelectedTracks() const;
    // Renders channel enable/disable checkboxes and editable channel-name boxes.
    bool renderChannelMaskControls(uint32_t& mask,
                                   int totalCh,
                                   std::vector<std::string>& channelNames,
                                   const char* idPrefix,
                                   bool sameLineStart = false,
                                   bool* outNamesEdited = nullptr);

    AppTab activeTab_ = AppTab::UnpackAndBundle;
    UnpackPhase unpackPhase_ = UnpackPhase::SelectSource;

    // Status banner
    std::string statusText_ = "Ready. Select a game archive/folder to unpack, or open a .vgmb bundle to play.";
    bool statusIsError_ = false;

    // Registered archive plugins & active mounted archive
    std::vector<std::unique_ptr<IArchivePlugin>> archivePlugins_;
    std::unique_ptr<NestedContainerArchive> activeArchiveWrapper_;
    IArchivePlugin* mountedArchive_ = nullptr;
    std::filesystem::path tempWorkDir_;

    // Source & output path inputs
    std::string inputPathBuf_;
    std::string keyPathBuf_;
    std::string outputDirBuf_ = "vgmb_out";

    // Async scanning state
    std::thread scanThread_;
    std::atomic<bool> scanRunning_{false};
    std::atomic<bool> scanFinished_{false};
    std::atomic<bool> scanSucceeded_{false};
    std::atomic<size_t> scanCurrent_{0};
    std::atomic<size_t> scanTotal_{0};
    std::mutex scanMutex_;
    std::string scanCurrentFile_;
    std::string scanErrorMsg_;

    // Phase 2 curation state
    CurationSession session_;
    std::string trackFilter_;
    bool hideAssignedTracks_ = false;
    std::vector<std::pair<std::string, size_t>> trackContainers_;
    std::string selectedTrackContainer_;
    std::vector<size_t> rawTrackSortOrder_;
    bool rawTrackSortDirty_ = false;
    std::vector<uint8_t> trackChecked_;
    std::vector<uint32_t> rawTrackChannelMasks_;
    std::vector<std::vector<std::string>> rawTrackChannelNames_;
    int selectedRawTrack_ = -1;
    int selectedStagedSong_ = -1;
    float crossfadeDurationMs_ = 1500.0f;
    bool linkStereoPairs_ = true;

    // Mode 2 (.vgmb Player / Inspector) state
    std::vector<std::filesystem::path> bundleLibrary_;
    int selectedBundleIdx_ = -1;
    BundleReader activeBundle_;
    Manifest editableBundleManifest_{};
    bool bundleDirty_ = false;

    // Shared real-time audio player
    AudioPlayer player_;
    PlaybackOrigin playbackOrigin_ = PlaybackOrigin::None;
    int playingRawTrackIdx_ = -1;
    int playingStagedSongIdx_ = -1;
    std::string nowPlayingLabel_ = "Nothing loaded";

    // In-memory Song Version Playlist (test mode)
    std::vector<MixerPlaylistStep> testPlaylist_;
    bool loopTestPlaylist_ = true;
    int draftPlaylistVarIdx_ = 0;
    uint32_t draftPlaylistMask_ = 0xFFFFFFFFu;
    int draftPlaylistLoops_ = 1;
    float draftPlaylistFadeMs_ = 500.0f;
    StepEntryAlign draftPlaylistAlign_ = StepEntryAlign::Auto;
    StepSwitchPoint draftPlaylistSwitch_ = StepSwitchPoint::LoopCycleEnd;
    float draftPlaylistSwitchOffsetMs_ = 0.0f;
};

} // namespace vgmb::ui
