#include "vgmb/plugins/WwiseHircParser.hpp"
#include "vgmb/IArchivePlugin.hpp"
#include "../InternalUtils.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <unordered_set>

namespace vgmb {

namespace {

using internal::fnv1a64;
using internal::toLower;
constexpr auto readU16Raw = internal::readU16;
constexpr auto readU32Raw = internal::readU32;
constexpr auto readU64Raw = internal::readU64;

constexpr uint32_t kMarkerIdEntry = 43573010u;     // FNV-1 hash of "entry" cue
constexpr uint32_t kMarkerIdExit = 1539036744u;    // FNV-1 hash of "exit" cue
constexpr uint32_t kMarkerIdEntryOld = 0u;         // <= v62
constexpr uint32_t kMarkerIdExitOld = 1u;          // <= v62
constexpr uint32_t kMinSupportedBankVersion = 46u; // Wwise 2009.3
constexpr uint32_t kMaxSupportedBankVersion = 176u;// Wwise 2026.1.4
constexpr int kMaxTreeDepth = 64;

// Formats a number as a zero-padded 3-digit string (e.g. 7 -> "007").
std::string zeroPadded3(uint32_t n) {
    std::ostringstream oss;
    oss << std::setw(3) << std::setfill('0') << n;
    return oss.str();
}

// Builds a lowercase lookup key pairing a container filename with a byte offset.
std::string makeWaiKey(const std::string& containerFilename, uint64_t sliceOffset) {
    return toLower(containerFilename) + "@" + std::to_string(sliceOffset);
}

// Bounds-checked binary reader for Wwise soundbank buffers.
class BankReader {
public:
    // Creates a reader over a byte buffer with the specified byte order.
    BankReader(const uint8_t* data, size_t size, bool bigEndian)
        : data_(data), size_(size), bigEndian_(bigEndian) {}

    // Returns true if no out-of-bounds or format error has occurred.
    bool ok() const { return ok_; }
    // Returns the current read offset in bytes.
    size_t pos() const { return pos_; }
    // Returns the total buffer size in bytes.
    size_t size() const { return size_; }
    // Returns how many unread bytes remain in the buffer.
    size_t remaining() const { return pos_ <= size_ ? (size_ - pos_) : 0; }
    // Returns a pointer to the next unread byte.
    const uint8_t* currentPtr() const { return data_ + pos_; }
    // Marks the reader as failed so subsequent reads stop safely.
    void fail() { ok_ = false; }

    // Returns true if at least n unread bytes remain.
    bool canRead(size_t n) const {
        return ok_ && data_ != nullptr && n <= remaining();
    }

    // Advances the read position by n bytes, failing if out of bounds.
    void skip(size_t n) {
        if (!canRead(n)) {
            ok_ = false;
            return;
        }
        pos_ += n;
    }

    // Reads an unsigned 8-bit integer.
    uint8_t readU8() {
        if (!canRead(1)) { ok_ = false; return 0; }
        return data_[pos_++];
    }

    // Reads a signed 8-bit integer.
    int8_t readS8() {
        return static_cast<int8_t>(readU8());
    }

    // Reads an unsigned 16-bit integer using the bank's byte order.
    uint16_t readU16() {
        if (!canRead(2)) { ok_ = false; return 0; }
        uint16_t v = readU16Raw(data_ + pos_, bigEndian_);
        pos_ += 2;
        return v;
    }

    // Reads a signed 16-bit integer using the bank's byte order.
    int16_t readS16() {
        return static_cast<int16_t>(readU16());
    }

    // Reads an unsigned 32-bit integer using the bank's byte order.
    uint32_t readU32() {
        if (!canRead(4)) { ok_ = false; return 0; }
        uint32_t v = readU32Raw(data_ + pos_, bigEndian_);
        pos_ += 4;
        return v;
    }

    // Reads a signed 32-bit integer using the bank's byte order.
    int32_t readS32() {
        return static_cast<int32_t>(readU32());
    }

    // Reads an unsigned 64-bit integer using the bank's byte order.
    uint64_t readU64() {
        if (!canRead(8)) { ok_ = false; return 0; }
        uint64_t v = readU64Raw(data_ + pos_, bigEndian_);
        pos_ += 8;
        return v;
    }

    // Reads a 32-bit floating-point value using the bank's byte order.
    float readF32() {
        uint32_t raw = readU32();
        float f = 0.0f;
        std::memcpy(&f, &raw, sizeof(f));
        return f;
    }

    // Reads a 64-bit floating-point value using the bank's byte order.
    double readF64() {
        uint64_t raw = readU64();
        double d = 0.0;
        std::memcpy(&d, &raw, sizeof(d));
        return d;
    }

    // Reads an unsigned 16-bit integer ahead of the cursor without advancing.
    uint16_t peekU16(size_t relOffset = 0) const {
        if (!ok_ || !data_ || relOffset > remaining() || remaining() - relOffset < 2) {
            return 0;
        }
        return readU16Raw(data_ + pos_ + relOffset, bigEndian_);
    }

    // Reads a variable-length 7-bit-per-byte unsigned integer (Wwise TYPE_VAR).
    uint32_t readVar() {
        uint8_t cur = readU8();
        if (!ok_) return 0;
        uint32_t value = cur & 0x7Fu;
        int count = 0;
        while ((cur & 0x80u) != 0 && count < 10 && ok_) {
            cur = readU8();
            value = (value << 7) | (cur & 0x7Fu);
            ++count;
        }
        if (count >= 10) {
            ok_ = false;
            return 0;
        }
        return value;
    }

    // Reads a null-terminated UTF-8 string up to maxLen characters.
    std::string readNullTermString(size_t maxLen = 256) {
        std::string out;
        while (ok_) {
            uint8_t ch = readU8();
            if (!ok_) return {};
            if (ch == 0) break;
            if (out.size() >= maxLen) {
                ok_ = false;
                return {};
            }
            out.push_back(static_cast<char>(ch));
        }
        return out;
    }

