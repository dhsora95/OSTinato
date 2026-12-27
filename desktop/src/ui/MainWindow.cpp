#include "MainWindow.hpp"
#include "../FileDialogs.hpp"

#include "vgmb/BundleWriter.hpp"
#include "vgmb/plugins/CpkArchivePlugin.hpp"
#include "vgmb/plugins/FolderArchivePlugin.hpp"
#include "vgmb/plugins/WiiUArchivePlugin.hpp"
#include "vgmb/plugins/WwiseContainerArchivePlugin.hpp"
#include "vgmb/plugins/ZipArchivePlugin.hpp"

#include <imgui.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>

namespace vgmb::ui {

namespace {

// Returns a lowercase copy of s for case-insensitive filtering and sorting.
std::string toLowerStr(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

// Formats a sample count as a "M:SS.s" timestamp string.
std::string formatTime(int64_t samples, int sampleRate) {
    if (sampleRate <= 0 || samples < 0) return "0:00";
    double totalSec = static_cast<double>(samples) / static_cast<double>(sampleRate);
    int mins = static_cast<int>(totalSec) / 60;
    double secs = totalSec - mins * 60;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%d:%04.1f", mins, secs);
    return buf;
}

// Returns the descriptive display name for a PlayMode dropdown option.
const char* playModeLabel(PlayMode mode) {
    switch (mode) {
        case PlayMode::Single:     return "Single Track";
        case PlayMode::Layered:    return "Layered (Synced Parallel Stems)";
        case PlayMode::Sequential: return "Sequential (Intro -> Loop / Ordered)";
        case PlayMode::Switchable: return "Switchable (Independent Versions)";
    }
    return "Single Track";
}

// Returns a short badge label for a PlayMode table cell.
const char* playModeShortBadge(PlayMode mode) {
    switch (mode) {
        case PlayMode::Single:     return "Single";
        case PlayMode::Layered:    return "Layered";
        case PlayMode::Sequential: return "Sequential";
        case PlayMode::Switchable: return "Switchable";
    }
    return "Single";
}

// Draws a combo box for picking a PlayMode value and returns true if changed.
bool renderPlayModeCombo(const char* comboId, PlayMode& mode) {
    bool changed = false;
    const PlayMode modes[] = {PlayMode::Single, PlayMode::Layered, PlayMode::Sequential, PlayMode::Switchable};
    if (ImGui::BeginCombo(comboId, playModeLabel(mode))) {
        for (PlayMode m : modes) {
            bool isCur = (mode == m);
            if (ImGui::Selectable(playModeLabel(m), isCur)) {
                mode = m;
                changed = true;
            }
            if (isCur) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    return changed;
}

// Wraps ImGui::InputText so it works directly with std::string.
bool inputTextString(const char* label, std::string& str, ImGuiInputTextFlags flags = 0) {
    char buf[1024];
    std::strncpy(buf, str.c_str(), sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';
    if (ImGui::InputText(label, buf, sizeof(buf), flags)) {
        str = buf;
        return true;
    }
    return false;
}

// Wraps ImGui::InputTextWithHint so it works directly with std::string.
bool inputTextWithHintString(const char* label, const char* hint, std::string& str, ImGuiInputTextFlags flags = 0) {
    char buf[256];
    std::strncpy(buf, str.c_str(), sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';
    if (ImGui::InputTextWithHint(label, hint, buf, sizeof(buf), flags)) {
        str = buf;
        return true;
    }
    return false;
}

// Returns a bitmask enabling all channels from 0 to ch-1.
uint32_t fullMaskForChannels(int ch) {
    if (ch <= 0) return 0u;
    if (ch >= 32) return 0xFFFFFFFFu;
    return (1u << ch) - 1u;
}

// Formats a scanned track's display name, appending subsong number and stream name if present.
std::string formatRawTrackLabel(const RawTrackInfo& t) {
    std::string label = t.filename;
    if (t.subsong > 0) {
        label += " [#" + std::to_string(t.subsong);
        if (!t.metadata.streamName.empty()) {
            label += " " + t.metadata.streamName;
        }
        label += "]";
    }
    return label;
}

// Computes the grouping key used by the Container filter dropdown.
std::string trackContainerKey(const RawTrackInfo& t) {
    if (t.subsong > 0) return t.virtualPath;
    std::string parent = std::filesystem::path(t.virtualPath).parent_path().generic_string();
    return parent.empty() ? "(root)" : parent;
}

// Renders controls for toggling a variant's loop flag and editing start/end loop points live.
bool renderVariantLoopEditor(Variant& var,
                             int sampleRate,
                             bool livePlayingThisVariant,
                             CompositeTrackMixer& mixer,
                             size_t variantIdx) {
    bool changed = false;
    bool applyLive = false;
    int sr = std::max(1, sampleRate);
    int64_t maxSamples = (var.numSamples > 0)
                             ? var.numSamples
                             : (livePlayingThisVariant ? mixer.totalSamples() : int64_t{0});

    if (ImGui::Checkbox("Loop##vloop", &var.hasLoop)) {
        if (var.hasLoop && var.loopEnd <= var.loopStart) {
            var.loopStart = 0;
            var.loopEnd = (maxSamples > 0) ? maxSamples : 0;
        }
        changed = true;
        applyLive = true;
    }

    if (var.hasLoop) {
        double startSec = static_cast<double>(var.loopStart) / static_cast<double>(sr);
        double endSec = static_cast<double>(var.loopEnd) / static_cast<double>(sr);

        ImGui::SameLine();
        ImGui::SetNextItemWidth(92.0f);
        ImGui::InputDouble("Start(s)##vls", &startSec, 0.0, 0.0, "%.3f");
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            int64_t upper = (var.loopEnd > 0) ? (var.loopEnd - 1) : std::max<int64_t>(0, maxSamples - 1);
            var.loopStart = std::clamp<int64_t>(
                std::llround(std::max(0.0, startSec) * static_cast<double>(sr)),
                0,
                std::max<int64_t>(0, upper));
            changed = true;
            applyLive = true;
        }

        if (livePlayingThisVariant) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Now##setLS")) {
                int64_t upper = (var.loopEnd > 0) ? (var.loopEnd - 1) : std::max<int64_t>(0, maxSamples - 1);
                var.loopStart = std::clamp<int64_t>(mixer.currentSample(), 0, std::max<int64_t>(0, upper));
                changed = true;
                applyLive = true;
            }
        }

        ImGui::SameLine();
        ImGui::SetNextItemWidth(92.0f);
        ImGui::InputDouble("End(s)##vle", &endSec, 0.0, 0.0, "%.3f");
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            int64_t lower = var.loopStart + 1;
            int64_t upper = (maxSamples > 0) ? std::max(lower, maxSamples) : std::max(lower, var.loopEnd);
            var.loopEnd = std::clamp<int64_t>(
                std::llround(std::max(0.0, endSec) * static_cast<double>(sr)),
                lower,
                upper);
            changed = true;
            applyLive = true;
        }

        if (livePlayingThisVariant) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Now##setLE")) {
                int64_t lower = var.loopStart + 1;
                int64_t upper = (maxSamples > 0) ? std::max(lower, maxSamples) : std::max(lower, mixer.currentSample());
                var.loopEnd = std::clamp<int64_t>(mixer.currentSample(), lower, upper);
                changed = true;
                applyLive = true;
            }
        }
    }

    if (applyLive && livePlayingThisVariant) {
        mixer.setVariantLoopPoints(variantIdx, var.hasLoop, var.loopStart, var.loopEnd);
    }

    return changed;
}

} // namespace

// Registers all supported archive plugins and initializes the temp directory and default output path.
MainWindow::MainWindow() {
    archivePlugins_.push_back(std::make_unique<FolderArchivePlugin>());
    archivePlugins_.push_back(std::make_unique<ZipArchivePlugin>());
    archivePlugins_.push_back(std::make_unique<CpkArchivePlugin>());
    archivePlugins_.push_back(std::make_unique<WwiseContainerArchivePlugin>());
    archivePlugins_.push_back(std::make_unique<WiiUArchivePlugin>());

    tempWorkDir_ = std::filesystem::temp_directory_path() / "ost_unpacker_ui_work";
    std::error_code ec;
    std::filesystem::create_directories(tempWorkDir_, ec);

    // Pre-populate existing out_hw_fast or vgmb_out bundles if present in working directory
    if (std::filesystem::exists("out_hw_fast", ec)) {
        outputDirBuf_ = "out_hw_fast";
    }
}

// Stops audio, waits for any active scan thread, unmounts archives, and deletes temp files.
MainWindow::~MainWindow() {
    player_.stopAndClose();
    activeBundle_.close();
    if (scanThread_.joinable()) {
        scanThread_.join();
    }
    unmountActiveArchive();
    std::error_code ec;
    std::filesystem::remove_all(tempWorkDir_, ec);
}

// Unmounts and clears the active archive wrapper or plugin.
void MainWindow::unmountActiveArchive() {
    if (activeArchiveWrapper_) {
        activeArchiveWrapper_->unmount();
        activeArchiveWrapper_.reset();
        mountedArchive_ = nullptr;
    } else if (mountedArchive_) {
        mountedArchive_->unmount();
        mountedArchive_ = nullptr;
    }
}

// Ramps every variant in a Layered song to full volume (1.0).
void MainWindow::enableAllLayeredVariants(size_t count) {
    for (size_t i = 0; i < count; ++i) {
        player_.mixer().setVariantGain(i, 1.0f, 0.0f);
    }
}

// Returns checked track indices, falling back to the single selected row if nothing is checked.
std::vector<size_t> MainWindow::collectCheckedOrSelectedTracks() const {
    std::vector<size_t> indices;
    for (size_t i = 0; i < trackChecked_.size(); ++i) {
        if (trackChecked_[i]) {
            indices.push_back(i);
        }
    }
    if (indices.empty() && selectedRawTrack_ >= 0 &&
        static_cast<size_t>(selectedRawTrack_) < session_.tracks().size()) {
        indices.push_back(static_cast<size_t>(selectedRawTrack_));
    }
    return indices;
}

// Updates the status message shown in the top bar (styled red on errors).
void MainWindow::setStatus(const std::string& msg, bool isError) {
    statusText_ = msg;
    statusIsError_ = isError;
}

