// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "cover_cache.hpp"

#include <string>

#include "file_utils.hpp"

namespace livehd::bsyn {

namespace fs = std::filesystem;

void copy_cover_cache(const fs::path& from, const fs::path& to, std::error_code& ec) {
  const auto copy = [&](const fs::path& part, const auto& wanted) {
    fs::create_directories(to / part, ec);
    if (ec) {
      return;
    }
    for (fs::directory_iterator it(from / part, ec), end; !ec && it != end;) {
      const auto name = it->path().filename();
      if (wanted(*it, name) && !ec) {
        fs::copy(it->path(), to / part / name, fs::copy_options::recursive | fs::copy_options::copy_symlinks, ec);
      }
      if (ec) {
        return;  // a successful increment would clear the copy error
      }
      it.increment(ec);
    }
  };
  copy("", [&](const auto& entry, const auto& name) { return !entry.is_directory(ec) || name == "sizing"; });
  if (ec || !fs::exists(from / "tmap", ec)) {
    return;
  }
  // The regions keep the generations they have replaced beside the one that the file `current` names. Only that one is read.
  std::string live;
  if (const auto text = file_utils::read_file((from / "tmap/current").string())) {
    live = *text;
    live.erase(live.find_last_not_of(" \t\r\n") + 1);
  }
  copy("tmap", [&](const auto&, const auto& name) { return live.empty() || !name.string().starts_with("entry-") || name == live; });
}

}  // namespace livehd::bsyn
