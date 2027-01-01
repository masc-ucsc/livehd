# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
"""Bounded clock-control search for single-clock Pyrope, Verilog and SystemVerilog register banks."""

import argparse
import fcntl
import hashlib
import json
import math
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

DEFAULT_CLOCK_GATE_MIN_BITS = 4


def require(ok, message):
    if not ok:
        raise ValueError(message)


def read(path):
    return json.loads(path.read_text())


def digest(path):
    sha = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            sha.update(chunk)
    return sha.hexdigest()


def artifact_hashes(folder):
    return {str(p.relative_to(folder)): digest(p) for p in sorted(folder.rglob("*")) if p.is_file()}


def finite(value):
    require(type(value) in (int, float) and math.isfinite(value), "missing or nonfinite timing")
    return value


def delay_option(text):
    """Check a delay as an option gives it: a percentage of the critical path delay (core/critical_path.hpp)."""
    require(finite(float(text.removesuffix("%"))) >= 0, f"negative delay {text}")
    return text


def delay_ps(option, trial):
    """The same delay in ps for the critical path of a trial."""
    value, period, slack = float(option.removesuffix("%")), trial["period_ps"], trial["setup_ps"]
    return value / 100 * (period - slack if slack < period else period)


def full_proof(result):
    proof = result["lec"]
    require(proof["verdict"] == "proven-full" and proof["bounded"] is False, f"insufficient proof: {proof['verdict']}")
    # A full proof can still be conditional on user-supplied exclusions.
    require(proof.get("trusted_definitions") == [], "unverified or trusted definitions")
    require(proof.get("ignored_memories") == [], "unverified or ignored memories")
    # Reject inconsistent hierarchy accounting, including on cache hits.
    for step in result["recipe"]:
        if step.startswith("pass.lec hierarchical "):
            require("trusted:0" in step.split(), "conditional hierarchical proof")


def flop_frame(path, flops, *, seed=False):
    """Project LiveHD's own single-line DEF records onto a fixed placement for topology comparisons."""
    text = path.read_text()
    header, sep, body = text.partition("\nCOMPONENTS ")
    require(sep and flops and "\nROW " in header and "\nDIEAREA " in header and "\nUNITS " in header, f"incomplete frame in {path}")
    # Rebuild tracks, clock cells, buffers and nets for the new design.
    lines = [line for line in header.splitlines() if not line.startswith(("TRACKS ", "GCELLGRID "))]
    require(
        all(
            line.startswith(("VERSION ", "DIVIDERCHAR ", "BUSBITCHARS ", "DESIGN ", "UNITS ", "DIEAREA ", "ROW ")) for line in lines
        ),
        f"unsupported floorplan in {path}",
    )
    components, sep, rest = body.partition("\nEND COMPONENTS\n")
    require(sep and rest.startswith("PINS ") and "\nEND PINS\n" in rest, f"missing pins in {path}")
    count, *pins = rest.partition("\nEND PINS\n")[0].splitlines()
    require(count == f"PINS {len(pins)} ;" and pins, f"incomplete ports in {path}")
    # Remapping changes generated net numbers. Keep the port, layer and
    # shape, and let the current netlist supply the actual connections.
    ports = {}
    for line in pins:
        match = re.fullmatch(r"- (\S+) \+ NET \S+ (.+)", line)
        require(match and match[1] not in ports, f"invalid or duplicate port in {path}: {line}")
        ports[match[1]] = f"- {match[1]} + NET {match[1]} {match[2]}"
    cells = {}
    for line in components.splitlines()[1:]:
        fields = line.split(maxsplit=2)
        require(len(fields) == 3 and fields[0] == "-", f"invalid DEF component in {path}")
        name = fields[1]
        if name in flops:
            require(name not in cells, f"duplicate flop {name}")
            cells[name] = line
    require(cells.keys() == flops, f"missing flop positions in {path}")

    def fixed(line):
        if seed:
            line = line.replace(" + PLACED (", " + FIXED (")
        require(re.search(r" \+ FIXED \( -?\d+ -?\d+ \) \w+ ;$", line), f"expected fixed position in {path}: {line}")
        return line

    lines.extend([f"COMPONENTS {len(cells)} ;", *sorted(map(fixed, cells.values())), "END COMPONENTS"])
    lines.extend([count, *sorted(map(fixed, ports.values())), "END PINS", "END DESIGN"])
    return "\n".join(lines) + "\n"


def component_positions(placement):
    # Only read origins from our own DEF writer. Connectivity comes from
    # the propagated netlist, including changes during routing and repair.
    positions = {}
    component = re.compile(r"^- (\S+) \S+ \+ (?:PLACED|FIXED) \( (-?\d+) (-?\d+) \)")
    for line in placement.read_text().splitlines():
        if line == "END COMPONENTS":
            break
        match = component.match(line)
        if match:
            name, x, y = match.groups()
            require(name not in positions, f"duplicate DEF component {name}")
            positions[name] = (int(x), int(y))
    return positions


def far_word(placement, trial):
    """Select the whole source word containing the donor's most distant load."""
    bits = group_bits(trial, trial["control"])
    words = {}
    for bit in bits:
        words.setdefault(re.sub(r"\[\d+\]$", "", bit), []).append(bit)
    if len(words) < 2:
        return None
    positions = component_positions(placement)
    gate = trial["control"].rpartition(":")[0]
    gx, gy = positions[gate]
    distance, name = max(
        (abs(positions[b][0] - gx) + abs(positions[b][1] - gy), name) for name, group in words.items() for b in group
    )
    return {"from": trial["mode"], "gate": gate, "register": name, "distance_dbu": distance, "bits": words[name]}