    // Reads a 32-bit length-prefixed UTF-8 string.
    std::string readLenPrefixedString(size_t maxLen = 4096) {
        uint32_t len = readU32();
        if (!ok_ || len > maxLen || !canRead(len)) {
            ok_ = false;
            return {};
        }
        if (len == 0) return {};
        const char* p = reinterpret_cast<const char*>(data_ + pos_);
        size_t strLen = len;
        if (p[strLen - 1] == '\0') --strLen;
        std::string out(p, strLen);
        pos_ += len;
        return out;
    }

private:
    const uint8_t* data_ = nullptr;
    size_t size_ = 0;
    size_t pos_ = 0;
    bool bigEndian_ = false;
    bool ok_ = true;
};

// Soundbank format flags shared across HIRC object parsers.
struct BankContext {
    uint32_t version = 0;
    bool bigEndian = false;
    bool hasFeedback = false;
    bool isCustom = false;
};

// Raw entry read from a soundbank's DIDX index chunk.
struct DidXItem {
    uint32_t sourceId = 0;
    uint32_t relOffset = 0;
    uint32_t size = 0;
};

// Extracts the fmt chunk and start of the data chunk from a RIFF/RIFX WAVE stream for prefetch matching.
bool extractWemSignature(const uint8_t* buf,
                         size_t len,
                         std::vector<uint8_t>& outFmtBytes,
                         std::vector<uint8_t>& outDataHead) {
    outFmtBytes.clear();
    outDataHead.clear();
    if (!buf || len < 20) return false;

    bool bigEndian = false;
    if (std::memcmp(buf, "RIFF", 4) == 0 && std::memcmp(buf + 8, "WAVE", 4) == 0) {
        bigEndian = false;
    } else if (std::memcmp(buf, "RIFX", 4) == 0 && std::memcmp(buf + 8, "WAVE", 4) == 0) {
        bigEndian = true;
    } else {
        return false;
    }

    size_t pos = 12;
    while (pos + 8 <= len) {
        const uint8_t* tag = buf + pos;
        uint32_t chunkSize = readU32Raw(tag + 4, bigEndian);
        size_t payloadPos = pos + 8;

        if (std::memcmp(tag, "fmt ", 4) == 0) {
            if (chunkSize >= 16 && chunkSize <= 512 && chunkSize <= len - payloadPos) {
                outFmtBytes.assign(buf + payloadPos, buf + payloadPos + chunkSize);
            }
        } else if (std::memcmp(tag, "data", 4) == 0) {
            size_t avail = std::min<size_t>(chunkSize, len - payloadPos);
            size_t take = std::min<size_t>(64, avail);
            if (take > 0) {
                outDataHead.assign(buf + payloadPos, buf + payloadPos + take);
            }
            break;
        }

        size_t paddedSize = static_cast<size_t>(chunkSize) + (chunkSize & 1u);
        if (paddedSize > len - payloadPos) break;
        pos = payloadPos + paddedSize;
    }

    return !outFmtBytes.empty();
}

// ============================================================================
// Version-gated Wwise HIRC Music parsers ported from bnnm/wwiser wparser.py
// ============================================================================

// Parses an audio source descriptor (IDs and media sizing) inside a Wwise music track.
void parseAkBankSourceData(BankReader& r,
                           const BankContext& ctx,
                           uint32_t& outSourceId,
                           uint32_t& outFileId) {
    const uint32_t v = ctx.version;
    uint32_t pluginId = r.readU32();
    uint32_t pluginType = pluginId & 0x0Fu;

    uint32_t streamType = (v <= 89) ? r.readU32() : r.readU8();

    if (v <= 46) {
        // AkAudioFormat: u32 uSampleRate + u32 uFormatBits
        r.skip(8);
    }

    // AkMediaInformation
    outSourceId = r.readU32();
    outFileId = outSourceId;

    if (v <= 88) {
        outFileId = r.readU32();
        if (streamType != 1) {
            r.skip(8); // uFileOffset + uInMemoryMediaSize
        }
    } else if (v <= 89) {
        outFileId = r.readU32();
        if (streamType != 1) {
            r.skip(4); // uFileOffset
        }
        r.skip(4); // uInMemoryMediaSize
    } else if (v <= 112) {
        outFileId = r.readU32();
        if (streamType != 2) {
            r.skip(4); // uFileOffset
        }
        r.skip(4); // uInMemoryMediaSize
    } else if (v <= 150) {
        r.skip(4); // uInMemoryMediaSize
    } else {
        r.skip(8); // cacheID + uInMemoryMediaSize
    }

    r.skip(1); // uSourceBits

    bool hasParam = (v <= 126) ? (pluginType == 2u || pluginType == 5u) : (pluginType == 2u);
    if (hasParam && pluginId != 0 && pluginId != 0xFFFFFFFFu) {
        uint32_t uSize = r.readU32();
        r.skip(uSize);
    }
}

// Skips common node parameter blocks while extracting directParentId (layout varies by bank version).
void parseNodeBaseParams(BankReader& r,
                         const BankContext& ctx,
                         uint32_t& outDirectParentId) {
    const uint32_t v = ctx.version;

    // 1. CAkParameterNode::SetInitialFxParams (lines 344-409)
    r.skip(1); // bIsOverrideParentFX
    uint8_t uNumFx = r.readU8();
    if (uNumFx > 0) {
        r.skip(1); // bitsFXBypass / bBypassAll
        for (uint8_t i = 0; i < uNumFx && r.ok(); ++i) {
            r.skip(1); // uFXIndex
            uint32_t fxId = r.readU32();
            if (v <= 48) {
                r.skip(1); // bIsRendered
                if (fxId != 0 && fxId != 0xFFFFFFFFu) {
                    uint32_t ulPresetSize = r.readU32();
                    r.skip(ulPresetSize);
                }
            } else if (v <= 145) {
                r.skip(2); // bIsShareSet + bIsRendered
            } else {
                r.skip(1); // bitVector
            }

            if (v > 46 && v <= 48) {
                uint32_t ulNumBankData = r.readU32();
                r.skip(static_cast<size_t>(ulNumBankData) * 8);
            }
        }
    }

    // 2. CAkParameterNode::SetInitialMetadataParams (lines 982-995)
    if (v > 136) {
        r.skip(1); // bIsOverrideParentMetadata
        uint8_t uNumMetaFx = r.readU8();
        r.skip(static_cast<size_t>(uNumMetaFx) * 6); // uFXIndex(1) + fxID(4) + bIsShareSet(1)
    }

    // 3. bOverrideAttachmentParams (lines 708-713)
    if (v > 89 && v <= 145) {
        r.skip(1);
    }

    // 4. OverrideBusId / DirectParentID (lines 715-716)
    r.skip(4); // OverrideBusId
    outDirectParentId = r.readU32();

    // 5. Priority / Midi bitvector (lines 718-733)
    if (v <= 56) {
        r.skip(4);
    } else if (v <= 89) {
        r.skip(2);
    } else {
        r.skip(1);
    }

    // 6. CAkParameterNode::SetInitialParams (lines 412-456)
    if (v <= 56) {
        r.skip(48); // Volume, LFE, Pitch, LPF (each val/min/max f32)
    } else {
        uint8_t cProps1 = r.readU8();
        r.skip(static_cast<size_t>(cProps1) * 5); // u8 pID + 4B pValue
        uint8_t cProps2 = r.readU8();
        r.skip(static_cast<size_t>(cProps2) * 9); // u8 pID + 4B min + 4B max
    }
    if (v <= 52) {
        r.skip(4); // ulStateGroupID
    }

    // 7. CAkParameterNodeBase::SetPositioningParams (lines 791-971)
    {
        uint8_t uBitsPos = r.readU8();
        bool hasPos = (uBitsPos & 1u) != 0;
        bool has3D = false;

        if (hasPos) {
            if (v <= 56) {
                r.skip(12); // uCenterPct + fPAN_RL + fPAN_FR
            }
            if (v <= 72) {
                has3D = (r.readU8() != 0);
                if (!has3D) r.skip(1); // bIsPannerEnabled
            } else if (v <= 89) {
                uint8_t has2D = r.readU8();
                has3D = (r.readU8() != 0);
                if (has2D != 0) r.skip(1); // bPositioningEnablePanner
            } else if (v <= 122) {
                has3D = ((uBitsPos >> 3) & 1u) != 0;
            } else if (v <= 129) {
                has3D = ((uBitsPos >> 4) & 1u) != 0;
            } else {
                has3D = ((uBitsPos >> 1) & 1u) != 0;
            }
        }

        if (hasPos && has3D) {
            uint32_t eType = 0;
            uint8_t uBits3d = 0;
            if (v <= 89) {
                eType = r.readU32();
                r.skip(5); // uAttenuationID(4) + bIsSpatialized(1)
            } else {
                uBits3d = r.readU8();
                if (v <= 129) {
                    r.skip(4); // uAttenuationID(4)
                }
            }

            bool hasAuto = false;
            bool hasDyn = false;
            if (v <= 72) {
                hasAuto = (eType == 2u);
                hasDyn = (eType == 3u);
            } else if (v <= 89) {
                hasAuto = ((eType & 3u) != 1u);
                hasDyn = !hasAuto;
            } else if (v <= 122) {
                hasAuto = ((uBits3d & 3u) != 1u);
            } else if (v <= 126) {
                hasAuto = (((uBits3d >> 4) & 1u) != 1u);
            } else if (v <= 129) {
                hasAuto = (((uBits3d >> 6) & 1u) != 1u);
            } else {
                hasAuto = (((uBitsPos >> 5) & 3u) != 0u);
            }

            if (hasDyn) {
                r.skip(1); // bIsDynamic
            }

            if (hasAuto) {
                r.skip(v <= 89 ? 10 : 5); // ePathMode + [bIsLooping] + TransitionTime + [bFollowOrientation]
                uint32_t numVerts = r.readU32();
                if (!r.ok() || numVerts > 65536u) { r.fail(); return; }
                r.skip(static_cast<size_t>(numVerts) * 16); // X, Y, Z, Duration
                uint32_t numPL = r.readU32();
                if (!r.ok() || numPL > 65536u) { r.fail(); return; }
                r.skip(static_cast<size_t>(numPL) * 8); // AkPathListItemOffset
                r.skip(static_cast<size_t>(numPL) * (v <= 89 ? 8 : 12)); // Ak3DAutomationParams (count == numPL)
            }
        }
    }

    // 8. CAkParameterNodeBase::SetAuxParams (lines 464-491)
    if (v > 65) {
        bool hasAux = false;
        if (v <= 89) {
            r.skip(3); // bOverrideGameAuxSends, bUseGameAuxSends, bOverrideUserAuxSends
            hasAux = (r.readU8() != 0);
        } else {
            hasAux = ((r.readU8() >> 3) & 1u) != 0;
        }
        if (hasAux) {
            r.skip(16); // 4 x auxID
        }
        if (v > 134 && !(v <= 135 && ctx.isCustom)) {
            r.skip(4); // reflectionsAuxBus
        }
    }

    // 9. CAkParameterNode::SetAdvSettingsParams (lines 289-341)
    if (v <= 53) {
        r.skip(7);
    } else if (v <= 72) {
        r.skip(9);
    } else if (v <= 89) {
        r.skip(13);
    } else {
        r.skip(6);
    }

    // 10. StateChunk (lines 513-558, 753-777)
    if (v <= 52) {
        r.skip(1); // eStateSyncType
        uint16_t numStates = r.readU16();
        r.skip(static_cast<size_t>(numStates) * 9); // ulStateID(4) + bIsCustom(1) + ulStateInstanceID(4)
    } else if (v <= 122) {
        uint32_t numGroups = r.readU32();
        if (!r.ok() || numGroups > 65536u) { r.fail(); return; }
        for (uint32_t i = 0; i < numGroups && r.ok(); ++i) {
            r.skip(5); // ulStateGroupID(4) + eStateSyncType(1)
            uint16_t numStates = r.readU16();
            r.skip(static_cast<size_t>(numStates) * 8); // ulStateID(4) + ulStateInstanceID(4)
        }
    } else {
        uint32_t numStateProps = r.readVar();
        if (!r.ok() || numStateProps > 65536u) { r.fail(); return; }
        for (uint32_t i = 0; i < numStateProps && r.ok(); ++i) {
            (void)r.readVar(); // PropertyId
            r.skip(v <= 126 ? 1 : 2); // accumType + [inDb]
        }
        uint32_t numGroups = r.readVar();
        if (!r.ok() || numGroups > 65536u) { r.fail(); return; }
        for (uint32_t i = 0; i < numGroups && r.ok(); ++i) {
            r.skip(4); // ulStateGroupID
            if (v > 154) r.skip(4); // ulGroupUsageID
            r.skip(1); // eStateSyncType
            uint32_t numStates = r.readVar();
            if (!r.ok() || numStates > 65536u) { r.fail(); return; }
            for (uint32_t s = 0; s < numStates && r.ok(); ++s) {
                r.skip(4); // ulStateID
                if (v <= 145) {
                    r.skip(4); // ulStateInstanceID
                } else {
                    // AkPropBundle<float, unsigned short>
                    uint16_t cProps = r.readU16();
                    r.skip(static_cast<size_t>(cProps) * 6); // pID(u16) + pValue(f32)
                }
            }
        }
    }

    // 11. SetInitialRTPC<CAkParameterNodeBase> (lines 606-665)
    uint16_t numRtpc = r.readU16();
    for (uint16_t i = 0; i < numRtpc && r.ok(); ++i) {
        if (v <= 48) r.skip(5); // FXID(4) + _bIsRendered(1)
        r.skip(4); // RTPCID
        if (v > 89) r.skip(2); // rtpcType + rtpcAccum
        if (v <= 89) {
            r.skip(4); // ParamID (u32)
        } else if (v <= 113) {
            r.skip(1); // ParamID (u8)
        } else {
            (void)r.readVar(); // ParamID (varint)
        }
        r.skip(5); // rtpcCurveID(4) + eScaling(1)
        uint16_t numPoints = r.readU16();
        r.skip(static_cast<size_t>(numPoints) * 12); // From(4) + To(4) + Interp(4)
    }

    // 12. CAkParameterNodeBase::ReadFeedbackInfo (lines 567-603)
    if (v <= 126 && ctx.hasFeedback) {
        uint32_t busId = r.readU32();
        if (v <= 56 && busId != 0) {
            r.skip(24);
        }
    }
}

// Parses shared music node fields, extracting directParentId and child node IDs.
void parseMusicNodeParams(BankReader& r,
                          const BankContext& ctx,
                          uint32_t& outDirectParentId,
                          std::vector<uint32_t>& outChildIds) {
    const uint32_t v = ctx.version;
    if (v > 89) {
        r.skip(1); // uFlags
    }
    parseNodeBaseParams(r, ctx, outDirectParentId);

    uint32_t numChilds = r.readU32();
    if (!r.ok() || numChilds > 65536u || !r.canRead(static_cast<size_t>(numChilds) * 4)) {
        r.fail();
        return;
    }
    outChildIds.clear();
    outChildIds.reserve(numChilds);
    for (uint32_t i = 0; i < numChilds && r.ok(); ++i) {
        outChildIds.push_back(r.readU32());
    }

    r.skip(23); // AkMeterInfo (8+8+4+1+1 = 22) + bMeterInfoFlag (1)

    uint32_t numStingers = r.readU32();
    if (!r.ok() || numStingers > 65536u) { r.fail(); return; }
    r.skip(static_cast<size_t>(numStingers) * (v <= 62 ? 20 : 24));
}

// Parses shared music node fields and skips transition rules for switch/sequence containers.
void parseMusicTransNodeParams(BankReader& r,
                               const BankContext& ctx,
                               uint32_t& outDirectParentId,
                               std::vector<uint32_t>& outChildIds) {
    const uint32_t v = ctx.version;
    parseMusicNodeParams(r, ctx, outDirectParentId, outChildIds);

    uint32_t numRules = r.readU32();
    if (!r.ok() || numRules > 65536u) { r.fail(); return; }

    for (uint32_t i = 0; i < numRules && r.ok(); ++i) {
        uint32_t numSrc = (v <= 72) ? 1u : r.readU32();
        if (!r.ok() || numSrc > 65536u) { r.fail(); return; }
        r.skip(static_cast<size_t>(numSrc) * 4);

        uint32_t numDst = (v <= 72) ? 1u : r.readU32();
        if (!r.ok() || numDst > 65536u) { r.fail(); return; }
        r.skip(static_cast<size_t>(numDst) * 4);

        // AkMusicTransSrcRule
        r.skip(v <= 62 ? 17 : 21);
        // AkMusicTransDstRule
        r.skip(v <= 62 ? 23 : (v <= 132 ? 24 : 26));

        if (ctx.isCustom) {
            r.skip(8); // ulStateGroupID?_custom + ulStateID?_custom
        }

        uint8_t flag = r.readU8();
        bool hasTransObj = (v <= 72) ? true : (flag != 0);
        if (hasTransObj) {
            r.skip(30); // segmentID(4) + fadeIn(12) + fadeOut(12) + bPlayPreEntry(1) + bPlayPostExit(1)
        }
    }
}

// Parses a CAkMusicSegment object, collecting child tracks and resolving entry/exit cue markers.
bool parseMusicSegment(BankReader& r,
                       const BankContext& ctx,
                       uint32_t objId,
                       WwiseMusicSegment& out) {
    out = WwiseMusicSegment{};
    out.id = objId;

    parseMusicNodeParams(r, ctx, out.directParentId, out.childTrackIds);
    out.durationMs = r.readF64();

    uint32_t numMarkers = r.readU32();
    if (!r.ok() || numMarkers > 65536u) return false;
    out.markers.reserve(numMarkers);

    for (uint32_t i = 0; i < numMarkers && r.ok(); ++i) {
        WwiseMusicMarker mk;
        mk.id = r.readU32();
        mk.posMs = r.readF64();
        if (ctx.version <= 62) {
            // No marker name
        } else if (ctx.version <= 136) {
            mk.name = r.readLenPrefixedString();
        } else {
            mk.name = r.readNullTermString();
        }
        out.markers.push_back(std::move(mk));
    }

    if (ctx.isCustom && ctx.version <= 129) {
        uint32_t nUnk = r.readU32();
        if (!r.ok() || nUnk > 65536u) return false;
        r.skip(static_cast<size_t>(nUnk) * 16);
    }

    if (!r.ok() || r.remaining() != 0) return false;

    // Resolve Entry / Exit Cue markers matching wwiser bnode_markers.py
    if (out.markers.size() >= 2) {
        const WwiseMusicMarker* entry = nullptr;
        const WwiseMusicMarker* exitMk = nullptr;

        for (const auto& mk : out.markers) {
            if (!entry && (mk.id == kMarkerIdEntry || (ctx.version <= 62 && mk.id == kMarkerIdEntryOld))) {
                entry = &mk;
            }
            if (!exitMk && (mk.id == kMarkerIdExit || (ctx.version <= 62 && mk.id == kMarkerIdExitOld))) {
                exitMk = &mk;
            }
        }

        if (!entry || !exitMk) {
            for (const auto& mk : out.markers) {
                std::string lname = toLower(mk.name);
                if (!entry && lname.find("entry") != std::string::npos) entry = &mk;
                if (!exitMk && lname.find("exit") != std::string::npos) exitMk = &mk;
            }
        }

        out.entryCueMs = entry ? entry->posMs : out.markers.front().posMs;
        out.exitCueMs = exitMk ? exitMk->posMs : out.markers.back().posMs;

        if (out.exitCueMs <= out.entryCueMs) {
            double minPos = out.markers.front().posMs;
            double maxPos = out.markers.front().posMs;
            for (const auto& mk : out.markers) {
                if (std::isfinite(mk.posMs)) {
                    minPos = std::min(minPos, mk.posMs);
                    maxPos = std::max(maxPos, mk.posMs);
                }
            }
            out.entryCueMs = minPos;
            out.exitCueMs = maxPos;
        }

        out.hasValidCues = std::isfinite(out.entryCueMs) &&
                           std::isfinite(out.exitCueMs) &&
                           (out.exitCueMs > out.entryCueMs + 50.0);
    }

    return true;
}

// Parses a CAkMusicTrack object, collecting its source IDs, timeline clips, and switch settings.
bool parseMusicTrack(BankReader& r,
                     const BankContext& ctx,
                     uint32_t objId,
                     WwiseMusicTrack& out) {
    const uint32_t v = ctx.version;
    out = WwiseMusicTrack{};
    out.id = objId;

    if (v > 89 && v <= 152) {
        r.skip(1); // uOverrides / uFlags
    }

    uint32_t numSources = r.readU32();
    if (!r.ok() || numSources > 65536u) return false;
    std::unordered_map<uint32_t, uint32_t> sourceToFile;
    out.sourceIds.reserve(numSources);
    for (uint32_t i = 0; i < numSources && r.ok(); ++i) {
        uint32_t srcId = 0;
        uint32_t fileId = 0;
        parseAkBankSourceData(r, ctx, srcId, fileId);
        if (srcId != 0) {
            out.sourceIds.push_back(srcId);
            sourceToFile[srcId] = fileId;
        }
    }

    if (v > 152) {
        r.skip(1); // uFlags moved after pSource in v154+
    }

    uint32_t numPlaylist = r.readU32();
    if (!r.ok() || numPlaylist > 65536u) return false;
    if (numPlaylist > 0) {
        out.clips.reserve(numPlaylist);
        for (uint32_t i = 0; i < numPlaylist && r.ok(); ++i) {
            WwiseTrackClip clip;
            clip.trackIndex = r.readU32();
            clip.sourceId = r.readU32();
            auto fit = sourceToFile.find(clip.sourceId);
            clip.fileId = (fit != sourceToFile.end()) ? fit->second : clip.sourceId;
            if (v > 150) r.skip(4); // cacheID
            if (v > 132) r.skip(4); // eventID
            clip.playAtMs = r.readF64();
            clip.beginTrimMs = r.readF64();
            clip.endTrimMs = r.readF64();
            clip.srcDurationMs = r.readF64();
            out.clips.push_back(clip);
        }
        out.numSubTracks = r.readU32();
    }

    if (v > 62) {
        uint32_t numAuto = r.readU32();
        if (!r.ok() || numAuto > 65536u) return false;
        for (uint32_t i = 0; i < numAuto && r.ok(); ++i) {
            r.skip(8); // uClipIndex(4) + eAutoType(4)
            uint32_t nPts = r.readU32();
            if (!r.ok() || nPts > 65536u) return false;
            r.skip(static_cast<size_t>(nPts) * 12); // AkRTPCGraphPoint
        }
    }

    parseNodeBaseParams(r, ctx, out.directParentId);

    if (v <= 56) {
        r.skip(6); // Loop, LoopMod.min, LoopMod.max
    }

    if (v <= 89) {
        out.trackType = static_cast<uint8_t>(r.readU32());
    } else {
        out.trackType = r.readU8();
        if (out.trackType == 3) {
            // SwitchParams (lines 2209-2219)
            r.skip(1); // eGroupType
            out.switchGroupId = r.readU32();
            out.defaultSwitch = r.readU32();
            uint32_t numAssoc = r.readU32();
            if (!r.ok() || numAssoc > 65536u || !r.canRead(static_cast<size_t>(numAssoc) * 4)) {
                return false;
            }
            out.switchAssocs.reserve(numAssoc);
            for (uint32_t i = 0; i < numAssoc && r.ok(); ++i) {
                out.switchAssocs.push_back(r.readU32());
            }
            // TransParams (lines 2192-2206): srcFade(12) + eSyncType(4) + uCueFilterHash(4) + destFade(12)
            r.skip(32);
        }
    }

    if (v <= 172) {
        r.skip(4); // iLookAheadTime
    }

    return r.ok() && r.remaining() == 0;
}

// Recursively walks a Wwise switch decision tree and records each leaf key path and target node.
void parseDecisionTreeBatch(BankReader& tr,
                            uint32_t count,
                            uint32_t countMax,
                            uint32_t curDepth,
                            uint32_t maxDepth,
                            std::vector<uint32_t>& keyPath,
                            std::vector<WwiseSwitchLeaf>& outLeaves) {
    if (curDepth > static_cast<uint32_t>(kMaxTreeDepth) || !tr.ok()) return;

    struct PendingChild {
        uint32_t key = 0;
        uint16_t childCount = 0;
    };
    std::vector<PendingChild> pending;
    pending.reserve(std::min<uint32_t>(count, countMax + 1));

    for (uint32_t i = 0; i < count && tr.ok(); ++i) {
        size_t nodeStart = tr.pos();
        uint32_t key = tr.readU32();
        uint16_t uidx = tr.peekU16(0);
        uint16_t ucnt = tr.peekU16(2);
        bool isLeaf = (curDepth == maxDepth) ||
                      (uidx > countMax) ||
                      (ucnt > countMax) ||
                      (static_cast<size_t>(ucnt) > (tr.size() - nodeStart) / 12u);

        if (isLeaf) {
            uint32_t audioNodeId = tr.readU32();
            tr.skip(4); // uWeight(2) + uProbability(2)
            if (!tr.ok()) return;
            if (audioNodeId != 0) {
                WwiseSwitchLeaf leaf;
                leaf.keyPath = keyPath;
                if (curDepth > 0) {
                    leaf.keyPath.push_back(key);
                }
                leaf.audioNodeId = audioNodeId;
                outLeaves.push_back(std::move(leaf));
            }
        } else {
            (void)tr.readU16(); // children.uIdx
            uint16_t childCount = tr.readU16();
            tr.skip(4); // uWeight(2) + uProbability(2)
            if (!tr.ok()) return;
            pending.push_back(PendingChild{key, childCount});
        }
    }

    for (const auto& p : pending) {
        if (p.childCount == 0) continue;
        if (curDepth > 0) keyPath.push_back(p.key);
        parseDecisionTreeBatch(tr, p.childCount, countMax, curDepth + 1, maxDepth, keyPath, outLeaves);
        if (curDepth > 0) keyPath.pop_back();
    }
}

// Parses a CAkMusicSwitchCntr object, extracting its argument groups and switch decision leaves.
bool parseMusicSwitchCntr(BankReader& r,
                          const BankContext& ctx,
                          uint32_t objId,
                          WwiseMusicSwitchCntr& out) {
    const uint32_t v = ctx.version;
    out = WwiseMusicSwitchCntr{};
    out.id = objId;

    parseMusicTransNodeParams(r, ctx, out.directParentId, out.childIds);

    if (v <= 72) {
        r.skip(13); // eGroupType(4) + ulGroupID(4) + ulDefaultSwitch(4) + bIsContinuousValidation(1)
        uint32_t numAssocs = r.readU32();
        if (!r.ok() || numAssocs > 65536u || !r.canRead(static_cast<size_t>(numAssocs) * 8)) {
            return false;
        }
        out.leaves.reserve(numAssocs);
        for (uint32_t i = 0; i < numAssocs && r.ok(); ++i) {
            uint32_t swId = r.readU32();
            uint32_t nodeId = r.readU32();
            if (nodeId != 0) {
                out.leaves.push_back(WwiseSwitchLeaf{{swId}, nodeId});
            }
        }
    } else {
        r.skip(1); // bIsContinuePlayback
        uint32_t depth = r.readU32();
        if (!r.ok() || depth > static_cast<uint32_t>(kMaxTreeDepth)) return false;

        out.argGroups.reserve(depth);
        for (uint32_t i = 0; i < depth && r.ok(); ++i) {
            out.argGroups.push_back(r.readU32());
        }
        out.argGroupTypes.reserve(depth);
        for (uint32_t i = 0; i < depth && r.ok(); ++i) {
            out.argGroupTypes.push_back(r.readU8());
        }

        uint32_t treeSize = r.readU32();
        out.mode = r.readU8();
        if (!r.ok() || !r.canRead(treeSize)) return false;

        if (treeSize >= 12) {
            BankReader tr(r.currentPtr(), treeSize, ctx.bigEndian);
            uint32_t countMax = treeSize / 12u;
            std::vector<uint32_t> keyPath;
            parseDecisionTreeBatch(tr, 1, countMax, 0, depth, keyPath, out.leaves);
        }
        r.skip(treeSize);
    }

    return r.ok() && r.remaining() == 0;
}

// Recursively parses one node in a Wwise random/sequence playlist tree.
void parsePlaylistNode(BankReader& r,
                       const BankContext& ctx,
                       int depth,
                       uint32_t& visited,
                       uint32_t maxItems,
                       WwisePlaylistNode& outNode) {
    if (!r.ok() || depth > kMaxTreeDepth || visited >= maxItems) {
        r.fail();
        return;
    }
    ++visited;

    outNode.segmentId = r.readU32();
    outNode.playlistItemId = r.readU32();
    uint32_t numChildren = r.readU32();
    outNode.rsType = r.readU32();
    outNode.loopCount = r.readS16();
    if (ctx.version > 89) {
        r.skip(4); // LoopMin(s16) + LoopMax(s16)
    }
    outNode.weight = (ctx.version <= 56) ? r.readU16() : r.readU32();
    r.skip(4); // wAvoidRepeatCount(u16) + bIsUsingWeight(u8) + bIsShuffle(u8)

    if (!r.ok() || numChildren > maxItems) {
        r.fail();
        return;
    }

    outNode.children.resize(numChildren);
    for (uint32_t i = 0; i < numChildren && r.ok(); ++i) {
        parsePlaylistNode(r, ctx, depth + 1, visited, maxItems, outNode.children[i]);
    }
}

// Parses a CAkMusicRanSeqCntr object and its playlist tree.
bool parseMusicRanSeqCntr(BankReader& r,
                          const BankContext& ctx,
                          uint32_t objId,
                          WwiseMusicRanSeqCntr& out) {
    out = WwiseMusicRanSeqCntr{};
    out.id = objId;

    parseMusicTransNodeParams(r, ctx, out.directParentId, out.childIds);

    uint32_t numPlaylistItems = r.readU32();
    if (!r.ok() || numPlaylistItems > 65536u) return false;

    if (numPlaylistItems > 0) {
        uint32_t visited = 0;
        WwisePlaylistNode root;
        parsePlaylistNode(r, ctx, 0, visited, numPlaylistItems, root);
        if (!r.ok()) return false;
        out.playlistRoots.push_back(std::move(root));
    }

    return r.ok() && r.remaining() == 0;
}

// Walks a playlist tree to mark which segments are referenced and whether they can loop infinitely.
void collectPlaylistLoopInfo(const WwisePlaylistNode& node,
                             bool ancestorLoopsInfinitely,
                             std::unordered_map<uint32_t, bool>& referenced,
                             std::unordered_map<uint32_t, bool>& loopsInfinitely) {
    bool thisLoopsInf = ancestorLoopsInfinitely || (node.loopCount == 0);
    if (node.segmentId != 0) {
        referenced[node.segmentId] = true;
        loopsInfinitely[node.segmentId] = loopsInfinitely[node.segmentId] || thisLoopsInf;
    }
    for (const auto& child : node.children) {
        collectPlaylistLoopInfo(child, thisLoopsInf, referenced, loopsInfinitely);
    }
}

// Parses an unsigned 32-bit integer from the beginning of a string (after optional whitespace).
std::optional<uint32_t> parseLeadingUint(const std::string& s) {
    size_t i = 0;
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    if (i >= s.size() || !std::isdigit(static_cast<unsigned char>(s[i]))) return std::nullopt;
    uint64_t val = 0;
    while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) {
        val = val * 10 + static_cast<uint64_t>(s[i] - '0');
        if (val > 0xFFFFFFFFULL) return std::nullopt;
        ++i;
    }
    return static_cast<uint32_t>(val);
}

// Parses a trailing unsigned 32-bit integer from a string if it has at least minDigits digits.
std::optional<uint32_t> parseTrailingUintMinDigits(const std::string& s, size_t minDigits) {
    if (s.empty()) return std::nullopt;
    size_t end = s.size();
    size_t start = end;
    while (start > 0 && std::isdigit(static_cast<unsigned char>(s[start - 1]))) {
        --start;
    }
    if (end - start < minDigits) return std::nullopt;
    uint64_t val = 0;
    for (size_t i = start; i < end; ++i) {
        val = val * 10 + static_cast<uint64_t>(s[i] - '0');
        if (val > 0xFFFFFFFFULL) return std::nullopt;
    }
    return static_cast<uint32_t>(val);
}

} // namespace

