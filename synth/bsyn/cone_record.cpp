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
// How far a time may move, in inverter delays.
int64_t slack_of(double window, double target, double inverter_ps) {
  return std::max<int64_t>(1, inverter_ps > 0 ? std::llround(window * target / inverter_ps) : 0);
}
bool near_request(const auto& now, const auto& last, double window, double inverter_ps) {
  const auto slack = slack_of(window, last.target, inverter_ps);
  const auto share = static_cast<float>(window);
  return near(now.target, last.target, share / 2) && near(now.price, last.price, 2 * share) && near_late(now.late, last.late, slack)
         && near_due(now.due, last.due, slack);
}
}  // namespace

Cone_record::Cone_record(std::string file, std::string_view identity) : file_(std::move(file)) {
  identity_ = std::format("requests8 {:016x} {:016x}", kBsynSrcSalt, hash_util::fnv1a64(identity));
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
  first_ = first.places;
  for (const auto& [region, seed] : first.regions) {
    edits_.add(region, seed ? seed->subject_size() : 0, !seed || !seed->cached_nodes);
  }
}

bool Cone_record::move(Clock_aim& aim, std::string_view stage, const timing::fast::Clock_reaches& reached, double fraction, bool enlist) {
  std::string key(stage);
  while (now_.aims.contains(key)) {  // the stage runs again
    key += '+';
  }
  // A stage that starts from the edits of the last run is ahead of where that run first moved the aim.
  std::vector<timing::fast::Clock_periods> last;
  for (auto [name, at] = std::pair(std::string(stage), last_.aims.find(stage)); at != last_.aims.end(); at = last_.aims.find(name += '+')) {
    last.push_back(at->second);
  }
  const bool moved = aim.move(reached, fraction, enlist, last);
  now_.aims.emplace(std::move(key), aim.periods());
  return moved;
}

std::optional<Cone_record::Joined> Cone_record::joined(std::string_view name, const synth::Backsynth_seeds& mapped) const {
  const auto at = last_.mappings.find(name);
  if (at == last_.mappings.end()) {
    return {};
  }
  std::map<std::pair<std::string_view, int>, std::string_view> holder;  // of each color
  for (const auto& [region, place] : mapped.places) {
    holder.emplace(std::pair{std::string_view(place.definition), place.color}, region);
  }
  if (mapped.available.rest) {
    for (const auto& group : mapped.available.rest->groups) {
      std::string_view region;
      for (const auto color : group.colors) {
        if (const auto held = holder.find({group.definition, color}); held != holder.end()) {
          region = held->second;
        }
      }
      for (const auto color : group.colors) {
        holder.try_emplace({group.definition, color}, region);
      }
    }
  }
  const auto now = [&](const std::string& region) {
    const auto place = first_.find(region);
    const auto held = place == first_.end() ? holder.end() : holder.find({place->second.definition, place->second.color});
    return held == holder.end() || held->second.empty() ? region : std::string(held->second);
  };
  Joined out;
  for (const auto& region : edits_.changed()) {
    out.changed.insert(now(region));
  }
  for (const auto& group : at->second.groups) {
    auto& members = (group.spare ? out.spare : out.groups).emplace_back();
    for (const auto& member : group.members) {
      members.push_back(now(member));
    }
    std::ranges::sort(members);
    members.erase(std::ranges::unique(members).begin(), members.end());
  }
  return out;
}

