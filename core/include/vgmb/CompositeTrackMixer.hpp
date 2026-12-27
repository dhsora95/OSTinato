#pragma once

#include "vgmb/Manifest.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace vgmb {

class BundleReader;
class IArchivePlugin;

// How an incoming variant's playback position is aligned when a playlist step starts.
enum class StepEntryAlign {
    Auto,          // Continuous for same-file stems; StartZero (0:00) when switching files
    MatchPlayhead, // Seek incoming variant to the outgoing variant's current sample
    LoopStart,     // Seek incoming variant to its own loopStart (or 0 if unlooped)
    StartZero      // Reset incoming variant to sample 0
};

// Which point in the outgoing loop triggers a switch to the next playlist step.
enum class StepSwitchPoint {
    LoopCycleEnd,     // Switch at (loopEnd - loopStart): aligns with 0:00 when loopStart is mid-song
    HalfLoopCycleEnd, // Switch at (loopEnd - loopStart / 2)
    FileLoopEnd       // Switch at the file's raw loopEnd
};

// Describes one step in the mixer's live playback playlist.
struct MixerPlaylistStep {
    size_t variantIndex = 0;
    uint32_t channelMask = 0xFFFFFFFFu; // Enabled channels for this step (0xFFFFFFFF = all)
    int loopCount = 1;                  // Number of loops before advancing
    float crossfadeMs = 500.0f;         // Crossfade duration when transitioning into this step
    StepEntryAlign entryAlign = StepEntryAlign::Auto;
    StepSwitchPoint switchPoint = StepSwitchPoint::LoopCycleEnd;
    float switchOffsetMs = 0.0f;        // Optional offset in ms (negative = sooner, positive = later)
};

// Real-time stereo audio mixer powered by libvgmstream, usable with any audio backend.
class CompositeTrackMixer {
public:
    // Creates an empty, closed mixer.
    CompositeTrackMixer();
    // Closes all open streams and releases mixer state.
    ~CompositeTrackMixer();

    CompositeTrackMixer(const CompositeTrackMixer&) = delete;
    CompositeTrackMixer& operator=(const CompositeTrackMixer&) = delete;

    // Opens a .vgmb bundle for direct playback without extracting uncompressed entries.
    bool open(const BundleReader& bundle);

    // Opens a manifest directly from a mounted archive without extracting files to disk.
    bool open(IArchivePlugin& archive,
              const Manifest& manifest,
              const std::vector<std::string>& sourceVirtualPaths = {});

    // Stops playback and closes all open audio decoders.
    void close();
    // Returns true if audio streams are currently loaded.
    bool isOpen() const;

    // Renders interleaved stereo float samples into outStereo (needs frames * 2 floats).
    size_t renderFrames(float* outStereo, size_t frames);

    // Resumes or pauses audio rendering.
    void setPlaying(bool playing);
    // Returns true if playback is currently running.
    bool isPlaying() const;

    // Enables or disables infinite looping of the active track.
    void setInfiniteLoop(bool infinite);
    // Returns true if infinite looping is enabled.
    bool isInfiniteLoop() const;

    // Sets how many loops to play before stopping when infinite looping is off.
    void setTargetLoopCount(int loops);
    // Returns the configured finite loop count.
    int targetLoopCount() const;

    // Sets the overall output volume multiplier.
    void setMasterGain(float gain);
    // Returns the overall output volume multiplier.
    float masterGain() const;

    // Jumps playback to the given sample position.
    void seekSample(int64_t sample);

    // Smoothly ramps a variant's volume by index over fadeMs milliseconds.
    void setVariantGain(size_t index, float targetGain, float fadeMs = 0.0f);
    // Smoothly ramps a variant's volume by ID over fadeMs milliseconds.
    void setVariantGain(const std::string& variantId, float targetGain, float fadeMs = 0.0f);
    // Returns a variant's current volume level.
    float getVariantGain(size_t index) const;
    // Returns the target volume level a variant is ramping toward.
    float getVariantTargetGain(size_t index) const;

    // Returns how many raw audio channels a variant contains.
    int variantTotalChannels(size_t variantIndex) const;
    // Returns the bitmask of currently enabled channels for a variant.
    uint32_t variantChannelMask(size_t variantIndex) const;
    // Replaces the enabled-channel bitmask for a variant.
    void setVariantChannelMask(size_t variantIndex, uint32_t mask);
    // Enables or disables one channel inside a variant.
    void setVariantChannelEnabled(size_t variantIndex, int channel, bool enabled);
    // Returns true if the given channel inside a variant is enabled.
    bool isVariantChannelEnabled(size_t variantIndex, int channel) const;

    // Overrides a variant's loop flag and loop boundaries at runtime.
    void setVariantLoopPoints(size_t variantIdx, bool hasLoop, int64_t loopStart, int64_t loopEnd);

    // Smoothly crossfades playback to the variant at the given index.
    void transitionToVariant(size_t index, float crossfadeMs = 1500.0f);
    // Smoothly crossfades playback to the variant with the given ID.
    void transitionToVariant(const std::string& variantId, float crossfadeMs = 1500.0f);

    // Schedules a switch to another variant at the active variant's next loop end.
    void queueVariantAtLoopEnd(size_t index, float crossfadeMs = 500.0f);
    // Returns the queued variant index, or -1 if none is queued.
    int queuedVariantIndex() const;

    // Replaces the active playback playlist and optionally loops it.
    void setPlaylist(const std::vector<MixerPlaylistStep>& steps, bool loopPlaylist = true);
    // Clears the playback playlist and returns to normal mode.
    void clearPlaylist();
    // Returns true if a playlist is currently active.
    bool hasPlaylist() const;
    // Returns the number of steps in the active playlist.
    size_t playlistSize() const;
    // Returns the index of the currently playing playlist step.
    size_t activePlaylistStepIndex() const;
    // Returns how many loops have completed on the current playlist step.
    int activePlaylistStepLoopsDone() const;
    // Sets whether the playlist repeats from the first step after finishing.
    void setLoopPlaylist(bool loop);
    // Returns true if the playlist is set to loop.
    bool isLoopPlaylist() const;
    // Immediately jumps playback to the given playlist step index.
    void jumpToPlaylistStep(size_t stepIndex);

    // Returns the manifest loaded into this mixer.
    const Manifest& manifest() const;
    // Returns the playback sample rate in Hz.
    int sampleRate() const;
    // Returns the active variant's current playback position in samples.
    int64_t currentSample() const;
    // Returns the active variant's total length in samples.
    int64_t totalSamples() const;
    // Returns true if the active variant has loop points.
    bool activeHasLoop() const;
    // Returns the active variant's loop start sample.
    int64_t activeLoopStart() const;
    // Returns the active variant's loop end sample.
    int64_t activeLoopEnd() const;
    // Returns how many loops the active variant has completed.
    int completedLoops() const;
    // Returns the index of the currently active variant.
    size_t activeVariantIndex() const;
    // Returns the total number of loaded variants.
    size_t variantCount() const;
    // Returns true if finite playback has reached the end.
    bool isFinished() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace vgmb
