// Read-only access to a CHD disc image (MAME's compressed format, version 5) of a PS2 DVD, as `chdman createdvd`
// writes it: 2048-byte units, compressed in hunks with LZMA, deflate (zlib), Huffman or FLAC. Written here from the
// format, like the movies' MPEG-2 decoder: no library to download. CD-type CHDs (createcd), parent (delta) CHDs and
// Zstandard are refused with a message. tools/chd.py is the same reader for the build tools.
#pragma once

#include <cstddef>
#include <cstdint>
#include <list>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace vcs
{
    class ChdReader
    {
    public:
        static bool isChd(const uint8_t *file, uint64_t size);

        // `file` is the whole CHD (memory-mapped by the caller, kept alive while the reader is used).
        bool open(const uint8_t *file, uint64_t size, std::string &error);

        uint64_t logicalSize() const { return m_logical; }

        // Copies byteCount bytes of the disc from `offset`. False if out of range or a hunk doesn't decode. Any thread.
        bool read(uint64_t offset, size_t byteCount, void *dst) const;

    private:
        struct Hunk
        {
            uint64_t offset = 0; // in the file; for a "self" hunk, the hunk it repeats
            uint32_t length = 0;
            uint16_t crc = 0;
            uint8_t type = 0;
        };

        bool readMap(uint64_t mapOffset, std::string &error);
        bool decodeHunk(uint32_t index, uint8_t *out) const;
        const uint8_t *cachedHunk(uint32_t index) const;       // null if not cached; m_mutex held
        void keepHunk(uint32_t index, const uint8_t *data) const; // m_mutex held

        const uint8_t *m_file = nullptr;
        uint64_t m_fileSize = 0;
        uint64_t m_logical = 0;
        uint32_t m_hunkBytes = 0;
        uint32_t m_codecs[4] = {};
        std::vector<Hunk> m_map;

        // the last hunks used (streaming reads a hunk in several pieces; the game re-reads models and textures)
        mutable std::mutex m_mutex;
        mutable std::list<std::pair<uint32_t, std::vector<uint8_t>>> m_cache; // newest first
        mutable std::unordered_map<uint32_t, decltype(m_cache)::iterator> m_cached;
    };
}
