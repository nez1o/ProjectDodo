// ExeFS mods (exefs_mods.h): which enabled mods change the game's code, and how.
#include "exefs_mods.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>

namespace prep::exefs_mods {

namespace fs = std::filesystem;

namespace {

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) a++;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) b--;
    return s.substr(a, b - a);
}

std::string lower(std::string s) {
    for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string upper(std::string s) {
    for (char& c : s) c = char(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

std::string utf8(const fs::path& p) {
    const auto s = p.u8string();
    return std::string(s.begin(), s.end());
}

fs::path u8path(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }

bool read_file(const fs::path& p, std::string& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return true;
}

// A build id as files name it: hex, 16 to 32 bytes (a GNU build id has 20, the NSO header keeps 32, zero padded; the
// probe gives the first 16). Compared on those first 16 bytes.
std::string bid_key(std::string hex) {
    hex = upper(trim(hex));
    hex.resize(32, '0');
    return hex;
}

bool is_hex(const std::string& s) {
    if (s.empty()) return false;
    for (char c : s)
        if (!std::isxdigit(static_cast<unsigned char>(c))) return false;
    return true;
}

// config.ini's game.mods ([game] mods = a, b): the order is the priority, first wins (as the RomFS mods).
std::vector<std::string> enabled_mods(const fs::path& game_folder) {
    std::string text;
    if (!read_file(game_folder / "config.ini", text)) return {};
    std::istringstream in(text);
    std::string line, section, value;
    bool found = false;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        if (line.front() == '[' && line.back() == ']') {
            section = trim(line.substr(1, line.size() - 2));
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim(line.substr(0, eq));
        if (!section.empty() && k.find('.') == std::string::npos) k = section + "." + k;
        if (k == "game.mods") value = trim(line.substr(eq + 1)), found = true;
    }
    std::vector<std::string> out;
    if (!found) return out;
    std::set<std::string> seen;
    std::stringstream ss(value);
    std::string id;
    while (std::getline(ss, id, ',')) {
        id = trim(id);
        if (id.empty() || id == "." || id == ".." || id.find('/') != std::string::npos ||
            id.find('\\') != std::string::npos)
            continue;
        if (seen.insert(id).second) out.push_back(id);
    }
    return out;
}

// A folder's child named `name` in any case (exefs, ExeFS).
fs::path child_nocase(const fs::path& dir, const std::string& name) {
    std::error_code ec;
    if (fs::is_directory(dir / name, ec)) return dir / name;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
        if (it->is_directory(ec) && lower(utf8(it->path().filename())) == name) return it->path();
    return {};
}

struct RawPatch {
    uint64_t file_offset;  // IPS: from the start of the NSO as loaded (its 0x100-byte header first)
    std::vector<uint8_t> bytes;
};

// IPS ("PATCH", 24-bit offsets, "EOF") and IPS32 ("IPS32", 32-bit offsets, "EEOF"), with RLE records.
bool parse_ips(const std::string& d, std::vector<RawPatch>& out, std::string& why) {
    const bool ips32 = d.compare(0, 5, "IPS32") == 0;
    if (!ips32 && d.compare(0, 5, "PATCH") != 0) return why = "not an IPS patch", false;
    const size_t w = ips32 ? 4 : 3;
    size_t p = 5;
    auto u = [&](size_t at, size_t n) {
        uint64_t v = 0;
        for (size_t k = 0; k < n; k++) v = v << 8 | uint8_t(d[at + k]);
        return v;
    };
    for (;;) {
        if (p + w > d.size()) return why = "cut short (no EOF)", false;
        if (ips32 ? d.compare(p, 4, "EEOF") == 0 : d.compare(p, 3, "EOF") == 0) return true;
        if (p + w + 2 > d.size()) return why = "cut short", false;
        const uint64_t off = u(p, w);
        const size_t size = size_t(u(p + w, 2));
        p += w + 2;
        RawPatch r{off, {}};
        if (size == 0) {  // RLE: count, value
            if (p + 3 > d.size()) return why = "cut short (RLE)", false;
            r.bytes.assign(size_t(u(p, 2)), uint8_t(d[p + 2]));
            p += 3;
        } else {
            if (p + size > d.size()) return why = "cut short (data)", false;
            r.bytes.assign(d.begin() + std::ptrdiff_t(p), d.begin() + std::ptrdiff_t(p + size));
            p += size;
        }
        if (!r.bytes.empty()) out.push_back(std::move(r));
    }
}

// IPSwitch text (as yuzu and Eden read it): "@nsobid-<id>", "@flag offset_shift <n>", "@enabled", "@disabled",
// "@stop", and "<offset> <hex bytes>" or "<offset> \"string\"" lines in the enabled sections. The offsets are the
// IPS ones (from the NSO's start) minus offset_shift.
bool parse_pchtxt(const std::string& text, std::string& nsobid, std::vector<RawPatch>& out, std::string& why) {
    std::istringstream in(text);
    std::string raw;
    bool enabled = false;
    int64_t shift = 0;
    size_t lineno = 0;
    while (std::getline(in, raw)) {
        lineno++;
        std::string line = raw;
        // comments, but not inside a string
        bool quoted = false;
        for (size_t k = 0; k + 1 < line.size(); k++) {
            if (line[k] == '"' && (k == 0 || line[k - 1] != '\\')) quoted = !quoted;
            if (!quoted && line[k] == '/' && line[k + 1] == '/') {
                line.resize(k);
                break;
            }
        }
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        if (line[0] == '@') {
            std::string l = lower(line);
            if (l.rfind("@nsobid-", 0) == 0) nsobid = trim(line.substr(8));
            else if (l == "@enabled") enabled = true;
            else if (l == "@disabled") enabled = false;
            else if (l == "@stop") break;
            else if (l.rfind("@flag", 0) == 0) {
                std::istringstream fl(line.substr(5));
                std::string name, value;
                fl >> name >> value;
                if (lower(name) == "offset_shift" && !value.empty()) shift = std::strtoll(value.c_str(), nullptr, 0);
            }
            continue;
        }
        if (!enabled) continue;
        size_t sp = 0;
        while (sp < line.size() && !std::isspace(static_cast<unsigned char>(line[sp]))) sp++;
        const std::string offs = line.substr(0, sp), rest = trim(line.substr(sp));
        if (!is_hex(offs) || rest.empty()) {
            why = "line " + std::to_string(lineno) + " is not a patch: " + line;
            return false;
        }
        RawPatch r{uint64_t(int64_t(std::stoull(offs, nullptr, 16)) + shift), {}};
        if (rest[0] == '"') {
            for (size_t k = 1; k < rest.size() && rest[k] != '"'; k++) {
                char c = rest[k];
                if (c == '\\' && k + 1 < rest.size()) {
                    char e = rest[++k];
                    c = e == 'n' ? '\n' : e == 'r' ? '\r' : e == 't' ? '\t' : e == '0' ? '\0' : e == 'a' ? '\a' :
                        e == 'b' ? '\b' : e == 'f' ? '\f' : e == 'v' ? '\v' : e;
                }
                r.bytes.push_back(uint8_t(c));
            }
        } else {
            std::string hex;
            for (char c : rest)
                if (!std::isspace(static_cast<unsigned char>(c))) hex += c;
            if (!is_hex(hex) || hex.size() % 2) {
                why = "line " + std::to_string(lineno) + ": not whole hex bytes: " + line;
                return false;
            }
            for (size_t k = 0; k < hex.size(); k += 2) r.bytes.push_back(uint8_t(std::stoul(hex.substr(k, 2), nullptr, 16)));
        }
        if (!r.bytes.empty()) out.push_back(std::move(r));
    }
    return true;
}

bool is_nso(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    char m[4] = {};
    return f.read(m, 4) && std::string(m, 4) == "NSO0";
}

uint64_t fnv1a(const std::string& s) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned char c : s) h = (h ^ c) * 0x100000001b3ull;
    return h;
}

std::string hex_bytes(const std::vector<uint8_t>& b) {
    static const char* x = "0123456789abcdef";
    std::string s;
    for (uint8_t v : b) s += x[v >> 4], s += x[v & 15];
    return s;
}

std::string hexu(uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof b, "%llx", static_cast<unsigned long long>(v));
    return b;
}

}  // namespace