// Renders mono, paired L+R, or per-channel enable checkboxes alongside editable channel-name boxes.
bool MainWindow::renderChannelMaskControls(uint32_t& mask,
                                           int totalCh,
                                           std::vector<std::string>& channelNames,
                                           const char* idPrefix,
                                           bool sameLineStart,
                                           bool* outNamesEdited) {
    bool maskChanged = false;
    bool namesEdited = false;
    const int clampedTotal = std::clamp(totalCh, 1, 32);
    if (channelNames.size() < static_cast<size_t>(clampedTotal)) {
        channelNames.resize(static_cast<size_t>(clampedTotal));
    }

    if (clampedTotal == 1) {
        if (sameLineStart) ImGui::SameLine();
        bool en = (mask & 1u) != 0u;
        char cb[64];
        std::snprintf(cb, sizeof(cb), "Ch 1 (M)##%s_m0", idPrefix);
        if (ImGui::Checkbox(cb, &en)) {
            if (en) mask |= 1u;
            else    mask &= ~1u;
            maskChanged = true;
        }
        ImGui::SameLine(0.0f, 4.0f);
        ImGui::SetNextItemWidth(115.0f);
        char nb[64];
        std::snprintf(nb, sizeof(nb), "##%s_mname0", idPrefix);
        if (inputTextWithHintString(nb, "Channel name...", channelNames[0])) {
            namesEdited = true;
        }
        if (outNamesEdited && namesEdited) *outNamesEdited = true;
        return maskChanged;
    }

    if (linkStereoPairs_) {
        const int pairCount = clampedTotal / 2;
        for (int p = 0; p < pairCount; ++p) {
            if ((p % 3) != 0) {
                ImGui::SameLine(0.0f, 12.0f);
            } else if (p == 0 && sameLineStart) {
                ImGui::SameLine();
            }
            const int chL = p * 2;
            const int chR = chL + 1;
            const uint32_t pairBits = (1u << chL) | (1u << chR);
            bool en = (mask & pairBits) != 0u;

            char cb[64];
            std::snprintf(cb, sizeof(cb), "Ch %d-%d##%s_pair_%d", chL + 1, chR + 1, idPrefix, p);
            if (ImGui::Checkbox(cb, &en)) {
                if (en) mask |= pairBits;
                else    mask &= ~pairBits;
                maskChanged = true;
            }

            ImGui::SameLine(0.0f, 4.0f);
            ImGui::SetNextItemWidth(115.0f);
            char nb[64];
            char hint[32];
            std::snprintf(nb, sizeof(nb), "##%s_pname_%d", idPrefix, p);
            std::snprintf(hint, sizeof(hint), "Pair %d name...", p + 1);
            std::string pairName = channelNames[static_cast<size_t>(chL)];
            if (pairName.empty() && !channelNames[static_cast<size_t>(chR)].empty()) {
                pairName = channelNames[static_cast<size_t>(chR)];
            }
            if (inputTextWithHintString(nb, hint, pairName)) {
                channelNames[static_cast<size_t>(chL)] = pairName;
                channelNames[static_cast<size_t>(chR)] = pairName;
                namesEdited = true;
            }
        }
        // Trailing odd channel (if totalCh is 3, 5, 7, ...)
        if ((clampedTotal & 1) != 0) {
            const int lastCh = clampedTotal - 1;
            ImGui::SameLine(0.0f, 12.0f);
            bool en = (mask & (1u << lastCh)) != 0u;
            char cb[64];
            std::snprintf(cb, sizeof(cb), "Ch %d(M)##%s_odd_%d", lastCh + 1, idPrefix, lastCh);
            if (ImGui::Checkbox(cb, &en)) {
                if (en) mask |= (1u << lastCh);
                else    mask &= ~(1u << lastCh);
                maskChanged = true;
            }
            ImGui::SameLine(0.0f, 4.0f);
            ImGui::SetNextItemWidth(110.0f);
            char nb[64];
            std::snprintf(nb, sizeof(nb), "##%s_oname_%d", idPrefix, lastCh);
            if (inputTextWithHintString(nb, "Channel name...", channelNames[static_cast<size_t>(lastCh)])) {
                namesEdited = true;
            }
        }
    } else {
        for (int c = 0; c < clampedTotal; ++c) {
            if ((c % 3) != 0) {
                ImGui::SameLine(0.0f, 10.0f);
            } else if (c == 0 && sameLineStart) {
                ImGui::SameLine();
            }
            bool en = (mask & (1u << c)) != 0u;
            const char* side = ((c & 1) == 0) ? "L" : "R";
            char cb[64];
            std::snprintf(cb, sizeof(cb), "Ch %d(%s)##%s_ch_%d", c + 1, side, idPrefix, c);
            if (ImGui::Checkbox(cb, &en)) {
                if (en) mask |= (1u << c);
                else    mask &= ~(1u << c);
                maskChanged = true;
            }
            ImGui::SameLine(0.0f, 4.0f);
            ImGui::SetNextItemWidth(100.0f);
            char nb[64];
            char hint[32];
            std::snprintf(nb, sizeof(nb), "##%s_cname_%d", idPrefix, c);
            std::snprintf(hint, sizeof(hint), "Ch %d name...", c + 1);
            if (inputTextWithHintString(nb, hint, channelNames[static_cast<size_t>(c)])) {
                namesEdited = true;
            }
        }
    }

    if (outNamesEdited && namesEdited) *outNamesEdited = true;
    return maskChanged;
}

// Draws the full-viewport workspace: top tab bar, active tab content, and bottom transport bar.
void MainWindow::render() {
    checkScanCompletion();

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);

    ImGuiWindowFlags rootFlags = ImGuiWindowFlags_NoDecoration |
                                 ImGuiWindowFlags_NoMove |
                                 ImGuiWindowFlags_NoSavedSettings |
                                 ImGuiWindowFlags_NoBringToFrontOnFocus;

    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 10.0f));
    ImGui::Begin("##MainWorkspace", nullptr, rootFlags);
    ImGui::PopStyleVar();

    renderTopBar();
    ImGui::Separator();

    const float transportHeight = 108.0f;
    float contentHeight = std::max(120.0f, ImGui::GetContentRegionAvail().y - transportHeight - 8.0f);

    if (activeTab_ == AppTab::UnpackAndBundle) {
        renderUnpackTab(contentHeight);
    } else {
        renderVgmbPlayerTab(contentHeight);
    }

    ImGui::Separator();
    renderTransportBar();

    ImGui::End();
}

// Draws the mode-switching tab buttons and the live status banner.
void MainWindow::renderTopBar() {
    bool isUnpack = (activeTab_ == AppTab::UnpackAndBundle);
    bool isPlayer = (activeTab_ == AppTab::VgmbPlayer);

    if (isUnpack) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.20f, 0.48f, 0.78f, 1.0f));
    if (ImGui::Button("  1. Unpack & Bundle Game Files  ", ImVec2(0, 32))) {
        activeTab_ = AppTab::UnpackAndBundle;
    }
    if (isUnpack) ImGui::PopStyleColor();

    ImGui::SameLine();

    if (isPlayer) ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.20f, 0.48f, 0.78f, 1.0f));
    if (ImGui::Button("  2. .vgmb Player & Inspector  ", ImVec2(0, 32))) {
        activeTab_ = AppTab::VgmbPlayer;
    }
    if (isPlayer) ImGui::PopStyleColor();

    ImGui::SameLine(0.0f, 20.0f);
    ImGui::AlignTextToFramePadding();
    if (statusIsError_) {
        ImGui::TextColored(ImVec4(1.0f, 0.42f, 0.42f, 1.0f), "%s", statusText_.c_str());
    } else {
        ImGui::TextColored(ImVec4(0.68f, 0.85f, 0.72f, 1.0f), "%s", statusText_.c_str());
    }
}

// Routes rendering to the active phase of the Unpack & Bundle tab.
void MainWindow::renderUnpackTab(float contentHeight) {
    ImGui::BeginChild("##UnpackContent", ImVec2(0, contentHeight), false);

    switch (unpackPhase_) {
        case UnpackPhase::SelectSource:
            renderSelectSourcePhase();
            break;
        case UnpackPhase::Scanning:
            renderScanningPhase();
            break;
        case UnpackPhase::CurateAndBundle:
            renderCuratePhase(contentHeight);
            break;
    }

    ImGui::EndChild();
}

// Draws the form for choosing the input archive/folder, optional key file, and output directory.
void MainWindow::renderSelectSourcePhase() {
    ImGui::Dummy(ImVec2(0, 18));
    ImGui::TextColored(ImVec4(0.55f, 0.82f, 1.0f, 1.0f), "Step 1: Select Game Source & Scan for Audio");
    ImGui::TextWrapped("Point OST Unpacker at a game archive (.cpk, .pck, .wsp, .bnk, .wux, .wud, .zip) or an extracted game folder. "
                       "For encrypted Wii U images, also provide your keys.txt / .key file.");
    ImGui::Dummy(ImVec2(0, 12));

    ImGui::BeginChild("##SourceCard", ImVec2(std::min(880.0f, ImGui::GetContentRegionAvail().x), 270.0f), true);

    ImGui::Text("Game File or Folder:");
    ImGui::SetNextItemWidth(480.0f);
    inputTextString("##InputPath", inputPathBuf_);
    ImGui::SameLine();
    if (ImGui::Button("Browse File...")) {
        auto picked = PickOpenFileDialog("Select Game Archive (.cpk, .pck, .wsp, .bnk, .wux, .wud, .zip)", {
            {"Supported Archives (*.cpk;*.pck;*.wsp;*.bnk;*.wux;*.wud;*.zip)", "*.cpk;*.pck;*.wsp;*.bnk;*.wux;*.wud;*.zip"},
            {"CRI CPK Archives (*.cpk)", "*.cpk"},
            {"Wwise Containers (*.pck;*.wsp;*.bnk)", "*.pck;*.wsp;*.bnk"},
            {"Wii U Disc Images (*.wux;*.wud)", "*.wux;*.wud"},
            {"ZIP Archives (*.zip)", "*.zip"},
            {"All Files (*.*)", "*.*"}
        });
        if (picked) inputPathBuf_ = picked->string();
    }
    ImGui::SameLine();
    if (ImGui::Button("Browse Folder...")) {
        auto picked = PickFolderDialog("Select Game Folder");
        if (picked) inputPathBuf_ = picked->string();
    }

    ImGui::Dummy(ImVec2(0, 8));
    ImGui::Text("Decryption Key File (Optional - required for Wii U .wux / .wud):");
    ImGui::SetNextItemWidth(480.0f);
    inputTextString("##KeyPath", keyPathBuf_);
    ImGui::SameLine();
    if (ImGui::Button("Browse Keys...")) {
        auto picked = PickOpenFileDialog("Select Decryption Key File", {
            {"Key Files (*.txt;*.key;*.bin)", "*.txt;*.key;*.bin"},
            {"All Files (*.*)", "*.*"}
        });
        if (picked) keyPathBuf_ = picked->string();
    }

    ImGui::Dummy(ImVec2(0, 8));
    ImGui::Text("Default .vgmb Output Folder:");
    ImGui::SetNextItemWidth(480.0f);
    inputTextString("##OutDir", outputDirBuf_);
    ImGui::SameLine();
    if (ImGui::Button("Browse Output...")) {
        auto picked = PickFolderDialog("Select Output Folder for .vgmb Bundles");
        if (picked) outputDirBuf_ = picked->string();
    }

    ImGui::Dummy(ImVec2(0, 14));
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18f, 0.55f, 0.34f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.22f, 0.65f, 0.40f, 1.0f));
    bool canStart = !inputPathBuf_.empty() && !scanRunning_.load();
    if (!canStart) ImGui::BeginDisabled();
    if (ImGui::Button("   Scan & Index Detected Songs   ", ImVec2(280, 38))) {
        startAsyncScan();
    }
    if (!canStart) ImGui::EndDisabled();
    ImGui::PopStyleColor(2);

    if (!session_.tracks().empty() && mountedArchive_ != nullptr) {
        ImGui::SameLine();
        if (ImGui::Button("Return to Current Scan Results", ImVec2(230, 38))) {
            unpackPhase_ = UnpackPhase::CurateAndBundle;
        }
    }

    ImGui::EndChild();
}

// Draws the progress bar and current filename while scanning runs asynchronously.
void MainWindow::renderScanningPhase() {
    ImGui::Dummy(ImVec2(0, 40));
    ImGui::TextColored(ImVec4(0.55f, 0.82f, 1.0f, 1.0f), "Indexing Audio Files...");

    size_t cur = scanCurrent_.load();
    size_t tot = scanTotal_.load();
    float frac = (tot > 0) ? static_cast<float>(cur) / static_cast<float>(tot) : 0.0f;

    char overlay[64];
    if (tot > 0) {
        std::snprintf(overlay, sizeof(overlay), "%zu / %zu candidates probed", cur, tot);
    } else {
        std::snprintf(overlay, sizeof(overlay), "Mounting archive & reading file table...");
    }
    ImGui::ProgressBar(frac, ImVec2(620.0f, 28.0f), overlay);

    std::string curFile;
    {
        std::lock_guard<std::mutex> lock(scanMutex_);
        curFile = scanCurrentFile_;
    }
    if (!curFile.empty()) {
        ImGui::TextDisabled("Probing: %s", curFile.c_str());
    }
}

