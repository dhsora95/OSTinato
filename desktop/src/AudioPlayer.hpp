#pragma once

#include "vgmb/BundleReader.hpp"
#include "vgmb/CompositeTrackMixer.hpp"
#include "vgmb/IArchivePlugin.hpp"
#include "vgmb/Manifest.hpp"

#include <memory>
#include <string>
#include <vector>

namespace vgmb::ui {

// Connects CompositeTrackMixer to the operating system's audio output using miniaudio.
class AudioPlayer {
public:
    // Creates an AudioPlayer with no audio device started yet.
    AudioPlayer();
    // Stops audio playback and closes the hardware device.
    ~AudioPlayer();

    AudioPlayer(const AudioPlayer&) = delete;
    AudioPlayer& operator=(const AudioPlayer&) = delete;

    // Opens a song directly from a mounted archive and starts audio output if autoPlay is true.
    bool loadFromArchive(IArchivePlugin& archive,
                         const Manifest& manifest,
                         const std::vector<std::string>& sourceVirtualPaths,
                         bool autoPlay = true);

    // Opens a .vgmb bundle and starts audio output if autoPlay is true.
    bool loadFromBundle(const BundleReader& bundle, bool autoPlay = true);

    // Stops the audio device and closes all open audio streams.
    void stopAndClose();

    // Returns true if an audio device and mixer stream are currently active.
    bool isLoaded() const;

    // Returns the mutable mixer used to control playback, volumes, channels, and playlists.
    CompositeTrackMixer& mixer();
    // Returns the read-only mixer for inspecting playback status.
    const CompositeTrackMixer& mixer() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace vgmb::ui
