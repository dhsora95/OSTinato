#include "vgmb/CompositeTrackMixer.hpp"
#include "vgmb/BundleReader.hpp"
#include "vgmb/IArchivePlugin.hpp"
#include "VgmStreamFile.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <vector>

extern "C" {
#include <vgmstream.h>
#include <base/render.h>
#include <base/sbuf.h>
#include <base/seek.h>
}

namespace vgmb {

namespace {

constexpr float kInvInt16 = 1.0f / 32768.0f;
constexpr size_t kChunkFrames = 512;

// Builds a unique lookup key combining an audio path and subsong index.
std::string decoderKey(const std::string& path, int subsong) {
    return path + "#" + std::to_string(subsong);
}

// Returns a bitmask with bits 0..(totalChannels-1) enabled.
uint32_t fullChannelMask(int totalChannels) {
    if (totalChannels <= 0) return 0u;
    if (totalChannels >= 32) return 0xFFFFFFFFu;
    return (1u << totalChannels) - 1u;
}

// Applies custom loop settings to a vgmstream handle, optionally keeping its current playback position.
void applyLoopPointsToVgm(VGMSTREAM* vgm,
                          bool hasLoop,
                          int64_t loopStart,
                          int64_t loopEnd,
                          bool preservePlayhead) {
    if (!vgm || vgm->num_samples <= 0) return;

    int64_t curPos = vgm->current_sample;
    if (preservePlayhead) {
        // Snapshot initial start_ch at sample 0 instead of mid-song inside vgmstream_force_loop
        reset_vgmstream(vgm);
    }

    if (hasLoop) {
        int64_t ls = std::clamp<int64_t>(loopStart, 0, std::max<int64_t>(0, vgm->num_samples - 1));
        int64_t le = (loopEnd > ls) ? std::min<int64_t>(loopEnd, vgm->num_samples) : vgm->num_samples;
        if (le > ls) {
            vgmstream_force_loop(vgm, 1, static_cast<int32_t>(ls), static_cast<int32_t>(le));
        }
    } else if (vgm->loop_flag != 0) {
        vgmstream_force_loop(vgm, 0, 0, 0);
    }

    if (preservePlayhead && curPos > 0) {
        int64_t seekTarget = std::clamp<int64_t>(curPos, 0, std::max<int64_t>(0, vgm->num_samples - 1));
        seek_vgmstream(vgm, static_cast<int32_t>(seekTarget));
    }
}

// Mixes enabled channels from an interleaved int16 source buffer into an interleaved stereo float buffer.
// 1-channel source -> Mono (L+R); >=2-channel source -> even channels (0,2,4...) to Left, odd (1,3,5...) to Right.
void accumulateMaskedStereo(const int16_t* src,
                            int srcChannels,
                            uint32_t channelMask,
                            size_t frames,
                            float startGain,
                            float gainStepPerFrame,
                            float* outStereo) {
    if (!src || srcChannels <= 0 || channelMask == 0u || frames == 0) return;

    const int maxCh = std::min(srcChannels, 32);
    float g = startGain;

    if (srcChannels == 1) {
        if ((channelMask & 1u) == 0u) return;
        for (size_t i = 0; i < frames; ++i) {
            float m = static_cast<float>(src[i]) * kInvInt16 * g;
            outStereo[i * 2]     += m;
            outStereo[i * 2 + 1] += m;
            g += gainStepPerFrame;
        }
        return;
    }

    for (size_t i = 0; i < frames; ++i) {
        const int16_t* frame = src + i * static_cast<size_t>(srcChannels);
        float L = 0.0f;
        float R = 0.0f;

        for (int c = 0; c < maxCh; ++c) {
            if ((channelMask & (1u << c)) == 0u) continue;
            float s = static_cast<float>(frame[c]) * kInvInt16;
            if ((c & 1) == 0) {
                L += s;
            } else {
                R += s;
            }
        }

        outStereo[i * 2]     += L * g;
        outStereo[i * 2 + 1] += R * g;
        g += gainStepPerFrame;
    }
}

// Wraps a vgmstream decoder along with its cached format info and scratch PCM buffer.
struct SharedDecoder {
    VGMSTREAM* vgm = nullptr;
    int channels = 0;
    int sampleRate = 0;
    int64_t numSamples = 0;
    bool hasLoop = false;
    int64_t loopStart = 0;
    int64_t loopEnd = 0;
    std::vector<int16_t> pcmBuf;

    // Closes the underlying vgmstream handle on destruction.
    ~SharedDecoder() {
        if (vgm) {
            close_vgmstream(vgm);
            vgm = nullptr;
        }
    }

    // Decodes up to frames samples into pcmBuf with looping turned on or off.
    size_t decodeChunk(size_t frames, bool loopEnabled) {
        if (!vgm || frames == 0) return 0;
        if (pcmBuf.size() < frames * static_cast<size_t>(channels)) {
            pcmBuf.resize(frames * static_cast<size_t>(channels));
        }

        if (hasLoop) {
            vgm->loop_flag = loopEnabled ? 1 : 0;
        }

        sbuf_t sbuf{};
        sbuf_init_s16(&sbuf, pcmBuf.data(), static_cast<int>(frames), channels);
        render_layout(&sbuf, vgm);
        return static_cast<size_t>(std::max(0, sbuf.filled));
    }
};

// Tracks per-variant decoder assignment, channel mask, and smooth volume ramping.
struct VariantState {
    Variant meta{};
    size_t decoderIdx = 0;
    int totalChannels = 0;
    std::atomic<uint32_t> channelMask{0xFFFFFFFFu};
    float currentGain = 1.0f;
    std::atomic<float> targetGain{1.0f};
    std::atomic<float> fadeMs{0.0f};
    std::atomic<bool> gainDirty{false};
    float activeStep = 0.0f;
};

// Runtime representation of one step in Sequential playback mode.
struct RuntimeStep {
    size_t variantIdx = 0;
    int loopCount = 1;
    int crossfadeMs = 0;
};

} // namespace

// Internal mixer state protected by mtx for safe sharing between UI and audio threads.
struct CompositeTrackMixer::Impl {
    mutable std::mutex mtx;
    bool isOpen = false;
    Manifest manifest{};
    int sampleRate = 48000;

    std::atomic<bool> playing{false};
    std::atomic<bool> infiniteLoop{true};
    std::atomic<int> targetLoopCount{2};
    std::atomic<float> masterGain{1.0f};

    // Active timeline tracking (updated on audio thread)
    std::atomic<int64_t> currentSample{0};
    std::atomic<int64_t> activeTotalSamples{0};
    std::atomic<bool> activeHasLoopFlag{false};
    std::atomic<int64_t> activeLoopStartSample{0};
    std::atomic<int64_t> activeLoopEndSample{0};
    std::atomic<int> loopsCompleted{0};
    std::atomic<size_t> activeVariantIdx{0};
    std::atomic<bool> finished{false};

    std::vector<std::unique_ptr<SharedDecoder>> decoders;
    std::vector<std::unique_ptr<VariantState>> variants;
    std::vector<RuntimeStep> sequence;

