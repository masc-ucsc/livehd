// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstddef>
#include <limits>
#include <memory>
#include <optional>
#include <string>

namespace livehd::liberty {

// Hold a synthesis input for the lifetime of the command. Concurrent readers
// share the immutable text and its lazily built cell index. The last owner
// releases both. Other files keep using the bounded streaming reader.
std::shared_ptr<const std::string> share_liberty_file(const std::string& path);
// The current snapshot if a caller already holds this version of the file.
std::shared_ptr<const std::string> shared_liberty_text(const std::string& path);

// A Liberty file as text; a `.gz` one is decompressed (ABC, the mapper,
// reads a gzipped Liberty natively, so every other reader must too). At most
// `max_bytes` of text (the header scans read only the head). nullopt when the
// file cannot be read. A reader that only looks for cells or header fields
// should not call this on a whole library: liberty_stream.hpp reads it without
// holding it.
std::optional<std::string> read_liberty_file(const std::string& path, std::size_t max_bytes = std::numeric_limits<std::size_t>::max());

}  // namespace livehd::liberty