def far_bits(placement, trial, minimum):
    """Choose the most distant half of a word while keeping both branches large enough."""
    positions = component_positions(placement)
    gate = trial["control"].rpartition(":")[0]
    gx, gy = positions[gate]
    words = {}
    for bit in group_bits(trial, trial["control"]):
        match = re.fullmatch(r"(.+)\[([0-9]+)\]", bit)
        if match:
            x, y = positions[bit]
            words.setdefault(match[1], []).append((abs(x - gx) + abs(y - gy), bit))
    options = []
    for word, lanes in words.items():
        if len(lanes) >= 2 * minimum:
            far = sorted(lanes, reverse=True)[: len(lanes) // 2]
            options.append((far[0][0], word, sorted(bit for _, bit in far)))
    if not options:
        return None
    distance, word, bits = max(options)
    return {"from": trial["mode"], "gate": gate, "register": word, "distance_dbu": distance, "bits": bits}


def far_leaf(placement, trial, minimum):
    """Rank complete leaf nets by the placement of driver and ICG."""
    gate = trial["control"].rpartition(":")[0]
    leaves = {}
    bank = group_bits(trial, trial["control"])
    for bit in bank:
        path = trial["clock_drivers"][bit]
        driver = path[0].rpartition(":")[0]
        if driver and driver != gate:
            leaves.setdefault(driver, []).append(bit)
    if not leaves:
        return None
    positions = component_positions(placement)
    gx, gy = positions[gate]
    options = []
    for driver, members in leaves.items():
        x, y = positions[driver]
        if len(bank) - len(members) >= minimum:
            options.append((abs(x - gx) + abs(y - gy), driver, sorted(members)))
    if not options:
        return None
    distance, driver, members = max(options)
    return {"from": trial["mode"], "gate": gate, "driver": driver, "distance_dbu": distance, "bits": members}


def check_signal_nets(text, nets, audit):
    # The exporter may rename a net, so compare its whole set of endpoints.
    components = text.partition("\nCOMPONENTS ")[2].partition("END COMPONENTS")[0]
    instances = re.findall(r"^- (\S+) (\S+) ", components, re.MULTILINE)
    require(sorted(instances) == sorted(map(tuple, audit["instances"])), "DEF cells disagree with timed graph")
    terminals = text.partition("\nPINS ")[2].partition("END PINS")[0]
    ports = {}
    for name, net, direction in re.findall(r"^- (\S+) \+ NET (\S+) \+ DIRECTION (\S+)", terminals, re.MULTILINE):
        pin = "PIN:" + name
        require(pin not in ports and nets.get(pin, net) == net, f"ambiguous DEF terminal {name}")
        ports[pin] = direction
    groups = {}
    for pin, name in nets.items():
        groups.setdefault(name, set()).add(pin)
    for driver, *sinks in audit["signal_nets"]:
        actual = groups.pop(nets.get(driver), None)
        require(actual == {driver, *sinks} and len(actual) == 1 + len(sinks), f"wrong DEF connections for {driver}")
        for pin in actual:
            if pin.startswith("PIN:"):
                require(ports.get(pin) == ("INPUT" if pin == driver else "OUTPUT"), f"wrong DEF direction for {pin}")
    # An unused primary input may still have a single-terminal net.
    for name, group in groups.items():
        require(len(group) == 1 and ports.get(next(iter(group))) == "INPUT", f"unexpected DEF connections on {name}")


def def_connections(text):
    nets, ports = {}, {}
    for line in text.partition("\nNETS ")[2].partition("END NETS")[0].splitlines():
        if line.startswith("- "):
            for cell, port in re.findall(r"\( (\S+) (\S+) \)", line.partition("+")[0]):
                pin = f"{cell}:{port}"
                require(pin not in nets, f"ambiguous DEF connection {pin}")
                nets[pin] = line.split(maxsplit=2)[1]
                ports.setdefault(cell, set()).add(pin)
    return nets, ports


def routed_nets(folder, pins, drivers, audit):
    """Match each consecutive pair on the timing path against routed DEF."""
    text = (folder / "route/routed.def").read_text()
    nets, ports = def_connections(text)
    # Pairwise path checks alone also succeed if two complete branches
    # are shorted together. Every output along a clock path owns one net.
    sources = {"PIN:" + chain[-1] for chain in drivers.values()}
    sources.update(output for chain in drivers.values() for output in chain[:-1])
    require(len({nets[pin] for pin in sources}) == len(sources), "multiple DEF clock drivers on one net")
    gate_inputs = {p["pin"].rpartition(":")[0]: p for p in audit["pins"] if p["gate"] and p["clock_pin"]}
    for bit, chain in drivers.items():
        sink = pins[bit]
        for index, output in enumerate(chain[:-1]):
            require(nets[sink] == nets[output], f"wrong DEF driver at {sink}")
            cell = output.rpartition(":")[0]
            if cell in gate_inputs:
                ck = gate_inputs[cell]
                require(ck["clock_drivers"] == chain[index + 1 :], f"changed upstream clock at {cell}")
                sink = ck["pin"]
            else:
                # A single clock buffer/inverter input is unambiguous.
                (sink,) = ports[cell] - {output}
        require(nets[sink] == nets["PIN:" + chain[-1]], f"wrong DEF clock root at {sink}")
    check_signal_nets(text, nets, audit)
    return nets


def control_loads(nets, design, data, gates, source):
    """Trace a top input through the routed DEF and its physical pin directions."""
    outputs, readers = {}, {}
    for p in design["physical_pins"]:
        pin = p["pin"]
        cell = pin.rpartition(":")[0]
        if pin not in nets:
            continue
        if "load_ff" in p:
            outputs.setdefault(cell, []).append(nets[pin])
        else:
            readers.setdefault(nets[pin], []).append(pin)
    return trace_loads(outputs, readers, data, gates, nets["PIN:" + source])


def timed_data_loads(audit, data, gates, source):
    """Trace a restored term even during a preview, before there is a routed DEF."""
    outputs, readers = {}, {}
    for driver, *sinks in audit["signal_nets"]:
        require(driver not in readers, f"duplicate timed driver {driver}")
        readers[driver] = sinks
        if not driver.startswith("PIN:"):
            outputs.setdefault(driver.rpartition(":")[0], []).append(driver)
    loads = trace_loads(outputs, readers, data, gates, "PIN:" + source)
    require(loads and gates.isdisjoint(loads), "late input did not move to data")
    return loads


def trace_loads(outputs, readers, data, gates, net):
    stops = set(data) | {name.rpartition(":")[0] for name in gates}
    pending = [net]
    visited, endpoints = set(), set()
    while pending:
        net = pending.pop()
        if net in visited:
            continue
        visited.add(net)
        for pin in readers.get(net, ()):
            cell, _, port = pin.rpartition(":")
            if cell in stops:
                if pin in gates or (cell in data and port == "D"):
                    endpoints.add(pin)
            else:
                pending.extend(outputs.get(cell, ()))
    return sorted(endpoints)


def verify_clock_tree(tree, audit, nets):
    """Compare every PCRS branch with the timing paths already checked against DEF."""
    clocks = [pin for pin in audit["pins"] if pin["clock_pin"]]
    gates = {pin["pin"].rpartition(":")[0] for pin in clocks if pin["gate"]}
    paths = {}
    for pin in clocks:
        chain = pin["clock_drivers"]
        source = "PIN:" + chain[-1]
        buffers = []
        for output in chain[:-1]:
            name = output.rpartition(":")[0]
            if name in gates:
                source = output
                break
            buffers.append(name)
        paths.setdefault(source, {})[pin["pin"]] = buffers

    def connect(parents, parent, children, allowed):
        for child in children:
            require(child in allowed, f"unexpected PCRS child {child} at {parent}")
            require(child not in parents, f"duplicate PCRS child {child}")
            parents[child] = parent

    for net in tree["networks"]:
        source = net["source_instance"] + ":" + net["source_pin"]
        # PCRS source_net is a pre-route label. DEF can renumber the net,
        # so join on the physical output pin used in routed_nets.
        require(source in paths and source in nets, f"unexpected PCRS clock source {source}")
        sinks = paths.pop(source)
        require(net["sinks"] == len(sinks), f"wrong PCRS sink count at {source}")
        branches = {b["instance"] for b in net["branches"]}
        require(len(branches) == len(net["branches"]), f"duplicate PCRS branch at {source}")
        parents = {}

        require(("root_buffer" in net) != ("root_buffers" in net), f"ambiguous PCRS roots at {source}")
        roots = [net["root_buffer"]] if net.get("root_buffer") else net.get("root_buffers", [])
        connect(parents, source, roots, branches)
        connect(parents, source, net["retained_sinks"], sinks)
        connect(parents, source, net.get("gate_leaf_sinks", []), sinks)
        for branch in net["branches"]:
            connect(parents, branch["instance"], branch["children"], sinks if branch["leaf"] else branches)
            connect(parents, branch["instance"], branch.get("direct_sinks", []), sinks)
        used = set()
        for sink, buffers in sinks.items():
            child = sink
            for parent in [*buffers, source]:
                require(parents.get(child) == parent, f"wrong PCRS clock driver at {child}")
                child = parent
            used.update(buffers)
        require(used == branches, f"unused PCRS branch at {source}")
    require(not paths, "missing PCRS clock network")


def verify_copies(tree, copies, members, pins, audit, nets):
    """Cross-check accepted PCRS edits with the final timing graph and DEF."""
    inputs = {}
    for p in audit["pins"]:
        if p["gate"] and not p["clock_pin"]:
            name, _, port = p["pin"].rpartition(":")
            inputs.setdefault(name, {})[port] = nets[p["pin"]]
    require(
        {net["source_instance"] for net in tree["networks"] if "partitioned_from" in net} == copies.keys(), "unexpected partition"
    )
    for name, bits in members.items():
        (net,) = [n for n in tree["networks"] if n["source_instance"] == name]
        require(net["sinks"] == len(bits), f"wrong PCRS sink count at {name}")
        if name in copies:
            edit = copies[name]
            donor = edit["gate"]
            require(inputs[name] == inputs[donor], f"changed gate inputs at {name}")
            require(net["partitioned_from"] == donor and edit["master"] == net["source_master"], f"wrong PCRS donor at {name}")
            require(edit["sinks"] == len(bits) and not net["branches"] and not net["root_buffer"], f"buffered copy at {name}")
        if name in copies or "gate_leaf_sinks" in net:
            direct = [pins[bit] for bit in bits]
            require(sorted(net["gate_leaf_sinks"]) == sorted(direct), f"wrong PCRS direct sinks at {name}")
            driver = nets[name + ":" + net["source_pin"]]
            require(all(nets[pin] == driver for pin in direct), f"wrong DEF gate branch at {name}")


def gate_members(folder, functions, gates, drivers, pins, restored, allow_copies, audit, nets):
    """Keep the mapped gate for each bit, even when PCRS splits multiple donors."""
    controls = {pin.rpartition(":")[0]: pin for pin in gates}
    require(len(controls) == len(gates), "expected one enable per physical gate")
    mapped, outputs = {}, {}
    for function in functions:
        require(not function["parent"] and not function["inverted_clock"], "nested or inverted gate")
        groups = function["flop_pins_by_gate"]
        require(set(function["gates"]) == groups.keys(), "missing mapped gate")
        require(sum(map(len, groups.values())) == function["flop_clock_pins"], "partial gate coverage")
        for output, sinks in groups.items():
            name = output.rpartition(":")[0]
            require(name in controls and name not in outputs.values(), f"missing or ambiguous mapped gate {name}")
            outputs[output] = name
            for sink in sinks:
                require(sink not in mapped, f"duplicate mapped sink {sink}")
                mapped[sink] = name
    require(mapped.keys() <= set(pins.values()), "lost mapped gate sinks")
    donors = {name: name for name in outputs.values()}
    copies = {}
    if allow_copies:
        tree = read(folder / "pcrs_clock.json")
        for edit in tree["gate_partition_trials"]:
            if edit["decision"] == "accepted":
                name, donor = edit["copy"], edit["gate"]
                require(
                    donor in donors and donor not in copies and name in controls and name not in donors,
                    f"ambiguous donor for {name}",
                )
                donors[name] = donor
                copies[name] = edit
                (net,) = [n for n in tree["networks"] if n["source_instance"] == name]
                outputs[name + ":" + net["source_pin"]] = name
    require(donors.keys() == controls.keys(), "gate without accepted partition")
    members = {name: [] for name in controls}
    for bit, chain in drivers.items():
        expected = mapped.get(pins[bit])
        path = [outputs[pin] for pin in chain if pin in outputs]
        require([donors[name] for name in path] == ([expected] if expected else []), f"wrong clock branch at {bit}")
        if restored:
            require(bool(path) == (bit not in restored), f"wrong clock branch at {bit}")
        if path:
            members[path[0]].append(bit)
    require(all(members.values()), "empty gated branch")
    if allow_copies:
        verify_clock_tree(tree, audit, nets)
        verify_copies(tree, copies, members, pins, audit, nets)
    return {controls[name]: controls[donor] for name, donor in donors.items()}, {
        controls[name]: sorted(bits) for name, bits in members.items()
    }


def group_bits(trial, control):
    return sorted(bit for pin, bits in trial["gate_members"].items() if trial["control_origin"][pin] == control for bit in bits)


def target_control(trial):
    """Follow a failed capture check to its physical gate and BSYN donor."""
    setup_gate = trial["worst_path"][-1] in trial["gate_members"]
    failures = trial.get("risks", trial["reject"])
    if setup_gate and "setup" in failures:
        return True
    for check in ("setup", "hold", "endpoint_hold_margin"):
        if check not in failures:
            continue
        if check == "endpoint_hold_margin":
            pin = trial["pcrs_hold"]["worst"]["pin"]
        else:
            pin = trial["limiting_" + check][1]
        # A control check can be on a PCRS copy. For a D check follow
        # the capture branch, never the source of the data path.
        gate = pin if pin in trial["gate_members"] else None
        if pin in trial["data"]:
            bit = pin.removesuffix(":D")
            gate = next((g for g, bits in trial["gate_members"].items() if bit in bits), None)
        if gate:
            trial["control"] = trial["control_origin"][gate]
            trial["recovery"] = {"check": check, "pin": pin, "gate": gate}
            return True
    return setup_gate


def routed_bypass(reference, previews):
    """Recover one timing-limited donor that the forecasts did not isolate."""
    # The fixed-frame buffered control disables gated leaves. It cannot
    # diagnose a miss in the keep forecast, which permits those leaves.
    if reference["mode"] != "keep":
        return None
    failures = set(reference["reject"])
    if not failures or not failures <= {"setup", "hold", "endpoint_hold_margin"}:
        return None
    if len(reference["controls"]) < 2 or not target_control(reference):
        return None
    if "recovery" not in reference and "setup" not in failures:
        # A passing gate setup path cannot identify an unrelated hold failure.
        return None
    bits = group_bits(reference, reference["control"])
    # A word or bit trial can already cover the entire donor. Compare the
    # actual sinks, since placement can renumber gates or create copies.
    if any(sorted(t.get("bypass_bits", [])) == bits for t in previews):
        return None
    return bits


def corner_id(name):
    # Each command has a private workdir. Match merged and slimmed
    # Liberty artifacts there by content, independent of the trial path.
    path = Path(name)
    return "sha256:" + digest(path) if path.parent.name == "liberty" else name


def endpoints(audit):
    return audit["outputs"] + [p for p in audit["pins"] if not p["clock_pin"] and not p["fixed"]]


def check_endpoints(audit, trial):
    """Reconstruct both summaries from individual checks, including output ports."""
    (domain,) = audit["domains"]
    rows = endpoints(audit)
    require(len({p["pin"] for p in rows}) == len(rows) == domain["endpoints"] > 0, "incomplete endpoint coverage")
    require(domain["setup_tns_ps"] == audit["setup_tns_ps"], "inconsistent setup TNS")
    for pin in rows:
        name = pin["pin"]
        require([c["name"] for c in pin["corners"]] == trial["corner_files"], f"incomplete corners at {name}")
        # Setup uses every view, hold only the final one. Do not infer the
        # active set from the fields that survive in the report.
        for check in ("setup", "hold"):
            active = pin["corners"] if check == "setup" else pin["corners"][-1:]
            slacks = [finite(c.get(f"{check}_{edge}_ps")) for c in active for edge in ("rise", "fall")]
            require(min(slacks) == finite(pin[check + "_ps"]), f"inconsistent {check} at {name}")
    for check in ("setup", "hold"):
        values = [(p[check + "_ps"], p["pin"]) for p in rows]
        worst = min(values)
        require(worst[0] == trial[check + "_ps"], f"inconsistent {check} WNS")
        violations = [v for v, _ in values if v < 0]
        # The engine accumulates TNS in single precision, in netlist order.
        require(math.isclose(sum(violations), trial[check + "_tns_ps"], rel_tol=len(violations) * 1e-7), f"inconsistent {check} TNS")
        trial[check + "_violations"] = len(violations)
        trial["limiting_" + check] = worst
    # Keep the two transitions independent. Taking the minimum first can
    # hide a regression when another edge was already limiting this pin.
    trial["timing_views"] = []
    for index, corner in enumerate(trial["timing_corners"]):
        checks = ("setup", "hold") if index == len(trial["timing_corners"]) - 1 else ("setup",)
        for check in checks:
            for edge in ("rise", "fall"):
                slacks = {p["pin"]: p["corners"][index][f"{check}_{edge}_ps"] for p in rows}
                wns, pin = min((value, pin) for pin, value in slacks.items())
                negative = [v for v in slacks.values() if v < 0]
                trial["timing_views"].append(dict(
                    check=check, corner=corner, edge=edge, slack_ps=slacks, limiting_pin=pin,
                    wns_ps=wns, tns_ps=math.fsum(negative), violations=len(negative),
                ))
    trial["outputs"] = sorted(p["pin"] for p in audit["outputs"])
    if "pcrs_hold" in trial:
        trial["pcrs_hold"]["slack_ps"] = {p["pin"]: p["hold_ps"] for p in rows}


def check_setup_path(audit, worst, trial):
    path = worst["path"]
    require(path and len(path) >= 2 and path[-1]["pin"] == worst["endpoint"], "missing setup path")
    require(worst["corner"] == audit["path_corner"] in trial["corner_files"], "changed setup path corner")
    index = trial["corner_files"].index(worst["corner"])
    endpoint = next((p for p in endpoints(audit) if p["pin"] == worst["endpoint"]), None)
    require(endpoint is not None, "unknown setup endpoint")
    edge = path[-1]["dir"]
    slack = finite(endpoint["corners"][index].get(f"setup_{edge}_ps"))
    require(slack == worst["slack_ps"] == trial["setup_ps"], "inconsistent setup path slack")
    trial.update(setup_corner=trial["timing_corners"][index], setup_edge=edge)
    return [point["pin"] for point in path]


def audit_checks(audit, trial):
    """Use the same propagated clock and endpoint coverage checks before and after routing."""
    require(audit["schema_version"] == 1 and audit["hold_computed"], "incomplete hold analysis")
    if audit["model_conflict"] is not None:
        raise ValueError(audit["model_conflict"])
    if audit["borrowed_arcs"]:
        arc = audit["borrowed_arcs"][0]
        raise ValueError(f"missing {arc['kind']} arc {arc['from']} -> {arc['to']} in {arc['corner']}")
    for key in [
        "unsupported",
        "unclocked_flops",
        "unclocked_endpoints",
        "untimed_cells",
        "unmapped_nodes",
        "opaque_cells",
        "unresolved_sinks",
        "undriven_sinks",
        "multiple_driver_sinks",
        "slew_violations",
        "capacitance_violations",
        "fanout_violations",
        "unsupported_clock_phase",
        "unchecked_clock_gate",
        "incomplete_inputs",
        "missing_pulse_checks",
        "pulse_violations",
    ]:
        require(not audit[key], key)
    require(len(audit["domains"]) == 1, "expected one rising-edge clock domain")
    (domain,) = audit["domains"]
    setup, hold = finite(audit["setup_wns_ps"]), finite(domain["hold_wns_ps"])
    require(finite(domain["period_ps"]) > 0 and setup == domain["setup_wns_ps"], "invalid clock domain")
    clocks, data, gates, arrivals = set(), set(), set(), {}
    drivers, gate_clocks, pins = {}, {}, {}
    pulse_checks = unspecified = 0
    high = None
    corners = None
    for pin in audit["pins"]:
        name = pin["pin"]
        instance, _sep, port = name.rpartition(":")
        require(instance and not pin["violations"], f"invalid pin {name}")
        names = [c["name"] for c in pin["corners"]]
        if corners is None:
            corners = {name: corner_id(name) for name in names}
            require(len(set(corners.values())) == len(names), f"duplicate timing corner at {name}")
        require(names and names == list(corners), f"incomplete corners at {name}")
        if pin["clock_pin"]:
            require(pin["propagated"] and pin["clock"] == domain["clock"], f"unpropagated clock {name}")
            if high is None:
                high = finite(pin["source_high_ps"])
            require(0 < high < domain["period_ps"] and pin["source_high_ps"] == high, f"changed source waveform at {name}")
            if pin["gate"]:
                require(instance not in gate_clocks, f"duplicate gate clock {name}")
                gate_clocks[instance] = {}
            else:
                require(instance not in clocks, f"duplicate clock {name}")
                clocks.add(instance)
                drivers[instance] = pin["clock_drivers"]
                pins[instance] = name
            for c in pin["corners"]:
                require(c["supported"], f"unsupported clock at {name}")
                checked = False
                for phase, source_edge, opposite, duration in (
                    ("high", "rise", "low", high),
                    ("low", "fall", "high", domain["period_ps"] - high),
                ):
                    wave = c[phase]
                    require(wave["source_edge"] == source_edge, f"wrong source edge at {name}")
                    width = finite(wave["width_ps"])
                    expected = duration + finite(c[opposite]["early_ps"]) - finite(wave["late_ps"])
                    # The timer computes pulse widths and slacks in single precision.
                    tolerance = domain["period_ps"] * 1e-6
                    require(width > 0 and math.isclose(width, expected, abs_tol=tolerance), f"invalid pulse {name}")
                    require(("minimum_ps" in wave) == ("slack_ps" in wave), f"incomplete pulse check {name}")
                    if "slack_ps" in wave:
                        minimum = finite(wave["minimum_ps"])
                        slack = finite(wave["slack_ps"])
                        require(0 <= minimum <= width and slack >= 0, f"pulse violation {name}")
                        require(math.isclose(width - minimum, slack, abs_tol=tolerance), f"inconsistent pulse slack {name}")
                        pulse_checks += 1
                        checked = True
                    else:
                        unspecified += 1
                    for slew in ("early_slew_ps", "late_slew_ps"):
                        require(finite(wave[slew]) >= 0, f"invalid clock slew {name}")
                    for edge in ("early_ps", "late_ps"):
                        value = finite(wave[edge])
                        if pin["gate"]:
                            gate_clocks[instance].setdefault(corners[c["name"]], {})[phase + "_" + edge] = value
                        else:
                            arrivals[name, corners[c["name"]], phase, edge] = value
                require(checked, f"missing pulse check {name}")
        elif not pin["fixed"]:
            require(pin["complete"], f"incomplete input {name}")
            if pin["gate"]:
                gates.add(name)
            else:
                require(port == "D" and instance not in data, f"expected one D input at {name}")
                data.add(instance)
            require(pin["setup_edges"] == pin["hold_edges"] == 1, f"expected rising capture at {name}")
    require(pulse_checks == audit["pulse_checks"] and clocks and clocks == data, "incomplete register coverage")
    require(unspecified == audit["unspecified_phases"], "inconsistent unspecified pulse count")
    require({name.rpartition(":")[0] for name in gates} == gate_clocks.keys(), "unmatched gate clock")
    trial.update(
        corner_files=list(corners),
        timing_corners=list(corners.values()),
        gate_arrivals=gate_clocks,
        clock_drivers=drivers,
        setup_ps=setup,
        hold_ps=hold,
        setup_tns_ps=finite(audit["setup_tns_ps"]),
        hold_tns_ps=finite(domain["hold_tns_ps"]),
        data=sorted(i + ":D" for i in data),
        pulse_checks=pulse_checks,
        unspecified_phases=audit["unspecified_phases"],
        period_ps=domain["period_ps"],
        source_high_ps=high,
        clock=domain["clock"],
    )
    check_endpoints(audit, trial)
    return arrivals, gates, pins


def output_drivers(audit):
    drivers = {}
    for driver, *sinks in audit["signal_nets"]:
        for sink in sinks:
            if sink.startswith("PIN:"):
                port = sink[4:]
                require(port not in drivers, f"multiple drivers at {sink}")
                drivers[port] = driver
    return drivers


def physical_state(structure, audit, trial):
    """Join a renamed instance only via a direct flop output in both netlists."""
    ports = structure.get("state_outputs", [])
    if not ports:
        return structure
    flops = {row["instance"] for row in structure["mapped_state"] if row["kind"] == "flop"}
    clocks = trial["clock_drivers"].keys()
    drivers = output_drivers(audit)
    aliases, outputs, seen = {}, {}, set()
    for row in ports:
        port = row["port"]
        mapped, _, pin = row["driver"].rpartition(":")
        placed, _, terminal = drivers.get(port, "").rpartition(":")
        require(mapped in flops and pin and port not in seen, f"invalid mapped flop output {port}")
        seen.add(port)
        # An intervening output buffer or inverter supplies no direct
        # evidence. Keep the usual exact instance match in that case.
        if placed not in clocks or pin != terminal:
            continue
        if mapped != placed:
            require(mapped not in clocks and placed not in flops, f"conflicting state at {port}")
            require(aliases.setdefault(mapped, placed) == placed, f"ambiguous physical state at {port}")
        outputs[port] = placed + ":" + pin
    trial["state_outputs"] = outputs
    if not aliases:
        return structure
    require(len(set(aliases.values())) == len(aliases), "multiple mapped flops share one physical state")
    trial["physical_aliases"] = aliases

    def physical(pin):
        instance, sep, local = pin.rpartition(":")
        return aliases.get(instance, instance) + sep + local

    # Work on the decoded census only. Retain the original names in the
    # signed-off file and the exact correspondence in the selection report.
    for row in structure["mapped_state"]:
        row["instance"] = aliases.get(row["instance"], row["instance"])
        for item in row["inputs"]:
            item["pin"] = physical(item["pin"])
            if "driver" in item:
                item["driver"] = physical(item["driver"])
    for function in structure["gating_functions"]:
        for output, sinks in function["flop_pins_by_gate"].items():
            function["flop_pins_by_gate"][output] = [physical(pin) for pin in sinks]
    return structure


def bind_mapped_state(structure, trial, pins):
    """Join placed sinks to mapped clock and data pins, retaining the port bit at every region crossing."""
    cells, outputs = {}, {}
    for row in structure["mapped_state"]:
        name = row["instance"]
        require(name and name not in cells, f"duplicate mapped state {name}")
        inputs = {}
        for item in row["inputs"]:
            pin = item["pin"]
            require(pin.rpartition(":")[0] == name and pin not in inputs, f"invalid mapped pin {pin}")
            require(not item.get("ambiguous"), f"ambiguous mapped region output at {pin}")
            for port in item.get("region_outputs", []):
                key = (port["region"], port["occurrence"], port["port"], port["bit"])
                require(key[0] and key[2] and key[3] >= 0, f"invalid mapped region output at {pin}")
                driver = item.get("driver", item.get("constant"))
                require(driver is not None and outputs.setdefault(key, driver) == driver, f"conflicting mapped drivers at {pin}")
            inputs[pin] = item
        cells[name] = {**row, "inputs": inputs}

    donors = {control.rpartition(":")[0] for control in trial["control_origin"].values()}
    require(cells.keys() == pins.keys() | donors, "incomplete mapped state coverage")
    branches = {bit: trial["control_origin"][pin] for pin, bits in trial["gate_members"].items() for bit in bits}
    expected, sinks_seen = {}, set(pins.values())
    for function in structure["gating_functions"]:
        for output, sinks in function["flop_pins_by_gate"].items():
            for sink in sinks:
                require(sink in sinks_seen and sink not in expected, f"invalid mapped sink {sink}")
                expected[sink] = output
    for bit, clock in pins.items():
        row = cells[bit]
        inputs = row["inputs"]
        require(row["kind"] == "flop" and clock in inputs and bit + ":D" in inputs, f"missing mapped clock or data at {bit}")
        data = inputs[bit + ":D"]
        require(data.get("driver") or "constant" in data, f"missing mapped data driver at {bit}")
        source = inputs[clock].get("driver")
        require(source, f"missing mapped clock driver at {bit}")
        donor = branches.get(bit)
        output = expected.get(clock)
        require(bool(output) == bool(donor), f"wrong mapped clock at {bit}")
        if donor:
            name = donor.rpartition(":")[0]
            gate = cells[name]
            require(gate["kind"] == "gate" and donor in gate["inputs"], f"missing mapped control {donor}")
            require(gate["inputs"][donor].get("driver"), f"missing mapped enable driver at {donor}")
            require(output.rpartition(":")[0] == name, f"wrong mapped donor at {bit}")
            # With a direct ICG connection the innermost output must
            # belong to that exact occurrence. A buffer can be in a
            # different region, in which case the census traces through it.
            if source == output and "region" in gate:
                producer = (gate["region"], gate["occurrence"])
                consumer = (row.get("region"), row.get("occurrence"))
                ports = inputs[clock].get("region_outputs", [])
                if producer != consumer or ports:
                    require(ports and (ports[-1]["region"], ports[-1]["occurrence"]) == producer, f"wrong mapped region at {bit}")
        if source.rpartition(":")[0] in donors:
            require(source == output, f"wrong mapped gate output at {bit}")
        row.update(clock_pin=clock, mapped_control=donor)
    trial["mapped_state"] = cells


def check_propagation(design, audit):
    """Match each audited clock edge to the final timing report."""
    scale = finite(design["time_unit_ps"])
    require(scale > 0, "invalid time unit")
    rows = design["propagated_clock_sinks"]
    sinks = {(p["pin"], p["corner"]): p for p in rows}
    require(len(sinks) == len(rows), "duplicate propagated clock sink")
    for pin in audit["pins"]:
        if not pin["clock_pin"]:
            continue
        for corner in pin["corners"]:
            name = pin["pin"]
            sink = sinks.pop((name, corner["name"]), None)
            require(sink and sink["clock"] == pin["clock"], f"missing propagated clock at {name}")
            for view in ("early", "late"):
                for edge, phase in (("rise", "high"), ("fall", "low")):
                    sample, wave = sink[view][edge], corner[phase]
                    require(sample["source_edge"] == wave["source_edge"], f"changed source edge at {name}")
                    for field, suffix in (("arrival", "_ps"), ("slew", "_slew_ps")):
                        measured = finite(sample[field]) * scale
                        require(math.isclose(measured, wave[view + suffix], abs_tol=1e-6), f"changed {view} {edge} {field} at {name}")
    require(not sinks, "unaudited propagated clock sinks")
    rows = design["endpoint_slacks"]
    reported = {p["pin"]: p for p in rows}
    require(len(rows) == len(reported), "duplicate timing endpoint")
    for pin in endpoints(audit):
        name = pin["pin"]
        row = reported.pop(name, None)
        require(row, f"missing timing endpoint {name}")
        for check in ("setup", "hold"):
            slack = finite(row.get(check)) * scale
            require(math.isclose(slack, pin[check + "_ps"], abs_tol=1e-6), f"changed {check} at {name}")
    require(not reported, "unaudited timing endpoints")


def audit_bank(folder, qor, trial, allow_copies=False, rcx=False):
    """Match a single D per CLK. Never compare extrema of different endpoint sets."""
    route = folder / "route"
    place = qor["place"]
    rc = place["route"]
    require(rc["complete"] and rc["rc_extracted_nets"] > 0 and not place["untied_loads"], "incomplete route")
    for key in ("unrouted", "findings", "rc_estimated_nets", "rc_unrouted_estimated_nets", "rc_fallback"):
        require(not rc[key], key)
    # With a route handoff place.legal describes the provisional frame. Routing owns site assignment.
    stats = read(route / "stats.json")
    for key in ("verify_cell_off_site", "verify_cell_overlap", "verify_open_nets", "verify_short"):
        require(stats[key] == 0, key)
    for key, value in stats.items():
        if key.startswith("verify_"):
            require(value == 0, key)
    audit = read(route / "clock_audit.json")
    arrivals, gates, pins = audit_checks(audit, trial)
    drivers = trial["clock_drivers"]
    clocks = set(drivers)
    setup = trial["setup_ps"]
    require(math.isclose(setup, finite(rc["wns_ps"]), rel_tol=1e-12), "inconsistent routed setup")
    (design,) = read(folder / "timing.json")["designs"]
    parasitics = design["parasitics"]
    if rcx:
        require(
            parasitics["model"] == "detailed_route_rcx"
            and re.fullmatch(r"rcx:detailed_route_rcx:[0-9a-f]{16}", parasitics["identity"]),
            "missing detailed route RCX",
        )
        trial["rcx_identity"] = parasitics["identity"]
    else:
        require(parasitics["identity"].endswith(":routed"), "incomplete final timing")
    require(
        design["module"] == qor["top"]
        and design["constraints_complete"]
        and design["timing_cells_complete"]
        and not parasitics["approximate"]
        and not design["unsupported"]
        and not design["opaque_logic_nodes"],
        "incomplete final timing",
    )
    require(design["parasitics"]["nets"] == rc["rc_extracted_nets"], "incomplete routed RC coverage")
    check_propagation(design, audit)
    worst = design["setup_summary"]["worst_setup"]
    final_path = check_setup_path(audit, worst, trial)
    structure = physical_state(read(folder / "pcrs_clock_structure.json"), audit, trial)
    (physical,) = structure["domains"]
    functions = structure["gating_functions"]
    require(
        structure["flop_clock_pins"] == physical["rising_flop_pins"] == len(clocks)
        and physical["clock_pins"] == len(clocks)
        and physical["root"] == trial["clock"]
        and not structure["pins_without_active_root"]
        and not structure["unresolved_clock_pins"]
        and not structure["state_instances_without_clock_pin"],
        "expected one rising-edge clock",
    )
    restored = set(trial.get("parent_bits", []))
    require(bool(functions) == bool(gates) and restored <= clocks, "inconsistent gate or restored clocks")
    require(not restored or (gates and restored < clocks), "missing residual gate")
    for instance, chain in drivers.items():
        require(chain and chain[-1] == physical["root"], f"missing clock root at {instance}")
    nets = routed_nets(folder, pins, drivers, audit)
    origins, members = gate_members(folder, functions, gates, drivers, pins, restored, allow_copies, audit, nets)
    if trial.get("late"):
        loads = control_loads(nets, design, clocks, gates, trial["late"])
        require(loads == timed_data_loads(audit, clocks, gates, trial["late"]), "changed late input loads")
        trial["late_loads"] = loads
    trial["gate_members"] = members
    trial["control_origin"] = origins
    bind_mapped_state(structure, trial, pins)
    path = (route / "worst_path.txt").read_text().strip().split(" -> ")
    require(len(path) >= 2 and path[0] and path[-1], "missing limiting path")
    require(final_path == path, "inconsistent limiting path")
    trial.update(loop_nets=rc["rc_loop_nets"], area_um2=finite(design["area"]), wire_nm=stats["q_wire_nm"])
    bind_controls(qor, trial, path)
    return arrivals


def bind_source_bits(qor, trial):
    """Join the original state to the verified physical branch for an occurrence trial."""
    restored = set(trial.get("parent_bits", []))
    drivers = trial["clock_drivers"]
    branches = {}
    for pin, bits in trial["gate_members"].items():
        for bit in bits:
            require(bit not in branches, f"duplicate gated sink {bit}")
            branches[bit] = pin
    if restored:
        require(branches.keys() == drivers.keys() - restored, "wrong restored gate membership")
    sources, identities, names, words = {}, set(), {}, {}
    for row in qor["clock_sources"]:
        name = row["register"]
        # Each merged word contributes one physical sink per lane. Keep all
        # original occurrences, including the ones whose Q was deleted.
        aliases = row.get("aliases", [])
        group = []
        for origin in (row, *aliases):
            register = origin["register"]
            require(register.startswith(origin["scope"]) and row["stage"] == 0, "unresolved source occurrence")
            anonymous = origin.get("anonymous", False)
            if anonymous:
                require(register == f"{origin['scope']}flop_{origin['node']}", f"wrong unnamed source occurrence at {register}")
            key = (origin["definition"], origin["scope"], origin["node"])
            identity = (key, row["stage"], row["bit"])
            require(identity not in identities, "duplicate source bit")
            identities.add(identity)
            require(names.setdefault(register, key) == key, f"ambiguous source register {register}")
            group.append((key, register, anonymous))
        width = row.get("width")
        require(bool(aliases) == (width is not None), f"incomplete merge at {name}")
        members, expected, lanes = words.setdefault(name, (group, width, set()))
        require(members == group and width == expected, f"inconsistent source group at {name}")
        lanes.add(row["bit"])
        bit = f"{name}[{row.get('declared_bit', row['bit'])}]"
        if row["bit"] == 0 and name in drivers:
            require(bit not in drivers, f"ambiguous scalar bit {name}")
            bit = name
        require(bit in drivers and bit not in sources, f"ambiguous source bit {bit}")
        require(row["restored"] == (bit in restored), f"stale clock choice at {bit}")
        pin = branches.get(bit)
        sources[bit] = {**row, "physical_control": pin, "mapped_control": trial["control_origin"][pin] if pin else None}
    for name, (_, width, lanes) in words.items():
        if width is not None:
            require(len(lanes) == width and min(lanes) == 0 and max(lanes) == width - 1, f"incomplete merged word {name}")
    require(sources.keys() == branches.keys() | restored, "incomplete source bit coverage")
    trial["source_bits"] = sources


def bind_controls(qor, trial, path):
    if trial.get("parent_bits") or "clock_sources" in qor:
        bind_source_bits(qor, trial)
    origins = trial["control_origin"]
    controls = sorted(set(origins.values()))
    trial.update(
        controls=controls,
        control=origins.get(path[-1], controls[0] if len(controls) == 1 else None),
        worst_path=path,
        mapped_setup_ps=finite(qor["bsyn"]["selected"]["wns_ps"]),
    )
    for donor in controls:
        (mapped,) = [entry for entry in qor["bsyn"]["clock_controls"] if entry["pin"] == donor]
        selected = mapped["selected"]
        require(selected["checks_complete"], "incomplete BSYN control checks")
        corners = trial["corner_files"]
        require(selected["setup_corner"] == corners[0], f"changed BSYN setup corner at {donor}")
        require(selected["hold_corner"] == corners[-1], f"changed BSYN hold corner at {donor}")


def preview_bank(qor, trial, structure):
    """Resolve projected gate pins to BSYN donors through the physical clock chains."""
    require(qor["kind"] == "clock_preview", "expected provisional PCRS timing")
    arrivals, gates, pins = audit_checks(qor["clock_audit"], trial)
    structure = physical_state(structure, qor["clock_audit"], trial)
    worst = qor["setup_summary"]["worst_setup"]
    path = check_setup_path(qor["clock_audit"], worst, trial)
    copies = qor["copies"]
    controls = {pin.rpartition(":")[0]: pin for pin in gates}
    require(len(controls) == len(gates) and copies.keys() <= controls.keys(), "ambiguous predicted controls")
    origins = {pin: controls[copies.get(name, name)] for name, pin in controls.items()}
    members = {pin: [] for pin in gates}
    for bit, chain in trial["clock_drivers"].items():
        require(chain and chain[-1] == trial["clock"], f"missing predicted root at {bit}")
        branch = [controls[p.rpartition(":")[0]] for p in chain if p.rpartition(":")[0] in controls]
        require(len(branch) <= 1, f"nested predicted gates at {bit}")
        if branch:
            members[branch[0]].append(bit)
    require(all(members.values()), "empty predicted branch")
    trial.update(control_origin=origins, gate_members={pin: sorted(bits) for pin, bits in members.items()})
    if trial.get("late"):
        trial["late_loads"] = timed_data_loads(qor["clock_audit"], pins, gates, trial["late"])
    bind_mapped_state(structure, trial, pins)
    bind_controls(qor, trial, path)
    return arrivals


def match_state(trial, baseline):
    """Return reference-to-trial renames proved by matching top-level outputs."""
    before, after = baseline["clock_drivers"].keys(), trial["clock_drivers"].keys()
    if before == after:
        return {}
    missing, added = before - after, after - before
    aliases = {}
    for port, driver in baseline.get("state_outputs", {}).items():
        old, _, pin = driver.rpartition(":")
        new, _, terminal = trial.get("state_outputs", {}).get(port, "").rpartition(":")
        if not new or (old not in missing and new not in added):
            continue
        require(old in missing and new in added and pin == terminal, f"conflicting state output {port}")
        require(aliases.setdefault(old, new) == new, f"ambiguous replacement of {old}")
    require(
        aliases.keys() == missing and set(aliases.values()) == added and len(before) == len(after),
        "changed state without a unique output correspondence",
    )
    trial["state_replacements"] = aliases
    return aliases


def bind_replacements(trial, baseline):
    aliases = match_state(trial, baseline)
    inherited = {pin: [aliases.get(b, b) for b in bits] for pin, bits in baseline["gate_members"].items()}
    current = {bit: pin for pin, bits in trial["gate_members"].items() for bit in bits}
    trial["replacement_controls"] = {
        pin: sorted({current[b] for b in bits if b in current}) for pin, bits in inherited.items()
    }
    restored = set(trial["clock_drivers"]) - current.keys()
    restored.update(pin.rpartition(":")[0] for pin in trial.get("late_loads", []))
    trial["restored_checks"] = {
        pin: [bit + ":D" for bit in bits if bit in restored]
        for pin, bits in inherited.items()
        if restored.intersection(bits)
    }


def compare_endpoint_views(trial, baseline):
    """Compare matching checks across copies, merges, renames and restorations to D."""
    renamed = {old + ":D": new + ":D" for old, new in trial.get("state_replacements", {}).items()}
    ordinary = baseline["data"] + baseline["outputs"]
    pairs = [(pin, renamed.get(pin, pin)) for pin in ordinary]
    for source in baseline["gate_members"]:
        targets = trial["replacement_controls"][source] + trial["restored_checks"].get(source, [])
        require(targets, f"missing replacement checks for {source}")
        pairs.extend((source, pin) for pin in targets)
    reference = set(ordinary) | baseline["gate_members"].keys()
    current = set(trial["data"] + trial["outputs"]) | trial["gate_members"].keys()
    require({pin for _, pin in pairs} == current, "unmatched trial checks")
    copies = {pin for pin in trial["gate_members"] if pin not in reference and trial["control_origin"][pin] != pin}
    report = trial.get("pcrs_hold")
    require((report is not None) == ("pcrs_hold" in baseline), "changed PCRS hold policy")
    if report is not None:
        require(report.get("percent") == baseline["pcrs_hold"].get("percent"), "changed PCRS hold margin policy")
    failed_pairs = set()
    hold_losses = []
    require(len(baseline["timing_views"]) == len(trial["timing_views"]) > 0, "changed timing view count")
    for old, view in zip(baseline["timing_views"], trial["timing_views"]):
        for key in ("check", "corner", "edge"):
            require(view[key] == old[key], f"changed timing {key}")
        before, after = old["slack_ps"], view["slack_ps"]
        require(before.keys() == reference and after.keys() == current, "incomplete endpoint view")
        protect = report is not None and view["check"] == "hold"
        margin = report["margin_ps"] if protect else 0
        losses = []
        for source, pin in pairs:
            # A new copy owes the whole reserve on both transitions. A
            # survivor inherits the floors of every donor it replaces.
            floor = margin if pin in copies else min(margin, before[source])
            loss = floor - after[pin]
            if loss > 1e-4:  # Same tolerance as pass/place/clock_bounds.hpp.
                losses.append((loss, source, pin, floor))
                if protect:
                    failed_pairs.add((source, pin))
        view.update(comparisons=len(pairs), shortfalls=len(losses))
        if losses:
            loss, source, pin, floor = max(losses)
            view["worst"] = dict(
                reference_pin=source, pin=pin, reference_ps=before[source], floor_ps=floor,
                trial_ps=after[pin], shortfall_ps=loss, corner=view["corner"], edge=view["edge"],
            )
            if protect:
                hold_losses.append(view["worst"])
    if report is not None:
        report.update(checks=len(pairs), violations=len(failed_pairs))
        if hold_losses:
            report["worst"] = max(hold_losses, key=lambda v: v["shortfall_ps"])
            trial["reject"].append("endpoint_hold_margin")


def assess_timing(trial, arrivals, baseline, original, fraction, reserve):
    bind_replacements(trial, baseline)
    for key in ("period_ps", "source_high_ps", "clock", "outputs"):
        require(trial[key] == baseline[key], f"changed {key}")
    aliases = trial.get("state_replacements", {})
    if aliases:
        data = {old + ":D": new + ":D" for old, new in aliases.items()}
        clocks = {baseline["mapped_state"][old]["clock_pin"]: trial["mapped_state"][new]["clock_pin"] for old, new in aliases.items()}
        original = {(clocks.get(pin, pin), *rest): value for (pin, *rest), value in original.items()}
        require(trial["data"] == sorted(data.get(pin, pin) for pin in baseline["data"]), "changed data")
    else:
        require(trial["data"] == baseline["data"], "changed data")
    require(arrivals.keys() == original.keys(), "changed clock pins or corners")
    shift, pin = max((abs(value - original[key]), key) for key, value in arrivals.items())
    # The gate's clock can move farther than the flops even for a single
    # donor. Match each physical gate to every branch it inherited.
    original_gate = {aliases.get(bit, bit): pin.rpartition(":")[0] for pin, bits in baseline["gate_members"].items() for bit in bits}
    for pin_name, bits in trial["gate_members"].items():
        name = pin_name.rpartition(":")[0]
        corners = trial["gate_arrivals"][name]
        require(all(bit in original_gate for bit in bits), f"missing reference gate at {name}")
        for donor in sorted({original_gate[bit] for bit in bits}):
            reference = baseline["gate_arrivals"][donor]
            require(corners.keys() == reference.keys(), f"changed gate corners at {name}")
            for corner, edges in corners.items():
                for edge, value in edges.items():
                    displacement = abs(value - reference[corner][edge])
                    if displacement > shift:
                        shift, pin = displacement, (name, corner, edge, donor)
    trial.update(shift_ps=shift, shift_at=pin, hold_reserve_ps=delay_ps(reserve, trial))
    if trial["setup_ps"] < 0 or trial["setup_tns_ps"] < 0:
        trial["reject"].append("setup")
    if trial["hold_ps"] < trial["hold_reserve_ps"] or trial["hold_tns_ps"] < 0:
        trial["reject"].append("hold")
    compare_endpoint_views(trial, baseline)
    if shift > fraction * trial["period_ps"]:
        trial["reject"].append("arrival")


def qualify(trial, arrivals, baseline, original, fraction, reserve):
    # A loop cut for tree extraction is useful for comparing alternatives, but
    # cannot certify either the reference arrivals or a replacement.
    if trial["loop_nets"]:
        trial["reject"].append("rc_loop_nets")
    if baseline["loop_nets"] and baseline is not trial:
        trial["reject"].append("reference_rc_loop_nets")
    assess_timing(trial, arrivals, baseline, original, fraction, reserve)


def flags(settings):
    return [item for key, value in settings.items() for item in ("--set", f"{key}={value}")]


def search_options(binary, args):
    # Use the CLI registry for names and defaults. Driver controls never
    # reach a trial's synthesis recipe or its incremental cache key.
    prefix = "synth.clock.fallback."
    result = subprocess.run([binary, "list", "options", "^" + re.escape(prefix)], capture_output=True, text=True, check=True)
    defaults = {o["name"]: o["default"] for o in json.loads(result.stdout)["items"]}
    settings = {}
    for flag in args.set:
        key, sep, value = flag.partition("=")
        require(key and sep and (value or key in ("synth.rcx_rules", "synth.clock.tree.cells")), f"expected KEY=VALUE, got {flag}")
        settings[key] = value
    disabled = settings.get(prefix + "optional_gates") == "false"
    for key, default in defaults.items():
        name = key.removeprefix(prefix)
        value = settings.pop(key, default)
        if name == "pass_limit":
            require(not value or value.isdecimal(), f"expected integer for {key}")
            value = int(value) if value else None
        elif name == "hold_percent":
            value = delay_option(value)
        elif name == "fixed_flops":
            value = Path(value) if value else None
        elif name == "optional_gates" and value == "auto":
            value = args.source.suffix == ".prp"
        else:
            require(value in ("true", "false"), f"expected true or false for {key}")
            value = value == "true"
        setattr(args, name, value)
    require(not disabled or not (args.split_optional or args.split_bits),
            "split choices require optional gates")
    args.spef = settings.pop("synth.dr.spef", None)
    args.settings = settings


class Search:
    def __init__(self, binary, args, root):
        self.binary = binary
        self.args = args
        self.rcx = bool(args.spef)
        self.root = root
        self.run = Path(tempfile.mkdtemp(prefix="run-", dir=root))
        self.report = {
            "commands": [],
            "schema_version": 1,
            "top": args.top,
            "hold_percent": args.hold_percent,
            "inputs": {},
            "trials": [],
            "selected": None,
        }
        self.settings = {
            "synth.mapper": "bsyn",
            "synth.clock.report": "true",
            "synth.clock.source_names": "true",
            "synth.clock.audit": "true",
            "synth.clock.tree": "true",
            "synth.clock.tree.balance": "verified",
            # The trials are compared pin by pin: no arrival moves by more than the fraction of the period below, and all
            # trees have the same leaf buffers, whether clock gates drive leaves or not.
            "synth.clock.tree.windows": "false",
            "synth.clock.tree.leaf_drive_steps": "0",
            "synth.clock.tree.gated_leaves": "4",
            "synth.clock.tree.skew_period_fraction": "0.05",
            # Compare alternative clocks from a common placement. This
            # command has an explicit hold floor and verifies each trial.
            "synth.clock.tree.after_gr": "false",
            "synth.dr.hold_repair_rounds": "3",
            "synth.dr.hold_max_area_frac": "0.05",
            "synth.place.virtual_buffers.after_gr": "true",
            "synth.backsynth.clock_priority": "true",
            "synth.backsynth.predict_clock": "true",
            "synth.place": "true",
            "synth.place.legalize": "true",
            "synth.place.learn": "off",  # the alternatives start from the same placement
            "synth.route": "true",
        }
        self.common = {}
        self.proof_graphs = {}
        self.choice_proofs = {}
        self.mapped_proofs = {}
        self.baseline = None
        self.original = None
        self.fixed = None
        self.keep = None
        self.planning = False
        self.plans = {}

    def snapshot(self, path):
        path = Path(path).resolve(strict=True)
        sha = digest(path)
        self.report["inputs"][str(path)] = sha
        target = self.root / "inputs" / sha / path.name
        target.parent.mkdir(parents=True, exist_ok=True)
        if not target.exists():
            shutil.copyfile(path, target)
        require(sha == digest(target), f"input changed or snapshot damaged: {path}")
        return str(target)

    def prepare(self):
        suffix = self.args.source.suffix
        require(suffix in {".prp", ".v", ".sv"}, "expected one Pyrope, Verilog or SystemVerilog source")
        pyrope = suffix == ".prp"
        # Slang banks historically used required gates only. Opt in to
        # the shared choice explicitly or as part of proving a split.
        self.try_optional = self.args.optional_gates or self.args.split_optional or self.args.split_bits
        self.report["try_optional"] = self.try_optional
        self.source = self.snapshot(self.args.source)
        self.report["source"] = self.source
        self.rtl = [self.source] if pyrope else [self.source, "--reader", "slang"]
        self.report["reader"] = "pyrope" if pyrope else "slang"
        self.report["compiler"] = digest(self.binary)
        self.report["driver"] = digest(Path(__file__))
        allowed = {
            "synth.liberty",
            "synth.lef",
            "synth.wire_rc",
            "synth.wire_spread",
            "synth.rcx_rules",
            "synth.route.io_layers",
            "synth.route.layers",
            "synth.route.timing_coupling",
            "synth.gr.layer_adjustment",
            "synth.gr.fastroute",
            "synth.sdc",
            "synth.fanout.max",
            "synth.fanout.reset_max",
            "synth.fanout.clock_max",
            "synth.fanout.deadline",
            "synth.backsynth.clock_balance",
            "pass.bsyn.topology",
            "synth.backsynth.replay",
            "synth.backsynth.calls",
            "synth.backsynth.work",
            "synth.backsynth.max_area",
            "synth.backsynth.virtual_buffers",
            "synth.backsynth.delay_exponent",
            "synth.timing.local_sizing",
            "synth.timing.fast_candidates",
            "synth.clock.tree.after_gr",
            "synth.clock.tree.rcx",
            "synth.clock.tree.incremental_trials",
            "synth.clock.tree.gated_leaves",
            "synth.clock.tree.gate_copies",
            "synth.clock.tree.bypass_buffers",
            "synth.clock.tree.cells",
            "synth.clock.tree.fast_trunk",
            "synth.clock.tree.window_split",
            "synth.clock.tree.leaf_drive_steps",
            "synth.clock.tree.skew_period_fraction",
            "synth.clock.tree.skew_hold_margin_percent",
            "synth.clock.gate_min_bits",
            "synth.clock.tree.leaf_pull",
            "synth.covers",
            "synth.place.cell_repulsion.start",
            "synth.place.cell_repulsion.weight",
            "synth.place.iterations",
            "synth.place.grid.density",
            "synth.place.utilization",
            "synth.place.core_margin_tracks",
            "synth.place.legroute.plan.dense",
            "synth.place.legroute.plan.headroom",
            "synth.place.meet_limits",
            "synth.place.path_size",
            "synth.place.recover_area",
            "synth.place.pcrs.reset_pipeline",
            "synth.dr.hold_repair_rounds",
            "synth.dr.hold_keep_wns",
            "synth.dr.hold_max_area_frac",
            "synth.dr.hold_setup_margin_percent",
            "synth.dr.hold_setup_tolerance_percent",
            "synth.dr.hold_min_gain_percent",
            "synth.dr.hold_target_percent",
        }
        for key, value in self.args.settings.items():
            if key in {"lhd.jobs", "lhd.ram_max_gb", "lhd.incremental", "compile.aegraph.rules_disable"}:
                self.common[key] = value
            else:
                require(key in allowed, f"unsupported clock-fallback setting {key}")
                self.settings[key] = value
        if self.rcx:
            require(self.settings.get("synth.clock.tree.rcx", "true") == "true", "synth.dr.spef requires placement RCX")
            self.settings["synth.clock.tree.rcx"] = "true"
            self.report["rcx"] = True
            self.report["spef"] = str(Path(self.args.spef).absolute())
        for key in ("synth.liberty", "synth.sdc", "synth.lef"):
            require(key in self.settings, f"missing --set {key}")
            self.settings[key] = ",".join(self.snapshot(file) for file in self.settings[key].split(","))
        for key in ("synth.rcx_rules", "synth.route.timing_coupling", "synth.gr.fastroute"):
            if self.settings.get(key):
                self.settings[key] = self.snapshot(self.settings[key])
        wire = self.settings.get("synth.wire_rc", "auto")
        if wire not in ("auto", "0") and "," not in wire:
            self.settings["synth.wire_rc"] = self.snapshot(wire)
        for key in ("synth.dr.hold_target_percent", "synth.dr.hold_setup_margin_percent"):
            if key in self.settings:
                value = finite(float(self.settings[key].removesuffix("%")))
                require(value >= 0, f"negative {key}")
                self.settings[key] = str(value)
        if self.args.plan_first:
            require(self.settings.get("synth.backsynth.replay", "off") == "off", "clock previews require backsynth.replay=off")
            self.settings["synth.backsynth.replay"] = "off"
        if self.args.pass_limit is not None:
            minimum = 4 if self.args.plan_first else 1
            require(self.args.pass_limit >= minimum, f"expected synth.clock.fallback.pass_limit of at least {minimum}")
            require(self.settings.get("synth.backsynth.replay", "off") == "off", "pass limit requires backsynth.replay=off")
            self.settings["synth.backsynth.replay"] = "off"
            # An area restart would silently repeat both the pilot and the final search.
            self.settings["synth.place.area_restarts"] = "0"
            self.report["pass_budget"] = {"limit": self.args.pass_limit, "charged": 0, "skipped": []}
        if self.args.fixed_flops:
            # A failed route has no physical result to restore. Adaptive
            # replay would spend another search budget and change the mapped
            # competitor on each retry. Keep physical and proof reuse.
            require(
                self.settings.get("synth.backsynth.replay", "off") == "off", "fixed flop comparisons require backsynth.replay=off"
            )
            self.settings["synth.backsynth.replay"] = "off"
            route = self.args.fixed_flops.resolve(strict=True) / "route"
            audit = read(Path(self.snapshot(route / "clock_audit.json")))
            names = [p["pin"].rpartition(":")[0] for p in audit["pins"] if p["clock_pin"] and not p["gate"]]
            self.fixed = set(names)
            require(self.fixed and len(self.fixed) == len(names) and not audit["unclocked_flops"], "incomplete seed clock pins")
            seed = Path(self.snapshot(route / "routed.def"))
            self.frame = flop_frame(seed, self.fixed, seed=True)
            # A coordinate-only seed still needs an exact name match. A
            # routed seed can identify a renamed register by its output.
            if audit.get("signal_nets"):
                text = seed.read_text()
                nets, _ = def_connections(text)
                check_signal_nets(text, nets, audit)
                outputs = {k: v for k, v in output_drivers(audit).items() if v.rpartition(":")[0] in self.fixed}
                if outputs:
                    self.settings["synth.clock.fixed_outputs"] = json.dumps(outputs, sort_keys=True, separators=(",", ":"))
            frame = self.run / "fixed.def"
            frame.write_text(self.frame)
            self.settings["synth.place.floorplan"] = self.snapshot(frame)
            self.report["fixed_flops"] = {"count": len(names), "sha256": digest(frame)}
        if self.rcx:
            path = Path(self.args.spef)
            output = path.parent.resolve() / path.name
            require(str(output.resolve()) not in self.report["inputs"], "SPEF output would replace an input")
            require(not output.is_relative_to(self.root), "SPEF output must be outside the managed clock_fallback directory")
        self.copy_limit = int(self.settings.get("synth.clock.tree.gate_copies", 1))
        require(self.copy_limit >= 1, "expected a positive gate copy budget")
        require(
            self.copy_limit == 1 or int(self.settings["synth.clock.tree.gated_leaves"]) > 0, "enable gated leaves to copy gates"
        )
        self.fraction = finite(float(self.settings["synth.clock.tree.skew_period_fraction"]))
        require(0 <= self.fraction <= 1, "invalid clock bound")
        self.hold_margin = self.settings.get("synth.clock.tree.skew_hold_margin_percent")
        if self.hold_margin not in (None, "auto"):
            self.hold_margin = finite(float(self.hold_margin.removesuffix("%")))
            require(self.hold_margin >= 0, "negative PCRS hold margin")
        self.report.update(settings=self.settings, common=self.common, try_far_leaf=self.args.far_leaf, feedback=self.args.feedback)
        # Resolve the same mapping corner as synthesis, including lists in
        # which the fastest view comes first.
        library = "synth.liberty=" + self.settings["synth.liberty"]
        models = self.call(self.run, "models", "pass", "liberty", "gensim", "--set", library, "--emit-dir", "lg:models")
        self.record_graph("models")
        (model,) = models["inputs"]
        self.report["model_corner"] = corner_id(model)
        # Every proof uses the unmodified source transition as its reference.
        self.compile_reference("off")
        result = None
        if self.try_optional:
            self.compile_reference("keep")
            result = self.prove_choices("keep", "choices")
        self.optional = result is not None
        if self.optional:
            full_proof(result)
        self.report["optional"] = self.optional
        self.report["split_optional"] = self.args.split_optional
        self.report["split_bits"] = self.args.split_bits

    def compile_reference(self, mode):
        # The source snapshot and reader must agree with the routed trials,
        # including when a shared choice is replaced by independent ones.
        options = ["--set", f"compile.clock.optional_gates={mode}"] if self.try_optional else []
        self.call(self.run, mode, "compile", *self.rtl, "--top", self.args.top, *options, "--emit-dir", "lg:ref_" + mode)
        self.record_graph("ref_" + mode)

    def record_graph(self, name):
        files = artifact_hashes(self.run / name)
        require(files, f"missing proof graph {name}")
        self.proof_graphs[name] = files

    def check_proof_inputs(self):
        for name, files in self.proof_graphs.items():
            require(files == artifact_hashes(self.run / name), f"proof graph changed before publication: {name}")
        for name, sha in self.choice_proofs.items():
            require(sha == digest(self.run / name), f"proof changed before publication: {name}")
        self.report["proof_graphs"] = self.proof_graphs
        self.report["choice_proofs"] = self.choice_proofs

    def prove_choices(self, mode, label):
        # Free choices belong to the actual implementation groups. A proof
        # for a coupled pair cannot authorize independent decisions.
        return self.call(
            self.run,
            label,
            "lec",
            "--impl",
            "lg:ref_" + mode,
            "--ref",
            "lg:ref_off",
            "--top",
            self.args.top,
            "--set",
            "formal.lec.free_bypass=true",
            "--set",
            "formal.effort=proof",
        )

    def split_group(self, keep, mode):
        bits = mode == "bits"
        grouping = "bits" if bits else "split"
        try:
            base = self.run / ("preview_" + keep["mode"] if self.planning else keep["mode"])
            placement = base / ("preview.def" if self.planning else "route/routed.def")
            minimum = int(self.settings.get("synth.clock.gate_min_bits", DEFAULT_CLOCK_GATE_MIN_BITS))
            candidate = far_bits(placement, keep, minimum) if bits else far_word(placement, keep)
            self.report["far_" + mode] = candidate
            if not candidate:
                return
            self.compile_reference(grouping)
            proof = self.prove_choices(grouping, grouping + "_choices")
            full_proof(proof)
            candidate["proof"] = proof["lec"]["verdict"]
        except (KeyError, OSError, TypeError, ValueError) as error:
            self.report[grouping + "_error"] = str(error)
            return
        self.attempt(mode, leaf=candidate)

    def call(self, folder, label, *args):
        result = folder / (label + ".json")
        work = self.root / "work" / (folder.name if folder != self.run else "source") / label
        cmd = [str(self.binary), *args, *flags(self.common), "--workdir", str(work), "--result-json", str(result)]
        (folder / (label + ".argv.json")).write_text(json.dumps(cmd) + "\n")
        with (folder / (label + ".log")).open("w") as log:
            start = time.monotonic()
            with subprocess.Popen(cmd, cwd=folder, stdout=log, stderr=subprocess.STDOUT) as proc:
                _, status, usage = os.wait4(proc.pid, 0)
                proc.returncode = os.waitstatus_to_exitcode(status)
            self.report["commands"].append(
                {
                    "result": str(result.relative_to(self.run)),
                    "seconds": time.monotonic() - start,
                    "exit": proc.returncode,
                    "cpu_seconds": usage.ru_utime + usage.ru_stime,
                    "peak_bytes": usage.ru_maxrss * (1 if sys.platform == "darwin" else 1024),
                }
            )
        require(result.is_file(), f"{label} exited {proc.returncode} without a result, see {folder / (label + '.log')}")
        if args[0] == "lec":
            # Bind the exact bytes that supplied the verdict. Reading the
            # result again to obtain its digest could bind a replacement.
            payload = result.read_bytes()
            data = json.loads(payload)
            sha = hashlib.sha256(payload).hexdigest()
            if folder == self.run:
                self.choice_proofs[result.name] = sha
            else:
                self.mapped_proofs[folder] = sha
        else:
            data = read(result)
        if (
            label == "choices"
            and proc.returncode == 2
            and data["error"]["message"] == "formal.lec.free_bypass found no optional implementation clock gates"
        ):
            return None
        require(proc.returncode == 0 and data["status"] == "pass", f"{label} failed, see {result}")
        if args[0] == "synth" and (conflict := data["qor"]["bsyn"].get("model_conflict")):
            raise ValueError(conflict)
        if args[0] in ("compile", "synth") and self.report["reader"] == "slang":
            # Slang may report both relative and absolute spellings. Check
            # each invocation in case preprocessing adds an input only for
            # synthesis. Never sign off a file outside the saved inputs.
            inputs = {(folder / name).resolve() for name in data["inputs"]}
            allowed = {Path(self.source)}
            if args[0] == "synth":
                for key in ("synth.liberty", "synth.lef", "synth.sdc", "synth.place.floorplan",
                            "synth.rcx_rules", "synth.wire_rc", "synth.route.timing_coupling", "synth.gr.fastroute"):
                    if key in self.settings:
                        allowed.update(map(Path, self.settings[key].split(",")))
            require(Path(self.source) in inputs and inputs <= allowed, "expected self-contained Verilog or SystemVerilog without includes")
        return data

    def check_corners(self, trial):
        names = trial["timing_corners"]
        require(names[0] == self.report["model_corner"], "timing and proof libraries disagree")
        require(names == self.report.setdefault("timing_corners", names), "changed timing corners")

    def read_clock_plan(self, folder, trial):
        tree = read(folder / "pcrs_clock.json")
        if self.rcx:
            search = tree["useful_skew"]
            require(search["placement_rcx"] and not search["rcx_fallback_nets_total"], "incomplete PCRS RCX")
        trial["donor_groups"] = max((p["donor_groups"] for p in tree["gate_partition_trials"]), default=0)
        if self.hold_margin is not None:
            margin = finite(tree["useful_skew"]["hold_margin_ps"])
            require(margin >= 0, "invalid PCRS hold margin")
            if self.hold_margin == "auto":
                require(margin == self.report.setdefault("pcrs_hold_margin_ps", margin), "changed PCRS hold margin")
            else:
                path = finite(tree["useful_skew"]["reference_path_ps"])
                require(math.isclose(margin, self.hold_margin / 100 * path), "invalid PCRS hold margin")
            trial["pcrs_hold"] = {"margin_ps": margin, "percent": self.hold_margin}

    def verify_route(self, folder, trial):
        # Reopen the exported geometry, including data and reset nets. The
        # router's in-memory checks cannot detect damage during DEF handoff.
        path = folder / "route/routed.def"
        lefs = self.settings["synth.lef"].split(",")
        result = self.call(folder, "verify", "route", "verify", "def:" + str(path), *("lef:" + lef for lef in lefs))
        # A successful command can report an incomplete route.
        route = result["qor"]
        trial["route_verify"] = route
        require(route["complete"] is True and route["unrouted"] == 0 and route["violations"] == {}, f"failed DEF readback: {route}")

    def attempt(self, mode, late=None, leaf=None, extra_copies=False, reprice=False, *, routed_bits=None):
        label = mode + "_copies" if extra_copies else mode
        if routed_bits is not None:
            label = "routed_local"
        if reprice:
            label += "_feedback"
        feedback = mode == "feedback" or reprice
        if self.args.pass_limit is not None:
            budget = self.report["pass_budget"]
            cost = 2 if feedback else 1
            # Leave room to route the reference and at least one ordinary
            # alternative. Skipping a pilot can still leave room for a cheaper trial.
            reserve = 2 if self.planning else 0
            if budget["charged"] + cost + reserve > budget["limit"]:
                budget["skipped"].append({"mode": label, "preview": self.planning, "passes": cost})
                return None
            budget["charged"] += cost
        folder = self.run / ("preview_" + label if self.planning else label)
        folder.mkdir()
        settings = {**self.settings, "synth.clock.gate": "false" if mode == "ungated" else "true"}
        if self.try_optional:
            policy = "keep" if mode in {"buffered", "keep", "local", "feedback"} else "bypass"
            settings["compile.clock.optional_gates"] = policy if self.optional else "off"
        if mode == "buffered":
            settings["synth.clock.tree.gated_leaves"] = "0"
        if feedback:
            settings["synth.backsynth.clock_feedback"] = "true"
        if late:
            settings["synth.clock.data_input"] = late
        if not extra_copies and self.copy_limit > 1:
            settings.pop("synth.clock.tree.gate_copies")
        trial = {"mode": label, "late": late, "copy_limit": self.copy_limit if extra_copies else 1, "reject": []}
        if mode == "local":
            trial["bypass_bits"] = routed_bits if routed_bits is not None else group_bits(self.keep, self.keep["control"])
            regs = sorted({re.sub(r"\[\d+\]$", "", bit) for bit in trial["bypass_bits"]})
            settings["synth.clock.bypass_regs"] = ",".join(regs)
        if mode == "bits":
            settings["compile.clock.optional_gates"] = "bits"
            settings["synth.clock.bypass_bits"] = ",".join(leaf["bits"])
            trial["bypass_bits"] = leaf["bits"]
        elif mode == "word":
            settings["compile.clock.optional_gates"] = "split"
            settings["synth.clock.bypass_regs"] = leaf["register"]
            trial["bypass_bits"] = leaf["bits"]
        elif leaf:
            trial["parent_bits"] = leaf["bits"]
            settings["synth.clock.parent_bits"] = ",".join(leaf["bits"])
        self.report["previews" if self.planning else "trials"].append(trial)
        start = time.monotonic()
        try:
            if self.planning:
                settings["synth.clock.preview"] = "true"
                result = self.call(folder, "synth", "synth", *self.rtl, "--top", self.args.top, *flags(settings), "--stats")
                work = self.root / "work" / folder.name / "synth/clock_preview/synth/place"
                shutil.copy2(work.parent / "pcrs_clock_structure.json", folder)
                shutil.copy2(work / "pcrs_clock.json", folder)
                self.read_clock_plan(folder, trial)
                if self.rcx:
                    trial["clock_rc"] = result["qor"]["clock_rc"]
                    require(trial["clock_rc"].startswith("rcx:placement_flute:"), "missing clock preview RCX")
                arrivals = preview_bank(result["qor"], trial, read(folder / "pcrs_clock_structure.json"))
                self.check_corners(trial)
                shutil.copy2(work / "preview.def", folder)
                trial["frame_sha256"] = digest(folder / "preview.def")
                audit = json.dumps(result["qor"]["clock_audit"], sort_keys=True).encode()
                trial["audit_sha256"] = hashlib.sha256(audit).hexdigest()
                if self.baseline is None:
                    self.baseline, self.original = trial, arrivals
                assess_timing(trial, arrivals, self.baseline, self.original, self.fraction, self.args.hold_percent)
                trial["risks"], trial["reject"] = trial["reject"], []
                self.plans[label] = (mode, late, leaf, extra_copies, reprice)
                return trial
            if self.rcx:
                settings["synth.dr.spef"] = "routed.spef"
            result = self.call(
                folder, "synth", "synth", *self.rtl, "--top", self.args.top, *flags(settings), "--stats", "--emit-dir", "lg:net"
            )
            if "synth.backsynth.clock_feedback" in settings:
                prediction = result["qor"]["clock_feedback"]
                trial["projected_sinks"] = len(prediction["sinks"])
                trial["projected_controls"] = len(prediction["controls"])
                trial["projected_copies"] = prediction["copies"]
            place = result["qor"]["place"]
            trial["physical_hit"] = place["incremental"]["hit"]
            trial["placement_seed_reused"] = "pass.place.seed" in result["recipe"]
            trial["estimated_nets"] = place["route"]["rc_estimated_nets"]
            net = artifact_hashes(folder / "net")
            require(net, "missing mapped netlist")
            proof = self.call(
                folder,
                "proof",
                "lec",
                "--ref",
                "lg:../ref_off",
                "--impl",
                "lg:net",
                "--lib",
                "lg:../models",
                "--top",
                result["qor"]["top"],
                "--set",
                "formal.effort=proof",
                "--set",
                "formal.lec.synth_flop_names=true",
            )
            full_proof(proof)
            trial["proof"] = proof["lec"]["verdict"]
            proof_sha = self.mapped_proofs[folder]
            work = self.root / "work" / label / "synth" / "synth"
            (folder / "route").mkdir()
            for name in ("routed.def", "stats.json", "clock_audit.json", "worst_path.txt", "findings.tsv", "feedback.tsv"):
                shutil.copy2(work / "route" / name, folder / "route" / name)
            if (work / "route/si.json").is_file() and self.common.get("lhd.incremental", "true") == "true":
                shutil.copy2(work / "route/si.json", folder / "route")
            for name in ("timing.json", "pcrs_clock_structure.json"):
                shutil.copy2(work / name, folder)
            # The first gate copy is legal even without far_leaf or an
            # increased copy budget. Verify its donor and direct sinks too.
            shutil.copy2(work / "place/pcrs_clock.json", folder)
            timed_files = {
                name: digest(folder / name)
                for name in ("route/routed.def", "route/clock_audit.json", "timing.json", "pcrs_clock.json", "pcrs_clock_structure.json")
            }
            self.read_clock_plan(folder, trial)
            if self.rcx:
                timed_files["routed.spef"] = digest(folder / "routed.spef")
            arrivals = audit_bank(folder, result["qor"], trial, allow_copies=True, rcx=self.rcx)
            self.check_corners(trial)
            if self.fixed:
                require(trial["clock_drivers"].keys() == self.fixed, "changed fixed flop membership")
                if trial.get("physical_aliases"):
                    outputs = json.loads(self.settings.get("synth.clock.fixed_outputs", "{}"))
                    for placed in trial["physical_aliases"].values():
                        require(
                            any(driver.rpartition(":")[0] == placed and outputs.get(port) == driver
                                for port, driver in trial["state_outputs"].items()),
                            f"unverified fixed state at {placed}",
                        )
                shutil.copy2(work / "place/out.def", folder / "placed.def")
                for path in (folder / "placed.def", folder / "route/routed.def"):
                    require(flop_frame(path, self.fixed) == self.frame, f"changed fixed flop or port placement in {path}")
                trial["fixed_frame_sha256"] = self.report["fixed_flops"]["sha256"]
            if self.baseline is None:
                self.baseline, self.original = trial, arrivals
            if mode == "ungated":
                require(not trial["controls"], "remaining gate on ungated path")
            qualify(trial, arrivals, self.baseline, self.original, self.fraction, self.args.hold_percent)
            self.verify_route(folder, trial)
            trial["sha256"] = artifact_hashes(folder)
            for name, sha in timed_files.items():
                require(trial["sha256"].get(name) == sha, f"{name} changed during verification")
            require(trial["sha256"]["proof.json"] == proof_sha, "proof changed during verification")
            checked_net = {p[4:]: sha for p, sha in trial["sha256"].items() if p.startswith("net/")}
            require(checked_net == net, "mapped netlist changed during verification")
            return trial
        except (KeyError, OSError, ValueError, TypeError) as error:
            trial["reject"].append(str(error))
            if self.baseline is None or trial is self.baseline:
                raise
            return None
        finally:
            trial["seconds"] = time.monotonic() - start

    def compare(self):
        if self.fixed and int(self.settings["synth.clock.tree.gated_leaves"]) > 0:
            # Recheck every topology against the actual routed buffered
            # tree. Even the first leaf copy can exceed its predicted shift.
            self.attempt("buffered")
        self.keep = self.attempt("keep") or self.baseline
        keep = self.keep
        if self.args.feedback and keep["controls"]:
            self.attempt("feedback")
        if target_control(keep) or (self.planning and keep["controls"]):
            if self.optional and len(keep["controls"]) > 1 and keep["control"]:
                self.attempt("local")
            if self.optional and self.args.split_optional and keep["control"]:
                self.split_group(keep, "word")
            if self.optional and self.args.split_bits and keep["control"]:
                self.split_group(keep, "bits")
            required = self.attempt("bypass") if self.optional else keep
            if required and target_control(required):
                # Only a real setup path into a gate identifies a late
                # predicate. A data path can still motivate a leaf move.
                path = required["worst_path"]
                late = path[0]
                if path[-1] in required["gate_members"] and re.fullmatch(r"[a-zA-Z_][a-zA-Z_0-9]*(?:\[(?:0|[1-9][0-9]*)\])?", late):
                    self.attempt("short", late)
                if self.args.far_leaf:
                    try:
                        placement = self.run / required["mode"] / "route/routed.def"
                        if self.planning:
                            placement = self.run / ("preview_" + required["mode"]) / "preview.def"
                        leaf = far_leaf(placement, required, int(self.settings.get("synth.clock.gate_min_bits", DEFAULT_CLOCK_GATE_MIN_BITS)))
                        self.report["far_leaf"] = leaf
                        if leaf:
                            self.attempt("parent", leaf=leaf)
                    except (ValueError, KeyError, OSError, TypeError) as error:
                        self.report["far_leaf_error"] = str(error)
            self.attempt("ungated")
        # The pre-route choice can lose after routing. Always keep the
        # one-copy candidates in the comparison. Only revisit an arm when
        # its donor has another group that PCRS could actually move.
        if self.copy_limit > 1:
            for trial in list(self.report["previews" if self.planning else "trials"]):
                if trial.get("donor_groups", 0) > 2:
                    leaf = self.report["far_leaf"] if trial["mode"] == "parent" else None
                    if trial["mode"] in {"word", "bits"}:
                        leaf = self.report["far_" + trial["mode"]]
                    self.attempt(trial["mode"], trial["late"], leaf, extra_copies=True)

    def plan_first(self):
        self.report["previews"] = []
        self.planning = True
        self.compare()
        if self.args.feedback:
            # Price the modified controls independently. A feedback trial can
            # miss hold after routing even when its original passes.
            for trial in list(self.report["previews"]):
                if trial["reject"] or not trial["controls"]:
                    continue
                mode, late, leaf, copies, _ = self.plans[trial["mode"]]
                if mode in {"local", "bypass", "short", "parent", "word", "bits"}:
                    self.attempt(mode, late, leaf, copies, reprice=True)
        self.planning = False
        self.baseline, self.original = None, None
        # Forecasts rank the alternatives only. Always route a fresh reference
        # and never qualify against an estimated arrival or a preview netlist.
        previews = {t["mode"]: t for t in self.report["previews"]}
        reference = next(iter(previews))
        alternatives = []
        for name, trial in previews.items():
            if name == reference or trial["reject"]:
                continue
            # A larger copy budget may produce exactly the same tree. Only
            # coalesce the same logical choice and feedback policy.
            original = name.replace("_copies", "")
            if (
                original != name
                and original in self.plans
                and all(trial[key] == previews[original][key] for key in ("frame_sha256", "audit_sha256"))
            ):
                trial["duplicate_of"] = original
                continue
            alternatives.append(trial)
        alternatives.sort(key=lambda t: (bool(t["risks"]), -t["setup_ps"]))
        order = [t["mode"] for t in alternatives]
        incumbent = self.attempt(reference)
        recovery = routed_bypass(incumbent, previews.values()) if self.optional else None
        if recovery:
            # Preserve clean forecasts first. Try the newly identified bank
            # before spending the remaining budget on predicted violations.
            index = next((i for i, t in enumerate(alternatives) if t["risks"]), len(order))
            order.insert(index, "routed_local")
        self.report["route_order"] = [reference, *order]
        for index, name in enumerate(order):
            if name == "routed_local":
                trial = self.attempt("local", routed_bits=recovery)
            else:
                trial = self.attempt(*self.plans[name])
            if trial and not trial["reject"] and (incumbent["reject"] or trial["setup_ps"] > incumbent["setup_ps"]):
                # A preview cannot see routed hold repair. Before accepting a
                # split word, spend at most one more trial on a faster variant
                # whose only forecast risk was hold. Never revisit a route.
                if name in self.plans and self.plans[name][0] in {"word", "bits"}:
                    for other_name in order[index + 1 :]:
                        if other_name not in previews:
                            continue
                        other = previews[other_name]
                        only_hold = other["risks"] and set(other["risks"]) <= {"hold", "endpoint_hold_margin"}
                        if only_hold and other["setup_ps"] > trial["setup_ps"]:
                            self.report["hold_challenger"] = other["mode"]
                            self.attempt(*self.plans[other["mode"]])
                            break
                break

    def search(self):
        self.prepare()
        if self.args.plan_first:
            self.plan_first()
        else:
            self.compare()
        viable = [t for t in self.report["trials"] if not t["reject"]]
        require(viable, "no implementation meets proof, timing and routing requirements")
        require(self.report["compiler"] == digest(self.binary) and self.report["driver"] == digest(Path(__file__)), "build changed")
        for path, sha in self.report["inputs"].items():
            require(sha == digest(Path(path)), f"input changed: {path}")
            snapshot = self.root / "inputs" / sha / Path(path).name
            require(sha == digest(snapshot), f"snapshot changed: {path}")
        # Stable trial order keeps the more selective gate on exact timing ties.
        winner = max(viable, key=lambda t: t["setup_ps"])
        self.check_proof_inputs()
        if winner is not self.baseline:
            reference = self.run / self.baseline["mode"]
            require(artifact_hashes(reference) == self.baseline["sha256"], "clock reference changed before publication")
        # Later candidates can spend several seconds routing. Publish
        # exactly the files that passed the winning trial's checks.
        folder = self.run / winner["mode"]
        require(artifact_hashes(folder) == winner["sha256"], "verified clock trial changed before publication")
        self.report["selected"] = winner["mode"]
        return folder

    def publish(self):
        start = time.monotonic()
        try:
            winner = self.search()
            self.report["seconds"] = time.monotonic() - start
            (self.run / "selection.json").write_text(json.dumps(self.report, indent=2) + "\n")
            # Workdirs are mutable. Publish only this generation's independent net, DEF, audit and proof together.
            pending = self.run / "pending"
            pending.symlink_to(winner.relative_to(self.root))
            if self.rcx:
                # Each candidate writes privately. Only publish the winner,
                # even when several trials share one requested output path.
                output = Path(self.args.spef)
                output.parent.mkdir(parents=True, exist_ok=True)
                with tempfile.NamedTemporaryFile(dir=output.parent, delete=False) as stream:
                    temp = Path(stream.name)
                try:
                    shutil.copyfile(winner / "routed.spef", temp)
                    trial = next(t for t in self.report["trials"] if t["mode"] == winner.name)
                    require(digest(temp) == trial["sha256"]["routed.spef"], "verified SPEF changed before publication")
                    os.replace(temp, output)
                finally:
                    temp.unlink(missing_ok=True)
            os.replace(pending, self.root / "selected")
        except (KeyError, ValueError, TypeError, OSError) as error:
            self.report.update(selected=None, error=str(error), seconds=time.monotonic() - start)
            (self.run / "selection.json").write_text(json.dumps(self.report, indent=2) + "\n")
            raise
        finally:
            print(self.run / "selection.json")


def main():
    parser = argparse.ArgumentParser(allow_abbrev=False, prog="lhd synth clock-fallback", description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("--workdir", type=Path, required=True)
    parser.add_argument("--top", required=True)
    parser.add_argument("--set", action="append", default=[])
    args = parser.parse_args(sys.argv[2:])
    search_options(Path(sys.argv[1]), args)
    root = args.workdir.resolve() / "clock_fallback"
    root.mkdir(exist_ok=True, parents=True)
    with (root / "lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        Search(Path(sys.argv[1]), args, root).publish()


if __name__ == "__main__":
    try:
        main()
    except (KeyError, ValueError, TypeError, OSError) as exc:
        sys.exit(f"lhd synth clock-fallback: {exc}")
