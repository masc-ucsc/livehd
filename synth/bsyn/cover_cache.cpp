// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "cover_cache.hpp"

#include <format>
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

bool switch_records(const fs::path& cache, std::span<const fs::path> beside, std::string_view policy, const Asked& asked, std::error_code& ec) {
  constexpr int kOthers = 2;
  constexpr std::string_view kMeasured = "physical_record.json";
  const auto own = std::format("{}\n", policy);
  // The policy, then a line for each thing that its runs ask for.
  const auto stamp = [](const fs::path& records) { return file_utils::read_file((records / "policy").string()).value_or(""); };
  const auto replays = [](const std::string& found) { return found.contains("\nedits\n"); };
  const auto fits = [&](const std::string& found) {
    return found.starts_with(own) && (asked.edits || !replays(found)) && (asked.measured || !found.contains("\nmeasured\n"));
  };
  const auto move = [](const fs::path& from, const fs::path& to) {
    if (fs::exists(from)) {
      fs::rename(from, to);
    }
  };
  const auto put_back = [&] {
    for (const auto& file : beside) {
      move(cache / file.filename(), file);
    }
  };
  auto others = cache;
  others += "_others";
  const auto aside = others / "last";
  const auto slot = [&](int i) { return others / std::to_string(i); };  // the latest one first
  // In a free place, that of records with this policy, which no run asks for again, or that of the oldest ones.
  const auto keep = [&](const fs::path& records) {
    int at = 0;
    while (at < kOthers - 1 && fs::exists(slot(at)) && !stamp(slot(at)).starts_with(own)) {
      ++at;
    }
    fs::remove(slot(at) / "policy");  // what a stop leaves of them is of no use
    fs::remove_all(slot(at));
    for (; at > 0; --at) {
      fs::rename(slot(at - 1), slot(at));
    }
    fs::rename(records, slot(0));
  };
  const auto work_in_copy = [&] {
    const auto found = stamp(cache);
    if (!asked.edits || replays(found)) {
      return;
    }
    for (const auto& file : beside) {
      move(file, cache / file.filename());
    }
    fs::create_directories(others);
    keep(cache);
    fs::create_directory(cache);
    for (const auto& entry : fs::directory_iterator(slot(0))) {
      if (const auto name = entry.path().filename(); name != "policy") {
        fs::copy(entry.path(), cache / name, fs::copy_options::recursive | fs::copy_options::copy_symlinks);
      }
    }
    put_back();
    ec = file_utils::write_file_atomic((cache / "policy").string(), found + "edits\n");  // now they are complete
  };
  ec.clear();
  bool had = false;
  try {
    const auto last = stamp(cache);
    if (fits(last)) {
      put_back();
      work_in_copy();
      return false;
    }
    had = fs::exists(cache) && !fs::is_empty(cache);
    // Records move as a whole, with their policy in them. So a run that is stopped here leaves complete ones or none.
    fs::remove_all(aside);
    fs::create_directories(others);
    fs::create_directories(cache);
    fs::rename(cache, aside);
    for (const auto& file : beside) {
      move(file, aside / file.filename());
    }
    int at = 0;
    while (at < kOthers && !fits(stamp(slot(at)))) {
      ++at;
    }
    if (at < kOthers) {
      fs::rename(slot(at), cache);
      put_back();
    } else {
      auto text = own;
      fs::create_directory(cache);
      if (asked.edits) {
        text += "edits\n";
        if (fs::exists(aside / "backsynth")) {
          for (const auto& entry : fs::recursive_directory_iterator(aside / "backsynth")) {
            if (entry.path().extension() == ".edits") {
              const auto to = cache / entry.path().lexically_relative(aside);
              fs::create_directories(to.parent_path());
              fs::copy_file(entry.path(), to);
            }
          }
        }
      }
      if (asked.measured && fs::exists(aside / kMeasured)) {
        fs::copy_file(aside / kMeasured, cache / kMeasured);
        text += "measured\n";
      }
      if (ec = file_utils::write_file_atomic((cache / "policy").string(), text); ec) {
        return had;
      }
    }
    if (last.empty() || last.starts_with(own)) {  // no run can ask for these again
      fs::remove_all(aside);
      std::error_code used;
      fs::remove(others, used);  // unless it holds the records of other options
    } else {
      keep(aside);
    }
    work_in_copy();
  } catch (const fs::filesystem_error& error) {
    ec = error.code();
  }
  return had;
}

}  // namespace livehd::bsyn
