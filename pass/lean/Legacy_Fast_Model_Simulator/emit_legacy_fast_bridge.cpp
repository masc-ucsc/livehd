// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "emit_legacy_fast_bridge.hpp"

#include <algorithm>
#include <set>
#include <stdexcept>

#include "emit_legacy_fast_model.hpp"
#include "emit_legacy_graph_cert.hpp"
#include "lean_format.hpp"
namespace lean_export {
bool needs_nary_bridge(const CertificateIR& c) {
  return std::any_of(c.nodes.begin(), c.nodes.end(), [](const CertNode& n) {
    const auto arity = n.deps.size();
    return (n.op.kind == Operation::And && arity > 0 && arity != 2 && arity != 3 && arity != 4) || (n.op.kind == Operation::Xor && arity != 2)
           || (n.op.kind == Operation::Sum && !(arity == 2 && (n.op.parameter == 1 || n.op.parameter == 2)));
  });
}
bool needs_or_bridge(const CertificateIR& c) {
  return std::any_of(c.nodes.begin(), c.nodes.end(), [](const CertNode& n) { return n.op.kind == Operation::Or && n.deps.size() > 4; });
}
bool needs_mul_bridge(const CertificateIR& c) {
  return std::any_of(c.nodes.begin(), c.nodes.end(), [](const CertNode& n) { return n.op.kind == Operation::Mult && n.deps.size() == 2; });
}
bool needs_whole_array(const CertificateIR& c) {
  return std::any_of(c.nodes.begin(), c.nodes.end(), [](const CertNode& n) { return n.op.kind == Operation::MemLoad || n.op.kind == Operation::MemToBus; });
}
bool needs_sext_bridge(const CertificateIR& c) {
  return std::any_of(c.nodes.begin(), c.nodes.end(),
                     [&](const CertNode& n) { return n.op.kind == Operation::Sext && n.deps.size() == 2 && !legacy_sext_natural(c, n); });
}
void emit_legacy_fast_bridge(const DesignScan& design, const CertificateIR& c, const LegacyNames& names, std::ostream& ofs) {
  const auto& base_name = names.base;
  const bool sequential = names.sequential;
  const bool mem_mode = names.memory_values;
  const std::string val_ty = mem_mode ? "CertVal" : "BV";
  std::vector<uint32_t> topo_ids, source_ids;
  std::map<uint32_t, std::string> source_leaf;
  for (const auto& n : c.nodes) {
    topo_ids.push_back(n.id);
  }
  for (const auto& src : c.sources) {
    source_ids.push_back(src.id);
    source_leaf.emplace(src.id, legacy_source_leaf(c, names, src));
  }
  auto val_wrap = [&](const std::string& value, int memory) { return legacy_value_wrap(names, value, memory == 3); };
  const std::string P = sequential ? ("(i : " + base_name + "_in) (s : " + base_name + "_state)") : ("(i : " + base_name + "_in)");
  const std::string A = sequential ? "i s" : "i";
  const std::string G = base_name + "_graphCert";

  auto width_of = [&](uint32_t id) { return certificate_width(c, id); };
  const std::set<uint32_t> topo_set(topo_ids.begin(), topo_ids.end());
  auto is_mem_val = [&](uint32_t d) { return certificate_memory_value(c, d); };
  auto phi_dep = [&](uint32_t d) -> std::string {
    if (topo_set.count(d)) {
      if (mem_mode && is_mem_val(d)) {
        // a memory is an `LMem`; the certificate's image is what it reads
        return "memenc (LMem.read (" + base_name + "_fv" + std::to_string(d) + " " + A + "))";
      }
      return "bvenc (" + base_name + "_fv" + std::to_string(d) + " " + A + ")";
    }
    if (mem_mode) {
      const std::string proj = is_mem_val(d) ? ").asMem" : ").asBV";
      return "(" + base_name + "_sourceEnv " + A + " " + std::to_string(d) + proj;
    }
    return base_name + "_sourceEnv " + A + " " + std::to_string(d);
  };
  auto raw_dep = [&](uint32_t d) -> std::string {
    if (topo_set.count(d)) {
      return "(" + base_name + "_fv" + std::to_string(d) + " " + A + ")";
    }
    auto it = source_leaf.find(d);
    return "(" + (it == source_leaf.end() ? std::string("0#0") : it->second) + ")";
  };

  ofs << "\n-- Step-5 fast-view bridge: fast model = certificate model.\n\n";

  {
    const std::string phi_closure = sequential ? "fun i s => " : "fun i => ";
    const std::string phi_ty = sequential ? ("(" + base_name + "_in → " + base_name + "_state → " + val_ty + ")") : ("(" + base_name + "_in → " + val_ty + ")");
    std::vector<std::pair<uint32_t, std::string>> phi_pairs;
    for (const auto id : topo_ids) {
      const bool memv = mem_mode && is_mem_val(id);
      const std::string val
          = (memv ? "memenc (LMem.read (" : "bvenc (") + base_name + "_fv" + std::to_string(id) + " " + A + (memv ? "))" : ")");
      phi_pairs.emplace_back(id, phi_closure + val_wrap(val, is_mem_val(id) ? 3 : 0));
    }
    ofs << "def " << base_name << "_phiTree : BT " << phi_ty << " :=\n  " << bst_literal(phi_pairs) << "\n\n";
    ofs << "def " << base_name << "_phi " << P << " : Nat → " << val_ty << " := fun n =>\n"
        << "  (BT.find " << base_name << "_phiTree n).elim (" << base_name << "_sourceEnv " << A << " n) (fun f => f " << A << ")\n\n";
  }

  for (const auto sid : source_ids) {
    const auto kind = certificate_source(c, sid)->kind;
    const std::string leaf = source_leaf.count(sid) ? source_leaf.at(sid) : "0#0";
    if (mem_mode) {
      if ((kind == SourceKind::MemImage || kind == SourceKind::RomConst)) {
        ofs << "theorem " << base_name << "_src" << sid << " " << P << " : (" << base_name << "_sourceEnv " << A << " " << sid
            << ").asMem = memenc (LMem.read (" << leaf << ")) := by\n  rfl\n";
      } else {
        ofs << "theorem " << base_name << "_src" << sid << " " << P << " : (" << base_name << "_sourceEnv " << A << " " << sid << ").asBV = bvenc (" << leaf
            << ") := by\n";
        ofs << (kind == SourceKind::Const ? "  exact mk_bv_ofInt _\n" : "  rfl\n");
      }
      continue;
    }
    ofs << "theorem " << base_name << "_src" << sid << " " << P << " : " << base_name << "_sourceEnv " << A << " " << sid << " = bvenc (" << leaf
        << ") := by\n";
    if (kind == SourceKind::Const) {
      ofs << "  exact mk_bv_ofInt _\n";
    } else {
      ofs << "  rfl\n";
    }
  }
  ofs << "\n";

  // The graph facts are decided by the kernel (`decide +kernel`): no compiled code, so every bridge
  // theorem rests on the standard axioms alone (the `#audit_axioms` line at the end). Each decision
  // goes through Translation/DenseSlots: a slot tree (node id -> position in topo) and an index tree
  // (position -> node id) make it one or two tree lookups per node or dependency, O(n log n). Decided
  // on the lists (`List.Nodup`, `DepOrderedB`, `⊆`) the kernel's time was quadratic: 6 s for a
  // 200-node graph, 175 s for 1,000 nodes, against 0.9 s and 3.7 s here.
  const std::string slot = "(DenseSlots.slotK " + base_name + "_bridge_slots " + std::to_string(topo_ids.size()) + ")";
  const std::string T = base_name + "_nodesTree";
  // The trees are proof data only: `noncomputable`, so the code generator does not compile them.
  ofs << "noncomputable def " << base_name << "_bridge_slots : BT Nat :=\n  " << legacy_slot_tree(c, topo_ids) << "\n\n";
  ofs << "noncomputable def " << base_name << "_bridge_idx : BT Nat :=\n  " << legacy_index_tree(c, topo_ids) << "\n\n";
  ofs << "theorem " << base_name << "_bridge_dense : " << G << ".topo.map " << slot << " = List.range " << G << ".topo.length :=\n";
  ofs << "  DenseSlots.dense_of_denseB _ _ (by decide +kernel)\n";
  ofs << "theorem " << base_name << "_bridge_nodup : " << G << ".topo.Nodup := DenseSlots.nodup_of_dense _ _ " << base_name << "_bridge_dense\n";
  ofs << "theorem " << base_name << "_bridge_some : ∀ n ∈ " << G << ".topo, (" << G << ".nodes n).isSome :=\n";
  ofs << "  DenseSlots.some_of_someB " << G << " " << T << " (fun _ => rfl) _ (by decide +kernel)\n";
  ofs << "theorem " << base_name << "_bridge_depord : GraphRefine.DepOrdered " << G << " " << G << ".topo :=\n";
  ofs << "  DenseSlots.depOrdered_of_slots " << G << " " << T << " (fun _ => rfl) _ _ " << base_name << "_bridge_dense (by decide +kernel)\n";
  ofs << "theorem " << base_name << "_bridge_aligned : DenseSlots.alignedB " << base_name << "_bridge_idx " << G << ".topo = true := by decide +kernel\n\n";

  for (const auto& info : c.nodes) {
    std::string deplist;
    for (size_t k = 0; k < info.deps.size(); ++k) {
      if (k != 0) {
        deplist += ", ";
      }
      deplist += phi_dep(info.deps[k]);
    }
    std::string bridge_call;
    bool sext_mode = false;
    bool sext_natural = false;
    std::string sext_a, sext_amt;
    bool getmask_allones_mode = false;
    std::string getmask_allones_call;
    std::string closer = "ofInt_zero_eq, bv_zext_id, Int.ofNat_eq_natCast, Nat.cast_ofNat, Nat.cast_one";
    bool supported = true;
    if (info.op.kind == Operation::GetMask) {
      bridge_call = "getmask_bridge' _ _ (by decide)";
      if (info.deps.size() == 2) {
        const uint32_t mdep = info.deps[1];
        const auto* mask = certificate_source(c, mdep);
        const uint32_t mw = width_of(mdep);
        if (mask && mask->kind == SourceKind::Const && mask->const_int == "-1" && mw <= info.width) {
          getmask_allones_mode = true;
          getmask_allones_call = "@getmask_bridge_allones_ofNat " + std::to_string(width_of(info.deps[0])) + " " + std::to_string(mw) + " "
                                 + std::to_string(info.width) + " _ (by decide)";
        }
      }

    } else if ((info.op.kind == Operation::Sum && info.op.parameter == 2) && info.deps.size() == 2) {
      bridge_call = "sum2_bridge";
    } else if (info.op.kind == Operation::And && info.deps.size() == 2) {
      bridge_call = "and_bridge";
    } else if (info.op.kind == Operation::And && info.deps.size() == 4) {
      bridge_call = "and4_bridge";
    } else if (info.op.kind == Operation::And && info.deps.size() == 3) {
      bridge_call = "and3_bridge";
    } else if (info.op.kind == Operation::And && !info.deps.empty()) {
      bridge_call = "andn_bv_bridge";
      closer
          = "List.foldl_cons, List.foldl_nil, bv_to_bitvec_bvenc_zext, "
            "ofInt_zero_eq, bv_zext_id, Int.ofNat_eq_natCast, Nat.cast_ofNat, Nat.cast_one";
    } else if (info.op.kind == Operation::Or && info.deps.size() == 2) {
      bridge_call = "or_bridge";
    } else if (info.op.kind == Operation::Or && info.deps.size() == 1) {
      bridge_call = "or1_bridge";
    } else if (info.op.kind == Operation::Or && info.deps.size() == 3) {
      bridge_call = "or3_bridge";
    } else if (info.op.kind == Operation::Or && info.deps.size() == 4) {
      bridge_call = "or4_bridge";
    } else if (info.op.kind == Operation::Or && !info.deps.empty()) {
      bridge_call = "orn_nonempty_bv_bridge";
      closer
          = "List.foldl_cons, List.foldl_nil, bv_to_bitvec_bvenc_zext, "
            "bv_zext_id, Int.ofNat_eq_natCast, Nat.cast_ofNat, Nat.cast_one";
    } else if (info.op.kind == Operation::Or) {
      bridge_call = "orn_bv_bridge";
      closer
          = "List.foldl_cons, List.foldl_nil, bv_to_bitvec_bvenc_zext, BitVec.zero_or, "
            "bv_zext_id, Int.ofNat_eq_natCast, Nat.cast_ofNat, Nat.cast_one";
    } else if (info.op.kind == Operation::Xor && info.deps.size() == 2) {
      bridge_call = "xor_bridge";
    } else if (info.op.kind == Operation::Xor) {
      bridge_call = "xorn_bv_bridge";
      closer
          = "List.foldl_cons, List.foldl_nil, bv_to_bitvec_bvenc_zext, BitVec.zero_xor, "
            "ofInt_zero_eq, bv_zext_id, Int.ofNat_eq_natCast, Nat.cast_ofNat, Nat.cast_one";
    } else if (info.op.kind == Operation::Not && info.deps.size() == 1) {
      bridge_call = "not_bridge";
    } else if (info.op.kind == Operation::SHL && info.deps.size() == 2) {
      bridge_call = "shl_bridge";
    } else if (info.op.kind == Operation::Ror && info.deps.size() == 1) {
      bridge_call = "ror1_bridge";
    } else if (info.op.kind == Operation::MuxBool && info.deps.size() == 3) {
      bridge_call = "muxbool_bridge";
    } else if (info.op.kind == Operation::MuxN && info.deps.size() == 3) {
      bridge_call = "muxn3_bridge";
    } else if (info.op.kind == Operation::SRA && info.deps.size() == 2) {
      bridge_call = (info.width > width_of(info.deps[0])) ? "sra_bridge_sext" : "sra_bridge _ _ (by decide)";
    } else if ((info.op.kind == Operation::EQ || info.op.kind == Operation::ULT || info.op.kind == Operation::UGT) && info.deps.size() == 2) {
      const uint32_t w0 = width_of(info.deps[0]);
      const uint32_t w1 = width_of(info.deps[1]);
      const uint32_t cw = std::max(w0, w1);
      const std::string base_lemma = info.op.kind == Operation::EQ ? "eq_bridge" : info.op.kind == Operation::ULT ? "ult_bridge" : "ugt_bridge";
      bridge_call = "@" + base_lemma + " " + std::to_string(w0) + " " + std::to_string(w1) + " " + std::to_string(cw) + " _ _ (by decide) (by decide)";
    } else if (info.op.kind == Operation::Sext && info.deps.size() == 2) {
      sext_mode = true;
      sext_natural = legacy_sext_natural(c, info);
      sext_a = raw_dep(info.deps[0]);
      sext_amt = raw_dep(info.deps[1]);
    } else if (info.op.kind == Operation::SLT && info.deps.size() == 2) {
      bridge_call = width_of(info.deps[0]) == width_of(info.deps[1]) ? "slt_bridge" : "slt_widths_bridge";
    } else if (info.op.kind == Operation::SGT && info.deps.size() == 2) {
      bridge_call = width_of(info.deps[0]) == width_of(info.deps[1]) ? "sgt_bridge" : "sgt_widths_bridge";
    } else if ((info.op.kind == Operation::Sum && info.op.parameter == 1) && info.deps.size() == 2) {
      bridge_call = "sum1_bridge";
    } else if (info.op.kind == Operation::Sum) {
      bridge_call = "sumn_bv_bridge";
      closer
          = "sumn_fast, bvSum, List.take_succ_cons, List.take_zero, List.take_nil, List.drop_succ_cons, "
            "List.drop_zero, List.drop_nil, List.map_cons, List.map_nil, List.foldl_cons, List.foldl_nil, "
            "bv_to_bitvec_bvenc_zext, BitVec.zero_add, BitVec.sub_zero, ofInt_zero_eq, bv_zext_id, "
            "Int.ofNat_eq_natCast, Nat.cast_ofNat, Nat.cast_one";
    } else if (info.op.kind == Operation::Mult && info.deps.size() == 2) {
      bridge_call = "mul2_bridge";
    } else {
      supported = false;
    }
    bool mem_result = false;
    // A read reads `LMem.read m`, a function: OpBridge's lemmas as they are. A node that makes a
    // memory makes an `LMem`: LegacyMemBridge's lemmas (Translation/LegacyMemBridge.lean).
    if (info.op.kind == Operation::MemRead) {
      bridge_call = "mem_read_bridge";
      supported = true;
    } else if (info.op.kind == Operation::MemWrite) {
      bridge_call = "lmem_write_bridge";
      supported = true;
      mem_result = true;
    } else if (info.op.kind == Operation::MemWriteBE) {
      bridge_call = "lmem_write_be_bridge _ _ _ _ _ (by decide)";
      supported = true;
      mem_result = true;
    } else if (info.op.kind == Operation::MemLoad) {
      // `n ≤ 2^a`: a memory has no more entries than addresses.
      bridge_call = "lmem_load_bridge _ _ _ _ (by decide)";
      supported = true;
      mem_result = true;
    } else if (info.op.kind == Operation::MemToBus) {
      bridge_call = "mem_to_bus_bridge";
      supported = true;
    }
    std::string srcfacts;
    for (const auto d : info.deps) {
      if (certificate_source(c, d) != nullptr) {
        srcfacts += base_name + "_src" + std::to_string(d) + " " + A + ", ";
      }
    }
    const std::string mem_closer;
    const std::string eval_node_fn = mem_mode ? "evalNodeC" : "evalNode";
    const bool abstract_or = info.op.kind == Operation::Or && info.deps.size() > 4;
    std::vector<uint32_t> abstract_deps;
    if (abstract_or) {
      // Check the fold proof before substituting potentially large circuit
      // expressions. Otherwise kernel checking repeatedly unfolds those
      // expressions inside the simplifier's congruence proofs.
      std::map<uint32_t, std::string> variables;
      std::string parameters, operands;
      for (const auto dep : info.deps) {
        if (!variables.contains(dep)) {
          const auto name = "a" + std::to_string(variables.size());
          variables.emplace(dep, name);
          abstract_deps.push_back(dep);
          parameters += " (" + name + " : BitVec " + std::to_string(width_of(dep)) + ")";
        }
        if (!operands.empty()) {
          operands += ", ";
        }
        operands += "bvenc " + variables.at(dep);
      }
      const auto expression = render_fast_expr(lower_fast_expr(c, info), info, [&](uint32_t dep) { return variables.at(dep); });
      ofs << "theorem " << base_name << "_or_value" << info.id << parameters << " : bvenc (" << expression << ") = eval_op (" << format_op(info.op) << ") "
          << info.width << " [" << operands << "] := by\n"
          << "  rw [" << bridge_call << "]\n"
          << "  simp only [" << closer << "]\n\n";
    }
    ofs << "theorem " << base_name << "_rec" << info.id << " " << P << " : " << base_name << "_phi " << A << " " << info.id << " = " << eval_node_fn << " " << G
        << " (" << base_name << "_phi " << A << ") " << info.id << " := by\n";
    if (supported) {
      if (sext_mode) {
        // Reduce lookups separately: a direct `show` can unfold wide Sext
        // arithmetic while checking definitional equality of the recurrence.
        std::string args;
        for (const auto dep : info.deps) {
          if (!args.empty()) {
            args += ", ";
          }
          args += mem_mode ? "CertVal.bv (" + phi_dep(dep) + ")" : phi_dep(dep);
        }
        const auto value = "bvenc (" + base_name + "_fv" + std::to_string(info.id) + " " + A + ")";
        ofs << "  apply " << (mem_mode ? "evalNodeC_bridge" : "evalNode_bridge") << " " << G << " (" << base_name << "_phi " << A << ") " << info.id << " ("
            << legacy_node_cert(info) << ") [" << args << "] (" << (mem_mode ? "CertVal.bv (" + value + ")" : value) << ") (by rfl) (by rfl) (by rfl)\n";
      }
      if (mem_mode) {
        const std::string ctor = mem_result ? "CertVal.mem" : "CertVal.bv";
        const std::string enc = mem_result ? "memenc" : "bvenc";
        auto op_arg = [&](size_t k) { return "(" + phi_dep(info.deps[k]) + ")"; };
        if (info.op.kind == Operation::MemRead) {
          ofs << "  show CertVal.bv (bvenc (" << base_name << "_fv" << info.id << " " << A << ")) = CertVal.bv (cert_mem_read " << info.width << " "
              << op_arg(0) << " " << op_arg(1) << " " << op_arg(2) << ")\n";
        } else if (info.op.kind == Operation::MemWrite) {
          ofs << "  show CertVal.mem (memenc (LMem.read (" << base_name << "_fv" << info.id << " " << A << "))) = CertVal.mem (cert_mem_write " << op_arg(0) << " "
              << op_arg(1) << " " << op_arg(2) << " " << op_arg(3) << ")\n";
        } else if (info.op.kind == Operation::MemLoad) {
          ofs << "  show CertVal.mem (memenc (LMem.read (" << base_name << "_fv" << info.id << " " << A << "))) = CertVal.mem (cert_mem_load " << info.width << " "
              << info.op.parameter << " " << op_arg(0) << " " << op_arg(1) << " " << op_arg(2) << ")\n";
        } else if (info.op.kind == Operation::MemToBus) {
          ofs << "  show CertVal.bv (bvenc (" << base_name << "_fv" << info.id << " " << A << ")) = CertVal.bv (cert_mem_to_bus " << info.width << " "
              << info.op.parameter << " " << op_arg(0) << ")\n";
        } else if (mem_result) {
          const std::string byte_w = std::to_string(info.op.parameter);
          ofs << "  show CertVal.mem (memenc (LMem.read (" << base_name << "_fv" << info.id << " " << A << "))) = CertVal.mem (cert_mem_write_be " << info.width << " "
              << op_arg(0) << " " << op_arg(1) << " " << op_arg(2) << " " << op_arg(3) << " " << byte_w << ")\n";
        } else {
          ofs << "  show " << ctor << " (" << enc << " (" << base_name << "_fv" << info.id << " " << A << ")) = " << ctor << " (eval_op (" << format_op(info.op)
              << ") " << info.width << " [" << deplist << "])\n";
        }
        ofs << "  refine congrArg " << ctor << " ?_\n";
      } else {
        ofs << "  show bvenc (" << base_name << "_fv" << info.id << " " << A << ") = eval_op (" << format_op(info.op) << ") " << info.width << " [" << deplist
            << "]\n";
      }
      if (abstract_or) {
        if (!srcfacts.empty()) {
          ofs << "  rw [" << srcfacts.substr(0, srcfacts.size() - 2) << "]\n";
        }
        ofs << "  exact " << base_name << "_or_value" << info.id;
        for (const auto dep : abstract_deps) {
          ofs << " " << raw_dep(dep);
        }
        ofs << "\n";
        continue;
      }
      if (sext_mode && sext_natural) {
        ofs << "  first\n";
        ofs << "  | rw [" << srcfacts << "sext_bridge " << sext_a << " " << sext_amt << " (by decide)]\n";
        ofs << "  | rw [" << srcfacts << "sext_bridge_low " << sext_a << " " << sext_amt << " (by decide) (by decide)]\n";
      } else if (sext_mode) {
        // Any other sign position, constant or not (decision #21).
        ofs << "  rw [" << srcfacts << "sext_bridge_any " << sext_a << " " << sext_amt << "]\n";
      } else if (getmask_allones_mode) {
        ofs << "  first\n";
        ofs << "  | rw [" << srcfacts << getmask_allones_call << "]\n";
        ofs << "  | rw [" << srcfacts << bridge_call << "]\n";
      } else {
        ofs << "  rw [" << srcfacts << bridge_call << "]\n";
      }
      ofs << "  simp only [" << base_name << "_fv" << info.id << mem_closer << ", " << closer << "]\n";
    } else {
      throw std::runtime_error("legacy fast bridge does not support " + format_op(info.op) + " at node " + std::to_string(info.id));
    }
  }
  ofs << "theorem " << base_name << "_bridge_rec " << P << " : ∀ n ∈ " << G << ".topo, " << base_name << "_phi " << A
      << " n = " << (mem_mode ? "evalNodeC " : "evalNode ") << G << " (" << base_name << "_phi " << A << ") n :=\n";
  {
    std::string term = "List.forall_mem_nil _";
    for (auto it = topo_ids.rbegin(); it != topo_ids.rend(); ++it) {
      term = "List.forall_mem_cons.mpr ⟨" + base_name + "_rec" + std::to_string(*it) + " " + A + ", " + term + "⟩";
    }
    ofs << "  " << term << "\n\n";
  }

  ofs << "theorem " << base_name << "_phiTree_keys_sub : BT.keys " << base_name << "_phiTree ⊆ " << G << ".topo :=\n";
  ofs << "  DenseSlots.keys_sub_of_memSlotB _ " << slot << " " << base_name << "_bridge_aligned (by decide +kernel)\n";
  ofs << "theorem " << base_name << "_bridge_src " << P << " : ∀ n ∈ " << G << ".topo, ∀ d ∈ depopts_of " << G << " n, d ∉ " << G << ".topo → " << base_name
      << "_sourceEnv " << A << " d = " << base_name << "_phi " << A << " d := by\n";
  ofs << "  intro n _ d _ hd\n";
  ofs << "  have hnone : BT.find " << base_name << "_phiTree d = none :=\n";
  ofs << "    BT.find_eq_none _ d (fun hc => hd (" << base_name << "_phiTree_keys_sub hc))\n";
  ofs << "  show " << base_name << "_sourceEnv " << A << " d = (BT.find " << base_name << "_phiTree d).elim (" << base_name << "_sourceEnv " << A
      << " d) (fun f => f " << A << ")\n";
  ofs << "  rw [hnone]\n  rfl\n\n";

  ofs << "theorem " << base_name << "_comb_refines_fast " << P << " : " << base_name << "_comb " << A << " = " << base_name << "_comb_cert " << A << " := by\n";
  ofs << "  have hb := GraphRefine." << (mem_mode ? "evalGraphC_of_localAgree " : "evalGraph_of_localAgree ") << G << " (" << base_name << "_phi " << A << ") ("
      << base_name << "_sourceEnv " << A << ")\n";
  ofs << "    " << base_name << "_bridge_nodup " << base_name << "_bridge_depord " << base_name << "_bridge_some (" << base_name << "_bridge_rec " << A << ") ("
      << base_name << "_bridge_src " << A << ")\n";
  ofs << "  unfold " << base_name << "_comb " << base_name << "_comb_cert " << base_name << "_outputsFromCert\n";
  std::set<uint32_t> output_seen;
  for (const auto& output : legacy_output_ids(design, c)) {
    if (!output || !output_seen.insert(*output).second) {
      continue;
    }
    const auto oid = *output;
    if (!topo_set.count(oid)) {
      ofs << "  rw [GraphRefine." << (mem_mode ? "evalGraphC_not_mem " : "evalGraph_not_mem ") << G << " (" << base_name << "_sourceEnv " << A << ") " << G
          << ".topo " << oid << " (by decide), " << base_name << "_src" << oid << " " << A << "]\n";
      continue;
    }
    if (mem_mode) {
      ofs << "  rw [hb " << oid << " (by decide), show (" << base_name << "_phi " << A << " " << oid << ").asBV = bvenc (" << base_name << "_fv" << oid << " "
          << A << ") from by rfl]\n";
    } else {
      ofs << "  rw [hb " << oid << " (by decide), show " << base_name << "_phi " << A << " " << oid << " = bvenc (" << base_name << "_fv" << oid << " " << A
          << ") from by rfl]\n";
    }
  }
  ofs << "  simp only [bv_to_bitvec_bvenc_zext, bv_to_bitvec_bvenc, bv_zext_id]\n\n";

  if (sequential) {
    // Per-domain edges (two or more clocks) are one more argument of the
    // next-state functions; the proof body does not change.
    const auto EP = names.edge_parameter(), EA = names.edge_argument();
    ofs << "theorem " << base_name << "_next_refines_fast " << EP << P << " : " << base_name << "_next " << EA << A << " = " << base_name << "_next_cert " << EA
        << A << " := by\n";
    ofs << "  have hb := GraphRefine." << (mem_mode ? "evalGraphC_of_localAgree " : "evalGraph_of_localAgree ") << G << " (" << base_name << "_phi " << A
        << ") (" << base_name << "_sourceEnv " << A << ")\n";
    ofs << "    " << base_name << "_bridge_nodup " << base_name << "_bridge_depord " << base_name << "_bridge_some (" << base_name << "_bridge_rec " << A
        << ") (" << base_name << "_bridge_src " << A << ")\n";
    ofs << "  unfold " << base_name << "_next " << base_name << "_next_cert " << base_name << "_nextStateFromCert\n";

    std::vector<uint32_t> next_ids;
    std::set<uint32_t> next_seen;
    for (const auto& f : c.flops) {
      for (const auto id : {std::optional<uint32_t>(f.din), f.reset_pin, f.enable}) {
        if (id && next_seen.insert(*id).second) {
          next_ids.push_back(*id);
        }
      }
    }
    // A memory's next state reads its image, and each commit-table entry's
    // image too (DCERT3, decision #9); both sides choose among them by the same
    // edge test (legacy_memory_next), so rewriting the images is the proof.
    for (const auto& m : c.memories) {
      if (next_seen.insert(m.next_img).second) {
        next_ids.push_back(m.next_img);
      }
      for (const auto& cm : m.commits) {
        if (next_seen.insert(cm.second).second) {
          next_ids.push_back(cm.second);
        }
      }
      // ...and the image an asynchronous reset holds (DCERT3 `asyncImg`),
      // which the next state reads only when there is an edges record: with
      // one domain the model commits on every step (legacy_memory_next).
      if (m.async_img && !names.edges.empty() && next_seen.insert(*m.async_img).second) {
        next_ids.push_back(*m.async_img);
      }
    }
    for (const auto d : next_ids) {
      if (topo_set.count(d)) {
        if (mem_mode) {
          const bool memv = is_mem_val(d);
          ofs << "  rw [hb " << d << " (by decide), show (" << base_name << "_phi " << A << " " << d << ")." << (memv ? "asMem" : "asBV") << " = "
              << (memv ? "memenc (LMem.read (" : "bvenc (") << base_name << "_fv" << d << " " << A << (memv ? ")) from by rfl]\n" : ") from by rfl]\n");
          continue;
        }
        ofs << "  rw [hb " << d << " (by decide), show " << base_name << "_phi " << A << " " << d << " = bvenc (" << base_name << "_fv" << d << " " << A
            << ") from by rfl]\n";
      } else {
        ofs << "  rw [GraphRefine." << (mem_mode ? "evalGraphC_not_mem " : "evalGraph_not_mem ") << G << " (" << base_name << "_sourceEnv " << A << ") " << G
            << ".topo " << d << " (by decide), " << base_name << "_src" << d << " " << A << "]\n";
      }
    }
    {
      std::string next_closer = "bv_to_bitvec_bvenc_zext, bv_to_bitvec_bvenc, bv_zext_id, bv_nonzero_bvenc";
      if (mem_mode) {
        // the certificate's next image, `LMem.ofFn (memdec (memenc m.read))`, is `m`
        next_closer += ", memdec_memenc, LMem.ofFn_read";
      }
      ofs << "  simp only [" << next_closer << "]\n";
    }
    ofs << "\n";

    ofs << "theorem " << base_name << "_step_refines_fast " << EP << P << " : " << base_name << "_step " << EA << A << " = " << base_name << "_step_cert " << EA
        << A << " := by\n";
    ofs << "  unfold " << base_name << "_step " << base_name << "_step_cert\n";
    ofs << "  rw [" << base_name << "_next_refines_fast " << EA << A << ", " << base_name << "_comb_refines_fast " << A << "]\n\n";
  }

  // The axiom gate (Projection/AxiomGate): elaboration fails on any axiom outside propext,
  // Classical.choice and Quot.sound (a sorry, a native_decide, a declared axiom). The gate walks every
  // constant a theorem reaches, in the interpreter (about 0.5 s on a small model), so a sequential
  // model gates `_step_refines_fast` alone: its proof rewrites with `_next_refines_fast` and
  // `_comb_refines_fast`, so its walk covers theirs, and those two are reported by `#print axioms`.
  ofs << "\n-- Axiom gate: anything but the standard axioms fails the file.\n";
  if (sequential) {
    ofs << "#print axioms " << base_name << "_comb_refines_fast\n";
    ofs << "#print axioms " << base_name << "_next_refines_fast\n";
    ofs << "-- `_step_refines_fast` rests on both theorems above, so this one gate covers all three.\n";
    ofs << "#audit_axioms " << base_name << "_step_refines_fast\n";
  } else {
    ofs << "#audit_axioms " << base_name << "_comb_refines_fast\n";
  }
}
}  // namespace lean_export