Found collect(const fs::path& game_folder, const std::map<std::string, std::string>& modules) {
    Found f;
    std::map<std::string, std::string> by_bid;  // bid_key -> module
    for (const auto& [name, bid] : modules) by_bid[bid_key(bid)] = name;
    auto module_of = [&](const std::string& bid) -> std::string {
        auto it = by_bid.find(bid_key(bid));
        return it == by_bid.end() ? "" : it->second;
    };
    // per module, the patches of each mod in game.mods order (mod index 0 wins)
    struct Taken {
        size_t mod;
        BytePatch p;
    };
    std::map<std::string, std::vector<Taken>> taken;
    const std::vector<std::string> mods = enabled_mods(game_folder);
    for (size_t mi = 0; mi < mods.size(); mi++) {
        const std::string& id = mods[mi];
        const fs::path dir = game_folder / "mods" / u8path(id);
        const fs::path ex = child_nocase(dir, "exefs");
        if (ex.empty()) continue;
        std::vector<fs::path> files;
        std::error_code ec;
        for (fs::directory_iterator it(ex, ec), end; !ec && it != end; it.increment(ec))
            if (it->is_regular_file(ec)) files.push_back(it->path());
        std::sort(files.begin(), files.end());
        bool any = false;
        for (const fs::path& p : files) {
            const std::string name = utf8(p.filename()), lname = lower(name), from = id + "/" + utf8(ex.filename()) + "/" + name;
            const std::string ext = lower(utf8(p.extension())), stem = utf8(p.stem());
            std::string data, why;
            std::vector<RawPatch> raw;
            std::string target, bid;
            if (ext == ".ips") {
                if (!read_file(p, data)) {
                    f.notes.push_back(from + ": cannot be read, left out");
                    continue;
                }
                if (!is_hex(stem)) {
                    f.notes.push_back(from + ": the name is not a build id, left out");
                    continue;
                }
                if (!parse_ips(data, raw, why)) {
                    f.notes.push_back(from + ": " + why + ", left out");
                    continue;
                }
                bid = stem;
            } else if (ext == ".pchtxt") {
                if (!read_file(p, data)) {
                    f.notes.push_back(from + ": cannot be read, left out");
                    continue;
                }
                if (!parse_pchtxt(data, bid, raw, why)) {
                    f.notes.push_back(from + ": " + why + ", left out");
                    continue;
                }
                if (bid.empty()) {
                    f.notes.push_back(from + ": no @nsobid line, left out");
                    continue;
                }
            } else if (lname == "dodo_code.tsv") {
                f.code_lists.push_back(p);
                f.notes.push_back(from + ": the places in code this mod changes while the game runs");
                continue;
            } else if (lname == "main.npdm") {
                f.notes.push_back(from + ": the Switch's process permissions, not needed here");
                continue;
            } else if (is_nso(p)) {
                if (lname.rfind("subsdk", 0) == 0 && lname != "subsdk0" && lname.size() == 7 && std::isdigit(
                        static_cast<unsigned char>(lname[6]))) {
                    auto same = std::find_if(f.plugins.begin(), f.plugins.end(), [&](const Plugin& q) { return q.name == lname; });
                    if (same != f.plugins.end()) {
                        f.notes.push_back(from + ": " + same->mod + " (listed first) has a " + lname + " too: left out");
                    } else {
                        f.plugins.push_back({id, lname, p});
                        f.notes.push_back(from + ": a plugin module, loaded as " + lname);
                    }
                } else {
                    f.notes.push_back(from + ": replaces the game's own " + name + ", which is not supported: left out");
                }
                any = true;
                continue;
            } else {
                f.notes.push_back(from + ": not an ExeFS mod file, left alone");
                continue;
            }
            target = module_of(bid);
            if (target.empty()) {
                f.notes.push_back(from + ": for build id " + upper(bid) + ", which none of this game's modules has " +
                                  "(another version of the game?), left out");
                continue;
            }
            size_t bytes = 0, header = 0;
            for (RawPatch& r : raw) {
                // IPS offsets count the NSO's 0x100-byte header: what falls in it changes nothing loaded
                if (r.file_offset + r.bytes.size() <= 0x100) {
                    header++;
                    continue;
                }
                if (r.file_offset < 0x100) {
                    r.bytes.erase(r.bytes.begin(), r.bytes.begin() + std::ptrdiff_t(0x100 - r.file_offset));
                    r.file_offset = 0x100;
                }
                bytes += r.bytes.size();
                taken[target].push_back({mi, BytePatch{r.file_offset - 0x100, std::move(r.bytes), from}});
            }
            f.notes.push_back(from + ": " + std::to_string(raw.size() - header) + " patches (" + std::to_string(bytes) +
                              " bytes) for " + target + (header ? ", " + std::to_string(header) + " in the header left out" : ""));
            any = true;
        }
        if (any) f.mods.push_back(id);
    }
    // Lowest priority first (the last mod in game.mods), so a mod listed earlier overwrites it; overlaps are noted.
    std::string canon;
    for (auto& [module, list] : taken) {
        std::stable_sort(list.begin(), list.end(), [](const Taken& a, const Taken& b) { return a.mod > b.mod; });
        std::map<uint64_t, std::pair<size_t, uint8_t>> owner;  // byte -> (mod, value)
        std::set<std::pair<size_t, size_t>> clash;
        for (const Taken& t : list) {
            for (size_t k = 0; k < t.p.bytes.size(); k++) {
                auto [it, fresh] = owner.try_emplace(t.p.offset + k, t.mod, t.p.bytes[k]);
                if (!fresh) {
                    if (it->second.first != t.mod && it->second.second != t.p.bytes[k])
                        clash.insert({std::min(it->second.first, t.mod), std::max(it->second.first, t.mod)});
                    it->second = {t.mod, t.p.bytes[k]};
                }
            }
            f.patches[module].push_back(t.p);
        }
        for (auto [a, b] : clash)
            f.notes.push_back(module + ": " + mods[a] + " and " + mods[b] + " change the same code differently: " + mods[a] +
                              " (listed first) wins");
        canon += module + ":";
        for (const BytePatch& p : f.patches[module]) canon += hexu(p.offset) + "=" + hex_bytes(p.bytes) + ";";
        canon += "\n";
    }
    std::sort(f.plugins.begin(), f.plugins.end(), [](const Plugin& a, const Plugin& b) { return a.name < b.name; });
    for (const Plugin& p : f.plugins) {
        std::string bytes;
        read_file(p.path, bytes);
        canon += "plugin:" + p.name + ":" + p.mod + ":" + std::to_string(bytes.size()) + ":" + hexu(fnv1a(bytes)) + "\n";
    }
    // the revision of how mods are recompiled: a library built by an older one is built again
    constexpr const char* kModsRevision = "exefs-mods r6";
    f.fingerprint = canon.empty() ? "none" : hexu(fnv1a(std::string(kModsRevision) + "\n" + canon));
    return f;
}

