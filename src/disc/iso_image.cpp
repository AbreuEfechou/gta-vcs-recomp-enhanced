#include "iso_image.h"

#include "chd_reader.h"

#include <algorithm>
#include <cstring>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace vcs
{
    namespace
    {
        uint32_t le32(const uint8_t *p)
        {
            return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
        }
    }

    IsoImage::IsoImage() = default;

    IsoImage::~IsoImage()
    {
        close();
    }

    std::string IsoImage::normalizePath(std::string_view path)
    {
        if (path.size() >= 7 && (path.substr(0, 7) == "cdrom0:" || path.substr(0, 7) == "CDROM0:"))
        {
            path.remove_prefix(7);
        }
        std::string out;
        out.reserve(path.size());
        for (char c : path)
        {
            if (c == ';')
            {
                break;
            }
            if (c == '\\')
            {
                c = '/';
            }
            if (c == '/' && (out.empty() || out.back() == '/'))
            {
                continue;
            }
            if (c >= 'a' && c <= 'z')
            {
                c = static_cast<char>(c - 'a' + 'A');
            }
            out.push_back(c);
        }
        while (!out.empty() && out.back() == '/')
        {
            out.pop_back();
        }
        return out;
    }

    bool IsoImage::open(const std::filesystem::path &path)
    {
        close();
#if defined(_WIN32)
        HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                  FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS, nullptr);
        if (file == INVALID_HANDLE_VALUE)
        {
            m_error = "cannot open " + path.string();
            return false;
        }
        LARGE_INTEGER size{};
        GetFileSizeEx(file, &size);
        HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!mapping)
        {
            CloseHandle(file);
            m_error = "cannot map " + path.string();
            return false;
        }
        void *view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
        if (!view)
        {
            CloseHandle(mapping);
            CloseHandle(file);
            m_error = "cannot map view of " + path.string();
            return false;
        }
        m_file = file;
        m_mapping = mapping;
        m_data = static_cast<const uint8_t *>(view);
        m_mappedSize = static_cast<uint64_t>(size.QuadPart);
#else
        int fd = ::open(path.c_str(), O_RDONLY);
        if (fd < 0)
        {
            m_error = "cannot open " + path.string();
            return false;
        }
        struct stat st{};
        fstat(fd, &st);
        void *view = mmap(nullptr, st.st_size, PROT_READ, MAP_SHARED, fd, 0);
        ::close(fd);
        if (view == MAP_FAILED)
        {
            m_error = "cannot map " + path.string();
            return false;
        }
        m_data = static_cast<const uint8_t *>(view);
        m_mappedSize = static_cast<uint64_t>(st.st_size);
