// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <filesystem>
#include <span>
#include <string_view>
#include <system_error>

namespace livehd::bsyn {

// Start the cache of a mapping as a copy of the cache of the one it extends: a few regions change, the others are found.
//
// Only the regions, the sizes and the files beside them are taken. The mappings and covers made from a design keep their
// caches in directories next to those, `to` often among them, and each has its own content.
void copy_cover_cache(const std::filesystem::path& from, const std::filesystem::path& to, std::error_code& ec);

// What a run without records of its own takes over from the last one, whatever the policy of that was.
struct Asked {
  bool edits = false;     // of the search: the run says itself whether it replays them
  bool measured = false;  // at the cells and block ports of the last placement
};

// Let `cache`, with the files `beside` it, hold the records of the runs with this `policy`: the digest of all that decides how a run
// maps and sizes a design.
//
// The records say how the last run went on: the regions with the form that won, the sizes it ended with, the requests and the edits
// of its search, its other mappings and its covers. Under another policy that is another search, and a run that started from it would
// not end as in an empty directory. So each policy has records of its own, all of them together. Those of the last run go to
// `<cache>_others`, and the ones of this run come back from there, as if there had been no run in between. The last two others stay.
//
// The next run that does not ask for what one has taken over starts without records.
//
// A run that asks for the edits says itself what it does with the records, so what it leaves is not how a search goes on. It works in
// a copy of those that the last run with its policy left, and the next search finds them as they were.
//
// True when the last run had other records.
bool switch_records(const std::filesystem::path& cache, std::span<const std::filesystem::path> beside, std::string_view policy, const Asked& asked,
                    std::error_code& ec);

}  // namespace livehd::bsyn
