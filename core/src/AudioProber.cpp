#include "vgmb/AudioProber.hpp"
#include "vgmb/IArchivePlugin.hpp"
#include "InternalUtils.hpp"
#include "VgmStreamFile.hpp"

#include <algorithm>

extern "C" {
#include <vgmstream.h>
const char** vgmstream_get_formats(size_t* size);
const char** vgmstream_get_common_formats(size_t* size);
}

namespace vgmb {

namespace {

// Copies sample rate, channel count, loop info, and subsong name out of an opened vgmstream handle.
AudioMetadata extractMetadata(VGMSTREAM* vgm) {
    AudioMetadata meta{};
    meta.sampleRate   = vgm->sample_rate;
    meta.channels     = vgm->channels;
    meta.numSamples   = vgm->num_samples;
    meta.hasLoop      = (vgm->loop_flag != 0);
    meta.loopStart    = vgm->loop_start_sample;
    meta.loopEnd      = vgm->loop_end_sample;
    meta.subsongCount = vgm->num_streams > 0 ? vgm->num_streams : 1;
    if (vgm->stream_name[0] != '\0') {
        meta.streamName = vgm->stream_name;
    }
    return meta;
}

// Opens a STREAMFILE with vgmstream for the requested subsong, extracts its metadata, and cleans up.
std::optional<AudioMetadata> probeFromStreamFile(STREAMFILE* sf, int subsong) {
    if (!sf) return std::nullopt;
    sf->stream_index = subsong;
    VGMSTREAM* vgm = init_vgmstream_from_STREAMFILE(sf);
    close_streamfile(sf);
    if (!vgm) return std::nullopt;

    AudioMetadata meta = extractMetadata(vgm);
    close_vgmstream(vgm);
    return meta;
}

} // namespace

// Probes audio metadata for a file located on disk.
std::optional<AudioMetadata> ProbeAudio(const std::filesystem::path& filePath,
                                        int subsong) {
    return probeFromStreamFile(open_stdio_streamfile(filePath.string().c_str()), subsong);
}

// Probes audio metadata directly from a mounted archive without extracting to disk.
std::optional<AudioMetadata> ProbeAudio(IArchivePlugin& archive,
                                        const std::string& virtualPath,
                                        int subsong) {
    return probeFromStreamFile(CreateArchiveStreamFile(archive, virtualPath, true), subsong);
}

// Builds and caches the lowercase set of all file extensions supported by libvgmstream.
const std::unordered_set<std::string>& GetSupportedAudioExtensions() {
    static const std::unordered_set<std::string> exts = []() {
        std::unordered_set<std::string> set;

        // Adds each non-empty extension from a vgmstream list with a leading dot.
        auto addList = [&](const char** list, size_t count) {
            if (!list) return;
            for (size_t i = 0; i < count; ++i) {
                if (!list[i] || list[i][0] == '\0') continue;
                set.insert(internal::toLower(std::string(".") + list[i]));
            }
        };

        size_t count = 0;
        const char** formats = vgmstream_get_formats(&count);
        addList(formats, count);

        count = 0;
        const char** commonFormats = vgmstream_get_common_formats(&count);
        addList(commonFormats, count);

        return set;
    }();

    return exts;
}

} // namespace vgmb