#endif

        m_imageSize = m_mappedSize;
        if (ChdReader::isChd(m_data, m_mappedSize))
        {
            m_chd = std::make_unique<ChdReader>();
            if (!m_chd->open(m_data, m_mappedSize, m_error))
            {
                close();
                return false;
            }
            m_imageSize = m_chd->logicalSize();
        }
        m_size = m_imageSize;

        uint8_t pvd[kSectorSize];
        if (m_size < 17 * kSectorSize || !readImage(16ull * kSectorSize, sizeof(pvd), pvd))
        {
            m_error = "image too small or unreadable";
            close();
            return false;
        }
        if (pvd[0] != 1 || std::memcmp(pvd + 1, "CD001", 5) != 0)
        {
            m_error = "not an ISO 9660 image";
            close();
            return false;
        }
        const uint8_t *root = pvd + 156;
        if (!indexDirectory(le32(root + 2), le32(root + 10), "", 0))
        {
            close();
            return false;
        }
        return true;
    }

    bool IsoImage::indexDirectory(uint32_t lba, uint32_t size, const std::string &prefix, int depth)
    {
        const uint64_t start = uint64_t(lba) * kSectorSize;
        if (depth > 16 || size > (16u << 20) || start + size > m_imageSize)
        {
            m_error = "corrupt directory tree";
            return false;
        }
        std::vector<uint8_t> bytes((size_t(size) + kSectorSize - 1) / kSectorSize * kSectorSize);
        if (!readImage(start, bytes.size(), bytes.data()))
        {
            m_error = "cannot read a directory of the disc";
            return false;
        }
        const uint8_t *dir = bytes.data();
        Children &kids = m_children[normalizePath(prefix)];
        uint32_t pos = 0;
        while (pos < size)
        {
            const uint8_t length = dir[pos];
            if (length == 0)
            {
                // Records never cross a sector boundary; zero means skip to the next sector.
                pos = (pos / kSectorSize + 1) * kSectorSize;
                continue;
            }
            const uint8_t *rec = dir + pos;
            const uint64_t record = start + pos;
            pos += length;
            const uint8_t nameLen = rec[32];
            if (nameLen == 1 && (rec[33] == 0 || rec[33] == 1))
            {
                continue; // "." and ".."
            }
            std::string name(reinterpret_cast<const char *>(rec + 33), nameLen);
            if (const size_t semi = name.find(';'); semi != std::string::npos)
                name.resize(semi);
            IsoEntry entry;
            entry.record = record;
            entry.lba = le32(rec + 2);
            entry.size = le32(rec + 10);
            entry.isDirectory = (rec[25] & 2) != 0;
            const std::string full = normalizePath(prefix.empty() ? name : prefix + "/" + name);
            m_entries[full] = entry;
            kids.emplace_back(name, entry);
            if (entry.isDirectory && !indexDirectory(entry.lba, entry.size, full, depth + 1))
            {
                return false;
            }
        }
        return true;
    }

    void IsoImage::close()
    {
#if defined(_WIN32)
        if (m_data)
        {
            UnmapViewOfFile(m_data);
        }
        if (m_mapping)
        {
            CloseHandle(static_cast<HANDLE>(m_mapping));
        }
        if (m_file)
        {
            CloseHandle(static_cast<HANDLE>(m_file));
        }
#else
        if (m_data)
        {
            munmap(const_cast<uint8_t *>(m_data), m_mappedSize);
        }
#endif
        m_data = nullptr;
        m_mapping = nullptr;
        m_file = nullptr;
        m_size = 0;
        m_imageSize = 0;
        m_mappedSize = 0;
        m_chd.reset();
        m_overlays.clear();
        m_entries.clear();
        m_children.clear();
    }

    const IsoImage::Children *IsoImage::children(std::string_view dirPath) const
    {
        auto it = m_children.find(normalizePath(dirPath));
        return it == m_children.end() ? nullptr : &it->second;
    }

    bool IsoImage::find(std::string_view path, IsoEntry &out) const
    {
        auto it = m_entries.find(normalizePath(path));
        if (it == m_entries.end())
        {
            return false;
        }
        out = it->second;
        return true;
    }

    bool IsoImage::readImage(uint64_t offset, size_t byteCount, void *dst) const
    {
        if (!m_data || offset >= m_imageSize)
        {
            std::memset(dst, 0, byteCount);
            return false;
        }
        const uint64_t available = m_imageSize - offset;
        const size_t n = available < byteCount ? static_cast<size_t>(available) : byteCount;
        bool ok = true;
        if (m_chd)
        {
            ok = m_chd->read(offset, n, dst);
            if (!ok)
                std::memset(dst, 0, n);
        }
        else
            std::memcpy(dst, m_data + offset, n);
        if (n < byteCount)
        {
            std::memset(static_cast<uint8_t *>(dst) + n, 0, byteCount - n);
            return false;
        }
        return ok;
    }

    bool IsoImage::readBytes(uint64_t offset, size_t byteCount, void *dst) const
    {
        if (m_overlays.empty())
            return readImage(offset, byteCount, dst);
        uint8_t *out = static_cast<uint8_t *>(dst);
        const uint64_t end = offset + byteCount;
        bool ok = m_data && end <= m_size;
        // the disc's own bytes where it has any, then the replaced ones over them
        const size_t real = offset < m_imageSize ? static_cast<size_t>(std::min<uint64_t>(byteCount, m_imageSize - offset)) : 0;
        if (real)
            ok = readImage(offset, real, out) && ok;
        std::memset(out + real, 0, byteCount - real);
        for (const Overlay &o : m_overlays)
        {
            const uint64_t from = std::max(offset, o.offset), to = std::min<uint64_t>(end, o.offset + o.bytes.size());
            if (from < to)
                std::memcpy(out + (from - offset), o.bytes.data() + (from - o.offset), static_cast<size_t>(to - from));
        }
        return ok;
    }

    bool IsoImage::readSectors(uint32_t lba, uint32_t count, void *dst) const
    {
        return readBytes(uint64_t(lba) * kSectorSize, size_t(count) * kSectorSize, dst);
    }

    void IsoImage::overlay(uint64_t offset, std::vector<uint8_t> bytes)
    {
        m_overlays.push_back({offset, std::move(bytes)});
    }

    bool IsoImage::replaceFile(std::string_view path, std::vector<uint8_t> data)
    {
        const std::string key = normalizePath(path);
        const auto it = m_entries.find(key);
        if (it == m_entries.end() || it->second.isDirectory || data.size() > 0x7FFFFFFFu)
            return false;
        IsoEntry &entry = it->second;
        const auto sectors = [](uint64_t bytes) { return (bytes + kSectorSize - 1) / kSectorSize; };
        const uint32_t size = static_cast<uint32_t>(data.size());
        const uint64_t needed = sectors(size), had = sectors(entry.size);
        uint32_t lba = entry.lba;
        if (needed > had)
        {
            lba = totalSectors();
            m_size = (uint64_t(lba) + needed) * kSectorSize;
            // the volume's size in the primary volume descriptor, both byte orders
            std::vector<uint8_t> volume(8);
            const uint32_t total = totalSectors();
            for (int i = 0; i < 4; ++i)
                volume[i] = volume[7 - i] = static_cast<uint8_t>(total >> (8 * i));
            overlay(16ull * kSectorSize + 80, std::move(volume));
        }
        data.resize(static_cast<size_t>(std::max(needed, had) * kSectorSize), 0);
        overlay(uint64_t(lba) * kSectorSize, std::move(data));

        // ISO 9660 directory record: +2 the sector, +10 the size, each little then big endian
        std::vector<uint8_t> record(16);
        for (int i = 0; i < 4; ++i)
        {
            record[i] = record[7 - i] = static_cast<uint8_t>(lba >> (8 * i));
            record[8 + i] = record[15 - i] = static_cast<uint8_t>(size >> (8 * i));
        }
        overlay(entry.record + 2, std::move(record));
        entry.lba = lba;
        entry.size = size;

        const size_t slash = key.rfind('/');
        const std::string parent = slash == std::string::npos ? std::string() : key.substr(0, slash);
        const std::string leaf = slash == std::string::npos ? key : key.substr(slash + 1);
        if (auto kids = m_children.find(parent); kids != m_children.end())
            for (auto &[name, child] : kids->second)
                if (normalizePath(name) == leaf)
                    child = entry;
        return true;
    }
}
