// Which links of GitHub's answer about a release the launcher takes (desktop.cpp): this build's own repository, the
// fork with ExeFS mods (nez1o/ProjectDodo), so that an update never replaces it with a release that cannot load them.
#pragma once

#include <initializer_list>
#include <string_view>

// Whether url is https://github.com/nez1o/ProjectDodo/<path>...: the exact prefix, with nothing in the rest that
// leads out of it ("..", or a % that may hide one).
inline bool is_project_url(std::string_view url, std::string_view path = "") {
    if (url.find("..") != std::string_view::npos || url.find('%') != std::string_view::npos) return false;
    for (std::string_view repo : {std::string_view("https://github.com/nez1o/ProjectDodo/")})
        if (url.substr(0, repo.size()) == repo && url.substr(repo.size(), path.size()) == path) return true;
    return false;
}
