# Languages (translations the player supplies)

The port can show the game in another language using a PS2 fan translation: the loose files such translations are
handed out as, meant to be copied into the .iso. The port uses them in memory instead; the disc image (.iso or .chd) is
never changed.

Translations are other people's work and hold game data: `translations/` is ignored by git and is not part of releases.

## Installing one

1. Put the translation's folder, as it comes, in `translations/`: next to `vcs.exe`, in the source folder of a build,
   or in the data folder (`%LOCALAPPDATA%\VCSRecomp\translations`).
2. Start the game, press F2 → **Game** → **Language**, pick it and restart. (`vcs.ini`: `game.language=1` for PT-BR.)

A folder counts when it holds a `.GXT` file, itself or up to three folders below. That folder stands for the disc's
root: every file in it with the same path as a disc file replaces it (`ENGLISH.GXT` - the text the USA game loads -,
`PS2/GAME.DTZ` - the font with the accented letters -, `SPLASH/*.XTX` - the loading screens). Other files (read-me
texts) are left alone.

The name shown, and the number `vcs.ini` keeps, come from a tag in the folder's name (`PT-BR`, `ES-ES`, `ES-LA`,
`FR-FR`, `DE-DE`, `IT-IT`, or the English name of the language, as in `SPANISH`); any other folder is listed by its own
name. The table is `kLanguages` in `src/disc/language_pack.cpp`.

## Tried with

PT-BR, "Tradução PT-BR, 17-04-22" by SlowSoldier21 and WanntedReneggade (for SLUS-21590): 5 files.

## How it works

`vcs::IsoImage::replaceFile` (`src/disc/iso_image.cpp`): a file that fits in the original's sectors keeps them; a larger
one (PT-BR's `ENGLISH.GXT` and `GAME.DTZ`) gets new sectors after the end of the image. The ISO 9660 directory record
and the volume size are patched in the bytes read, so both the runtime's file lookup and the game's own reads see the
new place and size.

## Button prompts

With Enhancements → button prompts set, the port turns the control names in the game's text into icons
(`src/game/vcs_prompts.cpp`). It recognises phrases, so each language needs its own: English and PT-BR are there. A new
language's are its `C<n><ACTION>` texts (`prompts text C0PDLT` on the control channel prints one). Without them that
language shows the words, as the PS2 does.

## Not covered

The port's own menus (F2, F5) and the launcher are in English. The trainer takes vehicle, weapon and district names
from the game's text, so those follow the language.