    // Sequential & Switchable mode state
    size_t currentStepIdx = 0;
    int currentStepLoopsDone = 0;
    int64_t lastStepSample = 0;
    bool inCrossfade = false;
    size_t outgoingVariantIdx = 0;
    size_t crossfadeTotalFrames = 0;
    size_t crossfadePosFrames = 0;

    // Layered / Single loop tracking
    int globalLoopsDone = 0;
    int64_t lastGlobalSample = 0;

    // Immediate or loop-end-queued transition requests
    std::atomic<int64_t> pendingTransitionIdx{-1};
    std::atomic<float> pendingTransitionFadeMs{0.0f};
    std::atomic<int64_t> queuedAtLoopEndIdx{-1};
    std::atomic<float> queuedAtLoopEndFadeMs{500.0f};

    // Runtime Song Playlist (in-memory ordered list of variant + channel-mask steps)
    std::vector<MixerPlaylistStep> playlist;
    std::atomic<bool> playlistEnabled{false};
    std::atomic<bool> loopPlaylist{true};
    std::atomic<size_t> playlistStepIdx{0};
    std::atomic<int> playlistStepLoopsDone{0};
    int64_t playlistLastSample = 0;
    uint32_t playlistOutgoingMask = 0xFFFFFFFFu;
    bool playlistSameDecoderFade = false;

    // Returns the variant index matching id, or -1 if not found.
    int findVariantIndexById(const std::string& id) const {
        for (size_t i = 0; i < variants.size(); ++i) {
            if (variants[i]->meta.id == id) return static_cast<int>(i);
        }
        return -1;
    }

    // Updates a variant's target volume and fade time (caller must hold mtx).
    void setVariantGainUnlocked(size_t index, float targetGain, float fadeMs) {
        if (index >= variants.size()) return;
        auto& vs = *variants[index];
        vs.targetGain.store(std::clamp(targetGain, 0.0f, 2.0f));
        vs.fadeMs.store(std::max(0.0f, fadeMs));
        vs.gainDirty.store(true);
    }

    // Publishes the active decoder's sample rate, length, and loop boundaries to atomic fields.
    void publishActiveDecoderTimeline(const SharedDecoder& dec) {
        sampleRate = dec.sampleRate;
        activeTotalSamples.store(dec.numSamples);
        activeHasLoopFlag.store(dec.hasLoop);
        activeLoopStartSample.store(dec.hasLoop ? dec.loopStart : 0);
        activeLoopEndSample.store(dec.hasLoop ? dec.loopEnd : dec.numSamples);
    }

    // Clears all decoders, variants, playlists, and playback counters (caller must hold mtx).
    void resetUnlocked() {
        decoders.clear();
        variants.clear();
        sequence.clear();
        manifest = {};
        sampleRate = 48000;
        isOpen = false;
        playing.store(false);
        currentSample.store(0);
        activeTotalSamples.store(0);
        activeHasLoopFlag.store(false);
        activeLoopStartSample.store(0);
        activeLoopEndSample.store(0);
        loopsCompleted.store(0);
        activeVariantIdx.store(0);
        finished.store(false);
        currentStepIdx = 0;
        currentStepLoopsDone = 0;
        lastStepSample = 0;
        inCrossfade = false;
        outgoingVariantIdx = 0;
        crossfadeTotalFrames = 0;
        crossfadePosFrames = 0;
        globalLoopsDone = 0;
        lastGlobalSample = 0;
        pendingTransitionIdx.store(-1);
        queuedAtLoopEndIdx.store(-1);
        playlist.clear();
        playlistEnabled.store(false);
        playlistStepIdx.store(0);
        playlistStepLoopsDone.store(0);
        playlistLastSample = 0;
        playlistOutgoingMask = 0xFFFFFFFFu;
        playlistSameDecoderFade = false;
    }

    // Opens all manifest variants using the provided STREAMFILE factory and prepares initial playback state.
    bool openWithFactory(const Manifest& m,
                         const std::vector<std::string>& paths,
                         const std::function<STREAMFILE*(const std::string&)>& sfFactory) {
        std::lock_guard<std::mutex> lock(mtx);
        resetUnlocked();

        if (m.variants.empty()) return false;

        manifest = m;
        // Share decoders in Single/Layered mode; keep separate playheads in Sequential/Switchable mode.
        bool shareDecoders = (m.mode == PlayMode::Single || m.mode == PlayMode::Layered);
        std::unordered_map<std::string, size_t> decoderMap;

        // Open (or reuse) a decoder and create a VariantState for every manifest variant.
        for (size_t i = 0; i < m.variants.size(); ++i) {
            const Variant& v = m.variants[i];
            std::string srcPath = (i < paths.size() && !paths[i].empty()) ? paths[i] : v.file;
            std::string key = decoderKey(srcPath, v.subsong);

            size_t decIdx = 0;
            auto it = shareDecoders ? decoderMap.find(key) : decoderMap.end();
            if (it != decoderMap.end()) {
                decIdx = it->second;
            } else {
                STREAMFILE* sf = sfFactory(srcPath);
                if (!sf) {
                    resetUnlocked();
                    return false;
                }
                sf->stream_index = v.subsong;
                VGMSTREAM* vgm = init_vgmstream_from_STREAMFILE(sf);
                close_streamfile(sf);
                if (!vgm) {
                    resetUnlocked();
                    return false;
                }

                // Honor explicit manifest loop overrides (e.g., Wwise HIRC cues or user-edited loop points)
                bool manifestEnablesOrChangesLoop =
                    v.hasLoop && (vgm->loop_flag == 0 ||
                                  v.loopStart != vgm->loop_start_sample ||
                                  v.loopEnd != vgm->loop_end_sample);
                bool manifestDisablesLoop = (!v.hasLoop && vgm->loop_flag != 0 && v.numSamples > 0);
                if (manifestEnablesOrChangesLoop || manifestDisablesLoop) {
                    applyLoopPointsToVgm(vgm, v.hasLoop, v.loopStart, v.loopEnd, false);
                }

                auto dec = std::make_unique<SharedDecoder>();
                dec->vgm        = vgm;
                dec->channels   = vgm->channels;
                dec->sampleRate = vgm->sample_rate;
                dec->numSamples = vgm->num_samples;
                dec->hasLoop    = (vgm->loop_flag != 0);
                dec->loopStart  = vgm->loop_start_sample;
                dec->loopEnd    = vgm->loop_end_sample;

                if (decoders.empty()) {
                    publishActiveDecoderTimeline(*dec);
                }

                decIdx = decoders.size();
                if (shareDecoders) {
                    decoderMap[key] = decIdx;
                }
                decoders.push_back(std::move(dec));
            }

            auto vs = std::make_unique<VariantState>();
            vs->meta = v;
            vs->decoderIdx = decIdx;
            vs->totalChannels = decoders[decIdx]->channels;
            vs->channelMask.store(fullChannelMask(vs->totalChannels));

            // In Layered mode, start with all layers audible at 1.0 if they come from separate stereo pairs
            // or start with variant 0 at 1.0? Let's start with variant 0 at 1.0 (or all at 1.0? Actually starting
            // variant 0 at 1.0 lets user enable/crossfade additional layers cleanly, OR in Single mode 1.0).
            float initGain = (i == 0) ? 1.0f : 0.0f;
            vs->currentGain = initGain;
            vs->targetGain.store(initGain);
            variants.push_back(std::move(vs));
        }

        // Build runtime sequence for Sequential mode
        if (manifest.mode == PlayMode::Sequential) {
            if (!manifest.defaultSequence.empty()) {
                for (const auto& step : manifest.defaultSequence) {
                    int idx = findVariantIndexById(step.variantId);
                    if (idx >= 0) {
                        sequence.push_back(RuntimeStep{
                            static_cast<size_t>(idx),
                            step.loopCount,
                            step.crossfadeMs
                        });
                    }
                }
            }
            if (sequence.empty()) {
                for (size_t i = 0; i < variants.size(); ++i) {
                    sequence.push_back(RuntimeStep{i, 1, 0});
                }
            }
            size_t firstVar = sequence.front().variantIdx;
            activeVariantIdx.store(firstVar);
            publishActiveDecoderTimeline(*decoders[variants[firstVar]->decoderIdx]);
        } else if (manifest.mode == PlayMode::Switchable) {
            activeVariantIdx.store(0);
            publishActiveDecoderTimeline(*decoders[variants[0]->decoderIdx]);
        }

        isOpen = true;
        return true;
    }