// Parses a Wwise .bnk soundbank from memory, indexing prefetch signatures and music hierarchy objects.
bool WwiseCueDatabase::parseBankBytes(const uint8_t* data, size_t size) {
    if (!data || size < 16) return false;

    size_t pos = 0;
    if (std::memcmp(data, "AKBK", 4) == 0) {
        if (size < 24) return false;
        pos = 12;
    }

    bool bigEndian = false;
    bool foundBkhd = false;
    BankContext ctx{};

    std::vector<DidXItem> didxItems;
    const uint8_t* dataPtr = nullptr;
    size_t dataSize = 0;
    const uint8_t* hircPtr = nullptr;
    size_t hircSize = 0;

    // Walk top-level chunks to read BKHD version/flags and locate DIDX, DATA, and HIRC.
    while (pos + 8 <= size) {
        const uint8_t* tag = data + pos;
        if (!foundBkhd && std::memcmp(tag, "BKHD", 4) == 0) {
            uint32_t szLE = readU32Raw(tag + 4, false);
            uint32_t szBE = readU32Raw(tag + 4, true);
            if ((szLE > 0x1000000u && szBE < 0x1000000u) ||
                (static_cast<size_t>(szLE) > size - (pos + 8) &&
                 static_cast<size_t>(szBE) <= size - (pos + 8))) {
                bigEndian = true;
            }
            ctx.bigEndian = bigEndian;
            foundBkhd = true;
        }

        uint32_t chunkSize = readU32Raw(tag + 4, bigEndian);
        pos += 8;
        if (chunkSize > size - pos) break;

        if (std::memcmp(tag, "BKHD", 4) == 0 && chunkSize >= 4) {
            BankReader br(data + pos, chunkSize, bigEndian);
            uint32_t rawVer = br.readU32();
            if (rawVer == 0 || rawVer == 1) {
                (void)br.readU32();
                rawVer = br.readU32();
            }

            // Custom versions from wwiser wdefs.py bank_custom_versions
            switch (rawVer) {
                case 0x8000007Au: ctx.version = 122u; ctx.isCustom = true; break;
                case 0x8000007Eu: ctx.version = 126u; ctx.isCustom = true; break;
                case 0x80000081u: ctx.version = 129u; ctx.isCustom = true; break;
                case 0x80000087u: ctx.version = 135u; ctx.isCustom = true; break;
                case 0x80000088u: ctx.version = 136u; ctx.isCustom = true; break;
                default:
                    if ((rawVer & 0xFFFF0000u) == 0x80000000u) {
                        ctx.version = rawVer & 0xFFFFu;
                        ctx.isCustom = true;
                    } else {
                        ctx.version = rawVer;
                    }
                    break;
            }

            if ((ctx.version & 0x0FFFF000u) == 0 && br.remaining() >= 8) {
                (void)br.readU32(); // dwSoundBankID
                (void)br.readU32(); // dwLanguageID
                if (br.remaining() >= 4) {
                    uint32_t fbOrAlt = br.readU32();
                    ctx.hasFeedback = (ctx.version <= 126u) ? ((fbOrAlt & 1u) != 0) : false;
                }
                uint32_t projectId = 0;
                if (ctx.version > 76u && br.remaining() >= 4) {
                    projectId = br.readU32();
                }
                // Star Fox Zero / Guard quirk from wwiser wparser.py lines 3371-3374
                if (ctx.version == 112u && ctx.bigEndian &&
                    (projectId == 0x000004A0u || projectId == 0x00000950u)) {
                    ctx.hasFeedback = false;
                }
            }
        } else if (std::memcmp(tag, "DIDX", 4) == 0) {
            size_t count = chunkSize / 12;
            didxItems.reserve(count);
            for (size_t i = 0; i < count; ++i) {
                const uint8_t* e = data + pos + i * 12;
                didxItems.push_back(DidXItem{
                    readU32Raw(e + 0, bigEndian),
                    readU32Raw(e + 4, bigEndian),
                    readU32Raw(e + 8, bigEndian)
                });
            }
        } else if (std::memcmp(tag, "DATA", 4) == 0) {
            dataPtr = data + pos;
            dataSize = chunkSize;
        } else if (std::memcmp(tag, "HIRC", 4) == 0) {
            hircPtr = data + pos;
            hircSize = chunkSize;
        }

        pos += chunkSize;
    }

    if (!foundBkhd) return false;

    ++stats_.banksParsed;
    stats_.lastBankVersion = ctx.version;

    bool parsedAny = false;

    // Index DIDX/DATA prefetch signatures so external stream files can be matched back to source IDs.
    if (dataPtr && !didxItems.empty()) {
        for (const auto& item : didxItems) {
            if (item.size < 20 || item.relOffset > dataSize || item.size > dataSize - item.relOffset) {
                continue;
            }
            const uint8_t* ptr = dataPtr + item.relOffset;
            size_t scanLen = std::min<size_t>(item.size, 4096);
            WemSignature sig;
            if (!extractWemSignature(ptr, scanLen, sig.fmtBytes, sig.dataHead)) {
                continue;
            }
            uint64_t hash = fnv1a64(sig.fmtBytes.data(), sig.fmtBytes.size());
            auto& bucket = prefetchBuckets_[hash];
            bool dup = false;
            for (const auto& existing : bucket) {
                if (existing.sourceId == item.sourceId &&
                    existing.sig.fmtBytes == sig.fmtBytes &&
                    existing.sig.dataHead == sig.dataHead) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                bucket.push_back(PrefetchEntry{item.sourceId, std::move(sig)});
                ++prefetchEntryCount_;
                stats_.prefetchEntries = prefetchEntryCount_;
                parsedAny = true;
            }
        }
    }

    // Skip HIRC parsing if the bank version is unknown or outside the supported range.
    if ((ctx.version & 0x0FFFF000u) != 0 ||
        ctx.version < kMinSupportedBankVersion ||
        ctx.version > kMaxSupportedBankVersion) {
        ++stats_.unknownVersionBanks;
        return parsedAny;
    }

    if (!hircPtr || hircSize < 4) return parsedAny;

    // Parse only the four Music Hierarchy object types in HIRC and skip all others.
    BankReader hirc(hircPtr, hircSize, ctx.bigEndian);
    uint32_t numObjects = hirc.readU32();
    if (!hirc.ok() || numObjects > 1000000u) {
        ++stats_.hircParseFailures;
        return parsedAny;
    }

    bool parsedAnyHirc = false;
    for (uint32_t i = 0; i < numObjects && hirc.ok(); ++i) {
        uint32_t type = (ctx.version <= 48u) ? hirc.readU32() : hirc.readU8();
        uint32_t objSize = hirc.readU32();
        if (!hirc.ok() || objSize < 4 || !hirc.canRead(objSize)) {
            ++stats_.hircParseFailures;
            break;
        }

        const uint8_t* objStart = hirc.currentPtr();
        hirc.skip(objSize); // Always advance parent by exact declared size

        if (type < 0x0Au || type > 0x0Du) {
            continue; // Skip non-music HIRC objects
        }

        BankReader obj(objStart, objSize, ctx.bigEndian);
        uint32_t objId = obj.readU32();
        if (!obj.ok()) {
            ++stats_.hircParseFailures;
            continue;
        }

        switch (type) {
            case 0x0Au: {
                ++stats_.rawMusicSegments;
                WwiseMusicSegment seg;
                if (parseMusicSegment(obj, ctx, objId, seg)) {
                    segments_[seg.id] = std::move(seg);
                    ++stats_.parsedMusicSegments;
                    parsedAnyHirc = true;
                } else {
                    ++stats_.hircParseFailures;
                }
                break;
            }
            case 0x0Bu: {
                ++stats_.rawMusicTracks;
                WwiseMusicTrack tr;
                if (parseMusicTrack(obj, ctx, objId, tr)) {
                    tracks_[tr.id] = std::move(tr);
                    ++stats_.parsedMusicTracks;
                    parsedAnyHirc = true;
                } else {
                    ++stats_.hircParseFailures;
                }
                break;
            }
            case 0x0Cu: {
                ++stats_.rawMusicSwitchCntrs;
                WwiseMusicSwitchCntr sw;
                if (parseMusicSwitchCntr(obj, ctx, objId, sw)) {
                    switchCntrs_[sw.id] = std::move(sw);
                    ++stats_.parsedMusicSwitchCntrs;
                    parsedAnyHirc = true;
                } else {
                    ++stats_.hircParseFailures;
                }
                break;
            }
            case 0x0Du: {
                ++stats_.rawMusicRanSeqCntrs;
                WwiseMusicRanSeqCntr rs;
                if (parseMusicRanSeqCntr(obj, ctx, objId, rs)) {
                    ranSeqCntrs_[rs.id] = std::move(rs);
                    ++stats_.parsedMusicRanSeqCntrs;
                    parsedAnyHirc = true;
                } else {
                    ++stats_.hircParseFailures;
                }
                break;
            }
            default:
                break;
        }
    }

    if (parsedAnyHirc) {
        rebuildDerivedCues();
        parsedAny = true;
    }

    return parsedAny;
}

