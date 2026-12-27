#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace vgmb {
    // Describes how a song's variants are meant to be played together.
    enum class PlayMode { Single, Layered, Sequential, Switchable };

    // Describes one audio variant (file, subsong, channels, and loop timing) inside a song manifest.
    struct Variant {
        std::string id;
        std::string file;
        int subsong = 0;

        // Total channels in the raw file and optional per-channel display names (indexed 0 .. totalChannels - 1).
        // Channel enable/disable selection is intentionally NOT baked into .vgmb so the player app controls it live.
        int totalChannels = 0;
        std::vector<std::string> channelNames;

        // Per-variant timing & loop metadata (essential for Sequential / Switchable modes).
        int64_t numSamples = 0;
        bool hasLoop = false;
        int64_t loopStart = 0;
        int64_t loopEnd = 0;
    };

    // Describes one step in a song's default playback sequence.
    struct SequenceStep {
        std::string variantId;
        int loopCount = 1;       // <= 0 means loop indefinitely until user advances/toggles
        int crossfadeMs = 0;     // 0 = instant cut at loop end
    };

    // Top-level metadata stored in manifest.json inside every .vgmb bundle.
    struct Manifest {
        int schemaVersion = 1;
        std::string title;
        PlayMode mode = PlayMode::Single;
        int sampleRate = 0;
        int64_t loopStart = 0;
        int64_t loopEnd = 0;
        std::vector<Variant> variants;
        std::vector<SequenceStep> defaultSequence;
    };

    // Converts a Manifest struct into a formatted JSON string.
    std::string SerializeManifest(const Manifest& manifest);

    // Parses a JSON string into a Manifest struct.
    Manifest DeserializeManifest(const std::string& json);

} // namespace vgmb