// Picks the right archive plugin and launches mounting and audio indexing on a background thread.
void MainWindow::startAsyncScan() {
    if (scanRunning_.load()) return;
    if (scanThread_.joinable()) scanThread_.join();

    // Stop playback and unmount any previously loaded archive before starting a new scan.
    player_.stopAndClose();
    playbackOrigin_ = PlaybackOrigin::None;
    playingRawTrackIdx_ = -1;
    playingStagedSongIdx_ = -1;

    unmountActiveArchive();

    // Find an archive plugin that can handle the selected file or folder.
    std::filesystem::path inPath(inputPathBuf_);
    IArchivePlugin* chosen = nullptr;
    for (auto& plugin : archivePlugins_) {
        if (plugin->canHandle(inPath)) {
            chosen = plugin.get();
            break;
        }
    }
    if (!chosen) {
        setStatus("No archive plugin supports the selected path: " + inputPathBuf_, true);
        return;
    }

    MountOptions opts{};
    if (!keyPathBuf_.empty()) {
        opts.keyFilePath = std::filesystem::path(keyPathBuf_);
    }

    // Reset progress counters and launch the scan worker thread.
    scanCurrent_.store(0);
    scanTotal_.store(0);
    scanFinished_.store(false);
    scanSucceeded_.store(false);
    {
        std::lock_guard<std::mutex> lock(scanMutex_);
        scanCurrentFile_.clear();
        scanErrorMsg_.clear();
    }

    scanRunning_.store(true);
    unpackPhase_ = UnpackPhase::Scanning;
    setStatus("Scanning " + inPath.filename().string() + "...");

    scanThread_ = std::thread([this, chosen, inPath, opts]() {
        if (!chosen->mount(inPath, opts)) {
            std::lock_guard<std::mutex> lock(scanMutex_);
            scanErrorMsg_ = "Failed to mount source. Check file path and decryption keys (for .wux/.wud).";
            scanSucceeded_.store(false);
            scanRunning_.store(false);
            scanFinished_.store(true);
            return;
        }

        auto wrapper = std::make_unique<NestedContainerArchive>();
        wrapper->wrap(chosen, inPath);
        activeArchiveWrapper_ = std::move(wrapper);
        mountedArchive_ = activeArchiveWrapper_.get();

        session_.clear();
        session_.setArchiveSourcePath(inPath.string());
        session_.scanArchive(*mountedArchive_, tempWorkDir_,
                             [this](size_t cur, size_t tot, const std::string& vPath) {
                                 scanCurrent_.store(cur);
                                 scanTotal_.store(tot);
                                 std::lock_guard<std::mutex> lock(scanMutex_);
                                 scanCurrentFile_ = vPath;
                             });

        scanSucceeded_.store(true);
        scanRunning_.store(false);
        scanFinished_.store(true);
    });
}

// Handles scan completion on the UI thread by initializing track filters, masks, and switching phases.
void MainWindow::checkScanCompletion() {
    if (!scanFinished_.exchange(false)) return;
    if (scanThread_.joinable()) scanThread_.join();

    if (!scanSucceeded_.load()) {
        std::string err;
        {
            std::lock_guard<std::mutex> lock(scanMutex_);
            err = scanErrorMsg_;
        }
        activeArchiveWrapper_.reset();
        mountedArchive_ = nullptr;
        unpackPhase_ = UnpackPhase::SelectSource;
        setStatus(err, true);
        return;
    }

    const auto& tracks = session_.tracks();
    trackChecked_.assign(tracks.size(), 0);
    std::map<std::string, size_t> containerCounts;
    rawTrackSortOrder_.resize(tracks.size());
    for (size_t i = 0; i < tracks.size(); ++i) {
        containerCounts[trackContainerKey(tracks[i])]++;
        rawTrackSortOrder_[i] = i;
    }
    trackContainers_.assign(containerCounts.begin(), containerCounts.end());
    selectedTrackContainer_.clear();
    rawTrackSortDirty_ = true;
    rawTrackChannelMasks_.resize(tracks.size());
    rawTrackChannelNames_.assign(tracks.size(), {});
    for (size_t i = 0; i < tracks.size(); ++i) {
        rawTrackChannelMasks_[i] = fullMaskForChannels(tracks[i].metadata.channels);
        rawTrackChannelNames_[i].resize(static_cast<size_t>(std::max(1, tracks[i].metadata.channels)));
    }
    selectedRawTrack_ = tracks.empty() ? -1 : 0;
    selectedStagedSong_ = -1;

    unpackPhase_ = UnpackPhase::CurateAndBundle;
    std::string status = "Indexed " + std::to_string(tracks.size()) + " audio track(s).";
    if (!session_.wwiseScanSummary().empty()) {
        status += "  |  " + session_.wwiseScanSummary();
    } else {
        status += " Audition tracks, toggle channels, and stage .vgmb bundles below.";
    }
    setStatus(status);
}

// Draws the toolbar and side-by-side raw-tracks and staged-songs curation layout.
void MainWindow::renderCuratePhase(float contentHeight) {
    // Phase 2 Top Toolbar
    if (ImGui::Button("< Change Source")) {
        unpackPhase_ = UnpackPhase::SelectSource;
    }
    ImGui::SameLine();
    ImGui::Text("Source: %s (%zu tracks)",
                std::filesystem::path(session_.archiveSourcePath()).filename().string().c_str(),
                session_.tracks().size());

    ImGui::SameLine(0.0f, 24.0f);
    ImGui::Text("Output Folder:");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(220.0f);
    inputTextString("##Phase2OutDir", outputDirBuf_);
    ImGui::SameLine();
    if (ImGui::Button("Browse...##Phase2Out")) {
        auto picked = PickFolderDialog("Select .vgmb Output Folder");
        if (picked) outputDirBuf_ = picked->string();
    }

    ImGui::SameLine(0.0f, 16.0f);
    bool hasSongs = !session_.songs().empty();
    if (!hasSongs) ImGui::BeginDisabled();
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18f, 0.55f, 0.34f, 1.0f));
    char exportBtn[64];
    std::snprintf(exportBtn, sizeof(exportBtn), "Export All (%zu) .vgmb", session_.songs().size());
    if (ImGui::Button(exportBtn)) {
        exportAllStagedSongs();
    }
    ImGui::PopStyleColor();
    if (!hasSongs) ImGui::EndDisabled();

    ImGui::Separator();

    float panelH = std::max(100.0f, contentHeight - 44.0f);
    float totalW = ImGui::GetContentRegionAvail().x;
    float leftW = std::floor(totalW * 0.48f);

    ImGui::BeginChild("##RawTracksCol", ImVec2(leftW, panelH), true);
    renderRawTracksPanel();
    ImGui::EndChild();

    ImGui::SameLine();

    ImGui::BeginChild("##StagedSongsCol", ImVec2(0, panelH), true);
    renderStagedSongsPanel();
    ImGui::EndChild();
}

