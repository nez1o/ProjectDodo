// ExeFS mods, as an emulator loads them: <game folder>/mods/<mod>/exefs/ of the mods config.ini's game.mods turns on
// (the same list, and the same order, as the RomFS mods).
//   *.ips      IPS / IPS32 patches named after the build id of the module they change (Atmosphere, yuzu, Eden)
//   *.pchtxt   IPSwitch text patches (@nsobid-<build id>, @flag offset_shift, @enabled / @disabled / @stop)
//   subsdk1..9 plugin modules (exlaunch, Skyline): recompiled with the game's modules and loaded with them
//   main.npdm  the Switch's permissions for the process: not needed here, left alone
// The patches go into the modules' images before they are recompiled, and into analysis/<module>.bin, so the code
// and the data the player loads are both the patched ones. A mod listed first wins where two change the same bytes.
#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace prep::exefs_mods {

struct BytePatch {
    uint64_t offset = 0;         // in the module's image (text at 0, as analysis/<module>.bin)
    std::vector<uint8_t> bytes;
    std::string from;            // "<mod>/<file>", for the log
};

// A plugin module: an NSO a mod adds beside the game's own (exlaunch and Skyline mods are subsdk1..subsdk9). It is
// recompiled like the game's modules and loaded between subsdk0 and sdk, as Horizon's loader orders them.
struct Plugin {
    std::string mod;   // the mod's folder name
    std::string name;  // subsdk1..subsdk9
    std::filesystem::path path;
};

struct Found {
    std::vector<std::string> mods;                            // enabled mods with ExeFS files, in game.mods order
    std::map<std::string, std::vector<BytePatch>> patches;    // module name -> its patches, lowest priority first
    std::vector<Plugin> plugins;                              // by name (subsdk1 first); one per name, first mod wins
    std::vector<std::filesystem::path> code_lists;            // <mod>/exefs/dodo_code.tsv of the enabled mods
    std::vector<std::string> notes;                           // what was taken and what was left, for the log
    std::string fingerprint;                                  // "none" without ExeFS patches
};

// modules: name -> build id (32 upper-case hex digits) of the game's own modules (main, sdk, subsdk0)
Found collect(const std::filesystem::path& game_folder, const std::map<std::string, std::string>& modules);

// The patches of `module` written into its image (lowest priority first, so the first listed mod wins).
// Returns the number of bytes changed; a patch past the image's end is left out (and counted in *skipped).
uint64_t apply(const Found& f, const std::string& module, std::vector<uint8_t>& image, size_t* skipped = nullptr);

// The code journal the player keeps (.import/mod_code.tsv, runtime/src/mod_code.h): the words the mods' code wrote
// into code while the game ran, and the addresses calls reached that had no function. The next preparation recompiles
// those places as dynamic sites (the word there decides what runs) and makes functions of those addresses.
struct Journal {
    std::map<std::string, std::map<uint64_t, std::set<uint32_t>>> words;  // module -> offset -> words (image's too)
    std::map<std::string, std::map<uint64_t, uint32_t>> image;            // module -> offset -> the image's word
    std::map<std::string, std::set<uint64_t>> entries;                    // module -> offsets
    std::string hash;                                                      // "" without a journal
};
// With `mods`: the enabled mods' own lists of such places too (<mod>/exefs/dodo_code.tsv, the journal's format), so
// that what a plugin changes only now and then (a feature turned off) is compiled in from the first preparation.
Journal read_journal(const std::filesystem::path& game_folder, const Found* mods = nullptr);
// The words the library's code knows (.import/mod_code_compiled.tsv), for the player to tell what is new.
bool write_compiled(const std::filesystem::path& game_folder, const Journal& j, std::string* error = nullptr);

// The fingerprint a preparation of this game folder would give now: its exefs/ modules' build ids, the enabled
// mods, and the code journal when there are plugins (what Runner::check computes; the launcher compares the two).
std::string current_fingerprint(const std::filesystem::path& game_folder);

// The fingerprint a library was built with: game/<platform>/mods.txt ("none" when the file is not there).
std::string library_fingerprint(const std::filesystem::path& game_folder, const std::string& platform);
bool write_library_fingerprint(const std::filesystem::path& game_folder, const std::string& platform, const Found& f,
                               std::string* error = nullptr);

}  // namespace prep::exefs_mods
