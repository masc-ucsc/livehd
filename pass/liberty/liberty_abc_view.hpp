// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdio>
#include <optional>
#include <string>
#include <string_view>

// The part of a Liberty library ABC's reader (`read_lib`, map/scl/sclLiberty.c) looks at, as Liberty text.
//
// ABC reads a Liberty whole: the file in one buffer plus one item per attribute, about twice the file in memory,
// and it tokenizes every table of the library to use the NLDM ones. A library with CCS, LVF or noise tables is
// gigabytes, almost all of it tables ABC never looks at. This view is what is left when every statement and group
// ABC's reader has no lookup for is dropped: the library header (units, table templates, wire loads, operating
// conditions) and, per cell, the attributes, pins, functions and NLDM timing/power tables. It is written from the
// stream of liberty_stream.hpp, so the largest thing in memory is one cell body, and ABC reading the view builds
// the library it builds from the file (//pass/abc:abc_scl_test holds the two equal).
//
// ABC finds an item by its key among the children of a group, so dropping an item whose key ABC never asks for
// changes nothing it reads; the statements are cut the way ABC's own tokenizer cuts them (Scl_LibertyBuildItem),
// and a kept one is copied as written. Like ABC, the view holds the FIRST library group of the file. A text ABC's
// tokenizer rejects is copied from that statement on, so ABC rejects the view at the same statement; a malformed
// statement inside a dropped group is dropped with it.
namespace livehd::liberty {

// Part of the identity of anything derived from a view: bump it when the kept keys or the output change.
inline constexpr int kAbcViewVersion = 2;

// Writes the view of the Liberty file `path` (a `.gz` one decompressed) to `out`. False, with the reason in
// `why`, when the file cannot be read to its end, holds no complete library group, or `out` cannot be written.
bool write_abc_view(const std::string& path, std::FILE* out, std::string* why = nullptr);

// The view of a Liberty text the caller holds; nullopt when it holds no complete library group.
std::optional<std::string> abc_view(std::string_view liberty);

}  // namespace livehd::liberty