std::shared_ptr<const synth::Cone_plan> Cone_record::settle(std::string_view name, std::shared_ptr<const synth::Cone_plan> plan, double window,
                                                            double inverter_ps) {
  settled_ = {};
  if (file_.empty() || !plan) {
    return plan;
  }
  static const Mapping none;
  const auto at = last_.mappings.find(name);
  const auto& last = at == last_.mappings.end() ? none : at->second;
  auto& now = now_.mappings[std::string(name)] = {};  // a mapping that is asked for again counts as it was mapped last
  const auto keep = [&](std::map<std::string, synth::Cone_choice, std::less<>>& regions) {
    for (auto& [region, choice] : regions) {
      const auto old = last.regions.find(region);
      const auto form = [](const synth::Cone_choice& c) { return std::tie(c.prefix, c.reverse, c.clean, c.split_late, c.form, c.budget); };
      ++settled_.all;
      if (old != last.regions.end() && !edits_.changed().contains(region) && form(choice) == form(old->second) && near_request(choice, old->second, window, inverter_ps)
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
    Group request{.members = {}, .target = group.target, .price = group.price, .spare = group.spare, .late = {}, .due = {}, .registers = group.registers};
    std::map<synth::Source_pin, std::pair<std::string, std::string>> ports;
    for (const auto& [region, place] : first_) {
      if (place.definition == group.definition && std::ranges::contains(group.colors, place.color)) {
        request.members.push_back(region);
        for (const auto& [port, pin] : place.drivers) {
          ports.try_emplace(pin, region, port);
        }
      }
    }
    if (request.members.empty()) {
      continue;  // there is no region to identify the group on the next run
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
    // near_late treats a missing input as early. Reuse still needs a pin for every saved time.
    const auto still_bound = [&](const auto& entry) {
      const auto& [region, port, bit] = entry.first;
      const auto place = first_.find(region);
      return place != first_.end() && place->second.drivers.contains(port);
    };
    if (old != last.groups.end() && old->spare == request.spare
        && std::ranges::none_of(request.members, [&](const auto& region) { return edits_.changed().contains(region); })
        && near_request(request, *old, window, inverter_ps) && near_due(request.registers, old->registers, slack_of(window, old->target, inverter_ps))
        && std::ranges::all_of(old->late, still_bound)) {
      ++settled_.kept;
      request = *old;
      group.target = old->target;
      group.price = old->price;
      const auto by_pin = [&](const auto& from, auto& to) {
        to.clear();
        for (const auto& [where, units] : from) {
          const auto& [region, port, bit] = where;
          to.emplace(std::pair{first_.at(region).drivers.at(port), bit}, units);
        }
      };
      by_pin(old->late, group.late);
      by_pin(old->due, group.due);
      group.registers = old->registers;
    }
    now.groups.push_back(std::move(request));
  }
  next->rest = std::move(rest);
  return next;
}

std::optional<Cone_record::Lead> Cone_record::lead(std::string_view setting) const {
  auto now = edited();
  if (!has_lead(setting) || !now.few()) {
    return {};
  }
  auto lead = *last_.lead;
  lead.edited = std::move(now.regions);
  return lead;
}

namespace {
// The region was mapped, not taken from the cache.
bool is_new(const synth::Backsynth_seeds& mapped, const std::string& region) {
  const auto seed = mapped.regions.find(region);
  return seed == mapped.regions.end() || !seed->second || !seed->second->cached_nodes;
}
}  // namespace

Cone_record::Mapping Cone_record::renamed(std::string_view name, const synth::Backsynth_seeds& mapped, Names* new_names) const {
  const auto at = last_.mappings.find(name);
  if (at == last_.mappings.end()) {
    return {};
  }
  Mapping out = at->second;
  // The ports each region of the last run had a time for, without the bits.
  std::map<std::string, std::set<std::string>, std::less<>> gone;
  const auto port_of = [](const std::string& bit) { return bit.substr(0, bit.rfind('[')); };
  const auto lost = [&](const std::string& region) -> std::set<std::string>* { return mapped.places.contains(region) ? nullptr : &gone[region]; };
  for (const auto& [region, choice] : out.regions) {
    if (auto* ports = lost(region)) {
      const auto add = [&](const auto& times) {
        for (const auto& [bit, time] : times) {
          ports->insert(port_of(bit));
        }
      };
      add(choice.late);
      add(choice.due);
      add(choice.spare);
    }
  }
  for (const auto& group : out.groups) {
    for (const auto& member : group.members) {
      (void)lost(member);
    }
    const auto add = [&](const auto& times) {
      for (const auto& [where, time] : times) {
        if (auto* ports = lost(std::get<0>(where))) {
          ports->insert(std::get<1>(where));
        }
      }
    };
    add(group.late);
    add(group.due);
  }
  if (gone.empty()) {
    return out;
  }
  std::set<std::string_view> known;
  for (const auto& [region, choice] : at->second.regions) {
    known.insert(region);
  }
  for (const auto& group : at->second.groups) {
    known.insert(group.members.begin(), group.members.end());
  }
  // The name of a region is its definition and a digest of its registers and outputs.
  const auto definition = [](std::string_view region) { return region.substr(0, region.rfind("__")); };
  Names now;
  for (const auto& [region, place] : mapped.places) {
    if (known.contains(region) || !is_new(mapped, region)) {
      continue;
    }
    std::string best;
    size_t shared = 0;
    for (const auto& [old, ports] : gone) {
      if (now.contains(old) || definition(old) != definition(region)) {
        continue;
      }
      const auto same = 1 + static_cast<size_t>(std::ranges::count_if(ports, [&](const auto& port) { return place.drivers.contains(port); }));
      if (same > shared) {
        shared = same;
        best = old;
      }
    }
    if (shared) {
      now.emplace(best, region);
    }
  }
  if (new_names) {
    *new_names = now;
  }
  const auto rename = [&](std::string& region) {
    if (const auto to = now.find(region); to != now.end()) {
      region = to->second;
    }
    return mapped.places.contains(region);
  };
  Mapping next;
  for (auto& [region, choice] : out.regions) {
    if (auto to = region; rename(to)) {
      next.regions.insert_or_assign(std::move(to), std::move(choice));
    }
  }
  for (auto& group : out.groups) {
    std::erase_if(group.members, [&](auto& member) { return !rename(member); });
    const auto move = [&](auto& times) {
      auto old = std::exchange(times, {});
      for (auto& [where, time] : old) {
        auto [region, port, bit] = where;
        if (rename(region) && mapped.places.at(region).drivers.contains(port)) {
          times.emplace(Port{region, port, bit}, time);
        }
      }
    };
    move(group.late);
    move(group.due);
    if (!group.members.empty()) {
      std::ranges::sort(group.members);
      next.groups.push_back(std::move(group));
    }
  }
  return next;
}

std::shared_ptr<const synth::Cone_plan> Cone_record::repeat(std::string_view name, const synth::Backsynth_seeds& mapped) {
  auto last = renamed(name, mapped);
  if (last.regions.empty() && last.groups.empty()) {
    return {};
  }
  auto rest = std::make_shared<synth::Cone_plan>();
  for (auto& [region, choice] : last.regions) {
    const auto seed = mapped.regions.find(region);
    if (choice.form && edits_.changed().contains(region) && seed != mapped.regions.end() && seed->second) {
      choice.form = seed->second->form;  // the first mapping has just chosen it for the new logic
    }
    rest->regions.emplace(region, choice);
  }
  for (const auto& old : last.groups) {
    const auto& first = mapped.places.at(old.members.front());
    synth::Cone_group group{.definition = first.definition,
                            .colors = {},
                            .target = old.target,
                            .price = old.price,
                            .spare = old.spare,
                            .late = {},
                            .due = {},
                            .registers = old.registers};
    for (const auto& member : old.members) {
      if (const auto& place = mapped.places.at(member); place.definition == group.definition) {
        group.colors.push_back(place.color);
      }
    }
    // As the run that made the group had them: the first one names the joined color, and its number is its place in the design.
    std::ranges::sort(group.colors);
    group.colors.erase(std::ranges::unique(group.colors).begin(), group.colors.end());
    const auto by_pin = [&](const auto& from, auto& to) {
      for (const auto& [where, units] : from) {
        const auto& [region, port, bit] = where;
        const auto& drivers = mapped.places.at(region).drivers;
        if (const auto pin = drivers.find(port); pin != drivers.end()) {
          to.emplace(std::pair{pin->second, bit}, units);
        }
      }
    };
    by_pin(old.late, group.late);
    by_pin(old.due, group.due);
    rest->groups.push_back(std::move(group));
  }
  now_.mappings.insert_or_assign(std::string(name), std::move(last));
  auto plan = std::make_shared<synth::Cone_plan>();
  plan->rest = std::move(rest);
  plan->register_file = mapped.available.register_file;
  return plan;
}

std::shared_ptr<const synth::Cone_plan> Cone_record::repeat_cover(std::string_view name, const synth::Backsynth_seeds& mapped) {
  Names names;
  auto last = renamed(name, mapped, &names);
  if (last.regions.empty()) {
    return {};
  }
  const auto& available = mapped.available;
  auto plan = std::make_shared<synth::Cone_plan>();
  plan->cache_directory = available.cache_directory;
  plan->rest = available.rest;
  auto forms = last_.lead ? last_.lead->forms : decltype(last_.lead->forms){};
  for (const auto& [old, region] : names) {
    if (const auto form = forms.find(old); form != forms.end()) {
      forms[region] = form->second;
    }
  }
  for (auto& [region, choice] : last.regions) {
    if (const auto form = forms.find(region); form != forms.end() && is_new(mapped, region)) {
      choice.form = form->second;  // its other forms lost before the edit
    }
    if (available.regions.contains(region)) {
      plan->regions.emplace(region, std::move(choice));
    }
  }
  return plan->regions.empty() ? nullptr : plan;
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
  if (run.lead) {
    const auto& lead = *run.lead;
    out << "lead " << std::quoted(lead.setting) << ' ' << std::quoted(lead.rest) << ' ' << std::quoted(lead.cover) << ' ' << std::quoted(lead.delay) << ' '
        << lead.edited.size();
    for (const auto& region : lead.edited) {
      out << ' ' << std::quoted(region);
    }
    const auto name = [&](const std::string& text) { out << std::quoted(text); };
    const auto aims = [&](const timing::fast::Clock_periods& periods) {
      out << ' ' << periods.size();
      for (const auto& [clock, period] : periods) {
        out << ' ' << std::quoted(clock) << ' ' << std::format("{}", period);
      }
    };
    for (const auto* periods : {&lead.at_rest, &lead.at_search, &lead.at_cover}) {
      aims(*periods);
    }
    times(lead.forms, name);
    out << std::format(" {:d}", lead.end.has_value());
    if (const auto& end = lead.end) {
      aims(end->aims);
      out << std::format(" {} {} {} {:d}", end->worst, end->period, end->pass, end->area);
    }
    out << '\n';
  }
  for (const auto& [name, mapping] : run.mappings) {
    out << "mapping " << std::quoted(name) << '\n';
    for (const auto& [region, c] : mapping.regions) {
      out << "region " << std::quoted(region)
          << std::format(" {:d} {:d} {:d} {:d} {} {} {} {}", c.prefix, c.reverse, c.clean, c.split_late, c.target, c.price, c.form ? int64_t{*c.form} : -1,
                         c.budget);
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
      out << std::format(" {} {} {:d}", group.target, group.price, group.spare);
      const auto port = [&](const Port& p) { out << std::quoted(std::get<0>(p)) << ' ' << std::quoted(std::get<1>(p)) << ' ' << std::get<2>(p); };
      times(group.late, port);
      times(group.due, port);
      times(group.registers, [&](const std::string& bit) { out << std::quoted(bit); });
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
    } else if (kind == "lead") {
      auto& lead = run.lead.emplace(Cone_record::Lead{});
      in >> std::quoted(lead.setting) >> std::quoted(lead.rest) >> std::quoted(lead.cover) >> std::quoted(lead.delay);
      for (auto n = count(); n && in; --n) {
        std::string region;
        in >> std::quoted(region);
        lead.edited.insert(std::move(region));
      }
      // The driver uses these names as directory components and reads the measured cover's round suffix.
      const auto numbered = [](std::string_view value, std::string_view prefix) {
        return value.starts_with(prefix) && value.find_first_not_of("0123456789", prefix.size()) == std::string_view::npos;
      };
      const auto known = [](std::string_view value) {
        if (value.ends_with(kMixed)) {
          value.remove_suffix(kMixed.size());
        }
        return value == "reachable" || value == "slower" || value == "joined";
      };
      if ((!lead.rest.empty() && !known(lead.rest)) || (!lead.cover.empty() && !numbered(lead.cover, "cones_due"))) {
        return {};
      }
      const auto aims = [&](timing::fast::Clock_periods& periods) {
        for (auto n = count(); n && in; --n) {
          std::string clock;
          in >> std::quoted(clock);
          in >> periods[clock];
        }
      };
      for (auto* periods : {&lead.at_rest, &lead.at_search, &lead.at_cover}) {
        aims(*periods);
      }
      times(lead.forms, bit);
      if (bool ended = false; in >> ended && ended) {
        auto& end = lead.end.emplace(Lead::End{});
        aims(end.aims);
        in >> end.worst >> end.period >> end.pass >> end.area;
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
      in >> c.prefix >> c.reverse >> c.clean >> c.split_late >> c.target >> c.price >> form >> c.budget;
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
      if (group.members.empty()) {
        return {};
      }
      in >> group.target >> group.price >> group.spare;
      times(group.late, port);
      times(group.due, port);
      times(group.registers, bit);
    } else {
      return {};
    }
    if (!in) {
      return {};
    }
  }
  return run;
}

void Cone_record::resumed(const synth::Backsynth_seeds& first) {
  skipped_.aims = last_.aims;
  for (const auto& [name, mapping] : last_.mappings) {
    auto& kept = skipped_.mappings[name] = renamed(name, first);
    // A region with new logic asks anew.
    std::erase_if(kept.regions, [&](const auto& region) { return edits_.changed().contains(region.first); });
    std::erase_if(kept.groups,
                  [&](const auto& group) { return std::ranges::any_of(group.members, [&](const auto& member) { return edits_.changed().contains(member); }); });
  }
}

void Cone_record::save() const {
  if (file_.empty() || (now_.aims.empty() && now_.mappings.empty() && !now_.lead && !last_.lead)) {
    return;
  }
  auto run = now_;
  run.aims.insert(skipped_.aims.begin(), skipped_.aims.end());
  run.mappings.insert(skipped_.mappings.begin(), skipped_.mappings.end());
  const auto body = print(run);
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