uint64_t apply(const Found& f, const std::string& module, std::vector<uint8_t>& image, size_t* skipped) {
    uint64_t changed = 0;
    size_t left = 0;
    auto it = f.patches.find(module);
    if (it != f.patches.end())
        for (const BytePatch& p : it->second) {
            if (p.offset + p.bytes.size() > image.size()) {
                left++;
                continue;
            }
            for (size_t k = 0; k < p.bytes.size(); k++)
                if (image[p.offset + k] != p.bytes[k]) image[p.offset + k] = p.bytes[k], changed++;
        }
    if (skipped) *skipped = left;
    return changed;
}

Journal read_journal(const fs::path& game_folder, const Found* mods) {
    Journal j;
    std::string text, more;
    read_file(game_folder / ".import" / "mod_code.tsv", text);
    if (mods)
        for (const fs::path& p : mods->code_lists)
            if (read_file(p, more)) text += "\n" + more;
    if (text.empty()) return j;
    std::istringstream in(text);
    std::string line, canon;
    std::set<std::string> lines;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#' || !lines.insert(line).second) continue;
        std::istringstream ls(line);
        std::string a, b, c, d;
        ls >> a >> b >> c >> d;
        try {
            if (a == "entry" && !b.empty() && is_hex(c)) {
                j.entries[b].insert(std::stoull(c, nullptr, 16));
            } else if (!a.empty() && is_hex(b) && is_hex(c)) {
                const uint64_t off = std::stoull(b, nullptr, 16);
                j.words[a][off].insert(uint32_t(std::stoul(c, nullptr, 16)));
                if (is_hex(d)) {
                    const uint32_t img = uint32_t(std::stoul(d, nullptr, 16));
                    j.image[a][off] = img;
                    j.words[a][off].insert(img);
                }
            }
        } catch (const std::exception&) {
        }
    }
    for (const std::string& l : lines) canon += l + "\n";  // sorted, so the order lines came in does not matter
    if (!canon.empty()) j.hash = hexu(fnv1a(canon));
    return j;
}