// Recomputes loop cues for all source IDs by combining music segments, tracks, and playlist loop flags.
void WwiseCueDatabase::rebuildDerivedCues() {
    cues_.clear();
    cueScores_.clear();

    // Propagate loop flags from CAkMusicRanSeqCntr playlist trees (LoopCount == 0 => infinite loop)
    std::unordered_map<uint32_t, bool> segReferencedByRanSeq;
    std::unordered_map<uint32_t, bool> segLoopsInfinitely;
    for (const auto& kv : ranSeqCntrs_) {
        for (const auto& root : kv.second.playlistRoots) {
            collectPlaylistLoopInfo(root, false, segReferencedByRanSeq, segLoopsInfinitely);
        }
    }

    // Index tracks by directParentId as a fallback link for cross-bank segments
    std::unordered_map<uint32_t, std::vector<uint32_t>> tracksByParent;
    for (const auto& kv : tracks_) {
        if (kv.second.directParentId != 0) {
            tracksByParent[kv.second.directParentId].push_back(kv.first);
        }
    }

    for (const auto& kv : segments_) {
        const WwiseMusicSegment& seg = kv.second;
        if (!seg.hasValidCues) continue;

        bool loopsInf = true;
        auto refIt = segReferencedByRanSeq.find(seg.id);
        if (refIt != segReferencedByRanSeq.end() && refIt->second) {
            loopsInf = segLoopsInfinitely[seg.id];
        }

        std::vector<uint32_t> childIds = seg.childTrackIds;
        auto pit = tracksByParent.find(seg.id);
        if (pit != tracksByParent.end()) {
            for (uint32_t tid : pit->second) {
                if (std::find(childIds.begin(), childIds.end(), tid) == childIds.end()) {
                    childIds.push_back(tid);
                }
            }
        }

        for (uint32_t childId : childIds) {
            auto tit = tracks_.find(childId);
            if (tit == tracks_.end()) continue;

            std::unordered_map<uint32_t, size_t> sidCounts;
            for (const auto& clip : tit->second.clips) {
                if (clip.sourceId != 0) ++sidCounts[clip.sourceId];
            }

            for (const auto& clip : tit->second.clips) {
                if (clip.sourceId == 0 || !std::isfinite(clip.srcDurationMs) || clip.srcDurationMs <= 0.0) {
                    continue;
                }
                if (!std::isfinite(clip.playAtMs) || !std::isfinite(clip.beginTrimMs) ||
                    !std::isfinite(clip.endTrimMs)) {
                    continue;
                }

                double clipStart = std::max(0.0, clip.beginTrimMs);
                double clipEnd = (clip.endTrimMs < 0.0)
                                     ? std::min(clip.srcDurationMs, clip.srcDurationMs + clip.endTrimMs)
                                     : clip.srcDurationMs;
                double effStart = std::max(clipStart, seg.entryCueMs - clip.playAtMs);
                double effEnd = std::min(clipEnd, seg.exitCueMs - clip.playAtMs);
                double dur = effEnd - effStart;
                if (dur <= 50.0) continue;

                std::pair<int, double> score{sidCounts[clip.sourceId] >= 2 ? 1 : 0, dur};
                auto registerCue = [&](uint32_t keyId) {
                    if (keyId == 0) return;
                    auto sit = cueScores_.find(keyId);
                    if (sit == cueScores_.end() || score > sit->second) {
                        cueScores_[keyId] = score;
                        cues_[keyId] = WwiseMusicCue{
                            keyId,
                            seg.id,
                            effStart,
                            effEnd,
                            loopsInf
                        };
                    } else if (sit->second == score && loopsInf) {
                        cues_[keyId].loopsInfinitely = true;
                    }
                };

                registerCue(clip.sourceId);
                if (clip.fileId != 0 && clip.fileId != clip.sourceId) {
                    registerCue(clip.fileId);
                }
            }
        }
    }

    stats_.cuesExtracted = cues_.size();
}

