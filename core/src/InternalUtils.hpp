#pragma once

#include "vgmb/AudioProber.hpp"
#include "vgmb/IArchivePlugin.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

namespace vgmb::internal {

// Converts all characters in a string to lowercase.
inline std::string toLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

// Replaces filename characters that are invalid on common filesystems with underscores.
inline std::string sanitizeFilename(const std::string& name) {
    std::string out;
    out.reserve(name.size());
    for (char c : name) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (c == '<' || c == '>' || c == ':' || c == '"' ||
            c == '/' || c == '\\' || c == '|' || c == '?' || c == '*' || uc < 0x20) {
            out.push_back('_');
        } else {
            out.push_back(c);
        }
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) {
        out.pop_back();
    }
    return out.empty() ? "untitled" : out;
}

// Computes a 64-bit FNV-1a hash for the given byte buffer.
inline uint64_t fnv1a64(const uint8_t* data, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; ++i) {
        h ^= data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

// Converts a virtual path into a short hex folder name to avoid temp path collisions.
inline std::string safeHashSubdir(const std::string& path) {
    std::ostringstream oss;
    oss << std::hex << fnv1a64(reinterpret_cast<const uint8_t*>(path.data()), path.size());
    return oss.str();
}

// Reads a 16-bit unsigned integer stored in little-endian byte order.
inline uint16_t readLE16(const uint8_t* p) {
    return static_cast<uint16_t>(uint16_t(p[0]) | (uint16_t(p[1]) << 8));
}

// Reads a 32-bit unsigned integer stored in little-endian byte order.
inline uint32_t readLE32(const uint8_t* p) {
    return uint32_t(p[0]) |
           (uint32_t(p[1]) << 8) |
           (uint32_t(p[2]) << 16) |
           (uint32_t(p[3]) << 24);
}

// Reads a 64-bit unsigned integer stored in little-endian byte order.
inline uint64_t readLE64(const uint8_t* p) {
    return uint64_t(readLE32(p)) | (uint64_t(readLE32(p + 4)) << 32);
}

// Reads a 16-bit unsigned integer stored in big-endian byte order.
inline uint16_t readBE16(const uint8_t* p) {
    return static_cast<uint16_t>((uint16_t(p[0]) << 8) | uint16_t(p[1]));
}

// Reads a 24-bit unsigned integer stored in big-endian byte order.
inline uint32_t readBE24(const uint8_t* p) {
    return (uint32_t(p[0]) << 16) | (uint32_t(p[1]) << 8) | uint32_t(p[2]);
}

// Reads a 32-bit unsigned integer stored in big-endian byte order.
inline uint32_t readBE32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) |
           (uint32_t(p[1]) << 16) |
           (uint32_t(p[2]) << 8) |
           uint32_t(p[3]);
}

// Reads a 64-bit unsigned integer stored in big-endian byte order.
inline uint64_t readBE64(const uint8_t* p) {
    return (uint64_t(readBE32(p)) << 32) | uint64_t(readBE32(p + 4));
}

// Reads a 16-bit unsigned integer using the requested byte order.
inline uint16_t readU16(const uint8_t* p, bool bigEndian) {
    return bigEndian ? readBE16(p) : readLE16(p);
}

// Reads a 32-bit unsigned integer using the requested byte order.
inline uint32_t readU32(const uint8_t* p, bool bigEndian) {
    return bigEndian ? readBE32(p) : readLE32(p);
}

// Reads a 64-bit unsigned integer using the requested byte order.
inline uint64_t readU64(const uint8_t* p, bool bigEndian) {
    return bigEndian ? readBE64(p) : readLE64(p);
}

// Returns true for generic extensions (like .bin/.dat) that often hold non-audio data.
inline bool isAmbiguousAudioExtension(const std::string& ext) {
    static const std::unordered_set<std::string> ambiguous = {
        ".bin", ".dat", ".raw", ".data", ".res", ".arc", ".pak",
        ".img", ".str", ".cmp", ".lst", ".idx", ".tbl", ".txt",
        ".a", ".b", ".c", ".d", ".s", ".0", ".1", ".2"
    };
    return ambiguous.count(ext) > 0;
}

// Returns true if a file has a known, unambiguous audio extension worth probing.
inline bool shouldProbeAudioFile(const std::filesystem::path& vPath) {
    std::string ext = toLower(vPath.extension().string());
    if (ext.empty()) return false;
    if (GetSupportedAudioExtensions().count(ext) == 0) return false;
    return !isAmbiguousAudioExtension(ext);
}

