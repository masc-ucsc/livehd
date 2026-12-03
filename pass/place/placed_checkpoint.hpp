// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// Checkpoint state of the placement boundaries of `lhd synth` (lhd/flow_steps.hpp: the entries of
// pass.pcrs.clock.final and pass.place.final_legalize). What the graph (hhds save), the frame (DEF) and the RC
// serialization already carry is not repeated here. This file holds the rest, which lives only in memory:
//   - the retained placement session (the DREAMPlace GpState the gate's round-0 re-GP continues, its physical frame
//     and the session's event history), as dense arrays in the session's own index order;
//   - the boundary IO-resynthesis flow's measured samples.
// The format is a private binary archive: raw IEEE doubles (a restart must be bit-exact), lengths as uint64. It is
// read only by the binary family that wrote it; a layout change of a DREAMPlace struct fails the build (static_assert
// in the .cpp), so a field added upstream cannot be dropped silently.

#include <string>

namespace livehd::placement {
class Placement_session;
class Io_timing_flow;

namespace checkpoint {
// The whole session: optimizer state, identities, physical frame, events and counters.
void write_session(const Placement_session& session, const std::string& path);
void read_session(Placement_session& session, const std::string& path);

// The IO-resynthesis flow's own state after construction (samples, counters, the occurrence timing of the last
// measured stage). The store it shares is persisted by the store itself (Io_store::save).
std::string io_flow_state(const Io_timing_flow& flow);
void        restore_io_flow(Io_timing_flow& flow, const std::string& state);
}  // namespace checkpoint
}  // namespace livehd::placement
