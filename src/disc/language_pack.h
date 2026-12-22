// Translations the player supplies (docs/LANGUAGES.md): a folder under translations/ whose files mirror the disc's
// (ENGLISH.GXT, PS2/GAME.DTZ, SPLASH/*.XTX), as PS2 fan translations are handed out to be copied into the .iso. The
// chosen one's files take the disc's place in memory (IsoImage::replaceFile); the image itself is never changed.
// Translations are not part of this project and are never committed or released (translations/ is ignored by git).
#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace vcs
{
    class IsoImage;

    struct LanguagePack
    {
        int id = 0;                 // the value of the game.language setting: the same for a language across starts
        std::string name;           // as the menu shows it, UTF-8
        std::filesystem::path root; // the folder that stands for the disc's root
    };

    // The packs in each of `directories` (a translations/ folder): one per subfolder, its root the folder in it (or
    // below, up to 3 levels) that holds a .GXT. The first pack of a language wins.
    std::vector<LanguagePack> findLanguagePacks(const std::vector<std::filesystem::path> &directories);

    // Replaces every file of the disc the pack has; returns how many.
    int applyLanguagePack(IsoImage &iso, const LanguagePack &pack);
}
