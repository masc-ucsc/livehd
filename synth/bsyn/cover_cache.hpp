// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <filesystem>
#include <system_error>

namespace livehd::bsyn {

// Start the cache of a mapping as a copy of the cache of the one it extends: a few regions change, the others are found.
//
// Only the regions, the sizes and the files beside them are taken. The mappings and covers made from a design keep their
// caches in directories next to those, `to` often among them, and each has its own content.
void copy_cover_cache(const std::filesystem::path& from, const std::filesystem::path& to, std::error_code& ec);

}  // namespace livehd::bsyn