// Draws the searchable, sortable table of discovered tracks plus live raw channel toggles.
void MainWindow::renderRawTracksPanel() {
    const auto& tracks = session_.tracks();

    ImGui::TextColored(ImVec4(0.55f, 0.82f, 1.0f, 1.0f), "Detected Audio Tracks (%zu)", tracks.size());

    ImGui::SetNextItemWidth(200.0f);
    inputTextString("Filter##TrackSearch", trackFilter_);
    ImGui::SameLine();
    ImGui::Checkbox("Hide Assigned", &hideAssignedTracks_);

    size_t checkedCount = 0;
    for (uint8_t c : trackChecked_) {
        if (c) ++checkedCount;
    }

    ImGui::SameLine();
    if (ImGui::SmallButton("Clear Checks")) {
        std::fill(trackChecked_.begin(), trackChecked_.end(), 0);
        checkedCount = 0;
    }

    // Container / subfolder filter dropdown
    ImGui::Text("Container:");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(-FLT_MIN);
    std::string allContainersLabel = "All Containers (" + std::to_string(tracks.size()) + ")";
    std::string activeContainerPreview = selectedTrackContainer_.empty()
                                             ? allContainersLabel
                                             : selectedTrackContainer_;
    if (ImGui::BeginCombo("##TrackContainerCombo", activeContainerPreview.c_str())) {
        bool allSelected = selectedTrackContainer_.empty();
        if (ImGui::Selectable(allContainersLabel.c_str(), allSelected)) {
            selectedTrackContainer_.clear();
        }
        if (allSelected) ImGui::SetItemDefaultFocus();
        for (const auto& entry : trackContainers_) {
            bool isSel = (selectedTrackContainer_ == entry.first);
            std::string itemLabel = entry.first + " (" + std::to_string(entry.second) + ")";
            if (ImGui::Selectable(itemLabel.c_str(), isSel)) {
                selectedTrackContainer_ = entry.first;
            }
            if (isSel) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }

    // Action buttons for grouping / registering
    bool hasTarget = (checkedCount > 0) || (selectedRawTrack_ >= 0 && static_cast<size_t>(selectedRawTrack_) < tracks.size());
    if (!hasTarget) ImGui::BeginDisabled();

    if (checkedCount > 1) {
        char btnLabel[64];
        std::snprintf(btnLabel, sizeof(btnLabel), "+ Bundle %zu Checked into 1 Song", checkedCount);
        if (ImGui::Button(btnLabel)) {
            registerCheckedOrActiveTracks(true);
        }
        ImGui::SameLine();
        if (ImGui::Button("+ Stage Each Separately")) {
            registerCheckedOrActiveTracks(false);
        }
    } else {
        if (ImGui::Button("+ Stage as New .vgmb Song")) {
            registerCheckedOrActiveTracks(true);
        }
    }

    if (selectedStagedSong_ >= 0 && static_cast<size_t>(selectedStagedSong_) < session_.songs().size()) {
        ImGui::SameLine();
        if (ImGui::Button("+ Add to Active Song")) {
            addCheckedOrActiveToCurrentSong();
        }
    }

    if (!hasTarget) ImGui::EndDisabled();

    // Matching sample-length hint for currently selected raw track
    std::vector<size_t> matchingForSelected;
    if (selectedRawTrack_ >= 0 && static_cast<size_t>(selectedRawTrack_) < tracks.size()) {
        matchingForSelected = session_.findMatchingTracks(static_cast<size_t>(selectedRawTrack_));
    }

    // Reserve space at bottom for the raw-track channel strip
    const float channelStripH = 108.0f;
    float tableH = std::max(80.0f, ImGui::GetContentRegionAvail().y - channelStripH);

    std::string lowerFilter = toLowerStr(trackFilter_);

    // Show the sortable table of detected audio tracks matching the active filters.
    ImGuiTableFlags tFlags = ImGuiTableFlags_Borders |
                             ImGuiTableFlags_RowBg |
                             ImGuiTableFlags_ScrollY |
                             ImGuiTableFlags_Resizable |
                             ImGuiTableFlags_Sortable |
                             ImGuiTableFlags_SortTristate;

    if (ImGui::BeginTable("##RawTracksTable", 6, tFlags, ImVec2(0, tableH))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Sel", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_NoSort, 30.0f);
        ImGui::TableSetupColumn("State", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_NoSort, 68.0f);
        ImGui::TableSetupColumn("Track", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Ch", ImGuiTableColumnFlags_WidthFixed, 38.0f);
        ImGui::TableSetupColumn("Len", ImGuiTableColumnFlags_WidthFixed, 54.0f);
        ImGui::TableSetupColumn("Loop", ImGuiTableColumnFlags_WidthFixed, 44.0f);
        ImGui::TableHeadersRow();

        if (rawTrackSortOrder_.size() != tracks.size()) {
            rawTrackSortOrder_.resize(tracks.size());
            for (size_t k = 0; k < tracks.size(); ++k) rawTrackSortOrder_[k] = k;
            rawTrackSortDirty_ = true;
        }

        if (ImGuiTableSortSpecs* sortSpecs = ImGui::TableGetSortSpecs()) {
            if (sortSpecs->SpecsDirty || rawTrackSortDirty_) {
                if (sortSpecs->SpecsCount == 0) {
                    for (size_t k = 0; k < tracks.size(); ++k) rawTrackSortOrder_[k] = k;
                } else {
                    const ImGuiTableColumnSortSpecs& spec = sortSpecs->Specs[0];
                    bool desc = (spec.SortDirection == ImGuiSortDirection_Descending);
                    auto durationSec = [](const RawTrackInfo& tr) -> double {
                        return static_cast<double>(tr.metadata.numSamples) /
                               static_cast<double>(std::max(1, tr.metadata.sampleRate));
                    };

                    std::stable_sort(rawTrackSortOrder_.begin(), rawTrackSortOrder_.end(),
                                     [&](size_t lhsIdx, size_t rhsIdx) {
                                         const auto& a = tracks[lhsIdx];
                                         const auto& b = tracks[rhsIdx];
                                         int cmp = 0;
                                         switch (spec.ColumnIndex) {
                                             case 2: {
                                                 std::string la = toLowerStr(formatRawTrackLabel(a));
                                                 std::string lb = toLowerStr(formatRawTrackLabel(b));
                                                 if (la != lb) cmp = (la < lb) ? -1 : 1;
                                                 else if (a.virtualPath != b.virtualPath) cmp = (a.virtualPath < b.virtualPath) ? -1 : 1;
                                                 else if (a.subsong != b.subsong) cmp = (a.subsong < b.subsong) ? -1 : 1;
                                                 break;
                                             }
                                             case 3: {
                                                 if (a.metadata.channels != b.metadata.channels) {
                                                     cmp = (a.metadata.channels < b.metadata.channels) ? -1 : 1;
                                                 }
                                                 break;
                                             }
                                             case 4: {
                                                 double da = durationSec(a);
                                                 double db = durationSec(b);
                                                 if (da != db) cmp = (da < db) ? -1 : 1;
                                                 break;
                                             }
                                             case 5: {
                                                 int la = a.metadata.hasLoop ? 1 : 0;
                                                 int lb = b.metadata.hasLoop ? 1 : 0;
                                                 if (la != lb) {
                                                     cmp = (la < lb) ? -1 : 1;
                                                 } else {
                                                     double da = durationSec(a);
                                                     double db = durationSec(b);
                                                     if (da != db) cmp = (da < db) ? -1 : 1;
                                                 }
                                                 break;
                                             }
                                             default:
                                                 break;
                                         }
                                         return desc ? (cmp > 0) : (cmp < 0);
                                     });
                }
                sortSpecs->SpecsDirty = false;
                rawTrackSortDirty_ = false;
            }
        }

        for (size_t i : rawTrackSortOrder_) {
            const auto& t = tracks[i];
            if (!selectedTrackContainer_.empty() &&
                trackContainerKey(t) != selectedTrackContainer_) {
                continue;
            }
            std::string displayTrack = formatRawTrackLabel(t);
            bool assigned = session_.isTrackAssigned(t.virtualPath, t.subsong);
            if (hideAssignedTracks_ && assigned) continue;

            if (!lowerFilter.empty() &&
                toLowerStr(t.virtualPath).find(lowerFilter) == std::string::npos &&
                toLowerStr(displayTrack).find(lowerFilter) == std::string::npos) {
                continue;
            }

            ImGui::TableNextRow();
            ImGui::PushID(static_cast<int>(i));

            // Column 0: multi-select checkbox
            ImGui::TableSetColumnIndex(0);
            bool chk = (trackChecked_[i] != 0);
            if (ImGui::Checkbox("##chk", &chk)) {
                trackChecked_[i] = chk ? 1 : 0;
            }

            // Column 1: Assigned / Match Sync status
            ImGui::TableSetColumnIndex(1);
            bool isSyncMatch = std::find(matchingForSelected.begin(), matchingForSelected.end(), i) !=
                               matchingForSelected.end();
            if (assigned) {
                ImGui::TextColored(ImVec4(0.45f, 0.90f, 0.55f, 1.0f), "Staged");
            } else if (isSyncMatch) {
                ImGui::TextColored(ImVec4(0.40f, 0.85f, 1.0f, 1.0f), "SyncLen");
            } else {
                ImGui::TextDisabled("-");
            }

            // Column 2: Selectable filename (click to select & preview)
            ImGui::TableSetColumnIndex(2);
            bool isSelected = (selectedRawTrack_ == static_cast<int>(i));
            bool isPlayingThis = (playbackOrigin_ == PlaybackOrigin::RawTrackPreview &&
                                  playingRawTrackIdx_ == static_cast<int>(i));
            std::string label = (isPlayingThis ? "> " : "") + displayTrack;
            if (ImGui::Selectable(label.c_str(), isSelected, ImGuiSelectableFlags_SpanAllColumns)) {
                selectedRawTrack_ = static_cast<int>(i);
                previewRawTrack(i);
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s\n%d Hz | %lld samples",
                                  t.virtualPath.c_str(),
                                  t.metadata.sampleRate,
                                  static_cast<long long>(t.metadata.numSamples));
            }

            // Column 3: Channel count
            ImGui::TableSetColumnIndex(3);
            if (t.metadata.channels > 2) {
                ImGui::TextColored(ImVec4(1.0f, 0.82f, 0.35f, 1.0f), "%dch", t.metadata.channels);
            } else {
                ImGui::Text("%dch", t.metadata.channels);
            }

            // Column 4: Duration
            ImGui::TableSetColumnIndex(4);
            std::string dur = formatTime(t.metadata.numSamples, t.metadata.sampleRate);
            ImGui::TextUnformatted(dur.c_str());

            // Column 5: Loop flag
            ImGui::TableSetColumnIndex(5);
            if (t.metadata.hasLoop) {
                ImGui::TextColored(ImVec4(0.55f, 0.85f, 1.0f, 1.0f), "Loop");
            } else {
                ImGui::TextDisabled("Once");
            }

            ImGui::PopID();
        }

        ImGui::EndTable();
    }

    // Show live channel enable toggles and names for whichever raw track is selected.
    ImGui::Separator();
    if (selectedRawTrack_ >= 0 && static_cast<size_t>(selectedRawTrack_) < tracks.size()) {
        size_t idx = static_cast<size_t>(selectedRawTrack_);
        const auto& t = tracks[idx];
        int totalCh = std::max(1, t.metadata.channels);
        uint32_t& mask = rawTrackChannelMasks_[idx];

        ImGui::Text("Channel Toggles for %s (%d ch):", formatRawTrackLabel(t).c_str(), totalCh);
        ImGui::SameLine();
        if (ImGui::SmallButton("Play Track")) {
            previewRawTrack(idx);
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("All On")) {
            mask = fullMaskForChannels(totalCh);
            if (playbackOrigin_ == PlaybackOrigin::RawTrackPreview && playingRawTrackIdx_ == selectedRawTrack_) {
                player_.mixer().setVariantChannelMask(0, mask);
            }
        }
        if (totalCh >= 2) {
            ImGui::SameLine();
            ImGui::Checkbox("Combine L+R Pairs##rawLinkLR", &linkStereoPairs_);
        }

        if (renderChannelMaskControls(mask, totalCh, rawTrackChannelNames_[idx], "raw", false)) {
            if (playbackOrigin_ == PlaybackOrigin::RawTrackPreview && playingRawTrackIdx_ == selectedRawTrack_) {
                player_.mixer().setVariantChannelMask(0, mask);
            }
        }
    } else {
        ImGui::TextDisabled("Click any track above to preview it and toggle individual channels.");
    }
}

// Draws the list of staged .vgmb songs and the detailed editor for the selected song.
void MainWindow::renderStagedSongsPanel() {
    auto& songs = session_.songs();

    ImGui::TextColored(ImVec4(0.55f, 0.82f, 1.0f, 1.0f), "Staged .vgmb Bundles (%zu)", songs.size());
    ImGui::SameLine();
    if (ImGui::SmallButton("Stage All Unassigned as Single Songs")) {
        for (size_t i = 0; i < session_.tracks().size(); ++i) {
            if (!session_.isTrackAssigned(session_.tracks()[i].virtualPath, session_.tracks()[i].subsong)) {
                size_t newIdx = session_.createSongFromTrack(i, "", "main");
                if (newIdx != CurationSession::npos && !songs[newIdx].variants.empty()) {
                    songs[newIdx].variants[0].meta.channelNames = rawTrackChannelNames_[i];
                }
            }
        }
        if (selectedStagedSong_ < 0 && !songs.empty()) selectedStagedSong_ = 0;
    }

    // Draw the top table listing all staged .vgmb songs and quick Play/Export/Remove buttons.
    float listH = 155.0f;
    ImGuiTableFlags sFlags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY;
    if (ImGui::BeginTable("##StagedSongsTable", 4, sFlags, ImVec2(0, listH))) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn(".vgmb Name", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Mode", ImGuiTableColumnFlags_WidthFixed, 76.0f);
        ImGui::TableSetupColumn("Tracks", ImGuiTableColumnFlags_WidthFixed, 50.0f);
        ImGui::TableSetupColumn("Actions", ImGuiTableColumnFlags_WidthFixed, 155.0f);
        ImGui::TableHeadersRow();

        int deleteIdx = -1;
        for (size_t i = 0; i < songs.size(); ++i) {
            ImGui::TableNextRow();
            ImGui::PushID(static_cast<int>(i));

            ImGui::TableSetColumnIndex(0);
            bool sel = (selectedStagedSong_ == static_cast<int>(i));
            bool playingThis = (playbackOrigin_ == PlaybackOrigin::StagedSongPreview &&
                                playingStagedSongIdx_ == static_cast<int>(i));
            std::string display = (playingThis ? "> " : "") + songs[i].title + ".vgmb";
            if (ImGui::Selectable(display.c_str(), sel)) {
                if (selectedStagedSong_ != static_cast<int>(i)) {
                    testPlaylist_.clear();
                    draftPlaylistVarIdx_ = 0;
                    draftPlaylistMask_ = 0xFFFFFFFFu;
                }
                selectedStagedSong_ = static_cast<int>(i);
            }

            ImGui::TableSetColumnIndex(1);
            ImGui::TextUnformatted(playModeShortBadge(songs[i].mode));

            ImGui::TableSetColumnIndex(2);
            ImGui::Text("%zu", songs[i].variants.size());

            ImGui::TableSetColumnIndex(3);
            if (ImGui::SmallButton("Play")) {
                selectedStagedSong_ = static_cast<int>(i);
                previewStagedSong(i);
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Export")) {
                exportSingleStagedSong(i);
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Remove")) {
                deleteIdx = static_cast<int>(i);
            }

            ImGui::PopID();
        }

        if (deleteIdx >= 0) {
            if (playbackOrigin_ == PlaybackOrigin::StagedSongPreview && playingStagedSongIdx_ == deleteIdx) {
                player_.stopAndClose();
                playbackOrigin_ = PlaybackOrigin::None;
                playingStagedSongIdx_ = -1;
            }
            session_.removeSong(static_cast<size_t>(deleteIdx));
            if (selectedStagedSong_ >= static_cast<int>(songs.size())) {
                selectedStagedSong_ = static_cast<int>(songs.size()) - 1;
            }
        }

        ImGui::EndTable();
    }

    ImGui::Separator();

    // Draw the editor for the selected song's title, mode, variants, loops, and channel names.
    if (selectedStagedSong_ < 0 || static_cast<size_t>(selectedStagedSong_) >= songs.size()) {
        ImGui::TextDisabled("Select or register a song on the left to configure its .vgmb name, variants, and channels.");
        return;
    }

    const size_t sIdx = static_cast<size_t>(selectedStagedSong_);
    auto& song = songs[sIdx];
    const bool liveAuditioning = (playbackOrigin_ == PlaybackOrigin::StagedSongPreview &&
                                  playingStagedSongIdx_ == selectedStagedSong_ &&
                                  player_.isLoaded());

    ImGui::BeginChild("##SongEditorScroll", ImVec2(0, 0), false);

    // Song / .vgmb file naming (#5)
    ImGui::Text(".vgmb File / Song Name:");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(250.0f);
    inputTextString("##SongTitleEdit", song.title);
    ImGui::SameLine();
    ImGui::TextDisabled("(%s.vgmb)", song.title.empty() ? "untitled" : song.title.c_str());

    // PlayMode selector
    ImGui::Text("Playback Mode:");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(290.0f);
    if (renderPlayModeCombo("##SongModeCombo", song.mode) && liveAuditioning) {
        previewStagedSong(sIdx);
    }

    ImGui::SameLine();
    if (ImGui::Button("Play Staged Song")) {
        previewStagedSong(sIdx);
    }
    ImGui::SameLine();
    if (ImGui::Button("Export .vgmb")) {
        exportSingleStagedSong(sIdx);
    }

    ImGui::Dummy(ImVec2(0, 4));
    ImGui::TextColored(ImVec4(0.75f, 0.88f, 1.0f, 1.0f),
                       "Registered Tracks / Variants & Channel Data (%zu):",
                       song.variants.size());
    ImGui::SameLine(0.0f, 16.0f);
    ImGui::Checkbox("Combine L+R Pairs##stagedLinkLR", &linkStereoPairs_);

    int removeVarIdx = -1;
    int moveUpIdx = -1;
    int moveDownIdx = -1;

    for (size_t v = 0; v < song.variants.size(); ++v) {
        auto& cv = song.variants[v];
        ImGui::PushID(static_cast<int>(v));

        int totalCh = std::max(1, cv.meta.totalChannels > 0 ? cv.meta.totalChannels : 2);
        int chControlsCount = linkStereoPairs_ ? ((totalCh + 1) / 2) : totalCh;
        int chRows = std::max(1, (chControlsCount + 2) / 3);
        float cardH = 98.0f + static_cast<float>(chRows) * 28.0f + (liveAuditioning ? 28.0f : 0.0f);

        ImGui::BeginChild("##VarCard", ImVec2(0, cardH), true);

        ImGui::Text("#%zu Variant ID:", v + 1);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(150.0f);
        inputTextString("##VarId", cv.meta.id);

        ImGui::SameLine();
        if (cv.meta.subsong > 0) {
            ImGui::TextDisabled("[%s #%d]",
                                std::filesystem::path(cv.sourceVirtualPath).filename().string().c_str(),
                                cv.meta.subsong);
        } else {
            ImGui::TextDisabled("[%s]", std::filesystem::path(cv.sourceVirtualPath).filename().string().c_str());
        }

        ImGui::SameLine();
        if (v > 0 && ImGui::SmallButton("Up")) moveUpIdx = static_cast<int>(v);
        if (v > 0) ImGui::SameLine();
        if (v + 1 < song.variants.size() && ImGui::SmallButton("Down")) moveDownIdx = static_cast<int>(v);
        if (v + 1 < song.variants.size()) ImGui::SameLine();
        if (ImGui::SmallButton("Remove")) removeVarIdx = static_cast<int>(v);

        // Checkboxes audition live playback only; channel names save into manifest.json upon export.
        int stagedRate = (song.sampleRate > 0) ? song.sampleRate : (liveAuditioning ? player_.mixer().sampleRate() : 48000);
        if (renderVariantLoopEditor(cv.meta, stagedRate, liveAuditioning, player_.mixer(), v)) {
            session_.syncSongMetadata(sIdx);
        }

        uint32_t liveMask = liveAuditioning ? player_.mixer().variantChannelMask(v)
                                            : fullMaskForChannels(totalCh);

        ImGui::TextDisabled("Audition Channels & Saved Names:");
        if (renderChannelMaskControls(liveMask, totalCh, cv.meta.channelNames, "stagedv", false)) {
            if (!liveAuditioning) {
                previewStagedSong(sIdx);
            }
            player_.mixer().setVariantChannelMask(v, liveMask);
        }

        // Live variant mix / switch controls while auditioning this staged song
        if (liveAuditioning) {
            if (song.mode == PlayMode::Layered) {
                float g = player_.mixer().getVariantTargetGain(v);
                ImGui::SetNextItemWidth(160.0f);
                if (ImGui::SliderFloat("Layer Vol", &g, 0.0f, 1.0f, "%.2f")) {
                    player_.mixer().setVariantGain(v, g, 40.0f);
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("Crossfade Focus")) {
                    player_.mixer().transitionToVariant(v, crossfadeDurationMs_);
                }
            } else if (song.mode == PlayMode::Switchable || song.mode == PlayMode::Sequential) {
                bool isAct = (player_.mixer().activeVariantIndex() == v);
                if (isAct) {
                    ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.55f, 1.0f), "[Active]");
                    ImGui::SameLine();
                }
                if (ImGui::SmallButton("Switch Now")) {
                    player_.mixer().transitionToVariant(v, crossfadeDurationMs_);
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("Switch at Loop End")) {
                    player_.mixer().queueVariantAtLoopEnd(v, crossfadeDurationMs_);
                }
            }
        }

        ImGui::EndChild();
        ImGui::PopID();
    }

    if (moveUpIdx > 0) {
        session_.moveVariant(sIdx, static_cast<size_t>(moveUpIdx), static_cast<size_t>(moveUpIdx - 1));
        if (liveAuditioning) previewStagedSong(sIdx);
    } else if (moveDownIdx >= 0) {
        session_.moveVariant(sIdx, static_cast<size_t>(moveDownIdx), static_cast<size_t>(moveDownIdx + 1));
        if (liveAuditioning) previewStagedSong(sIdx);
    } else if (removeVarIdx >= 0) {
        session_.removeVariant(sIdx, static_cast<size_t>(removeVarIdx));
        if (sIdx >= session_.songs().size()) {
            selectedStagedSong_ = static_cast<int>(session_.songs().size()) - 1;
        }
        if (liveAuditioning && selectedStagedSong_ >= 0) {
            previewStagedSong(static_cast<size_t>(selectedStagedSong_));
        }
    }

    // Optional Sequential step editor
    if (selectedStagedSong_ >= 0 && static_cast<size_t>(selectedStagedSong_) < session_.songs().size() &&
        session_.songs()[static_cast<size_t>(selectedStagedSong_)].mode == PlayMode::Sequential) {
        auto& seqSong = session_.songs()[static_cast<size_t>(selectedStagedSong_)];
        ImGui::Dummy(ImVec2(0, 6));
        ImGui::TextColored(ImVec4(0.75f, 0.88f, 1.0f, 1.0f), "Sequential Order (Default Arrangement):");
        ImGui::SameLine();
        if (ImGui::SmallButton("+ Populate From Variants")) {
            seqSong.defaultSequence.clear();
            for (const auto& cv : seqSong.variants) {
                seqSong.defaultSequence.push_back(SequenceStep{cv.meta.id, 1, 0});
            }
        }

        int eraseStep = -1;
        for (size_t st = 0; st < seqSong.defaultSequence.size(); ++st) {
            auto& step = seqSong.defaultSequence[st];
            ImGui::PushID(static_cast<int>(1000 + st));
            ImGui::SetNextItemWidth(130.0f);
            inputTextString("Variant##seqv", step.variantId);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(85.0f);
            ImGui::InputInt("Loops", &step.loopCount);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(105.0f);
            ImGui::InputInt("Fade ms", &step.crossfadeMs);
            ImGui::SameLine();
            if (ImGui::SmallButton("X")) eraseStep = static_cast<int>(st);
            ImGui::PopID();
        }
        if (eraseStep >= 0) {
            seqSong.defaultSequence.erase(seqSong.defaultSequence.begin() + eraseStep);
        }
    }

    if (selectedStagedSong_ >= 0 && static_cast<size_t>(selectedStagedSong_) < session_.songs().size()) {
        std::vector<Variant> previewVariants;
        previewVariants.reserve(session_.songs()[static_cast<size_t>(selectedStagedSong_)].variants.size());
        for (const auto& cv : session_.songs()[static_cast<size_t>(selectedStagedSong_)].variants) {
            previewVariants.push_back(cv.meta);
        }
        renderPlaylistTestPanel(previewVariants, liveAuditioning, [this, sIdx]() {
            previewStagedSong(sIdx);
        });
    }

    ImGui::EndChild();
}

