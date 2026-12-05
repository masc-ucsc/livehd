// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include "pass.hpp"

// gensim builds LGraph models from Liberty cell functions and sequential declarations.
class Pass_liberty : public Pass {
public:
  explicit Pass_liberty(const Eprp_var& var);

  static void setup();
  static void gensim(Eprp_var& var);
};
