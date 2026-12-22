// Mod-list comparison for the connect-time mismatch warning (PKT_MODLIST).
// Pure CRT so prototest exercises the same code the plugin runs. A list is the
// text of Kenshi's data\mods.cfg: one active mod per line, in load order.
// shortcut: compares names and order only; add each .mod's size or hash if
// players hit desyncs from different versions of the same mod.
#ifndef KENSHICOOP_MODLIST_H
#define KENSHICOOP_MODLIST_H

#include <string>
#include <vector>
#include <cstdio>
#include <cstring>

namespace coop {
namespace modlist {

// Bounds the pairwise compare: the text can come from a hostile peer.
const size_t MAX_MODS = 1024;

// One name per non-empty line, without line ends, outer spaces or ".mod".
inline std::vector<std::string> parse(const std::string& text) {
    std::vector<std::string> out;
    size_t at = 0;
    while (at < text.size() && out.size() < MAX_MODS) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string s = text.substr(at, end - at);
        at = end + 1;
        const size_t a = s.find_first_not_of(" \t\r");
        if (a == std::string::npos) continue;
        s = s.substr(a, s.find_last_not_of(" \t\r") - a + 1);
        if (s.size() > 4 && _stricmp(s.c_str() + s.size() - 4, ".mod") == 0) s.erase(s.size() - 4);
        out.push_back(s);
    }
    return out;
}

// Entries of a that b lacks. Case-insensitive, like the mod files' names.
inline std::vector<std::string> missingFrom(const std::vector<std::string>& a,
                                            const std::vector<std::string>& b) {
    std::vector<std::string> out;
    for (size_t i = 0; i < a.size(); ++i) {
        bool found = false;
        for (size_t j = 0; j < b.size() && !found; ++j)
            found = _stricmp(a[i].c_str(), b[j].c_str()) == 0;
        if (!found) out.push_back(a[i]);
    }
    return out;
}

// "A, B, C +2 more". MyGUI reads '#' as a colour code and throws on invalid
// UTF-8, and mods.cfg has no declared encoding: show anything unsafe as '?'.
inline std::string joinNames(const std::vector<std::string>& v, size_t maxNames) {
    std::string s;
    for (size_t i = 0; i < v.size() && i < maxNames; ++i) {
        if (i) s += ", ";
        for (size_t k = 0; k < v[i].size() && k < 48; ++k) {
            const unsigned char c = (unsigned char)v[i][k];
            s += (c < 0x20 || c > 0x7E || c == '#') ? '?' : (char)c;
        }
    }
    if (v.size() > maxNames) {
        char b[32];
        _snprintf(b, sizeof(b) - 1, " +%u more", (unsigned)(v.size() - maxNames));
        b[sizeof(b) - 1] = '\0';
        s += b;
    }
    return s;
}

// What differs, one line each, for the player holding `ours`. Empty = match.
inline std::vector<std::string> describe(const std::vector<std::string>& ours,
                                         const std::vector<std::string>& theirs,
                                         size_t maxNames) {
    std::vector<std::string> out;
    const std::vector<std::string> weLack   = missingFrom(theirs, ours);
    const std::vector<std::string> theyLack = missingFrom(ours, theirs);
    if (!weLack.empty())   out.push_back("You don't have: " + joinNames(weLack, maxNames));
    if (!theyLack.empty()) out.push_back("They don't have: " + joinNames(theyLack, maxNames));
    if (out.empty()) {
        bool same = ours.size() == theirs.size();
        for (size_t i = 0; same && i < ours.size(); ++i)
            same = _stricmp(ours[i].c_str(), theirs[i].c_str()) == 0;
        if (!same) out.push_back("Same mods, but in a different load order");
    }
    return out;
}

} // namespace modlist
} // namespace coop

#endif // KENSHICOOP_MODLIST_H