// Builds a temporary Single-mode manifest and plays a scanned track directly from the archive.
void MainWindow::previewRawTrack(size_t trackIndex) {
    if (!mountedArchive_ || trackIndex >= session_.tracks().size()) return;
    const auto& t = session_.tracks()[trackIndex];
    uint32_t mask = rawTrackChannelMasks_[trackIndex];
    int totalCh = std::max(1, t.metadata.channels);

    Manifest m{};
    m.title      = t.filename;
    m.mode       = PlayMode::Single;
    m.sampleRate = t.metadata.sampleRate;
    m.loopStart  = t.metadata.hasLoop ? t.metadata.loopStart : 0;
    m.loopEnd    = t.metadata.hasLoop ? t.metadata.loopEnd : t.metadata.numSamples;

    Variant v{};
    v.id            = "preview";
    v.file          = t.virtualPath;
    v.subsong       = t.subsong;
    v.totalChannels = totalCh;
    v.numSamples    = t.metadata.numSamples;
    v.hasLoop       = t.metadata.hasLoop;
    v.loopStart     = m.loopStart;
    v.loopEnd       = m.loopEnd;
    m.variants.push_back(std::move(v));

    if (player_.loadFromArchive(*mountedArchive_, m, {t.virtualPath}, true)) {
        player_.mixer().setVariantChannelMask(0, mask);
        playbackOrigin_ = PlaybackOrigin::RawTrackPreview;
        playingRawTrackIdx_ = static_cast<int>(trackIndex);
        playingStagedSongIdx_ = -1;
        nowPlayingLabel_ = "[Raw Track] " + formatRawTrackLabel(t);
    } else {
        setStatus("Failed to start playback for: " + t.virtualPath, true);
    }
}

// Plays a staged song directly from the mounted archive without exporting it first.
void MainWindow::previewStagedSong(size_t songIndex) {
    if (!mountedArchive_ || songIndex >= session_.songs().size()) return;
    const auto& song = session_.songs()[songIndex];
    if (song.variants.empty()) return;

    Manifest m = song.toManifest();
    std::vector<std::string> srcPaths;
    srcPaths.reserve(song.variants.size());
    for (const auto& cv : song.variants) {
        srcPaths.push_back(cv.sourceVirtualPath);
    }

    if (player_.loadFromArchive(*mountedArchive_, m, srcPaths, true)) {
        if (m.mode == PlayMode::Layered) {
            enableAllLayeredVariants(m.variants.size());
        }
        playbackOrigin_ = PlaybackOrigin::StagedSongPreview;
        playingStagedSongIdx_ = static_cast<int>(songIndex);
        playingRawTrackIdx_ = -1;
        nowPlayingLabel_ = "[Staged .vgmb] " + song.title + " (" + playModeShortBadge(song.mode) + ")";
    } else {
        setStatus("Failed to audition staged song: " + song.title, true);
    }
}

// Stages checked (or selected) tracks as either one combined song or individual Single songs.
void MainWindow::registerCheckedOrActiveTracks(bool asSingleCombinedSong) {
    std::vector<size_t> indices = collectCheckedOrSelectedTracks();
    if (indices.empty()) return;

    if (asSingleCombinedSong) {
        size_t newIdx = session_.createSongFromSelection(indices, "");
        if (newIdx != CurationSession::npos) {
            auto& created = session_.songs()[newIdx];
            for (size_t k = 0; k < indices.size() && k < created.variants.size(); ++k) {
                created.variants[k].meta.channelNames = rawTrackChannelNames_[indices[k]];
            }
            selectedStagedSong_ = static_cast<int>(newIdx);
            setStatus("Staged new .vgmb song '" + created.title +
                      "' with " + std::to_string(indices.size()) + " track(s).");
        }
    } else {
        size_t lastIdx = CurationSession::npos;
        for (size_t k = 0; k < indices.size(); ++k) {
            lastIdx = session_.createSongFromTrack(indices[k], "", "main");
            if (lastIdx != CurationSession::npos && !session_.songs()[lastIdx].variants.empty()) {
                session_.songs()[lastIdx].variants[0].meta.channelNames = rawTrackChannelNames_[indices[k]];
            }
        }
        if (lastIdx != CurationSession::npos) {
            selectedStagedSong_ = static_cast<int>(lastIdx);
            setStatus("Staged " + std::to_string(indices.size()) + " separate .vgmb songs.");
        }
    }

    std::fill(trackChecked_.begin(), trackChecked_.end(), 0);
}

// Appends checked (or selected) tracks as new variants inside the currently selected staged song.
void MainWindow::addCheckedOrActiveToCurrentSong() {
    if (selectedStagedSong_ < 0 || static_cast<size_t>(selectedStagedSong_) >= session_.songs().size()) return;
    size_t songIdx = static_cast<size_t>(selectedStagedSong_);

    std::vector<size_t> indices = collectCheckedOrSelectedTracks();

    for (size_t tIdx : indices) {
        if (session_.addTrackToSong(songIdx, tIdx, "")) {
            session_.songs()[songIdx].variants.back().meta.channelNames = rawTrackChannelNames_[tIdx];
        }
    }
    std::fill(trackChecked_.begin(), trackChecked_.end(), 0);

    if (playbackOrigin_ == PlaybackOrigin::StagedSongPreview && playingStagedSongIdx_ == selectedStagedSong_) {
        previewStagedSong(songIdx);
    }
    setStatus("Added " + std::to_string(indices.size()) + " track(s) to '" +
              session_.songs()[songIdx].title + ".vgmb'.");
}

// Exports one staged song to a .vgmb bundle in outputDirBuf_.
void MainWindow::exportSingleStagedSong(size_t songIndex) {
    if (!mountedArchive_) return;
    std::filesystem::path outPath;
    std::string err;
    if (session_.exportSong(songIndex, *mountedArchive_, outputDirBuf_, tempWorkDir_, &outPath, &err)) {
        setStatus("Exported: " + outPath.string());
    } else {
        setStatus("Export failed: " + err, true);
    }
}

// Exports every staged song to .vgmb bundles and reports the summary in the status bar.
void MainWindow::exportAllStagedSongs() {
    if (!mountedArchive_ || session_.songs().empty()) return;
    auto res = session_.exportAll(*mountedArchive_, outputDirBuf_, tempWorkDir_);
    if (res.failedCount == 0) {
        setStatus("Successfully exported " + std::to_string(res.exportedCount) +
                  " .vgmb bundle(s) to " + outputDirBuf_);
    } else {
        setStatus("Exported " + std::to_string(res.exportedCount) + ", failed " +
                  std::to_string(res.failedCount) + " (" + res.errors.front() + ")", true);
    }
}