bool write_compiled(const fs::path& game_folder, const Journal& j, std::string* error) {
    const fs::path p = game_folder / ".import" / "mod_code_compiled.tsv";
    std::ofstream o(p, std::ios::binary | std::ios::trunc);
    o << "# The words of the code journal (mod_code.tsv) this game folder's library has as dynamic sites\n";
    for (const auto& [module, sites] : j.words)
        for (const auto& [off, ws] : sites)
            for (uint32_t w : ws) {
                char b[96];
                std::snprintf(b, sizeof b, "%s\t%llx\t%08x", module.c_str(), static_cast<unsigned long long>(off), w);
                o << b << "\n";
            }
    if (!o.flush()) {
        if (error) *error = "cannot write " + utf8(p);
        return false;
    }
    return true;
}

std::string current_fingerprint(const fs::path& game_folder) {
    std::map<std::string, std::string> bids;
    for (const char* m : {"main", "sdk", "subsdk0"}) {
        std::ifstream f(game_folder / "exefs" / m, std::ios::binary);
        uint8_t h[0x50];
        if (!f.read(reinterpret_cast<char*>(h), sizeof h) || std::memcmp(h, "NSO0", 4) != 0) continue;
        static const char* x = "0123456789ABCDEF";
        std::string id;
        for (int k = 0; k < 16; k++) id += x[h[0x40 + k] >> 4], id += x[h[0x40 + k] & 15];
        bids[m] = id;
    }
    Found f = collect(game_folder, bids);
    if (!f.plugins.empty())
        if (Journal j = read_journal(game_folder, &f); !j.hash.empty()) f.fingerprint += "+" + j.hash;
    return f.fingerprint;
}

std::string library_fingerprint(const fs::path& game_folder, const std::string& platform) {
    std::ifstream in(game_folder / "game" / u8path(platform) / "mods.txt");
    std::string id;
    if (!(in >> id)) return "none";
    return id;
}

bool write_library_fingerprint(const fs::path& game_folder, const std::string& platform, const Found& f,
                               std::string* error) {
    const fs::path p = game_folder / "game" / u8path(platform) / "mods.txt";
    std::ofstream o(p, std::ios::binary | std::ios::trunc);
    o << f.fingerprint << "\n";
    o << "# The ExeFS mods this library was built with (game.mods order, first wins):\n";
    for (const std::string& m : f.mods) o << "# " << m << "\n";
    for (const auto& [module, list] : f.patches) o << "# " << module << ": " << list.size() << " patches\n";
    for (const Plugin& p : f.plugins) o << "# plugin " << p.name << ": " << p.mod << "\n";
    if (!o.flush()) {
        if (error) *error = "cannot write " + utf8(p);
        return false;
    }
    return true;
}

}  // namespace prep::exefs_mods