// Returns true when audio metadata describes a valid, playable sound stream.
inline bool isPlayableAudio(const AudioMetadata& m) {
    return m.sampleRate > 0 && m.channels > 0 && m.numSamples > 0;
}

// Probes every playable subsong inside an archive file, reading directly from memory when possible.
inline void probeArchiveFileSubsongs(
    IArchivePlugin& archive,
    const std::string& virtualPath,
    const std::filesystem::path& tempDir,
    const std::function<void(int subsong, AudioMetadata&& meta)>& onPlayable) {
    const bool randomAccess = archive.supportsRandomAccess();
    std::filesystem::path diskPath;
    // Choose in-memory probing when random access is supported, otherwise probe the extracted file.
    auto probe = [&](int subsong) -> std::optional<AudioMetadata> {
        if (randomAccess) return ProbeAudio(archive, virtualPath, subsong);
        if (diskPath.empty()) return std::nullopt;
        return ProbeAudio(diskPath, subsong);
    };

    // Extract to disk first only for archives that cannot stream byte ranges directly.
    if (!randomAccess) {
        diskPath = archive.extractFile(virtualPath, tempDir);
        if (diskPath.empty()) return;
    }

    // Probe the default stream to determine whether the file contains multiple subsongs.
    auto info = probe(0);
    if (!info) return;

    const int subsongCount = info->subsongCount;
    if (subsongCount <= 1) {
        if (isPlayableAudio(*info)) onPlayable(0, std::move(*info));
        return;
    }

    // Emit subsong 1 from the initial probe, then probe subsongs 2..N.
    if (isPlayableAudio(*info)) onPlayable(1, std::move(*info));
    for (int s = 2; s <= subsongCount; ++s) {
        auto subInfo = probe(s);
        if (subInfo && isPlayableAudio(*subInfo)) {
            onPlayable(s, std::move(*subInfo));
        }
    }
}

// Copies a byte range into a hash-isolated temp file, deleting the partial file on error.
inline std::filesystem::path extractRangeToTempFile(
    const std::string& virtualPath,
    const std::filesystem::path& tempDir,
    const char* dirPrefix,
    uint64_t totalSize,
    const std::function<size_t(uint64_t offset, uint8_t* dst, size_t length)>& readRange) {
    // Create a unique subfolder based on the virtual path hash so same-named files don't collide.
    std::error_code ec;
    std::filesystem::path outDir = tempDir / (std::string(dirPrefix) + safeHashSubdir(virtualPath));
    std::filesystem::create_directories(outDir, ec);
    std::filesystem::path outPath = outDir / std::filesystem::path(virtualPath).filename();

    std::ofstream out(outPath, std::ios::binary);
    if (!out.is_open()) return {};

    // Stream the file in 64 KB chunks to avoid allocating the full file in RAM.
    uint64_t remaining = totalSize;
    uint64_t offset = 0;
    std::vector<uint8_t> buf(65536);
    while (remaining > 0) {
        size_t chunk = static_cast<size_t>(std::min<uint64_t>(remaining, buf.size()));
        size_t got = readRange(offset, buf.data(), chunk);
        if (got == 0) {
            out.close();
            std::filesystem::remove(outPath, ec);
            return {};
        }
        out.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(got));
        if (!out.good()) {
            out.close();
            std::filesystem::remove(outPath, ec);
            return {};
        }
        offset += got;
        remaining -= got;
    }

    out.close();
    return outPath;
}

// Reads an entire disk file into a byte vector if its size is within [minSize, maxSize].
inline bool readFileToVector(const std::filesystem::path& path,
                             size_t minSize,
                             size_t maxSize,
                             std::vector<uint8_t>& out) {
    std::error_code ec;
    uint64_t fSize = std::filesystem::file_size(path, ec);
    if (ec || fSize < minSize || fSize > maxSize) return false;

    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return false;

    out.resize(static_cast<size_t>(fSize));
    f.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size()));
    return f.gcount() == static_cast<std::streamsize>(out.size());
}

// Reads an entire random-access archive file into a byte vector if its size is within [minSize, maxSize].
inline bool readArchiveFileToVector(IArchivePlugin& archive,
                                    const std::string& virtualPath,
                                    size_t minSize,
                                    size_t maxSize,
                                    std::vector<uint8_t>& out) {
    if (!archive.supportsRandomAccess()) return false;
    uint64_t fSize = archive.getFileSize(virtualPath);
    if (fSize < minSize || fSize > maxSize) return false;

    out.resize(static_cast<size_t>(fSize));
    return archive.readFileRange(virtualPath, 0, out.data(), out.size()) == out.size();
}

} // namespace vgmb::internal