// ---------------------------------------------------------------------------
// Mode 2: .vgmb Player & Inspector (#6 + Edit / Re-save)
// ---------------------------------------------------------------------------
// Draws the .vgmb library browser and live manifest, variant, loop, and channel inspector.
void MainWindow::renderVgmbPlayerTab(float contentHeight) {
    ImGui::BeginChild("##PlayerTabRoot", ImVec2(0, contentHeight), false);

    if (ImGui::Button("Open .vgmb File...")) {
        auto picked = PickOpenFileDialog("Open .vgmb Bundle", {
            {"VGM Bundles (*.vgmb)", "*.vgmb"},
            {"All Files (*.*)", "*.*"}
        });
        if (picked) openSingleVgmbFile(*picked);
    }
    ImGui::SameLine();
    if (ImGui::Button("Open Folder of .vgmb Files...")) {
        auto picked = PickFolderDialog("Select Folder Containing .vgmb Files");
        if (picked) openVgmbFolder(*picked);
    }
    ImGui::SameLine();
    if (std::filesystem::exists(outputDirBuf_)) {
        char quickBtn[128];
        std::snprintf(quickBtn, sizeof(quickBtn), "Load Output Folder (%s)", outputDirBuf_.c_str());
        if (ImGui::Button(quickBtn)) {
            openVgmbFolder(outputDirBuf_);
        }
    }

    if (activeBundle_.isOpen()) {
        ImGui::SameLine(0.0f, 24.0f);
        if (bundleDirty_) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.80f, 0.48f, 0.12f, 1.0f));
        }
        if (ImGui::Button("Save Metadata & Channel Changes to .vgmb")) {
            saveEditedBundleManifest();
        }
        if (bundleDirty_) {
            ImGui::PopStyleColor();
        }
    }

    ImGui::Separator();

    float bodyH = std::max(100.0f, contentHeight - 44.0f);
    float leftW = 270.0f;

    // Draw the left library list of loaded .vgmb files.
    ImGui::BeginChild("##BundleLibList", ImVec2(leftW, bodyH), true);
    ImGui::TextColored(ImVec4(0.55f, 0.82f, 1.0f, 1.0f), ".vgmb Library (%zu)", bundleLibrary_.size());
    ImGui::Separator();

    for (size_t i = 0; i < bundleLibrary_.size(); ++i) {
        bool sel = (selectedBundleIdx_ == static_cast<int>(i));
        std::string name = bundleLibrary_[i].filename().string();
        if (ImGui::Selectable(name.c_str(), sel)) {
            loadBundleAtIndex(i);
        }
    }
    if (bundleLibrary_.empty()) {
        ImGui::TextDisabled("No .vgmb files opened yet.");
    }
    ImGui::EndChild();

    ImGui::SameLine();

    // Draw the right inspector panel for editing metadata and mixing the active bundle.
    ImGui::BeginChild("##BundleInspector", ImVec2(0, bodyH), true);
    if (!activeBundle_.isOpen()) {
        ImGui::TextDisabled("Open a .vgmb file or folder above to play and customize variants, channels, and looping.");
        ImGui::EndChild();
        ImGui::EndChild();
        return;
    }

    const bool playingBundle = (playbackOrigin_ == PlaybackOrigin::LoadedVgmbBundle && player_.isLoaded());

    ImGui::Text("Song Title:");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(280.0f);
    if (inputTextString("##EditBundleTitle", editableBundleManifest_.title)) {
        bundleDirty_ = true;
    }

    ImGui::SameLine(0.0f, 16.0f);
    ImGui::Text("Playback Mode:");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(280.0f);
    if (renderPlayModeCombo("##BundleModeCombo", editableBundleManifest_.mode)) {
        bundleDirty_ = true;
    }

    ImGui::TextDisabled("File: %s  |  Sample Rate: %d Hz  |  Variants: %zu",
                        activeBundle_.path().string().c_str(),
                        player_.mixer().sampleRate(),
                        editableBundleManifest_.variants.size());

    if (playingBundle && editableBundleManifest_.variants.size() > 1) {
        ImGui::SetNextItemWidth(180.0f);
        ImGui::SliderFloat("Crossfade (ms)", &crossfadeDurationMs_, 0.0f, 4000.0f, "%.0f ms");
        if (editableBundleManifest_.mode == PlayMode::Layered) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Enable All Layers")) {
                for (size_t i = 0; i < editableBundleManifest_.variants.size(); ++i) {
                    player_.mixer().setVariantGain(i, 1.0f, 150.0f);
                }
            }
        }
    }

    ImGui::Separator();
    ImGui::TextColored(ImVec4(0.55f, 0.82f, 1.0f, 1.0f), "Audio Tracks / Variants & Channel Toggles");
    ImGui::SameLine(0.0f, 16.0f);
    ImGui::Checkbox("Combine L+R Pairs##bundleLinkLR", &linkStereoPairs_);

    for (size_t v = 0; v < editableBundleManifest_.variants.size(); ++v) {
        auto& var = editableBundleManifest_.variants[v];
        ImGui::PushID(static_cast<int>(v));

        int totalChEst = std::max(1, playingBundle ? player_.mixer().variantTotalChannels(v)
                                                   : (var.totalChannels > 0 ? var.totalChannels : 2));
        int chControlsCount = linkStereoPairs_ ? ((totalChEst + 1) / 2) : totalChEst;
        int chRows = std::max(1, (chControlsCount + 2) / 3);
        float cardH = 128.0f + static_cast<float>(chRows) * 28.0f;

        ImGui::BeginChild("##BundleVarCard", ImVec2(0, cardH), true);

        ImGui::Text("Variant #%zu:", v + 1);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(180.0f);
        if (inputTextString("##BVarId", var.id)) {
            bundleDirty_ = true;
        }
        ImGui::SameLine();
        ImGui::TextDisabled("(%s)", var.file.c_str());

        int bundleRate = (editableBundleManifest_.sampleRate > 0)
                             ? editableBundleManifest_.sampleRate
                             : (playingBundle ? player_.mixer().sampleRate() : 48000);
        if (renderVariantLoopEditor(var, bundleRate, playingBundle, player_.mixer(), v)) {
            if (v == 0) {
                editableBundleManifest_.loopStart = var.hasLoop ? var.loopStart : 0;
                editableBundleManifest_.loopEnd = var.hasLoop ? var.loopEnd : var.numSamples;
            }
            bundleDirty_ = true;
        }

        if (playingBundle) {
            int totalCh = std::max(1, player_.mixer().variantTotalChannels(v));
            uint32_t liveMask = player_.mixer().variantChannelMask(v);

            // Track/Variant mixing controls
            if (editableBundleManifest_.mode == PlayMode::Layered ||
                editableBundleManifest_.mode == PlayMode::Single) {
                float gain = player_.mixer().getVariantTargetGain(v);
                bool trackEnabled = (gain > 0.001f);
                if (ImGui::Checkbox("Track Enabled", &trackEnabled)) {
                    player_.mixer().setVariantGain(v, trackEnabled ? 1.0f : 0.0f, 80.0f);
                }
                ImGui::SameLine();
                ImGui::SetNextItemWidth(170.0f);
                if (ImGui::SliderFloat("Volume", &gain, 0.0f, 1.2f, "%.2f")) {
                    player_.mixer().setVariantGain(v, gain, 30.0f);
                }
                if (editableBundleManifest_.variants.size() > 1) {
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Solo")) {
                        for (size_t k = 0; k < editableBundleManifest_.variants.size(); ++k) {
                            player_.mixer().setVariantGain(k, k == v ? 1.0f : 0.0f, 80.0f);
                        }
                    }
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Crossfade Focus")) {
                        player_.mixer().transitionToVariant(v, crossfadeDurationMs_);
                    }
                }
            } else {
                bool isActive = (player_.mixer().activeVariantIndex() == v);
                bool isQueued = (player_.mixer().queuedVariantIndex() == static_cast<int>(v));
                if (isActive) {
                    ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.55f, 1.0f), "[NOW PLAYING]");
                } else if (isQueued) {
                    ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.35f, 1.0f), "[QUEUED AT LOOP END]");
                } else {
                    ImGui::TextDisabled("[STANDBY]");
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("Switch Immediately")) {
                    player_.mixer().transitionToVariant(v, crossfadeDurationMs_);
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("Queue Switch at Loop End")) {
                    player_.mixer().queueVariantAtLoopEnd(v, crossfadeDurationMs_);
                }
            }

            // Per-channel toggles (live listening only) & channel names (saved to .vgmb)
            ImGui::Text("Audition Channels & Names:");
            ImGui::SameLine();
            if (ImGui::SmallButton("All")) {
                player_.mixer().setVariantChannelMask(v, fullMaskForChannels(totalCh));
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("None")) {
                player_.mixer().setVariantChannelMask(v, 0u);
            }

            bool namesChanged = false;
            if (renderChannelMaskControls(liveMask, totalCh, var.channelNames, "bundlev", false, &namesChanged)) {
                player_.mixer().setVariantChannelMask(v, liveMask);
            }
            if (namesChanged) {
                bundleDirty_ = true;
            }
        }

        ImGui::EndChild();
        ImGui::PopID();
    }

    renderPlaylistTestPanel(editableBundleManifest_.variants, playingBundle, [this]() {
        if (selectedBundleIdx_ >= 0) {
            loadBundleAtIndex(static_cast<size_t>(selectedBundleIdx_));
        }
    });

    ImGui::EndChild();
    ImGui::EndChild();
}

