// See language_pack.h.
#include "language_pack.h"

#include "iso_image.h"

#include <algorithm>
#include <cstdio>
#include <fstream>

namespace vcs
{
    namespace
    {
        namespace fs = std::filesystem;

        std::string utf8(const fs::path &p)
        {
            const auto text = p.u8string();
            return std::string(text.begin(), text.end());
        }

        std::string upper(std::string s)
        {
            for (char &c : s)
                if (c >= 'a' && c <= 'z')
                    c = static_cast<char>(c - 'a' + 'A');
            return s;
        }

        struct Language
        {
            int id;
            const char *name;
            const char *tags[4]; // in the pack folder's name, upper case
        };
        // the ids are what vcs.ini keeps: never reuse one
        const Language kLanguages[] = {
            {1, "Portugu\xC3\xAAs (Brasil)", {"PT-BR", "PT_BR", "PTBR"}},
            {2, "Espa\xC3\xB1ol", {"ES-ES", "ES-LA", "SPANISH"}},
            {3, "Fran\xC3\xA7""ais", {"FR-FR", "FRENCH"}},
            {4, "Deutsch", {"DE-DE", "GERMAN"}},
            {5, "Italiano", {"IT-IT", "ITALIAN"}},
        };

        bool hasText(const fs::path &dir)
        {
            std::error_code ec;
            for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
                if (it->is_regular_file(ec) && upper(utf8(it->path().extension())) == ".GXT")
                    return true;
            return false;
        }

        std::vector<fs::path> subfolders(const fs::path &dir)
        {
            std::vector<fs::path> out;
            std::error_code ec;
            for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
                if (it->is_directory(ec))
                    out.push_back(it->path());
            std::sort(out.begin(), out.end());
            return out;
        }

        fs::path textRoot(const fs::path &dir, int depth)
        {
            if (hasText(dir))
                return dir;
            if (depth > 0)
                for (const fs::path &sub : subfolders(dir))
                    if (fs::path root = textRoot(sub, depth - 1); !root.empty())
                        return root;
            return {};
        }
    }

    std::vector<LanguagePack> findLanguagePacks(const std::vector<fs::path> &directories)
    {
        std::vector<LanguagePack> packs;
        const auto taken = [&](int id) {
            return std::any_of(packs.begin(), packs.end(), [&](const LanguagePack &p) { return p.id == id; });
        };
        for (const fs::path &directory : directories)
            for (const fs::path &folder : subfolders(directory))
            {
                LanguagePack pack;
                pack.root = textRoot(folder, 3);
                if (pack.root.empty())
                    continue;
                pack.name = utf8(folder.filename());
                const std::string name = upper(pack.name);
                for (const Language &language : kLanguages)
                    for (const char *tag : language.tags)
                        if (!pack.id && tag && name.find(tag) != std::string::npos)
                        {
                            pack.id = language.id;
                            pack.name = language.name;
                        }
                if (!pack.id) // another language: an id from the folder's name, shown by it
                {
                    uint32_t hash = 2166136261u;
                    for (unsigned char c : name)
                        hash = (hash ^ c) * 16777619u;
                    pack.id = 100 + static_cast<int>(hash % 1000000u);
                }
                if (!taken(pack.id))
                    packs.push_back(std::move(pack));
            }
        return packs;
    }

    int applyLanguagePack(IsoImage &iso, const LanguagePack &pack)
    {
        int replaced = 0;
        std::error_code ec;
        for (fs::recursive_directory_iterator it(pack.root, ec), end; !ec && it != end; it.increment(ec))
        {
            if (!it->is_regular_file(ec))
                continue;
            const std::string path = utf8(it->path().lexically_relative(pack.root));
            IsoEntry entry;
            if (!iso.find(path, entry) || entry.isDirectory)
                continue; // a readme and such
            const uintmax_t size = it->file_size(ec);
            if (ec || size > (64u << 20))
                continue;
            std::vector<uint8_t> data(static_cast<size_t>(size));
            std::ifstream file(it->path(), std::ios::binary);
            file.read(reinterpret_cast<char *>(data.data()), static_cast<std::streamsize>(data.size()));
            if (!file || !iso.replaceFile(path, std::move(data)))
            {
                std::fprintf(stderr, "[language] could not use %s\n", utf8(it->path()).c_str());
                continue;
            }
            ++replaced;
        }
        return replaced;
    }
}