// Reads a .bnk file from disk and parses it into the database.
bool WwiseCueDatabase::parseBankFile(const std::filesystem::path& path) {
    std::vector<uint8_t> buf;
    return internal::readFileToVector(path, 16, 512ULL << 20, buf) &&
           parseBankBytes(buf.data(), buf.size());
}

// Reads a .bnk file from a mounted archive and parses it into the database.
bool WwiseCueDatabase::parseBankFromArchive(IArchivePlugin& archive, const std::string& virtualPath) {
    std::vector<uint8_t> buf;
    return internal::readArchiveFileToVector(archive, virtualPath, 16, 512ULL << 20, buf) &&
           parseBankBytes(buf.data(), buf.size());
}

// Parses a PlatinumGames .wai index mapping .wsp container offsets to Wwise source IDs.
bool WwiseCueDatabase::parseWaiBytes(const uint8_t* data, size_t size) {
    if (!data || size < 16) return false;

    uint32_t numLangs = readU32Raw(data + 4, false);
    uint32_t numGroups = readU32Raw(data + 8, false);
    uint32_t numStreams = readU32Raw(data + 12, false);

    if (numLangs > 64 || numGroups == 0 || numGroups > 4096 ||
        numStreams == 0 || numStreams > 1000000) {
        return false;
    }

    uint64_t expectedSize = 16ULL +
                            uint64_t(numLangs) * 32ULL +
                            uint64_t(numGroups) * 32ULL +
                            uint64_t(numStreams) * 16ULL;
    if (expectedSize != size) return false;

    size_t pos = 16 + static_cast<size_t>(numLangs) * 32;
    std::vector<std::string> groups;
    groups.reserve(numGroups);
    for (uint32_t i = 0; i < numGroups; ++i) {
        const char* p = reinterpret_cast<const char*>(data + pos);
        size_t len = 0;
        while (len < 32 && p[len] != '\0') ++len;
        groups.emplace_back(p, len);
        pos += 32;
    }

    size_t added = 0;
    for (uint32_t i = 0; i < numStreams; ++i) {
        uint32_t sourceId = readU32Raw(data + pos + 0, false);
        uint32_t fileOffset = readU32Raw(data + pos + 8, false);
        uint32_t packed = readU32Raw(data + pos + 12, false);
        pos += 16;

        uint16_t groupIdx = static_cast<uint16_t>(packed & 0xFFFFu);
        uint16_t subId = static_cast<uint16_t>(packed >> 16);
        if (sourceId != 0 && groupIdx < groups.size() && !groups[groupIdx].empty()) {
            std::string wspName = groups[groupIdx] + "_" +
                                  std::to_string(subId / 1000u) + "_" +
                                  zeroPadded3(subId % 1000u) + ".wsp";
            waiLookup_[makeWaiKey(wspName, fileOffset)] = sourceId;
            ++added;
        }
    }

    stats_.waiEntries = waiLookup_.size();
    return added > 0;
}