    // Recomputes a variant's per-sample gain step when a new target volume was requested.
    void updateVariantGainRamp(VariantState& vs) {
        if (vs.gainDirty.exchange(false)) {
            float target = vs.targetGain.load();
            float fadeMs = vs.fadeMs.load();
            if (fadeMs <= 0.0f || sampleRate <= 0) {
                vs.currentGain = target;
                vs.activeStep = 0.0f;
            } else {
                float fadeSamples = (fadeMs * 0.001f) * static_cast<float>(sampleRate);
                vs.activeStep = (target - vs.currentGain) / std::max(1.0f, fadeSamples);
            }
        }
    }

    // Advances a variant's current volume along its active fade ramp by frames samples.
    void advanceVariantGain(VariantState& vs, size_t frames) {
        if (vs.activeStep == 0.0f) return;
        float target = vs.targetGain.load();
        float next = vs.currentGain + vs.activeStep * static_cast<float>(frames);
        if ((vs.activeStep > 0.0f && next >= target) ||
            (vs.activeStep < 0.0f && next <= target)) {
            vs.currentGain = target;
            vs.activeStep = 0.0f;
        } else {
            vs.currentGain = next;
        }
    }

    // Renders audio in Single or Layered mode, decoding all stems in lockstep and summing enabled channels.
    size_t renderLayeredOrSingle(float* outStereo, size_t frames) {
        bool inf = infiniteLoop.load();
        int maxLoops = targetLoopCount.load();
        bool shouldLoop = inf || (globalLoopsDone + 1 < maxLoops);

        size_t written = 0;
        while (written < frames) {
            size_t chunk = std::min(kChunkFrames, frames - written);
            float* dst = outStereo + written * 2;
            std::fill(dst, dst + chunk * 2, 0.0f);

            size_t decodedCount = chunk;
            for (auto& dec : decoders) {
                size_t got = dec->decodeChunk(chunk, shouldLoop);
                if (got < decodedCount) decodedCount = got;
            }

            if (decodedCount == 0) {
                finished.store(true);
                playing.store(false);
                break;
            }

            for (auto& vs : variants) {
                updateVariantGainRamp(*vs);
                auto& dec = *decoders[vs->decoderIdx];

                float gStart = vs->currentGain;
                float gStep = vs->activeStep;

                if (gStart > 0.0001f || gStep != 0.0f) {
                    accumulateMaskedStereo(dec.pcmBuf.data(),
                                           dec.channels,
                                           vs->channelMask.load(),
                                           decodedCount,
                                           gStart,
                                           gStep,
                                           dst);
                }
                advanceVariantGain(*vs, decodedCount);
            }

            if (!decoders.empty() && decoders[0]->vgm) {
                int64_t cur = decoders[0]->vgm->current_sample;
                if (decoders[0]->hasLoop && cur < lastGlobalSample) {
                    ++globalLoopsDone;
                    loopsCompleted.store(globalLoopsDone);
                    shouldLoop = inf || (globalLoopsDone + 1 < maxLoops);
                }
                lastGlobalSample = cur;
                currentSample.store(cur);

                bool hitEnd = (!decoders[0]->hasLoop && cur >= decoders[0]->numSamples) ||
                              (!inf && decoders[0]->hasLoop && globalLoopsDone >= maxLoops &&
                               cur >= decoders[0]->numSamples);
                if (hitEnd) {
                    finished.store(true);
                    playing.store(false);
                    written += decodedCount;
                    break;
                }
            }

            written += decodedCount;
            if (decodedCount < chunk) {
                finished.store(true);
                playing.store(false);
                break;
            }
        }
        return written;
    }

    // Switches active playback to nextVarIdx and optionally starts a crossfade from prevVarIdx.
    void triggerCrossfadeToVariant(size_t prevVarIdx, size_t nextVarIdx, float fadeMs) {
        auto& nextDec = *decoders[variants[nextVarIdx]->decoderIdx];
        if (nextDec.vgm) reset_vgmstream(nextDec.vgm);

        currentStepLoopsDone = 0;
        loopsCompleted.store(0);
        lastStepSample = 0;
        activeVariantIdx.store(nextVarIdx);
        publishActiveDecoderTimeline(nextDec);

        if (fadeMs > 0.0f && sampleRate > 0 && prevVarIdx != nextVarIdx) {
            outgoingVariantIdx = prevVarIdx;
            inCrossfade = true;
            crossfadeTotalFrames = static_cast<size_t>((fadeMs * 0.001f) * static_cast<float>(sampleRate));
            crossfadePosFrames = 0;
        } else {
            inCrossfade = false;
        }
    }

    // Mixes the active variant (and fades out the outgoing variant during a crossfade) into dst.
    void mixActiveAndCrossfade(VariantState& curVar,
                               SharedDecoder& curDec,
                               size_t got,
                               float* dst) {
        if (!inCrossfade) {
            accumulateMaskedStereo(curDec.pcmBuf.data(),
                                   curDec.channels,
                                   curVar.channelMask.load(),
                                   got,
                                   curVar.currentGain,
                                   0.0f,
                                   dst);
            return;
        }

        float denom = static_cast<float>(std::max<size_t>(1, crossfadeTotalFrames));
        float inStart = static_cast<float>(crossfadePosFrames) / denom;
        float stepRate = 1.0f / denom;

        accumulateMaskedStereo(curDec.pcmBuf.data(),
                               curDec.channels,
                               curVar.channelMask.load(),
                               got,
                               inStart * curVar.currentGain,
                               stepRate * curVar.currentGain,
                               dst);

        auto& outVar = *variants[outgoingVariantIdx];
        auto& outDec = *decoders[outVar.decoderIdx];
        size_t outGot = outDec.decodeChunk(got, outDec.hasLoop);
        if (outGot > 0) {
            float outStart = 1.0f - inStart;
            accumulateMaskedStereo(outDec.pcmBuf.data(),
                                   outDec.channels,
                                   outVar.channelMask.load(),
                                   outGot,
                                   outStart * outVar.currentGain,
                                   -stepRate * outVar.currentGain,
                                   dst);
        }

        crossfadePosFrames += got;
        if (crossfadePosFrames >= crossfadeTotalFrames) {
            inCrossfade = false;
        }
    }

