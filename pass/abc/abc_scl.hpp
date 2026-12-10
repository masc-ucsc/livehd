// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <memory>
#include <string>

// The standard-cell library ABC maps with, without ABC reading the Liberty file.
//
// `read_lib` is two steps: ABC's Liberty reader turns the text into a compact binary of the cells it can map with
// (the SCL image: areas, pins, functions, NLDM tables), and `Abc_SclReadFromStr` builds the library from that
// image. The first step holds the whole file plus one item per attribute, so it is what a multi-gigabyte Liberty
// breaks, and every ABC session (one per parallel lane) used to repeat it.
//
// Here the first step runs once per library and never on the Liberty itself: pass/liberty streams the file and
// writes the part ABC's reader looks at (liberty_abc_view.hpp), ABC's own reader turns that into the image, and
// the image is kept -- in this process for every session, and under `cache_dir` for the next run. A session loads
// the image, which is what `read_lib` did after parsing; the image is the reader's, so the library is the one
// `read_lib -s` builds (abc_scl_test.cpp).
namespace livehd::abc {

using Scl_image = std::shared_ptr<const std::string>;

// The image of the Liberty `library` (a `.gz` one decompressed). `cache_dir`: where it is kept between runs,
// empty for this process only. Null, with the reason in `why`, when the library cannot be read.
Scl_image scl_image(const std::string& library, const std::string& cache_dir, std::string& why);

// The size of the image when this process already holds it, else 0. Never reads the library.
uint64_t scl_image_bytes(const std::string& library);

// The image ABC's reader makes of the Liberty file `path` read whole, as `read_lib -s path` does.
Scl_image scl_image_of_file(const std::string& path, std::string& why);

// What `read_lib -s library` leaves in ABC's `frame` (an Abc_Frame_t*, the current one): the SCL library of
// `image` and the GENLIB derived from it. False, with the reason in `why`, when ABC rejects the image.
// `timed_cells`: the GENLIB carries the delay of every cell (ABC's gain-based view of the tables) instead of one
// unit-delay gate per function, so the structural mappers cover for delay and not for logic depth.
bool load_scl(void* frame, const std::string& image, const std::string& library, std::string& why, bool timed_cells = false);

// Tests: forget the images this process holds.
void scl_forget();

}  // namespace livehd::abc