// Reads a .wai index file from disk and parses it into the database.
bool WwiseCueDatabase::parseWaiFile(const std::filesystem::path& path) {
    std::vector<uint8_t> buf;
    return internal::readFileToVector(path, 16, 64ULL << 20, buf) &&
           parseWaiBytes(buf.data(), buf.size());
}

// Reads a .wai index file from a mounted archive and parses it into the database.
bool WwiseCueDatabase::parseWaiFromArchive(IArchivePlugin& archive, const std::string& virtualPath) {
    std::vector<uint8_t> buf;
    return internal::readArchiveFileToVector(archive, virtualPath, 16, 64ULL << 20, buf) &&
           parseWaiBytes(buf.data(), buf.size());
}

// Looks up a Wwise source ID by container filename and slice offset using parsed .wai data.
std::optional<uint32_t> WwiseCueDatabase::findWaiSourceId(const std::string& containerFilename,
                                                          uint64_t sliceOffset) const {
    if (waiLookup_.empty() || containerFilename.empty()) return std::nullopt;
    auto it = waiLookup_.find(makeWaiKey(containerFilename, sliceOffset));
    if (it == waiLookup_.end()) return std::nullopt;
    return it->second;
}

// Attempts to match an audio file's opening bytes against indexed DIDX/DATA prefetch signatures.
std::optional<uint32_t> WwiseCueDatabase::matchPrefetchBytes(const uint8_t* prefix,
                                                               size_t prefixLen) const {
    WemSignature sig;
    if (!extractWemSignature(prefix, prefixLen, sig.fmtBytes, sig.dataHead)) {
        return std::nullopt;
    }

    uint64_t hash = fnv1a64(sig.fmtBytes.data(), sig.fmtBytes.size());
    auto it = prefetchBuckets_.find(hash);
    if (it == prefetchBuckets_.end()) return std::nullopt;

    std::optional<uint32_t> headerOnlyMatch;
    for (const auto& entry : it->second) {
        if (entry.sig.fmtBytes != sig.fmtBytes) continue;

        if (!entry.sig.dataHead.empty() && !sig.dataHead.empty()) {
            size_t cmpLen = std::min(entry.sig.dataHead.size(), sig.dataHead.size());
            if (std::memcmp(entry.sig.dataHead.data(), sig.dataHead.data(), cmpLen) == 0) {
                return entry.sourceId;
            }
        } else if (sig.fmtBytes.size() >= 40 && !headerOnlyMatch) {
            headerOnlyMatch = entry.sourceId;
        }
    }
    return headerOnlyMatch;
}