    // Enters a playlist step, aligning the incoming playhead, updating channel masks, and starting any fade.
    void enterPlaylistStep(size_t nextStepIdx, bool allowCrossfade, bool resetIfSameDecoder = false) {
        if (nextStepIdx >= playlist.size()) return;

        size_t prevStepIdx = playlistStepIdx.load();
        size_t prevVarIdx = playlist[prevStepIdx].variantIndex;
        uint32_t prevMask = playlist[prevStepIdx].channelMask;

        const auto& nextStep = playlist[nextStepIdx];
        size_t nextVarIdx = std::min(nextStep.variantIndex, variants.size() - 1);

        auto& prevDec = *decoders[variants[prevVarIdx]->decoderIdx];
        auto& nextDec = *decoders[variants[nextVarIdx]->decoderIdx];

        bool sameDecoder = (variants[prevVarIdx]->decoderIdx == variants[nextVarIdx]->decoderIdx);
        int64_t prevSample = prevDec.vgm ? prevDec.vgm->current_sample : 0;

        // Align the incoming decoder's position according to the step's entry rule.
        if (!sameDecoder || resetIfSameDecoder) {
            int64_t targetSample = 0;
            switch (nextStep.entryAlign) {
                case StepEntryAlign::Auto:
                case StepEntryAlign::StartZero:
                    targetSample = 0;
                    break;
                case StepEntryAlign::MatchPlayhead:
                    targetSample = (resetIfSameDecoder && sameDecoder) ? 0 : prevSample;
                    break;
                case StepEntryAlign::LoopStart:
                    targetSample = nextDec.hasLoop ? nextDec.loopStart : 0;
                    break;
            }
            targetSample = std::clamp<int64_t>(targetSample, 0, nextDec.numSamples);
            if (nextDec.vgm) {
                if (targetSample == 0) {
                    reset_vgmstream(nextDec.vgm);
                } else {
                    seek_vgmstream(nextDec.vgm, static_cast<int32_t>(targetSample));
                }
            }
            playlistLastSample = nextDec.vgm ? nextDec.vgm->current_sample : 0;
        } else {
            // Same decoder: Auto & MatchPlayhead continue seamlessly without seeking.
            if (nextStep.entryAlign == StepEntryAlign::LoopStart) {
                int64_t t = nextDec.hasLoop ? nextDec.loopStart : 0;
                if (nextDec.vgm) seek_vgmstream(nextDec.vgm, static_cast<int32_t>(t));
            } else if (nextStep.entryAlign == StepEntryAlign::StartZero) {
                if (nextDec.vgm) reset_vgmstream(nextDec.vgm);
            }
            playlistLastSample = nextDec.vgm ? nextDec.vgm->current_sample : 0;
        }

        playlistStepIdx.store(nextStepIdx);
        playlistStepLoopsDone.store(0);
        loopsCompleted.store(0);
        activeVariantIdx.store(nextVarIdx);
        publishActiveDecoderTimeline(nextDec);

        // Apply active step's channel mask to the active variant
        uint32_t nextMask = nextStep.channelMask & fullChannelMask(variants[nextVarIdx]->totalChannels);
        variants[nextVarIdx]->channelMask.store(nextMask);

        if (allowCrossfade && nextStep.crossfadeMs > 0.0f && sampleRate > 0 &&
            (!sameDecoder || prevMask != nextMask)) {
            outgoingVariantIdx = prevVarIdx;
            playlistOutgoingMask = prevMask & fullChannelMask(variants[prevVarIdx]->totalChannels);
            playlistSameDecoderFade = sameDecoder;
            inCrossfade = true;
            crossfadeTotalFrames = static_cast<size_t>((nextStep.crossfadeMs * 0.001f) * static_cast<float>(sampleRate));
            crossfadePosFrames = 0;
        } else {
            inCrossfade = false;
            playlistSameDecoderFade = false;
        }
        (void)prevDec;
    }

