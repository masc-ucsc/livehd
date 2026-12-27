// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include "emit_legacy_schema.hpp"
namespace lean_export {
std::string legacy_node_cert(const CertNode&);
void emit_legacy_graph_cert(const DesignScan&, const CertificateIR&, const LegacyNames&, bool bridge, std::ostream&);
// Above the lookup-tree threshold the certificate part writes its sources and nodes as `OpBridge.BT` trees.
bool legacy_cert_large(const CertificateIR&);
// A balanced `OpBridge.BT` literal of (key, value) pairs, a subtree per line above that threshold.
std::string legacy_tree_literal(const CertificateIR&, std::vector<std::pair<uint32_t, std::string>> pairs);
// The dense-slot trees of a list of ids (Translation/DenseSlots): id -> position, and position -> id.
std::string legacy_slot_tree(const CertificateIR&, const std::vector<uint32_t>& ids);
std::string legacy_index_tree(const CertificateIR&, const std::vector<uint32_t>& ids);
}  // namespace lean_export
