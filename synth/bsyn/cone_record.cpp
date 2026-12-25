// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "cone_record.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <iomanip>
#include <sstream>

#include "bsyn_salt.hpp"
#include "core/file_utils.hpp"
#include "core/fnv1a.hpp"
#include "diag.hpp"

namespace livehd::bsyn {

namespace {
bool near(float now, float last, float share) { return now == last || (last > 0 && std::abs(now - last) <= share * last); }

// Times that ask for more speed than the last run did may move by a limit. The other way they may move by twice as much, because
// the cells of the last run still do.
constexpr int kEasier = 2;

// Whether no entry of `list` is above the one in `other` by more than its limit. A missing one counts as 0.
bool within(const auto& list, const auto& other, const auto& limit) {
  return std::ranges::all_of(list, [&](const auto& entry) {
    const auto at = other.find(entry.first);
    return entry.second <= (at == other.end() ? 0 : at->second) + limit(entry.second);
  });
}
// In whole inverter delays. An input that is not listed arrives early.
bool near_late(const auto& now, const auto& last, int64_t slack) {
  return within(now, last, [&](auto) { return slack; }) && within(last, now, [&](auto) { return kEasier * slack; });
}
// An output that is not listed has no deadline.
bool near_due(const auto& now, const auto& last, int64_t slack) {
  return std::ranges::equal(now, last, [&](const auto& a, const auto& b) {
    const auto later = int64_t{a.second} - int64_t{b.second};
    return a.first == b.first && later >= -slack && later <= kEasier * slack;
  });
}
// An output that is not listed cannot wait. The longer one can, the less a change of that matters.
bool near_spare(const auto& now, const auto& last, double window, double inverter_ps) {
  const auto limit = [&](double spare) { return std::max(inverter_ps, window * spare); };
  return within(last, now, limit) && within(now, last, [&](double spare) { return kEasier * limit(spare); });
}
bool near_request(const auto& now, const auto& last, double window, double inverter_ps) {
  const auto slack = std::max<int64_t>(1, inverter_ps > 0 ? std::llround(window * last.target / inverter_ps) : 0);
  const auto share = static_cast<float>(window);
  return near(now.target, last.target, share / 2) && near(now.price, last.price, 2 * share) && near_late(now.late, last.late, slack)
         && near_due(now.due, last.due, slack);
}
}  // namespace

Cone_record::Cone_record(std::string file, std::string_view identity) : file_(std::move(file)) {
  identity_ = std::format("requests3 {:016x} {:016x}", kBsynSrcSalt, hash_util::fnv1a64(identity));
  const auto text = file_.empty() ? std::nullopt : file_utils::read_file(file_);
  const auto end = text ? text->find('\n') : std::string::npos;
  if (end == std::string::npos) {
    return;
  }
  const auto body = text->substr(end + 1);
  if (text->substr(0, end) == std::format("{} {:016x}", identity_, hash_util::fnv1a64(body))) {
    last_ = parse(body).value_or(Run{});
  }
}

void Cone_record::start(const synth::Backsynth_seeds& first) {
  regions_ = first.regions.size();
  for (const auto& [region, seed] : first.regions) {
    if (!seed || !seed->cached_nodes) {
      changed_.insert(region);
    }
  }
}

bool Cone_record::move(Clock_aim& aim, std::string_view stage, const timing::fast::Clock_reaches& reached, double fraction, bool enlist) {
  std::string key(stage);
  while (now_.aims.contains(key)) {  // the stage runs again
    key += '+';
  }
  const auto last = last_.aims.find(key);
  const bool moved = aim.move(reached, fraction, enlist, last == last_.aims.end() ? nullptr : &last->second);
  now_.aims.emplace(std::move(key), aim.periods());
  return moved;
}

std::optional<Cone_record::Joined> Cone_record::joined(std::string_view name) const {
  const auto at = last_.mappings.find(name);
  if (at == last_.mappings.end()) {
    return {};
  }
  Joined out{.groups = {}, .spare = {}, .changed = changed_};
  for (const auto& group : at->second.groups) {
    (group.spare ? out.spare : out.groups).push_back(group.members);
  }
  return out;
}

std::shared_ptr<const synth::Cone_plan> Cone_record::settle(std::string_view name, std::shared_ptr<const synth::Cone_plan> plan,
                                                            const synth::Backsynth_seeds& mapped, double window, double inverter_ps) {
  settled_ = {};
  if (file_.empty() || !plan) {
    return plan;
  }
  static const Mapping none;
  const auto at = last_.mappings.find(name);
  const auto& last = at == last_.mappings.end() ? none : at->second;
  auto& now = now_.mappings[std::string(name)];
  const auto keep = [&](std::map<std::string, synth::Cone_choice, std::less<>>& regions) {
    for (auto& [region, choice] : regions) {
      const auto old = last.regions.find(region);
      const auto form = [](const synth::Cone_choice& c) { return std::tie(c.prefix, c.reverse, c.clean, c.split_late, c.form); };
      ++settled_.all;
      if (old != last.regions.end() && !changed_.contains(region) && form(choice) == form(old->second) && near_request(choice, old->second, window, inverter_ps)
          && near_spare(choice.spare, old->second.spare, window, inverter_ps)) {
        choice = old->second;
        ++settled_.kept;
      }
      now.regions.insert_or_assign(region, choice);
    }
  };
  auto next = std::make_shared<synth::Cone_plan>(*plan);
  if (!next->regions.empty() || !next->rest) {
    keep(next->regions);  // on top of a mapping whose own requests are settled
    return next;
  }
  auto rest = std::make_shared<synth::Cone_plan>(*next->rest);
  keep(rest->regions);
  for (auto& group : rest->groups) {
    Group request{.members = {}, .target = group.target, .price = group.price, .wire_share = group.wire_share, .spare = group.spare, .late = {}, .due = {}};
    std::map<synth::Source_pin, std::pair<std::string, std::string>> ports;
    for (const auto& [region, place] : mapped.places) {
      if (place.definition == group.definition && std::ranges::contains(group.colors, place.color)) {
        request.members.push_back(region);
        for (const auto& [port, pin] : place.drivers) {
          ports.try_emplace(pin, region, port);
        }
      }
    }
    const auto by_port = [&](const auto& from, auto& to) {
      for (const auto& [where, units] : from) {
        if (const auto found = ports.find(where.first); found != ports.end()) {
          to.emplace(Port{found->second.first, found->second.second, where.second}, units);
        }
      }
    };
    by_port(group.late, request.late);
    by_port(group.due, request.due);
    ++settled_.all;
    const auto old = std::ranges::find(last.groups, request.members, &Group::members);
    if (old != last.groups.end() && old->spare == request.spare
        && std::ranges::none_of(request.members, [&](const auto& region) { return changed_.contains(region); })
        && near(request.wire_share, old->wire_share, 2 * static_cast<float>(window)) && near_request(request, *old, window, inverter_ps)) {
      ++settled_.kept;
      request = *old;
      group.target = old->target;
      group.price = old->price;
      group.wire_share = old->wire_share;
      const auto by_pin = [&](const auto& from, auto& to) {
        to.clear();
        for (const auto& [where, units] : from) {
          const auto& [region, port, bit] = where;
          to.emplace(std::pair{mapped.places.at(region).drivers.at(port), bit}, units);
        }
      };
      by_pin(old->late, group.late);
      by_pin(old->due, group.due);
    }
    now.groups.push_back(std::move(request));
  }
  next->rest = std::move(rest);
  return next;
}

std::string Cone_record::print(const Run& run) {
  std::ostringstream out;
  const auto times = [&](const auto& list, const auto& name) {
    out << ' ' << list.size();
    for (const auto& [where, units] : list) {
      out << ' ';
      name(where);
      out << ' ' << units;
    }
  };
  for (const auto& [stage, periods] : run.aims) {
    out << "aim " << std::quoted(stage) << ' ' << periods.size();
    for (const auto& [clock, period] : periods) {
      out << ' ' << std::quoted(clock) << ' ' << std::format("{}", period);
    }
    out << '\n';
  }
  for (const auto& [name, mapping] : run.mappings) {
    out << "mapping " << std::quoted(name) << '\n';
    for (const auto& [region, c] : mapping.regions) {
      out << "region " << std::quoted(region)
          << std::format(" {:d} {:d} {:d} {:d} {} {} {}", c.prefix, c.reverse, c.clean, c.split_late, c.target, c.price, c.form ? int64_t{*c.form} : -1);
      const auto port = [&](const std::string& bit) { out << std::quoted(bit); };
      times(c.late, port);
      times(c.due, port);
      times(c.spare, port);
      out << '\n';
    }
    for (const auto& group : mapping.groups) {
      out << "group " << group.members.size();
      for (const auto& member : group.members) {
        out << ' ' << std::quoted(member);
      }
      out << std::format(" {} {} {} {:d}", group.target, group.price, group.wire_share, group.spare);
      const auto port = [&](const Port& p) { out << std::quoted(std::get<0>(p)) << ' ' << std::quoted(std::get<1>(p)) << ' ' << std::get<2>(p); };
      times(group.late, port);
      times(group.due, port);
      out << '\n';
    }
  }
  return std::move(out).str();
}

std::optional<Cone_record::Run> Cone_record::parse(const std::string& text) {
  Run run;
  Mapping* mapping = nullptr;
  std::istringstream rows(text);
  for (std::string row; std::getline(rows, row);) {
    std::istringstream in(row);
    const auto count = [&] {
      size_t n = 0;
      return in >> n ? n : 0;
    };
    const auto times = [&](auto& list, const auto& name) {
      for (auto n = count(); n && in; --n) {
        typename std::remove_reference_t<decltype(list)>::key_type where;
        typename std::remove_reference_t<decltype(list)>::mapped_type units{};
        name(where);
        in >> units;
        list.emplace(std::move(where), units);
      }
    };
    const auto bit = [&](std::string& where) { in >> std::quoted(where); };
    const auto port = [&](Port& where) { in >> std::quoted(std::get<0>(where)) >> std::quoted(std::get<1>(where)) >> std::get<2>(where); };
    std::string kind, name;
    in >> kind;
    if (kind == "aim") {
      in >> std::quoted(name);
      auto& periods = run.aims[name];
      for (auto n = count(); n && in; --n) {
        std::string clock;
        in >> std::quoted(clock);
        in >> periods[clock];
      }
    } else if (kind == "mapping") {
      in >> std::quoted(name);
      mapping = &run.mappings[name];
    } else if (!mapping) {
      return {};
    } else if (kind == "region") {
      in >> std::quoted(name);
      auto& c = mapping->regions[name];
      int64_t form = -1;
      in >> c.prefix >> c.reverse >> c.clean >> c.split_late >> c.target >> c.price >> form;
      if (form >= 0) {
        c.form = static_cast<uint32_t>(form);
      }
      times(c.late, bit);
      times(c.due, bit);
      times(c.spare, bit);
    } else if (kind == "group") {
      auto& group = mapping->groups.emplace_back();
      for (auto n = count(); n && in; --n) {
        in >> std::quoted(group.members.emplace_back());
      }
      in >> group.target >> group.price >> group.wire_share >> group.spare;
      times(group.late, port);
      times(group.due, port);
    } else {
      return {};
    }
    if (!in) {
      return {};
    }
  }
  return run;
}

void Cone_record::save() const {
  if (file_.empty() || (now_.aims.empty() && now_.mappings.empty())) {
    return;
  }
  const auto body = print(now_);
  std::error_code ec;
  std::filesystem::create_directories(std::filesystem::path(file_).parent_path(), ec);
  if (!ec) {
    ec = file_utils::write_file_atomic(file_, std::format("{} {:016x}\n", identity_, hash_util::fnv1a64(body)) + body);
  }
  if (ec) {
    diag::warn("pass.bsyn", "request-record", "io").msg("cannot write {}: {}", file_, ec.message()).emit();
  }
}

}  // namespace livehd::bsyn