    // Renders audio using the live playlist, handling custom switch points, loop counts, and step crossfades.
    size_t renderPlaylist(float* outStereo, size_t frames) {
        if (playlist.empty() || variants.empty()) return 0;

        size_t written = 0;
        while (written < frames) {
            size_t stepIdx = playlistStepIdx.load();
            if (stepIdx >= playlist.size()) {
                finished.store(true);
                playing.store(false);
                break;
            }

            const auto& step = playlist[stepIdx];
            size_t curVarIdx = std::min(step.variantIndex, variants.size() - 1);
            auto& curVar = *variants[curVarIdx];
            auto& curDec = *decoders[curVar.decoderIdx];

            size_t chunk = std::min(kChunkFrames, frames - written);
            float* dst = outStereo + written * 2;
            std::fill(dst, dst + chunk * 2, 0.0f);

            int targetLoops = std::max(1, step.loopCount);
            int doneLoops = playlistStepLoopsDone.load();
            bool shouldLoop = curDec.hasLoop &&
                              ((doneLoops + 1 < targetLoops) ||
                               (playlist.size() == 1 && loopPlaylist.load()) ||
                               (stepIdx + 1 < playlist.size()) ||
                               loopPlaylist.load());

            size_t got = curDec.decodeChunk(chunk, shouldLoop);
            if (got == 0) {
                if (stepIdx + 1 < playlist.size()) {
                    enterPlaylistStep(stepIdx + 1, true);
                    continue;
                } else if (loopPlaylist.load()) {
                    enterPlaylistStep(0, true, true);
                    continue;
                }
                finished.store(true);
                playing.store(false);
                break;
            }

            int64_t prevPos = playlistLastSample;
            int64_t curPos = curDec.vgm ? curDec.vgm->current_sample : 0;
            bool wrapped = (curDec.hasLoop && curPos < prevPos);

            // LoopCycleEnd: loopEnd - loopStart (equals loopEnd when loopStart == 0).
            // HalfLoopCycleEnd: loopEnd - loopStart / 2 (equals loopEnd when loopStart == 0).
            int stepRate = (curDec.sampleRate > 0) ? curDec.sampleRate : sampleRate;
            int64_t offsetSamples = (stepRate > 0)
                                        ? static_cast<int64_t>((static_cast<double>(step.switchOffsetMs) * 0.001) *
                                                               static_cast<double>(stepRate))
                                        : 0;
            int64_t cycleTarget = -1;
            if (curDec.hasLoop && curDec.loopEnd > curDec.loopStart) {
                if (step.switchPoint == StepSwitchPoint::LoopCycleEnd && curDec.loopStart > 0) {
                    cycleTarget = curDec.loopEnd - curDec.loopStart + offsetSamples;
                } else if (step.switchPoint == StepSwitchPoint::HalfLoopCycleEnd) {
                    cycleTarget = curDec.loopEnd - (curDec.loopStart / 2) + offsetSamples;
                } else if (step.switchPoint == StepSwitchPoint::FileLoopEnd && offsetSamples < 0) {
                    cycleTarget = curDec.loopEnd + offsetSamples;
                }
            }
            if (cycleTarget >= curDec.loopEnd) {
                cycleTarget = -1; // At or past file loopEnd: use normal loop-wrap detection
            } else if (cycleTarget != -1 && cycleTarget < 1) {
                cycleTarget = 1;
            }
            bool useCyclePoint = (cycleTarget > 0);
            bool crossedCycle = useCyclePoint && (prevPos < cycleTarget && curPos >= cycleTarget);

            if (useCyclePoint) {
                if (crossedCycle) {
                    ++doneLoops;
                    playlistStepLoopsDone.store(doneLoops);
                    loopsCompleted.store(doneLoops);
                }
            } else if (wrapped) {
                ++doneLoops;
                playlistStepLoopsDone.store(doneLoops);
                loopsCompleted.store(doneLoops);
            }
            playlistLastSample = curPos;
            currentSample.store(curPos);

            uint32_t curMask = step.channelMask & fullChannelMask(curVar.totalChannels);
            if (!inCrossfade) {
                accumulateMaskedStereo(curDec.pcmBuf.data(),
                                       curDec.channels,
                                       curMask,
                                       got,
                                       1.0f,
                                       0.0f,
                                       dst);
            } else {
                float denom = static_cast<float>(std::max<size_t>(1, crossfadeTotalFrames));
                float inStart = static_cast<float>(crossfadePosFrames) / denom;
                float fadeStep = 1.0f / denom;

                accumulateMaskedStereo(curDec.pcmBuf.data(),
                                       curDec.channels,
                                       curMask,
                                       got,
                                       inStart,
                                       fadeStep,
                                       dst);

                if (playlistSameDecoderFade) {
                    accumulateMaskedStereo(curDec.pcmBuf.data(),
                                           curDec.channels,
                                           playlistOutgoingMask,
                                           got,
                                           1.0f - inStart,
                                           -fadeStep,
                                           dst);
                } else {
                    auto& outVar = *variants[outgoingVariantIdx];
                    auto& outDec = *decoders[outVar.decoderIdx];
                    size_t outGot = outDec.decodeChunk(got, outDec.hasLoop);
                    if (outGot > 0) {
                        accumulateMaskedStereo(outDec.pcmBuf.data(),
                                               outDec.channels,
                                               playlistOutgoingMask,
                                               outGot,
                                               1.0f - inStart,
                                               -fadeStep,
                                               dst);
                    }
                }

                crossfadePosFrames += got;
                if (crossfadePosFrames >= crossfadeTotalFrames) {
                    inCrossfade = false;
                    playlistSameDecoderFade = false;
                }
            }

            bool hitNonLoopEnd = (!curDec.hasLoop && curPos >= curDec.numSamples);
            bool hitStepLoops = useCyclePoint
                                    ? (crossedCycle && doneLoops >= targetLoops)
                                    : (curDec.hasLoop && wrapped && doneLoops >= targetLoops);

            if (hitNonLoopEnd || hitStepLoops) {
                if (stepIdx + 1 < playlist.size()) {
                    enterPlaylistStep(stepIdx + 1, true);
                } else if (loopPlaylist.load()) {
                    enterPlaylistStep(0, true, variants[playlist[0].variantIndex]->decoderIdx == curVar.decoderIdx && !curDec.hasLoop);
                } else {
                    finished.store(true);
                    playing.store(false);
                    written += got;
                    break;
                }
            }

            written += got;
        }
        return written;
    }

    // Renders audio in Switchable mode, handling immediate and loop-end-queued variant switches.
    size_t renderSwitchable(float* outStereo, size_t frames) {
        if (variants.empty()) return 0;

        int64_t reqIdx = pendingTransitionIdx.exchange(-1);
        if (reqIdx >= 0 && static_cast<size_t>(reqIdx) < variants.size()) {
            queuedAtLoopEndIdx.store(-1);
            size_t prevIdx = activeVariantIdx.load();
            triggerCrossfadeToVariant(prevIdx, static_cast<size_t>(reqIdx), pendingTransitionFadeMs.load());
        }

        bool inf = infiniteLoop.load();
        int maxLoops = targetLoopCount.load();
        size_t written = 0;

        while (written < frames) {
            size_t chunk = std::min(kChunkFrames, frames - written);
            float* dst = outStereo + written * 2;
            std::fill(dst, dst + chunk * 2, 0.0f);

            size_t curIdx = activeVariantIdx.load();
            auto& curVar = *variants[curIdx];
            auto& curDec = *decoders[curVar.decoderIdx];
            updateVariantGainRamp(curVar);

            bool shouldLoop = inf || (queuedAtLoopEndIdx.load() >= 0) ||
                              (currentStepLoopsDone + 1 < maxLoops);
            size_t got = curDec.decodeChunk(chunk, curDec.hasLoop && shouldLoop);
            if (got == 0) {
                int64_t qIdx = queuedAtLoopEndIdx.exchange(-1);
                if (qIdx >= 0 && static_cast<size_t>(qIdx) < variants.size()) {
                    triggerCrossfadeToVariant(curIdx, static_cast<size_t>(qIdx), queuedAtLoopEndFadeMs.load());
                    continue;
                }
                finished.store(true);
                playing.store(false);
                break;
            }

            int64_t curPos = curDec.vgm ? curDec.vgm->current_sample : 0;
            bool wrappedLoop = (curDec.hasLoop && curPos < lastStepSample);
            if (wrappedLoop) {
                ++currentStepLoopsDone;
                loopsCompleted.store(currentStepLoopsDone);
            }
            lastStepSample = curPos;
            currentSample.store(curPos);

            mixActiveAndCrossfade(curVar, curDec, got, dst);
            advanceVariantGain(curVar, got);

            // If user queued a switch at loop end and we just wrapped (or reached end of non-looping track)
            bool hitNonLoopEnd = (!curDec.hasLoop && curPos >= curDec.numSamples);
            if (wrappedLoop || hitNonLoopEnd) {
                int64_t qIdx = queuedAtLoopEndIdx.exchange(-1);
                if (qIdx >= 0 && static_cast<size_t>(qIdx) < variants.size()) {
                    triggerCrossfadeToVariant(curIdx, static_cast<size_t>(qIdx), queuedAtLoopEndFadeMs.load());
                    written += got;
                    continue;
                }
            }

            if (hitNonLoopEnd || (!inf && curDec.hasLoop && currentStepLoopsDone >= maxLoops &&
                                  curPos >= curDec.numSamples)) {
                finished.store(true);
                playing.store(false);
                written += got;
                break;
            }

            written += got;
        }
        return written;
    }

