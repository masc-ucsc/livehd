// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// The one on-disk Pyrope import-resolution contract shared by normal compile
// discovery and the incremental closure scanner. Importer-directory-relative,
// case-sensitive, no ancestor/cwd fallback. One directory name is reserved:
// `prp/...` is the library inside the binary (prp_library.hpp), never a
// directory next to the importer.

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "file_utils.hpp"
#include "prp_library.hpp"

namespace livehd::prp_import {

inline std::string dir_of(std::string_view path) {
  const auto slash = path.rfind('/');
  return slash == std::string_view::npos ? std::string(".") : std::string(path.substr(0, slash));
}

inline std::string unit_name_of(std::string_view path) {
  const auto slash = path.rfind('/');
  const auto base = slash == std::string_view::npos ? path : path.substr(slash + 1);
  const auto dot = base.rfind('.');
  return std::string(dot == std::string_view::npos ? base : base.substr(0, dot));
}

inline std::string abspath_of(std::string_view path) {
  if (prp_library::is_library_path(path)) {
    return std::string(path);
  }
  std::error_code ec;
  auto abs = std::filesystem::absolute(std::filesystem::path(path), ec);
  return ec ? std::string(path) : abs.lexically_normal().string();
}

inline std::vector<std::string> candidates(std::string_view raw) {
  std::vector<std::string> names;
  const auto slash = raw.rfind('/');
  const auto dot = raw.rfind('.');
  if (dot != std::string_view::npos && (slash == std::string_view::npos || dot > slash)) {
    names.emplace_back(raw.substr(0, dot));
  }
  names.emplace_back(raw);
  return names;
}

// The one reader of a resolved unit: a file, or a module of the library.
inline std::optional<std::string> read_unit(const std::string& path) {
  if (const auto text = prp_library::source(path)) {
    return std::string(*text);
  }
  return file_utils::read_file(path);
}

class Resolver {
public:
  std::string find(const std::string& importer_dir, const std::string& stem) {
    if (prp_library::is_reserved(stem)) {
      return prp_library::find(stem);
    }
    if (prp_library::is_library_path(importer_dir)) {  // a module imports its sibling
      const auto path = (std::filesystem::path(importer_dir) / (stem + ".prp")).lexically_normal().string();
      return prp_library::source(path) ? path : std::string{};
    }
    return find_file(importer_dir, stem);
  }

  // The file a stem names in the importer's directory, the reserved name included.
  std::string find_file(const std::string& importer_dir, const std::string& stem) {
    std::string scan_dir = importer_dir;
    std::string leaf = stem;
    if (const auto slash = stem.rfind('/'); slash != std::string::npos) {
      scan_dir = (std::filesystem::path(importer_dir) / stem.substr(0, slash)).lexically_normal().string();
      leaf = stem.substr(slash + 1);
    }
    auto [listing, first] = listings_.try_emplace(scan_dir);
    if (first) {
      std::error_code ec;
      for (std::filesystem::directory_iterator it(scan_dir, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file()) {
          continue;
        }
        const auto filename = it->path().filename().string();
        if (filename.ends_with(".prp")) {
          listing->second.emplace(filename, it->path().string());
        }
      }
    }
    const auto found = listing->second.find(leaf + ".prp");
    return found == listing->second.end() ? std::string{} : found->second;
  }

private:
  std::map<std::string, std::map<std::string, std::string>> listings_;
};

}  // namespace livehd::prp_import