// Draws the in-memory playlist builder for testing ordered transitions across variants and channels.
void MainWindow::renderPlaylistTestPanel(const std::vector<Variant>& variants,
                                         bool isPlayingThisSong,
                                         const std::function<void()>& ensurePlayingCallback) {
    if (variants.empty()) return;

    ImGui::Dummy(ImVec2(0, 6));
    ImGui::Separator();
    ImGui::TextColored(ImVec4(0.45f, 0.90f, 0.72f, 1.0f),
                       "Song Version Playlist (In-Memory App Test)");
    ImGui::TextDisabled("Build an ordered list of versions/channels for this song (e.g. Pause -> Main -> Enemy Keep -> Focus -> GT).");

    if (draftPlaylistVarIdx_ < 0 || static_cast<size_t>(draftPlaylistVarIdx_) >= variants.size()) {
        draftPlaylistVarIdx_ = 0;
    }

    const auto& draftVar = variants[static_cast<size_t>(draftPlaylistVarIdx_)];
    int draftTotalCh = std::max(1, draftVar.totalChannels > 0 ? draftVar.totalChannels : 2);
    if (isPlayingThisSong && static_cast<size_t>(draftPlaylistVarIdx_) < player_.mixer().variantCount()) {
        draftTotalCh = std::max(1, player_.mixer().variantTotalChannels(static_cast<size_t>(draftPlaylistVarIdx_)));
    }
    uint32_t validDraftMask = draftPlaylistMask_ & fullMaskForChannels(draftTotalCh);
    if (validDraftMask == 0u && draftPlaylistMask_ == 0xFFFFFFFFu) {
        validDraftMask = fullMaskForChannels(draftTotalCh);
    }

    // Draw controls for adding a draft playlist step (variant, loop count, fade, switch/align rules).
    ImGui::Text("Add Version:");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(160.0f);
    if (ImGui::BeginCombo("##PlVarCombo", draftVar.id.c_str())) {
        for (size_t i = 0; i < variants.size(); ++i) {
            bool isCur = (draftPlaylistVarIdx_ == static_cast<int>(i));
            if (ImGui::Selectable(variants[i].id.c_str(), isCur)) {
                draftPlaylistVarIdx_ = static_cast<int>(i);
                int ch = std::max(1, variants[i].totalChannels > 0 ? variants[i].totalChannels : 2);
                draftPlaylistMask_ = fullMaskForChannels(ch);
            }
            if (isCur) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }

    ImGui::SameLine();
    ImGui::SetNextItemWidth(85.0f);
    if (ImGui::InputInt("Loops##plDraft", &draftPlaylistLoops_)) {
        draftPlaylistLoops_ = std::max(1, draftPlaylistLoops_);
    }

    ImGui::SameLine();
    ImGui::SetNextItemWidth(100.0f);
    if (ImGui::InputFloat("Fade ms##plDraft", &draftPlaylistFadeMs_, 0.0f, 0.0f, "%.0f")) {
        draftPlaylistFadeMs_ = std::clamp(draftPlaylistFadeMs_, 0.0f, 5000.0f);
    }

    // Entry Alignment & Automatic Switch Point controls
    auto alignLabel = [](StepEntryAlign a) -> const char* {
        switch (a) {
            case StepEntryAlign::Auto:          return "Auto (Sync / 0:00)";
            case StepEntryAlign::MatchPlayhead: return "Match Playhead";
            case StepEntryAlign::LoopStart:     return "Start at LoopStart";
            case StepEntryAlign::StartZero:     return "Start at 0:00";
        }
        return "Auto (Sync / 0:00)";
    };

    auto switchLabel = [](StepSwitchPoint s) -> const char* {
        switch (s) {
            case StepSwitchPoint::LoopCycleEnd:     return "Auto (loopEnd - loopStart)";
            case StepSwitchPoint::HalfLoopCycleEnd: return "loopEnd - loopStart / 2";
            case StepSwitchPoint::FileLoopEnd:      return "File loopEnd";
        }
        return "Auto (loopEnd - loopStart)";
    };

    ImGui::Text("Switch Point:");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(205.0f);
    if (ImGui::BeginCombo("##plSwitchCombo", switchLabel(draftPlaylistSwitch_))) {
        const StepSwitchPoint opts[] = {
            StepSwitchPoint::LoopCycleEnd,
            StepSwitchPoint::HalfLoopCycleEnd,
            StepSwitchPoint::FileLoopEnd
        };
        for (StepSwitchPoint sp : opts) {
            bool isCur = (draftPlaylistSwitch_ == sp);
            if (ImGui::Selectable(switchLabel(sp), isCur)) {
                draftPlaylistSwitch_ = sp;
            }
            if (isCur) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }

    ImGui::SameLine(0.0f, 12.0f);
    ImGui::Text("Entry Align:");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(165.0f);
    if (ImGui::BeginCombo("##plAlignCombo", alignLabel(draftPlaylistAlign_))) {
        const StepEntryAlign allAligns[] = {
            StepEntryAlign::Auto,
            StepEntryAlign::MatchPlayhead,
            StepEntryAlign::LoopStart,
            StepEntryAlign::StartZero
        };
        for (StepEntryAlign a : allAligns) {
            bool isCur = (draftPlaylistAlign_ == a);
            if (ImGui::Selectable(alignLabel(a), isCur)) {
                draftPlaylistAlign_ = a;
            }
            if (isCur) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }

    ImGui::SameLine(0.0f, 12.0f);
    ImGui::SetNextItemWidth(95.0f);
    if (ImGui::InputFloat("Offset ms##plSwitchOffset", &draftPlaylistSwitchOffsetMs_, 0.0f, 0.0f, "%.0f")) {
        draftPlaylistSwitchOffsetMs_ = std::clamp(draftPlaylistSwitchOffsetMs_, -60000.0f, 60000.0f);
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Optional switch-point offset in ms (negative = sooner, positive = later)");
    }

    // Channel pair selector for the step being added
    ImGui::Text("Step Channels:");
    if (draftTotalCh >= 2 && linkStereoPairs_) {
        int pairs = draftTotalCh / 2;
        for (int p = 0; p < pairs; ++p) {
            ImGui::SameLine();
            int chL = p * 2;
            uint32_t pairBits = (1u << chL) | (1u << (chL + 1));
            bool en = (validDraftMask & pairBits) != 0u;
            std::string chLabel = "Ch " + std::to_string(chL + 1) + "-" + std::to_string(chL + 2);
            if (static_cast<size_t>(chL) < draftVar.channelNames.size() && !draftVar.channelNames[static_cast<size_t>(chL)].empty()) {
                chLabel += " (" + draftVar.channelNames[static_cast<size_t>(chL)] + ")";
            }
            chLabel += "##plDraftPair_" + std::to_string(p);
            if (ImGui::Checkbox(chLabel.c_str(), &en)) {
                if (en) validDraftMask |= pairBits;
                else    validDraftMask &= ~pairBits;
                draftPlaylistMask_ = validDraftMask;
            }
        }
    } else {
        for (int c = 0; c < draftTotalCh && c < 32; ++c) {
            ImGui::SameLine();
            bool en = (validDraftMask & (1u << c)) != 0u;
            std::string chLabel = "Ch " + std::to_string(c + 1);
            if (static_cast<size_t>(c) < draftVar.channelNames.size() && !draftVar.channelNames[static_cast<size_t>(c)].empty()) {
                chLabel += " (" + draftVar.channelNames[static_cast<size_t>(c)] + ")";
            }
            chLabel += "##plDraftCh_" + std::to_string(c);
            if (ImGui::Checkbox(chLabel.c_str(), &en)) {
                if (en) validDraftMask |= (1u << c);
                else    validDraftMask &= ~(1u << c);
                draftPlaylistMask_ = validDraftMask;
            }
        }
    }

    auto syncMixerIfActive = [&]() {
        if (isPlayingThisSong && player_.mixer().hasPlaylist()) {
            if (testPlaylist_.empty()) {
                player_.mixer().clearPlaylist();
            } else {
                player_.mixer().setPlaylist(testPlaylist_, loopTestPlaylist_);
            }
        }
    };

    auto makeDraftStep = [&](uint32_t mask) {
        MixerPlaylistStep step{};
        step.variantIndex   = static_cast<size_t>(draftPlaylistVarIdx_);
        step.channelMask    = mask;
        step.loopCount      = std::max(1, draftPlaylistLoops_);
        step.crossfadeMs    = draftPlaylistFadeMs_;
        step.entryAlign     = draftPlaylistAlign_;
        step.switchPoint    = draftPlaylistSwitch_;
        step.switchOffsetMs = draftPlaylistSwitchOffsetMs_;
        return step;
    };

    if (ImGui::Button("+ Add Version to Playlist")) {
        testPlaylist_.push_back(makeDraftStep(validDraftMask));
        syncMixerIfActive();
    }

    if (draftTotalCh >= 4) {
        ImGui::SameLine();
        if (ImGui::Button("+ Add All Channel Pairs as Steps")) {
            int pairs = draftTotalCh / 2;
            for (int p = 0; p < pairs; ++p) {
                testPlaylist_.push_back(makeDraftStep((1u << (p * 2)) | (1u << (p * 2 + 1))));
            }
            syncMixerIfActive();
        }
    }

    ImGui::SameLine(0.0f, 16.0f);
    bool playlistActive = (isPlayingThisSong && player_.mixer().hasPlaylist());
    bool canPlayPl = !testPlaylist_.empty();
    if (!canPlayPl) ImGui::BeginDisabled();
    ImGui::PushStyleColor(ImGuiCol_Button,
                          playlistActive ? ImVec4(0.72f, 0.28f, 0.22f, 1.0f)
                                         : ImVec4(0.18f, 0.55f, 0.34f, 1.0f));
    if (ImGui::Button(playlistActive ? "Stop Playlist (Normal Mode)" : "Play Playlist")) {
        if (playlistActive) {
            player_.mixer().clearPlaylist();
        } else {
            if (!isPlayingThisSong && ensurePlayingCallback) {
                ensurePlayingCallback();
            }
            if (player_.isLoaded()) {
                player_.mixer().setPlaylist(testPlaylist_, loopTestPlaylist_);
                player_.mixer().setPlaying(true);
            }
        }
    }
    ImGui::PopStyleColor();
    if (!canPlayPl) ImGui::EndDisabled();

    ImGui::SameLine();
    if (ImGui::Checkbox("Loop Playlist##plLoop", &loopTestPlaylist_)) {
        if (playlistActive) {
            player_.mixer().setLoopPlaylist(loopTestPlaylist_);
        }
    }

    if (!testPlaylist_.empty()) {
        ImGui::SameLine();
        if (ImGui::SmallButton("Clear##plClear")) {
            testPlaylist_.clear();
            if (playlistActive) player_.mixer().clearPlaylist();
        }
    }

    // Draw the ordered playlist step table with live progress, offset editing, reorder, and jump controls.
    if (!testPlaylist_.empty()) {
        float tblH = std::min(190.0f, 34.0f + static_cast<float>(testPlaylist_.size()) * 28.0f);
        ImGuiTableFlags pFlags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY;
        if (ImGui::BeginTable("##SongPlaylistTable", 8, pFlags, ImVec2(0, tblH))) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("#", ImGuiTableColumnFlags_WidthFixed, 26.0f);
            ImGui::TableSetupColumn("Variant", ImGuiTableColumnFlags_WidthFixed, 105.0f);
            ImGui::TableSetupColumn("Channels", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("Align / Switch", ImGuiTableColumnFlags_WidthFixed, 115.0f);
            ImGui::TableSetupColumn("Offset ms", ImGuiTableColumnFlags_WidthFixed, 78.0f);
            ImGui::TableSetupColumn("Loops", ImGuiTableColumnFlags_WidthFixed, 52.0f);
            ImGui::TableSetupColumn("Fade", ImGuiTableColumnFlags_WidthFixed, 56.0f);
            ImGui::TableSetupColumn("Order / Jump", ImGuiTableColumnFlags_WidthFixed, 175.0f);
            ImGui::TableHeadersRow();

            int moveUp = -1;
            int moveDown = -1;
            int removeIdx = -1;
            int jumpIdx = -1;

            size_t activeStep = playlistActive ? player_.mixer().activePlaylistStepIndex() : 0;
            int activeLoopsDone = playlistActive ? player_.mixer().activePlaylistStepLoopsDone() : 0;

            for (size_t i = 0; i < testPlaylist_.size(); ++i) {
                auto& st = testPlaylist_[i];
                size_t vIdx = std::min(st.variantIndex, variants.size() - 1);
                const auto& var = variants[vIdx];
                bool isCurStep = (playlistActive && activeStep == i);

                ImGui::TableNextRow();
                ImGui::PushID(static_cast<int>(5000 + i));

                ImGui::TableSetColumnIndex(0);
                if (isCurStep) {
                    ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.55f, 1.0f), ">%zu", i + 1);
                } else {
                    ImGui::Text("%zu", i + 1);
                }

                ImGui::TableSetColumnIndex(1);
                ImGui::TextUnformatted(var.id.c_str());

                ImGui::TableSetColumnIndex(2);
                int chTotal = std::max(1, var.totalChannels > 0 ? var.totalChannels : 2);
                std::string chDesc;
                if (chTotal >= 2) {
                    int pairs = chTotal / 2;
                    for (int p = 0; p < pairs; ++p) {
                        uint32_t pb = (1u << (p * 2)) | (1u << (p * 2 + 1));
                        if ((st.channelMask & pb) != 0u) {
                            if (!chDesc.empty()) chDesc += ", ";
                            if (static_cast<size_t>(p * 2) < var.channelNames.size() &&
                                !var.channelNames[static_cast<size_t>(p * 2)].empty()) {
                                chDesc += var.channelNames[static_cast<size_t>(p * 2)];
                            } else {
                                chDesc += "Ch " + std::to_string(p * 2 + 1) + "-" + std::to_string(p * 2 + 2);
                            }
                        }
                    }
                } else if ((st.channelMask & 1u) != 0u) {
                    chDesc = (!var.channelNames.empty() && !var.channelNames[0].empty()) ? var.channelNames[0] : "Mono";
                }
                if (chDesc.empty()) chDesc = "(Muted)";
                ImGui::TextUnformatted(chDesc.c_str());

                ImGui::TableSetColumnIndex(3);
                const char* alignShort = "Auto";
                if (st.entryAlign == StepEntryAlign::MatchPlayhead) alignShort = "Sync";
                else if (st.entryAlign == StepEntryAlign::LoopStart) alignShort = "LoopSt";
                else if (st.entryAlign == StepEntryAlign::StartZero) alignShort = "0:00";
                const char* swShort = "LoopEnd";
                if (st.switchPoint == StepSwitchPoint::LoopCycleEnd) swShort = "E-S";
                else if (st.switchPoint == StepSwitchPoint::HalfLoopCycleEnd) swShort = "E-S/2";
                ImGui::Text("%s -> %s", alignShort, swShort);

                ImGui::TableSetColumnIndex(4);
                ImGui::SetNextItemWidth(-FLT_MIN);
                if (ImGui::InputFloat("##rowOffset", &st.switchOffsetMs, 0.0f, 0.0f, "%.0f")) {
                    st.switchOffsetMs = std::clamp(st.switchOffsetMs, -60000.0f, 60000.0f);
                }
                if (ImGui::IsItemDeactivatedAfterEdit()) {
                    syncMixerIfActive();
                }

                ImGui::TableSetColumnIndex(5);
                if (isCurStep) {
                    ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.55f, 1.0f), "%d/%d", activeLoopsDone + 1, st.loopCount);
                } else {
                    ImGui::Text("%dx", st.loopCount);
                }

                ImGui::TableSetColumnIndex(6);
                ImGui::Text("%.0fms", st.crossfadeMs);

                ImGui::TableSetColumnIndex(7);
                if (ImGui::SmallButton("Jump")) jumpIdx = static_cast<int>(i);
                ImGui::SameLine();
                if (i > 0 && ImGui::SmallButton("Up")) moveUp = static_cast<int>(i);
                if (i > 0) ImGui::SameLine();
                if (i + 1 < testPlaylist_.size() && ImGui::SmallButton("Dn")) moveDown = static_cast<int>(i);
                if (i + 1 < testPlaylist_.size()) ImGui::SameLine();
                if (ImGui::SmallButton("X")) removeIdx = static_cast<int>(i);

                ImGui::PopID();
            }

            if (jumpIdx >= 0) {
                if (!playlistActive) {
                    if (!isPlayingThisSong && ensurePlayingCallback) ensurePlayingCallback();
                    if (player_.isLoaded()) {
                        player_.mixer().setPlaylist(testPlaylist_, loopTestPlaylist_);
                        player_.mixer().setPlaying(true);
                    }
                }
                player_.mixer().jumpToPlaylistStep(static_cast<size_t>(jumpIdx));
            } else if (moveUp > 0) {
                std::swap(testPlaylist_[static_cast<size_t>(moveUp)],
                          testPlaylist_[static_cast<size_t>(moveUp - 1)]);
                syncMixerIfActive();
            } else if (moveDown >= 0 && static_cast<size_t>(moveDown + 1) < testPlaylist_.size()) {
                std::swap(testPlaylist_[static_cast<size_t>(moveDown)],
                          testPlaylist_[static_cast<size_t>(moveDown + 1)]);
                syncMixerIfActive();
            } else if (removeIdx >= 0) {
                testPlaylist_.erase(testPlaylist_.begin() + removeIdx);
                syncMixerIfActive();
            }

            ImGui::EndTable();
        }
    }
}