    // Renders audio in Sequential mode, advancing through sequence steps as each completes its loops.
    size_t renderSequential(float* outStereo, size_t frames) {
        if (sequence.empty()) return 0;

        int64_t reqIdx = pendingTransitionIdx.exchange(-1);
        if (reqIdx >= 0 && static_cast<size_t>(reqIdx) < variants.size()) {
            queuedAtLoopEndIdx.store(-1);
            startSequentialTransition(static_cast<size_t>(reqIdx), pendingTransitionFadeMs.load());
        }

        bool inf = infiniteLoop.load();
        size_t written = 0;

        while (written < frames) {
            size_t chunk = std::min(kChunkFrames, frames - written);
            float* dst = outStereo + written * 2;
            std::fill(dst, dst + chunk * 2, 0.0f);

            const auto& curStep = sequence[currentStepIdx];
            auto& curVar = *variants[curStep.variantIdx];
            auto& curDec = *decoders[curVar.decoderIdx];
            updateVariantGainRamp(curVar);

            bool stepShouldLoop = inf || (curStep.loopCount <= 0) ||
                                  (currentStepLoopsDone + 1 < curStep.loopCount);
            size_t got = curDec.decodeChunk(chunk, curDec.hasLoop && stepShouldLoop);

            if (got == 0) {
                if (!advanceSequenceStep()) {
                    finished.store(true);
                    playing.store(false);
                    break;
                }
                continue;
            }

            int64_t curPos = curDec.vgm ? curDec.vgm->current_sample : 0;
            bool wrapped = (curDec.hasLoop && curPos < lastStepSample);
            if (wrapped) {
                ++currentStepLoopsDone;
                loopsCompleted.store(currentStepLoopsDone);
            }
            lastStepSample = curPos;
            currentSample.store(curPos);

            mixActiveAndCrossfade(curVar, curDec, got, dst);
            advanceVariantGain(curVar, got);

            if (wrapped) {
                int64_t qIdx = queuedAtLoopEndIdx.exchange(-1);
                if (qIdx >= 0 && static_cast<size_t>(qIdx) < variants.size()) {
                    startSequentialTransition(static_cast<size_t>(qIdx), queuedAtLoopEndFadeMs.load());
                    written += got;
                    continue;
                }
            }

            bool hitEnd = (!curDec.hasLoop && curPos >= curDec.numSamples);
            bool hitLoops = (!inf && curStep.loopCount > 0 && currentStepLoopsDone >= curStep.loopCount);
            if (hitEnd || hitLoops) {
                if (!advanceSequenceStep()) {
                    finished.store(true);
                    playing.store(false);
                    written += got;
                    break;
                }
            }

            written += got;
        }

        return written;
    }

    // Jumps Sequential mode to targetVariantIdx (appending a step if missing) and crossfades smoothly.
    void startSequentialTransition(size_t targetVariantIdx, float fadeMs) {
        size_t curVarIdx = sequence[currentStepIdx].variantIdx;
        if (targetVariantIdx == curVarIdx) return;

        bool found = false;
        for (size_t i = 0; i < sequence.size(); ++i) {
            if (sequence[i].variantIdx == targetVariantIdx) {
                currentStepIdx = i;
                found = true;
                break;
            }
        }
        if (!found) {
            sequence.push_back(RuntimeStep{targetVariantIdx, 1, static_cast<int>(fadeMs)});
            currentStepIdx = sequence.size() - 1;
        }

        triggerCrossfadeToVariant(curVarIdx, targetVariantIdx, fadeMs);
    }

