// Compile the miniaudio implementation inside this single translation unit.
#define MINIAUDIO_IMPLEMENTATION
#include <miniaudio.h>

#include "AudioPlayer.hpp"

#include <algorithm>

namespace vgmb::ui {

// Internal mixer, miniaudio output device handle, and saved playback settings.
struct AudioPlayer::Impl {
    CompositeTrackMixer mixer;
    ma_device device{};
    bool hasDevice = false;
    float savedMasterGain = 0.85f;
    bool savedInfiniteLoop = true;
    int savedLoopCount = 2;

    // Audio-thread callback that fills the hardware output buffer from CompositeTrackMixer.
    static void dataCallback(ma_device* pDevice, void* pOutput, const void* /*pInput*/, ma_uint32 frameCount) {
        auto* self = static_cast<Impl*>(pDevice->pUserData);
        auto* outFloat = static_cast<float*>(pOutput);
        if (!self) {
            std::fill(outFloat, outFloat + static_cast<size_t>(frameCount) * 2, 0.0f);
            return;
        }
        self->mixer.renderFrames(outFloat, static_cast<size_t>(frameCount));
    }

    // Saves user playback settings and shuts down the active miniaudio output device.
    void teardownDevice() {
        if (hasDevice) {
            savedMasterGain   = mixer.masterGain();
            savedInfiniteLoop = mixer.isInfiniteLoop();
            savedLoopCount    = mixer.targetLoopCount();
            ma_device_uninit(&device);
            device = {};
            hasDevice = false;
        }
    }

    // Restores playback settings, opens a stereo float output device at the song's sample rate, and starts it.
    bool startDevice(bool autoPlay) {
        int rate = mixer.sampleRate();
        if (rate <= 0) rate = 48000;

        mixer.setMasterGain(savedMasterGain);
        mixer.setInfiniteLoop(savedInfiniteLoop);
        mixer.setTargetLoopCount(savedLoopCount);
        mixer.setPlaying(autoPlay);

        ma_device_config cfg = ma_device_config_init(ma_device_type_playback);
        cfg.playback.format   = ma_format_f32;
        cfg.playback.channels = 2;
        cfg.sampleRate        = static_cast<ma_uint32>(rate);
        cfg.dataCallback      = &Impl::dataCallback;
        cfg.pUserData         = this;

        if (ma_device_init(nullptr, &cfg, &device) != MA_SUCCESS) {
            mixer.close();
            return false;
        }
        hasDevice = true;

        if (ma_device_start(&device) != MA_SUCCESS) {
            teardownDevice();
            mixer.close();
            return false;
        }
        return true;
    }
};

// Initializes AudioPlayer with a default master volume of 85%.
AudioPlayer::AudioPlayer() : impl_(std::make_unique<Impl>()) {
    impl_->mixer.setMasterGain(0.85f);
}

// Stops playback and frees the audio device on destruction.
AudioPlayer::~AudioPlayer() {
    stopAndClose();
}

// Replaces the current track with one streamed directly from a mounted archive.
bool AudioPlayer::loadFromArchive(IArchivePlugin& archive,
                                  const Manifest& manifest,
                                  const std::vector<std::string>& sourceVirtualPaths,
                                  bool autoPlay) {
    impl_->teardownDevice();
    impl_->mixer.close();

    if (!impl_->mixer.open(archive, manifest, sourceVirtualPaths)) {
        return false;
    }
    return impl_->startDevice(autoPlay);
}

// Replaces the current track with one loaded from an open .vgmb bundle.
bool AudioPlayer::loadFromBundle(const BundleReader& bundle, bool autoPlay) {
    impl_->teardownDevice();
    impl_->mixer.close();

    if (!impl_->mixer.open(bundle)) {
        return false;
    }
    return impl_->startDevice(autoPlay);
}

// Stops the output device and closes all active mixer streams.
void AudioPlayer::stopAndClose() {
    if (!impl_) return;
    impl_->teardownDevice();
    impl_->mixer.close();
}

// Returns true when both the audio device and mixer are open and ready.
bool AudioPlayer::isLoaded() const {
    return impl_ && impl_->hasDevice && impl_->mixer.isOpen();
}

// Returns a mutable reference to the underlying mixer.
CompositeTrackMixer& AudioPlayer::mixer() {
    return impl_->mixer;
}

// Returns a read-only reference to the underlying mixer.
const CompositeTrackMixer& AudioPlayer::mixer() const {
    return impl_->mixer;
}

} // namespace vgmb::ui