// Adds a .vgmb file path to the library (if not already listed) and loads it.
void MainWindow::openSingleVgmbFile(const std::filesystem::path& path) {
    auto it = std::find(bundleLibrary_.begin(), bundleLibrary_.end(), path);
    size_t idx = 0;
    if (it == bundleLibrary_.end()) {
        bundleLibrary_.push_back(path);
        idx = bundleLibrary_.size() - 1;
    } else {
        idx = static_cast<size_t>(std::distance(bundleLibrary_.begin(), it));
    }
    loadBundleAtIndex(idx);
}

// Populates the library list with every .vgmb file in dir and loads the first one.
void MainWindow::openVgmbFolder(const std::filesystem::path& dir) {
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) {
        setStatus("Not a valid folder: " + dir.string(), true);
        return;
    }

    bundleLibrary_.clear();
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (entry.is_regular_file() && toLowerStr(entry.path().extension().string()) == ".vgmb") {
            bundleLibrary_.push_back(entry.path());
        }
    }
    std::sort(bundleLibrary_.begin(), bundleLibrary_.end());

    if (bundleLibrary_.empty()) {
        selectedBundleIdx_ = -1;
        setStatus("No .vgmb files found in " + dir.string(), true);
    } else {
        loadBundleAtIndex(0);
        setStatus("Loaded " + std::to_string(bundleLibrary_.size()) + " .vgmb file(s) from " + dir.string());
    }
}

// Opens the .vgmb bundle at idx, refreshes the editable manifest, and starts playback.
void MainWindow::loadBundleAtIndex(size_t idx) {
    if (idx >= bundleLibrary_.size()) return;

    player_.stopAndClose();
    activeBundle_.close();

    if (!activeBundle_.open(bundleLibrary_[idx])) {
        setStatus("Failed to open .vgmb bundle: " + bundleLibrary_[idx].string(), true);
        return;
    }

    selectedBundleIdx_ = static_cast<int>(idx);
    editableBundleManifest_ = activeBundle_.manifest();
    bundleDirty_ = false;
    testPlaylist_.clear();
    draftPlaylistVarIdx_ = 0;
    draftPlaylistMask_ = 0xFFFFFFFFu;

    if (player_.loadFromBundle(activeBundle_, true)) {
        if (editableBundleManifest_.mode == PlayMode::Layered) {
            enableAllLayeredVariants(editableBundleManifest_.variants.size());
        }
        playbackOrigin_ = PlaybackOrigin::LoadedVgmbBundle;
        playingRawTrackIdx_ = -1;
        playingStagedSongIdx_ = -1;
        nowPlayingLabel_ = "[.vgmb] " + editableBundleManifest_.title;
    } else {
        setStatus("Opened manifest, but failed to initialize audio stream.", true);
    }
}

// Closes locks, rewrites the open .vgmb file's manifest.json, and reopens it at the same playhead.
void MainWindow::saveEditedBundleManifest() {
    if (!activeBundle_.isOpen()) return;

    std::filesystem::path bundlePath = activeBundle_.path();
    bool wasPlaying = player_.mixer().isPlaying();
    int64_t savedSample = player_.mixer().currentSample();

    // Release Windows file locks held by RangeStreamFile and BundleReader before rewriting
    player_.stopAndClose();
    activeBundle_.close();

    std::string err;
    bool ok = RewriteBundleManifest(bundlePath, editableBundleManifest_, &err);

    // Reopen immediately and restore playhead
    if (activeBundle_.open(bundlePath)) {
        editableBundleManifest_ = activeBundle_.manifest();
        if (player_.loadFromBundle(activeBundle_, wasPlaying)) {
            if (editableBundleManifest_.mode == PlayMode::Layered) {
                enableAllLayeredVariants(editableBundleManifest_.variants.size());
            }
            player_.mixer().seekSample(savedSample);
            playbackOrigin_ = PlaybackOrigin::LoadedVgmbBundle;
            nowPlayingLabel_ = "[.vgmb] " + editableBundleManifest_.title;
        }
    }

    if (ok) {
        bundleDirty_ = false;
        setStatus("Saved updated manifest & channel settings to " + bundlePath.filename().string());
    } else {
        setStatus("Failed to save .vgmb changes: " + err, true);
    }
}

// ---------------------------------------------------------------------------
// Persistent Bottom Transport & Visual Loop Seek Bar
// ---------------------------------------------------------------------------
// Draws the persistent bottom playback bar with play/pause, loop controls, volume, and seek bar.
void MainWindow::renderTransportBar() {
    auto& mx = player_.mixer();
    const bool loaded = player_.isLoaded();

    if (!loaded) ImGui::BeginDisabled();

    // Draw playback buttons, loop options, seam-test shortcut, master volume, and now-playing label.
    bool playing = loaded && mx.isPlaying();
    if (ImGui::Button(playing ? "  Pause  " : "  Play  ", ImVec2(84, 28))) {
        mx.setPlaying(!playing);
    }
    ImGui::SameLine();
    if (ImGui::Button("Restart", ImVec2(68, 28))) {
        mx.seekSample(0);
    }

    ImGui::SameLine(0.0f, 14.0f);
    bool infLoop = mx.isInfiniteLoop();
    if (ImGui::Checkbox("Infinite Loop", &infLoop)) {
        mx.setInfiniteLoop(infLoop);
    }

    ImGui::SameLine();
    if (infLoop) ImGui::BeginDisabled();
    int loopTarget = mx.targetLoopCount();
    ImGui::SetNextItemWidth(76.0f);
    if (ImGui::InputInt("Loops", &loopTarget)) {
        mx.setTargetLoopCount(std::max(1, loopTarget));
    }
    if (infLoop) ImGui::EndDisabled();

    // "Test Loop Seam (-3s)" button
    bool hasLoop = loaded && mx.activeHasLoop() && mx.activeLoopEnd() > 0;
    ImGui::SameLine(0.0f, 12.0f);
    if (!hasLoop) ImGui::BeginDisabled();
    if (ImGui::Button("Test Loop Seam (-3s)")) {
        int64_t rate = std::max(1, mx.sampleRate());
        int64_t target = std::max<int64_t>(0, mx.activeLoopEnd() - 3 * rate);
        mx.seekSample(target);
        mx.setPlaying(true);
    }
    if (!hasLoop) ImGui::EndDisabled();

    ImGui::SameLine(0.0f, 16.0f);
    float vol = mx.masterGain();
    ImGui::SetNextItemWidth(120.0f);
    if (ImGui::SliderFloat("Vol", &vol, 0.0f, 1.5f, "%.2f")) {
        mx.setMasterGain(vol);
    }

    ImGui::SameLine(0.0f, 16.0f);
    ImGui::TextColored(ImVec4(0.80f, 0.90f, 1.0f, 1.0f), "%s", nowPlayingLabel_.c_str());
    if (loaded && mx.activeHasLoop()) {
        ImGui::SameLine();
        ImGui::TextDisabled("(Loops done: %d)", mx.completedLoops());
    }

    // Draw the interactive seek bar and overlay shaded loop region markers.
    int64_t curSample = loaded ? mx.currentSample() : 0;
    int64_t totSamples = loaded ? std::max<int64_t>(1, mx.totalSamples()) : 1;
    int rate = loaded ? std::max(1, mx.sampleRate()) : 48000;

    float progress = static_cast<float>(static_cast<double>(curSample) / static_cast<double>(totSamples));
    progress = std::clamp(progress, 0.0f, 1.0f);

    float availW = ImGui::GetContentRegionAvail().x;
    float timeTextW = 190.0f;
    float sliderW = std::max(120.0f, availW - timeTextW);

    ImVec2 barPos = ImGui::GetCursorScreenPos();
    ImGui::SetNextItemWidth(sliderW);
    if (ImGui::SliderFloat("##SeekBar", &progress, 0.0f, 1.0f, "")) {
        int64_t seekTo = static_cast<int64_t>(static_cast<double>(progress) * static_cast<double>(totSamples));
        mx.seekSample(seekTo);
    }
    ImVec2 barEnd = ImGui::GetItemRectMax();

    // Draw Loop Start & Loop End markers directly over the seek bar
    if (hasLoop && totSamples > 0) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        float fStart = std::clamp(static_cast<float>(static_cast<double>(mx.activeLoopStart()) /
                                                     static_cast<double>(totSamples)),
                                  0.0f, 1.0f);
        float fEnd = std::clamp(static_cast<float>(static_cast<double>(mx.activeLoopEnd()) /
                                                   static_cast<double>(totSamples)),
                                0.0f, 1.0f);
        float xStart = barPos.x + fStart * (barEnd.x - barPos.x);
        float xEnd   = barPos.x + fEnd   * (barEnd.x - barPos.x);

        dl->AddRectFilled(ImVec2(xStart, barPos.y), ImVec2(xEnd, barEnd.y),
                          IM_COL32(60, 210, 120, 38));
        dl->AddLine(ImVec2(xStart, barPos.y - 2.0f), ImVec2(xStart, barEnd.y + 2.0f),
                    IM_COL32(80, 240, 130, 230), 2.0f);
        dl->AddLine(ImVec2(xEnd, barPos.y - 2.0f), ImVec2(xEnd, barEnd.y + 2.0f),
                    IM_COL32(255, 190, 70, 230), 2.0f);
    }

    ImGui::SameLine();
    std::string curTimeStr = formatTime(curSample, rate);
    std::string totTimeStr = formatTime(loaded ? mx.totalSamples() : 0, rate);
    ImGui::Text("%s / %s", curTimeStr.c_str(), totTimeStr.c_str());

    if (hasLoop) {
        ImGui::TextDisabled("Loop Region: %s (%lld) -> %s (%lld)",
                            formatTime(mx.activeLoopStart(), rate).c_str(),
                            static_cast<long long>(mx.activeLoopStart()),
                            formatTime(mx.activeLoopEnd(), rate).c_str(),
                            static_cast<long long>(mx.activeLoopEnd()));
    } else {
        ImGui::TextDisabled("No embedded loop points on active stream.");
    }

    if (!loaded) ImGui::EndDisabled();
}

} // namespace vgmb::ui