    // Advances to the next step in Sequential mode, returning false at the end of the sequence.
    bool advanceSequenceStep() {
        if (currentStepIdx + 1 >= sequence.size()) {
            return false;
        }
        size_t prevVarIdx = sequence[currentStepIdx].variantIdx;
        ++currentStepIdx;
        const auto& nextStep = sequence[currentStepIdx];
        triggerCrossfadeToVariant(prevVarIdx, nextStep.variantIdx, static_cast<float>(nextStep.crossfadeMs));
        return true;
    }
};

// Constructs an empty CompositeTrackMixer.
CompositeTrackMixer::CompositeTrackMixer() : impl_(std::make_unique<Impl>()) {}
// Closes any open decoders and frees mixer state.
CompositeTrackMixer::~CompositeTrackMixer() { close(); }

// Opens a .vgmb bundle using direct file-range reads for uncompressed entries and RAM fallback for others.
bool CompositeTrackMixer::open(const BundleReader& bundle) {
    if (!bundle.isOpen()) return false;
    const auto bundlePath = bundle.path();

    auto factory = [&bundle, &bundlePath](const std::string& entryPath) -> STREAMFILE* {
        auto loc = bundle.getEntryLocation(entryPath);
        if (!loc) return nullptr;
        if (loc->isStored) {
            return CreateRangeStreamFile(bundlePath, loc->dataOffset, loc->size, entryPath, true);
        }
        auto buf = std::make_shared<std::vector<uint8_t>>();
        if (!bundle.readEntryToBuffer(entryPath, *buf)) return nullptr;
        return CreateMemoryStreamFile(std::move(buf), entryPath);
    };

    return impl_->openWithFactory(bundle.manifest(), {}, factory);
}

// Opens a manifest directly from a mounted archive without extracting files to disk.
bool CompositeTrackMixer::open(IArchivePlugin& archive,
                               const Manifest& manifest,
                               const std::vector<std::string>& sourceVirtualPaths) {
    auto factory = [&archive](const std::string& vPath) -> STREAMFILE* {
        return CreateArchiveStreamFile(archive, vPath, true);
    };

    return impl_->openWithFactory(manifest, sourceVirtualPaths, factory);
}

// Closes all open audio decoders and resets playback state.
void CompositeTrackMixer::close() {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    impl_->resetUnlocked();
}

// Returns true if audio streams are loaded and ready to render.
bool CompositeTrackMixer::isOpen() const {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    return impl_->isOpen;
}

// Fills outStereo with frames interleaved stereo samples, applies master gain, and pads with silence if needed.
size_t CompositeTrackMixer::renderFrames(float* outStereo, size_t frames) {
    if (!outStereo || frames == 0) return 0;

    std::lock_guard<std::mutex> lock(impl_->mtx);
    if (!impl_->isOpen || !impl_->playing.load() || impl_->finished.load()) {
        std::fill(outStereo, outStereo + frames * 2, 0.0f);
        return 0;
    }

    size_t written = 0;
    if (impl_->playlistEnabled.load() && !impl_->playlist.empty()) {
        written = impl_->renderPlaylist(outStereo, frames);
    } else {
        switch (impl_->manifest.mode) {
            case PlayMode::Sequential:
                written = impl_->renderSequential(outStereo, frames);
                break;
            case PlayMode::Switchable:
                written = impl_->renderSwitchable(outStereo, frames);
                break;
            case PlayMode::Single:
            case PlayMode::Layered:
                written = impl_->renderLayeredOrSingle(outStereo, frames);
                break;
        }
    }

    float master = impl_->masterGain.load();
    for (size_t i = 0; i < written * 2; ++i) {
        outStereo[i] = std::clamp(outStereo[i] * master, -1.0f, 1.0f);
    }
    if (written < frames) {
        std::fill(outStereo + written * 2, outStereo + frames * 2, 0.0f);
    }
    return written;
}

// Starts or pauses playback (rewinding to 0 if resuming from the end).
void CompositeTrackMixer::setPlaying(bool playing) {
    if (playing && impl_->finished.load()) {
        seekSample(0);
    }
    impl_->playing.store(playing);
}

// Returns true if playback is currently active.
bool CompositeTrackMixer::isPlaying() const {
    return impl_->playing.load();
}

// Enables or disables infinite looping.
void CompositeTrackMixer::setInfiniteLoop(bool infinite) {
    impl_->infiniteLoop.store(infinite);
}

// Returns true if infinite looping is enabled.
bool CompositeTrackMixer::isInfiniteLoop() const {
    return impl_->infiniteLoop.load();
}

// Sets the loop count used when infinite looping is turned off.
void CompositeTrackMixer::setTargetLoopCount(int loops) {
    impl_->targetLoopCount.store(std::max(1, loops));
}

// Returns the configured finite loop count.
int CompositeTrackMixer::targetLoopCount() const {
    return impl_->targetLoopCount.load();
}

// Sets the master output volume multiplier (clamped to 0.0..2.0).
void CompositeTrackMixer::setMasterGain(float gain) {
    impl_->masterGain.store(std::clamp(gain, 0.0f, 2.0f));
}

// Returns the master output volume multiplier.
float CompositeTrackMixer::masterGain() const {
    return impl_->masterGain.load();
}

// Seeks the active decoder (or all synced decoders) to the requested sample position.
void CompositeTrackMixer::seekSample(int64_t sample) {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    if (!impl_->isOpen) return;

    int64_t clamped = std::max<int64_t>(0, sample);
    bool singleActiveDecoder =
        (impl_->manifest.mode == PlayMode::Sequential && !impl_->sequence.empty()) ||
        (impl_->manifest.mode == PlayMode::Switchable && !impl_->variants.empty());
    if (singleActiveDecoder) {
        size_t vIdx = (impl_->manifest.mode == PlayMode::Sequential)
                          ? impl_->sequence[impl_->currentStepIdx].variantIdx
                          : impl_->activeVariantIdx.load();
        auto& dec = *impl_->decoders[impl_->variants[vIdx]->decoderIdx];
        if (dec.vgm) {
            seek_vgmstream(dec.vgm, static_cast<int32_t>(std::min<int64_t>(clamped, dec.numSamples)));
            impl_->lastStepSample = dec.vgm->current_sample;
            impl_->currentSample.store(dec.vgm->current_sample);
        }
        impl_->inCrossfade = false;
    } else {
        for (auto& dec : impl_->decoders) {
            if (dec->vgm) {
                seek_vgmstream(dec->vgm, static_cast<int32_t>(std::min<int64_t>(clamped, dec->numSamples)));
            }
        }
        impl_->lastGlobalSample = impl_->decoders.empty() ? 0 : impl_->decoders[0]->vgm->current_sample;
        impl_->currentSample.store(impl_->lastGlobalSample);
    }
    impl_->finished.store(false);
}

// Schedules a smooth volume ramp for the variant at index.
void CompositeTrackMixer::setVariantGain(size_t index, float targetGain, float fadeMs) {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    impl_->setVariantGainUnlocked(index, targetGain, fadeMs);
}

// Schedules a smooth volume ramp for the variant matching variantId.
void CompositeTrackMixer::setVariantGain(const std::string& variantId, float targetGain, float fadeMs) {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    int idx = impl_->findVariantIndexById(variantId);
    if (idx >= 0) {
        impl_->setVariantGainUnlocked(static_cast<size_t>(idx), targetGain, fadeMs);
    }
}

// Returns the variant's current volume level.
float CompositeTrackMixer::getVariantGain(size_t index) const {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    if (index >= impl_->variants.size()) return 0.0f;
    return impl_->variants[index]->currentGain;
}

// Returns the volume level the variant is ramping toward.
float CompositeTrackMixer::getVariantTargetGain(size_t index) const {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    if (index >= impl_->variants.size()) return 0.0f;
    return impl_->variants[index]->targetGain.load();
}

// Returns the total number of raw audio channels in the given variant.
int CompositeTrackMixer::variantTotalChannels(size_t variantIndex) const {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    if (variantIndex >= impl_->variants.size()) return 0;
    return impl_->variants[variantIndex]->totalChannels;
}

// Returns the enabled-channel bitmask for the given variant.
uint32_t CompositeTrackMixer::variantChannelMask(size_t variantIndex) const {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    if (variantIndex >= impl_->variants.size()) return 0u;
    return impl_->variants[variantIndex]->channelMask.load();
}

// Replaces the enabled-channel bitmask for the given variant.
void CompositeTrackMixer::setVariantChannelMask(size_t variantIndex, uint32_t mask) {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    if (variantIndex >= impl_->variants.size()) return;
    auto& vs = *impl_->variants[variantIndex];
    vs.channelMask.store(mask & fullChannelMask(vs.totalChannels));
}

// Enables or disables a single channel inside the given variant.
void CompositeTrackMixer::setVariantChannelEnabled(size_t variantIndex, int channel, bool enabled) {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    if (variantIndex >= impl_->variants.size() || channel < 0 || channel >= 32) return;
    auto& vs = *impl_->variants[variantIndex];
    if (channel >= vs.totalChannels) return;
    uint32_t cur = vs.channelMask.load();
    if (enabled) {
        cur |= (1u << channel);
    } else {
        cur &= ~(1u << channel);
    }
    vs.channelMask.store(cur);
}

// Returns true if the given channel inside the variant is currently enabled.
bool CompositeTrackMixer::isVariantChannelEnabled(size_t variantIndex, int channel) const {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    if (variantIndex >= impl_->variants.size() || channel < 0 || channel >= 32) return false;
    return (impl_->variants[variantIndex]->channelMask.load() & (1u << channel)) != 0u;
}

// Updates a variant's loop points live while preserving the current playback position.
void CompositeTrackMixer::setVariantLoopPoints(size_t variantIdx,
                                               bool hasLoop,
                                               int64_t loopStart,
                                               int64_t loopEnd) {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    if (variantIdx >= impl_->variants.size()) return;

    size_t decIdx = impl_->variants[variantIdx]->decoderIdx;
    auto& dec = *impl_->decoders[decIdx];
    if (!dec.vgm) return;

    applyLoopPointsToVgm(dec.vgm, hasLoop, loopStart, loopEnd, true);
    dec.hasLoop   = (dec.vgm->loop_flag != 0);
    dec.loopStart = dec.vgm->loop_start_sample;
    dec.loopEnd   = dec.vgm->loop_end_sample;

    for (size_t i = 0; i < impl_->variants.size(); ++i) {
        if (impl_->variants[i]->decoderIdx == decIdx) {
            impl_->variants[i]->meta.hasLoop   = dec.hasLoop;
            impl_->variants[i]->meta.loopStart = dec.loopStart;
            impl_->variants[i]->meta.loopEnd   = dec.loopEnd;
            if (i < impl_->manifest.variants.size()) {
                impl_->manifest.variants[i].hasLoop   = dec.hasLoop;
                impl_->manifest.variants[i].loopStart = dec.loopStart;
                impl_->manifest.variants[i].loopEnd   = dec.loopEnd;
            }
        }
    }

    size_t activeIdx = impl_->activeVariantIdx.load();
    if (activeIdx < impl_->variants.size() && impl_->variants[activeIdx]->decoderIdx == decIdx) {
        impl_->publishActiveDecoderTimeline(dec);
    }
}

// Crossfades playback to the variant at index (or ramps layers in Layered/Single mode).
void CompositeTrackMixer::transitionToVariant(size_t index, float crossfadeMs) {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    if (index >= impl_->variants.size()) return;

    if (impl_->manifest.mode == PlayMode::Sequential ||
        impl_->manifest.mode == PlayMode::Switchable) {
        impl_->pendingTransitionFadeMs.store(std::max(0.0f, crossfadeMs));
        impl_->pendingTransitionIdx.store(static_cast<int64_t>(index));
        return;
    }

    for (size_t i = 0; i < impl_->variants.size(); ++i) {
        auto& vs = *impl_->variants[i];
        vs.targetGain.store(i == index ? 1.0f : 0.0f);
        vs.fadeMs.store(std::max(0.0f, crossfadeMs));
        vs.gainDirty.store(true);
    }
    impl_->activeVariantIdx.store(index);
}

// Crossfades playback to the variant matching variantId.
void CompositeTrackMixer::transitionToVariant(const std::string& variantId, float crossfadeMs) {
    int idx = -1;
    {
        std::lock_guard<std::mutex> lock(impl_->mtx);
        idx = impl_->findVariantIndexById(variantId);
    }
    if (idx >= 0) {
        transitionToVariant(static_cast<size_t>(idx), crossfadeMs);
    }
}

// Queues a variant switch to trigger automatically at the next loop end.
void CompositeTrackMixer::queueVariantAtLoopEnd(size_t index, float crossfadeMs) {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    if (index >= impl_->variants.size()) {
        impl_->queuedAtLoopEndIdx.store(-1);
        return;
    }
    impl_->queuedAtLoopEndFadeMs.store(std::max(0.0f, crossfadeMs));
    impl_->queuedAtLoopEndIdx.store(static_cast<int64_t>(index));
}

// Returns the index of the queued variant, or -1 if none is waiting.
int CompositeTrackMixer::queuedVariantIndex() const {
    return static_cast<int>(impl_->queuedAtLoopEndIdx.load());
}

// Loads and activates a live playback playlist starting at step 0.
void CompositeTrackMixer::setPlaylist(const std::vector<MixerPlaylistStep>& steps, bool loopPlaylist) {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    impl_->playlist.clear();
    for (const auto& s : steps) {
        if (s.variantIndex < impl_->variants.size()) {
            impl_->playlist.push_back(s);
        }
    }
    impl_->loopPlaylist.store(loopPlaylist);
    if (impl_->playlist.empty()) {
        impl_->playlistEnabled.store(false);
        return;
    }
    impl_->playlistEnabled.store(true);
    impl_->finished.store(false);
    impl_->enterPlaylistStep(0, false, true);
}

// Disables and clears the active playback playlist.
void CompositeTrackMixer::clearPlaylist() {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    impl_->playlist.clear();
    impl_->playlistEnabled.store(false);
    impl_->inCrossfade = false;
    impl_->playlistSameDecoderFade = false;
}

// Returns true if a live playlist is currently enabled.
bool CompositeTrackMixer::hasPlaylist() const {
    return impl_->playlistEnabled.load();
}

// Returns the number of steps in the live playlist.
size_t CompositeTrackMixer::playlistSize() const {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    return impl_->playlist.size();
}

// Returns the index of the currently playing playlist step.
size_t CompositeTrackMixer::activePlaylistStepIndex() const {
    return impl_->playlistStepIdx.load();
}

// Returns how many loops have finished on the current playlist step.
int CompositeTrackMixer::activePlaylistStepLoopsDone() const {
    return impl_->playlistStepLoopsDone.load();
}

// Enables or disables looping back to step 0 when the playlist ends.
void CompositeTrackMixer::setLoopPlaylist(bool loop) {
    impl_->loopPlaylist.store(loop);
}

// Returns true if the playlist loops after its last step.
bool CompositeTrackMixer::isLoopPlaylist() const {
    return impl_->loopPlaylist.load();
}

// Immediately jumps playback to the given step index inside the active playlist.
void CompositeTrackMixer::jumpToPlaylistStep(size_t stepIndex) {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    if (!impl_->playlistEnabled.load() || stepIndex >= impl_->playlist.size()) return;
    impl_->finished.store(false);
    impl_->enterPlaylistStep(stepIndex, true, false);
}

// Returns the manifest currently loaded in the mixer.
const Manifest& CompositeTrackMixer::manifest() const {
    return impl_->manifest;
}

// Returns the sample rate of the active decoder in Hz.
int CompositeTrackMixer::sampleRate() const {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    return impl_->sampleRate;
}

// Returns the active variant's current playback position in samples.
int64_t CompositeTrackMixer::currentSample() const {
    return impl_->currentSample.load();
}

// Returns the active variant's total duration in samples.
int64_t CompositeTrackMixer::totalSamples() const {
    return impl_->activeTotalSamples.load();
}

// Returns true if the active variant has loop points enabled.
bool CompositeTrackMixer::activeHasLoop() const {
    return impl_->activeHasLoopFlag.load();
}

// Returns the active variant's loop start sample.
int64_t CompositeTrackMixer::activeLoopStart() const {
    return impl_->activeLoopStartSample.load();
}

// Returns the active variant's loop end sample.
int64_t CompositeTrackMixer::activeLoopEnd() const {
    return impl_->activeLoopEndSample.load();
}

// Returns the number of completed loops for the active track or step.
int CompositeTrackMixer::completedLoops() const {
    return impl_->loopsCompleted.load();
}

// Returns the index of the currently active variant.
size_t CompositeTrackMixer::activeVariantIndex() const {
    return impl_->activeVariantIdx.load();
}

// Returns how many variants are loaded in the mixer.
size_t CompositeTrackMixer::variantCount() const {
    std::lock_guard<std::mutex> lock(impl_->mtx);
    return impl_->variants.size();
}

// Returns true if finite playback has ended.
bool CompositeTrackMixer::isFinished() const {
    return impl_->finished.load();
}

} // namespace vgmb
