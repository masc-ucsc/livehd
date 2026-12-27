// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "emit_legacy_cert_wf.hpp"

#include <algorithm>
#include <stdexcept>

#include "emit_legacy_graph_cert.hpp"
#include "lean_format.hpp"
namespace lean_export {
namespace {
bool simple_shape(const CertNode& n) {
  const auto arity = n.deps.size();
  if (!n.width) {
    return false;
  }
  switch (n.op.kind) {
    case Operation::Const     : return arity == 0;
    case Operation::Sum       : return arity > 0 && n.op.parameter <= arity;
    case Operation::And       :
    case Operation::Or        :
    case Operation::Xor       : return arity > 0;
    case Operation::Ror       : return arity > 0 && n.width == 1;
    case Operation::Not       : return arity == 1;
    case Operation::EQ        :
    case Operation::SLT       :
    case Operation::SGT       :
    case Operation::ULT       :
    case Operation::UGT       : return arity == 2 && n.width == 1;
    case Operation::GetMask   :
    case Operation::SHL       :
    case Operation::SRA       :
    case Operation::Sext      : return arity == 2;
    case Operation::MuxBool   :
    case Operation::MemRead   : return arity == 3;
    case Operation::MuxN      : return arity > 1;
    case Operation::MemWrite  :
    case Operation::MemWriteBE: return arity == 4;
    case Operation::MemLoad   : return arity == 3;
    case Operation::MemToBus  : return arity == 1 && n.op.parameter > 0;
    case Operation::Mult      :
    case Operation::UDiv      :
    case Operation::SDiv      :
    case Operation::SetMask   : return false;  // no simpleOpCertWfBool lemma for these shapes
  }
  return false;
}
}  // namespace
void emit_legacy_cert_wf(const CertificateIR& c, const LegacyNames& n, const LegacyEmitOptions& o, std::ostream& os) {
  const auto g = n.base + "_graphCert";
  if (o.cert_wf == LeanCertWFMode::Skip) {
    os << "-- Certificate well-formedness proof skipped (cert_wf=skip).\n\n";
    return;
  }
  if (o.cert_wf == LeanCertWFMode::Sorry) {
    os << "-- Explicitly requested unproved certificate obligation (cert_wf=sorry).\n";
    os << "theorem " << n.base << "_graphCert_wf : graphCertWf " << g << " := by sorry\n";
    os << "#print axioms " << n.base << "_graphCert_wf\n\n";
    return;
  }
  // Every check below is a kernel decision (`decide +kernel`), so the theorem rests on the standard
  // axioms alone (the `#audit_axioms` line at the end). The checks go through Translation/DenseSlots,
  // one or two tree lookups per node or dependency (O(n log n)): `<base>_wf_slots` maps each id of
  // `sources ++ topo` to its position, `<base>_wf_idx` each position to its id, and the node table is
  // the graph's own `<base>_nodesTree` (emitted whenever cert_wf is on). Eval (an explicit request for
  // concrete local checks) decides a chunk's shapes by evaluation where no shape lemma applies; it
  // shares the chunked composition and never evaluates global all_ids for each node or chunk.
  const auto size = std::max<size_t>(1, o.cert_chunk_size);
  const auto count = (c.nodes.size() + size - 1) / size;
  const auto limit = o.cert_chunk_limit ? std::min(count, o.cert_chunk_limit) : count;
  std::vector<uint32_t> all_ids;
  for (const auto& source : c.sources) {
    all_ids.push_back(source.id);
  }
  for (const auto& node : c.nodes) {
    all_ids.push_back(node.id);
  }
  const auto slots = n.base + "_wf_slots";
  const auto idx = n.base + "_wf_idx";
  const auto table = n.base + "_nodesTree";
  const auto slot = "(DenseSlots.slotK " + slots + " " + std::to_string(all_ids.size()) + ")";
  const auto ids = "(" + g + ".sources ++ " + g + ".topo)";
  const auto lookup = [&](const std::string& chunk) {
    return "(DenseSlots.lookup_of_lookupB " + g + " " + table + " (fun _ => rfl) " + chunk + " (by decide +kernel))";
  };
  // The trees and the chunks are proof data only: `noncomputable`, so the code generator does not compile them.
  os << "noncomputable def " << slots << " : OpBridge.BT Nat :=\n  " << legacy_slot_tree(c, all_ids) << "\n";
  os << "noncomputable def " << idx << " : OpBridge.BT Nat :=\n  " << legacy_index_tree(c, all_ids) << "\n";
  os << "theorem " << n.base << "_wf_aligned : DenseSlots.alignedB " << idx << " " << ids << " = true := by decide +kernel\n";
  os << "theorem " << n.base << "_wf_dense : " << ids << ".map " << slot << " = List.range " << ids << ".length :=\n";
  os << "  DenseSlots.dense_of_denseB _ _ (by decide +kernel)\n\n";
  std::vector<std::string> chunks;
  for (size_t i = 0; i < limit; ++i) {
    const auto name = n.base + "_wf_chunk" + std::to_string(i);
    chunks.push_back(name);
    const auto end = std::min(c.nodes.size(), (i + 1) * size);
    bool constants = true, simple = true;
    os << "noncomputable def " << name << " : List NodeCert := [\n";
    for (size_t j = i * size; j < end; ++j) {
      const auto& node = c.nodes[j];
      constants &= node.op.kind == Operation::Const && node.deps.empty();
      simple &= simple_shape(node);
      os << "  " << legacy_node_cert(node) << (j + 1 == end ? "" : ",") << '\n';
    }
    os << "]\n";
    if (!simple && o.cert_wf != LeanCertWFMode::Eval && o.cert_wf_fallback == LeanCertWFFallback::Fail) {
      throw std::runtime_error("legacy cert_wf chunk " + std::to_string(i) + " has an unsupported simple proof shape; no fallback selected");
    }
    os << "theorem " << name << "_wf : LegacyCertWF.ChunkWf " << g << " (" << name << ".map NodeCert.nid) := by\n";
    if (!simple && o.cert_wf != LeanCertWFMode::Eval && o.cert_wf_fallback == LeanCertWFFallback::Sorry) {
      os << "  sorry -- explicitly requested cert_wf_fallback=sorry\n\n";
      continue;
    }
    if (constants) {
      os << "  exact LegacyCertWF.chunk_of_constants " << g << " " << name << " " << lookup(name) << " (by decide)\n\n";
    } else {
      os << "  apply LegacyCertWF.chunk_of_shape " << g << " " << name << " " << lookup(name) << "\n";
      if (simple) {
        os << "  · exact LegacyCertWF.simple_shape " << name << " (by decide)\n";
      } else {
        os << "  · decide +kernel\n";
      }
      os << "  · exact LegacyCertWF.deps_of_memSlotB " << g << " " << idx << " " << slot << " " << n.base << "_wf_aligned (nodeCertDeps " << name
         << ") (by decide +kernel)\n\n";
    }
  }
  if (limit != count) {
    os << "-- Partial certificate-WF experiment: cert_chunk_limit omitted the remaining chunks.\n";
    os << "-- No whole-graph well-formedness theorem is asserted.\n\n";
    return;
  }
  os << "theorem " << n.base << "_graphCert_wf : graphCertWf " << g << " := by\n";
  os << "  apply LegacyCertWF.graph_of_chunks " << g << "\n";
  os << "  · exact DenseSlots.nodup_of_dense _ _ " << n.base << "_wf_dense\n";
  os << "  · exact ";
  for (const auto& chunk : chunks) {
    os << "(LegacyCertWF.chunk_append " << g << " _ _ " << chunk << "_wf ";
  }
  os << "(by intro id h; cases h)";
  for (size_t i = 0; i < chunks.size(); ++i) {
    os << ")";
  }
  os << "\n  · exact DenseSlots.none_of_noneB " << g << " " << table << " (fun _ => rfl) _ (by decide +kernel)\n";
  // A fallback chunk proved by `sorry` (cert_wf_fallback=sorry, an explicit request) leaves a printed
  // report; any other theorem fails its build on an axiom outside the standard three.
  const bool sorry_chunk = o.cert_wf != LeanCertWFMode::Eval && o.cert_wf_fallback == LeanCertWFFallback::Sorry
                           && std::any_of(c.nodes.begin(), c.nodes.end(), [](const CertNode& x) { return !simple_shape(x); });
  os << (sorry_chunk ? "#print axioms " : "#audit_axioms ") << n.base << "_graphCert_wf\n\n";
}
}  // namespace lean_export
