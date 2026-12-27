#include "vgmb/Manifest.hpp"
#include <nlohmann/json.hpp>

namespace vgmb {
    // Maps PlayMode enum values to their JSON string names and back.
    NLOHMANN_JSON_SERIALIZE_ENUM(PlayMode, {
        {PlayMode::Single, "single"},
        {PlayMode::Layered, "layered"},
        {PlayMode::Sequential, "sequential"},
        {PlayMode::Switchable, "switchable"}
    });

    // Serializes a Variant into a JSON object.
    void to_json(nlohmann::json& j, const Variant& v) {
        j = nlohmann::json{
            {"id", v.id},
            {"file", v.file},
            {"subsong", v.subsong},
            {"totalChannels", v.totalChannels},
            {"channelNames", v.channelNames},
            {"numSamples", v.numSamples},
            {"hasLoop", v.hasLoop},
            {"loopStart", v.loopStart},
            {"loopEnd", v.loopEnd}
        };
    }

    // Populates a Variant from a JSON object, using defaults for missing fields.
    void from_json(const nlohmann::json& j, Variant& v) {
        v.id            = j.value("id", "");
        v.file          = j.value("file", "");
        v.subsong       = j.value("subsong", 0);
        v.totalChannels = j.value("totalChannels", 0);
        v.numSamples    = j.value("numSamples", int64_t{0});
        v.hasLoop       = j.value("hasLoop", false);
        v.loopStart     = j.value("loopStart", int64_t{0});
        v.loopEnd       = j.value("loopEnd", int64_t{0});

        v.channelNames.clear();
        if (j.contains("channelNames") && j["channelNames"].is_array()) {
            v.channelNames = j["channelNames"].get<std::vector<std::string>>();
        }
    }

    // Serializes a SequenceStep into a JSON object.
    void to_json(nlohmann::json& j, const SequenceStep& s) {
        j = nlohmann::json{
            {"variantId", s.variantId},
            {"loopCount", s.loopCount},
            {"crossfadeMs", s.crossfadeMs}
        };
    }

    // Populates a SequenceStep from a JSON object, using defaults for missing fields.
    void from_json(const nlohmann::json& j, SequenceStep& s) {
        s.variantId   = j.value("variantId", "");
        s.loopCount   = j.value("loopCount", 1);
        s.crossfadeMs = j.value("crossfadeMs", 0);
    }

    // Serializes a Manifest into a JSON object, omitting defaultSequence if empty.
    void to_json(nlohmann::json& j, const Manifest& m) {
        j = nlohmann::json{
            {"schemaVersion", m.schemaVersion},
            {"title", m.title},
            {"mode", m.mode},
            {"sampleRate", m.sampleRate},
            {"loopStart", m.loopStart},
            {"loopEnd", m.loopEnd},
            {"variants", m.variants}
        };
        if (!m.defaultSequence.empty()) {
            j["defaultSequence"] = m.defaultSequence;
        }
    }

    // Populates a Manifest from a JSON object, using defaults for missing fields.
    void from_json(const nlohmann::json& j, Manifest& m) {
        m.schemaVersion   = j.value("schemaVersion", 1);
        m.title           = j.value("title", "");
        m.mode            = j.value("mode", PlayMode::Single);
        m.sampleRate      = j.value("sampleRate", 0);
        m.loopStart       = j.value("loopStart", int64_t{0});
        m.loopEnd         = j.value("loopEnd", int64_t{0});
        if (j.contains("variants") && j["variants"].is_array()) {
            m.variants = j["variants"].get<std::vector<Variant>>();
        } else {
            m.variants.clear();
        }
        if (j.contains("defaultSequence") && j["defaultSequence"].is_array()) {
            m.defaultSequence = j["defaultSequence"].get<std::vector<SequenceStep>>();
        } else {
            m.defaultSequence.clear();
        }
    }

    // Converts a Manifest struct to a pretty-printed JSON string.
    std::string SerializeManifest(const Manifest& manifest) {
        nlohmann::json j = manifest;
        return j.dump(2);
    }

    // Parses a JSON string back into a Manifest struct.
    Manifest DeserializeManifest(const std::string& json) {
        return nlohmann::json::parse(json).get<Manifest>();
    }
} // namespace vgmb