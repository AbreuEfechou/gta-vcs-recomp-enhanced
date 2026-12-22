// Read-only access to the user's PS2 disc image (ISO 9660, 2048-byte sectors), a plain .iso or a .chd of it
// (chd_reader.h). The file is memory-mapped once; reads of an .iso are plain memcpy, so the game's sector streaming
// costs nothing beyond page faults. Files can be replaced in memory (the language packs, language_pack.h): the image on
// disk is never written.
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace vcs
{
    class ChdReader;

    struct IsoEntry
    {
        uint32_t lba = 0;
        uint32_t size = 0;
        bool isDirectory = false;
        uint64_t record = 0; // the byte offset of its directory record in the image
    };

    class IsoImage
    {
    public:
        static constexpr uint32_t kSectorSize = 2048;

        IsoImage();
        ~IsoImage();
        IsoImage(const IsoImage &) = delete;
        IsoImage &operator=(const IsoImage &) = delete;

        // Maps the image and indexes every file. Returns false with error() set on failure.
        bool open(const std::filesystem::path &path);
        void close();
        bool isOpen() const { return m_data != nullptr; }
        const std::string &error() const { return m_error; }

        // Path lookup is case-insensitive, accepts '/' or '\', an optional
        // "cdrom0:" prefix, and a trailing ";1" version suffix.
        bool find(std::string_view path, IsoEntry &out) const;

        uint32_t totalSectors() const { return static_cast<uint32_t>(m_size / kSectorSize); }

        // Puts `data` in place of a file of the disc: its sectors when it fits in them, else new ones after the end of
        // the image; the directory record (read raw by the game too) says the new place and size. Before the image is
        // read by other threads. False when the disc has no such file.
        bool replaceFile(std::string_view path, std::vector<uint8_t> data);

        // Copies sectors [lba, lba+count) into dst. Out-of-range sectors are zero-filled
        // and make the call return false.
        bool readSectors(uint32_t lba, uint32_t count, void *dst) const;

        // Copies byteCount bytes starting at a byte offset into the image.
        bool readBytes(uint64_t offset, size_t byteCount, void *dst) const;

        const std::unordered_map<std::string, IsoEntry> &entries() const { return m_entries; }

        // Children of a directory in on-disc order (leaf name, entry). Null if not a directory.
        using Children = std::vector<std::pair<std::string, IsoEntry>>;
        const Children *children(std::string_view dirPath) const;

        static std::string normalizePath(std::string_view path);

    private:
        bool indexDirectory(uint32_t lba, uint32_t size, const std::string &prefix, int depth);
        // the image as it is on disk (no replaced files), zero-filled past its end
        bool readImage(uint64_t offset, size_t byteCount, void *dst) const;
        void overlay(uint64_t offset, std::vector<uint8_t> bytes);

        struct Overlay
        {
            uint64_t offset;
            std::vector<uint8_t> bytes;
        };

        const uint8_t *m_data = nullptr;
        uint64_t m_mappedSize = 0; // the file
        uint64_t m_imageSize = 0;  // the disc (the .iso: the file; a .chd: what it holds)
        uint64_t m_size = 0;       // the disc with the replaced files' new sectors
        std::unique_ptr<ChdReader> m_chd;
        std::vector<Overlay> m_overlays; // later ones win
        void *m_file = nullptr;
        void *m_mapping = nullptr;
        std::string m_error;
        std::unordered_map<std::string, IsoEntry> m_entries; // key: normalizePath()
        std::unordered_map<std::string, Children> m_children; // key: normalizePath() of the directory, "" = root
    };
}