// Resolves a track's Wwise source ID using stream name, filename digits, .wai lookup, or prefetch bytes.
std::optional<uint32_t> WwiseCueDatabase::resolveSourceId(IArchivePlugin& archive,
                                                          const std::string& virtualPath,
                                                          int subsong,
                                                          const AudioMetadata& meta) const {
    // 1. Subsong streamName (e.g., "<sourceID>" from vgmstream bkhd.c)
    if (subsong > 0 && !meta.streamName.empty()) {
        if (auto id = parseLeadingUint(meta.streamName)) {
            return id;
        }
    }

    // 2. Trailing numeric ID in filename stem (>= 4 digits so _000 from .wsp doesn't match ID 0)
    {
        std::string stem = std::filesystem::path(virtualPath).stem().string();
        if (auto id = parseTrailingUintMinDigits(stem, 4)) {
            return id;
        }
    }

    // 3. PlatinumGames .wai container-offset -> sourceID lookup (for .wsp streams)
    {
        std::string containerFile;
        uint64_t sliceOff = 0;
        if (archive.getContainerSliceInfo(virtualPath, containerFile, sliceOff)) {
            if (auto id = findWaiSourceId(containerFile, sliceOff)) {
                return id;
            }
        }
    }

    // 4. DIDX/DATA prefetch prefix matching (4096B to read past 0x800-aligned JUNK chunks in .wsp)
    if (archive.supportsRandomAccess()) {
        uint8_t prefix[4096]{};
        size_t got = archive.readFileRange(virtualPath, 0, prefix, sizeof(prefix));
        if (auto id = matchPrefetchBytes(prefix, got)) {
            return id;
        }
    }

    return std::nullopt;
}

// Returns the derived loop cue for a Wwise source ID, or nullptr if none exists.
const WwiseMusicCue* WwiseCueDatabase::findCue(uint32_t sourceId) const {
    auto it = cues_.find(sourceId);
    if (it == cues_.end()) return nullptr;
    return &it->second;
}

// Scans the archive and nearby disk folders for .bnk and .wai files and loads them into db.
void PopulateWwiseCues(IArchivePlugin& archive,
                       const std::filesystem::path& sourcePath,
                       WwiseCueDatabase& db) {
    std::error_code ec;
    bool sourceIsDir = !sourcePath.empty() && std::filesystem::is_directory(sourcePath, ec);
    std::unordered_set<std::string> visitedCanon;

    for (const auto& vp : archive.listFiles()) {
        std::string ext = toLower(std::filesystem::path(vp).extension().string());
        if (ext == ".bnk" || ext == ".wai") {
            if (sourceIsDir) {
                std::filesystem::path canon = std::filesystem::weakly_canonical(sourcePath / std::filesystem::path(vp), ec);
                if (!canon.empty()) visitedCanon.insert(canon.string());
                ec.clear();
            }
            if (ext == ".bnk") db.parseBankFromArchive(archive, vp);
            else               db.parseWaiFromArchive(archive, vp);
        }
    }

    if (sourcePath.empty()) return;
    if (!std::filesystem::exists(sourcePath, ec)) return;

    std::filesystem::path baseDir = sourceIsDir ? sourcePath : sourcePath.parent_path();
    std::vector<std::filesystem::path> scanDirs;
    if (!baseDir.empty()) scanDirs.push_back(baseDir);
    if (baseDir.has_parent_path()) {
        std::filesystem::path parentDir = baseDir.parent_path();
        if (!parentDir.empty() && parentDir != baseDir) {
            scanDirs.push_back(parentDir);
            for (const auto& child : std::filesystem::directory_iterator(parentDir, ec)) {
                if (ec) break;
                if (child.is_directory(ec)) {
                    scanDirs.push_back(child.path());
                }
            }
            ec.clear();
        }
    }

    for (const auto& dir : scanDirs) {
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            if (ec) break;
            if (!entry.is_regular_file(ec)) continue;
            std::string ext = toLower(entry.path().extension().string());
            if (ext != ".bnk" && ext != ".wai") continue;
            std::filesystem::path canon = std::filesystem::weakly_canonical(entry.path(), ec);
            std::string key = canon.empty() ? entry.path().string() : canon.string();
            if (!visitedCanon.insert(key).second) continue;
            if (ext == ".bnk") db.parseBankFile(entry.path());
            else               db.parseWaiFile(entry.path());
        }
        ec.clear();
    }
}

// Applies a matching infinite-loop Wwise cue to meta when the audio file lacks embedded loop points.
bool ApplyWwiseCueToTrack(IArchivePlugin& archive,
                          const std::string& virtualPath,
                          int subsong,
                          AudioMetadata& meta,
                          const WwiseCueDatabase& db) {
    if (meta.hasLoop || meta.sampleRate <= 0 || meta.numSamples <= 0 || db.empty()) {
        return false;
    }

    auto id = db.resolveSourceId(archive, virtualPath, subsong, meta);
    if (!id) return false;

    const WwiseMusicCue* cue = db.findCue(*id);
    if (!cue || !cue->loopsInfinitely) return false;

    int64_t ls = std::clamp<int64_t>(
        std::llround((cue->loopStartMs / 1000.0) * static_cast<double>(meta.sampleRate)),
        0,
        meta.numSamples - 1);
    int64_t le = std::clamp<int64_t>(
        std::llround((cue->loopEndMs / 1000.0) * static_cast<double>(meta.sampleRate)),
        0,
        meta.numSamples);
    if (le <= ls) return false;

    meta.hasLoop = true;
    meta.loopStart = ls;
    meta.loopEnd = le;
    return true;
}

} // namespace vgmb
