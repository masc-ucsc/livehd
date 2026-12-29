// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
//
// Functional verification of the pass.abc arithmetic builders,
// independent of ABC/Liberty: instantiate the templates with a software bit
// model and check every adder architecture + comparator against reference
// arithmetic across a sweep of widths and block sizes.
//
// Bit = uint8_t (0/1) rather than bool: std::vector<bool> hands out a proxy
// reference that defeats the builders' template deduction; the real abc_map
// instantiation uses Bit = Abc_Obj_t* (a plain pointer), so uint8_t is the
// faithful stand-in.

#include "arith.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <ranges>
#include <vector>

#include "gtest/gtest.h"

using namespace livehd::synth::arith;

namespace {

using B = uint8_t;

// arith::Ops over 0/1 bytes.
struct ByteOps {
  B zero() { return 0; }
  B one() { return 1; }
  B inv(B a) { return a ? 0 : 1; }
  B and_(B a, B b) { return (a && b) ? 1 : 0; }
  B or_(B a, B b) { return (a || b) ? 1 : 0; }
  B xor_(B a, B b) { return ((a != 0) != (b != 0)) ? 1 : 0; }
};

std::vector<B> to_bits(uint64_t v, int w) {
  std::vector<B> r(w);
  for (int i = 0; i < w; ++i) {
    r[i] = static_cast<B>((v >> i) & 1U);
  }
  return r;
}

TEST(Arithmetic, UnsignedProductOverflow) {
  ByteOps ops;
  for (auto adder : {Adder_kind::rca, Adder_kind::brent}) {
    for (int aw = 1; aw <= 5; ++aw) {
      for (int bw = 1; bw <= 5; ++bw) {
        for (int a = 0; a < (1 << aw); ++a) {
          for (int b = 0; b < (1 << bw); ++b) {
            for (int cut = 0; cut <= aw + bw; ++cut) {
              EXPECT_EQ(product_overflow(adder, default_block_size(cut), ops, to_bits(a, aw), to_bits(b, bw), cut), (a * b) >= (1 << cut))
                  << a << " * " << b << " at bit " << cut;
            }
          }
        }
      }
    }
  }
}

uint64_t from_bits(const std::vector<B>& v) {
  uint64_t r = 0;
  for (size_t i = 0; i < v.size(); ++i) {
    if (v[i]) {
      r |= (uint64_t{1} << i);
    }
  }
  return r;
}

constexpr Adder_kind kKinds[] = {Adder_kind::rca, Adder_kind::cska, Adder_kind::cla, Adder_kind::prefix, Adder_kind::brent, Adder_kind::sklansky};
constexpr int kBlocks[] = {1, 2, 3, 4, 8};

}  // namespace

TEST(abc_arith, parse_and_default_block_size) {
  EXPECT_EQ(parse_adder_kind("rca").value(), Adder_kind::rca);
  EXPECT_EQ(parse_adder_kind("cska").value(), Adder_kind::cska);
  EXPECT_EQ(parse_adder_kind("cla").value(), Adder_kind::cla);
  EXPECT_EQ(parse_adder_kind("prefix").value(), Adder_kind::prefix);
  EXPECT_EQ(parse_adder_kind("brent").value(), Adder_kind::brent);
  EXPECT_EQ(parse_adder_kind("sklansky").value(), Adder_kind::sklansky);
  EXPECT_FALSE(parse_adder_kind("nope").has_value());

  EXPECT_EQ(parse_mult_kind("array").value(), Mult_kind::array);
  EXPECT_EQ(parse_mult_kind("csa").value(), Mult_kind::csa);
  EXPECT_EQ(parse_mult_kind("tdm").value(), Mult_kind::tdm);
  EXPECT_EQ(parse_mult_kind("sn").value(), Mult_kind::tdm);  // deprecated alias
  EXPECT_FALSE(parse_mult_kind("wallace").has_value());
  EXPECT_FALSE(parse_mult_kind("").has_value());

  EXPECT_EQ(default_block_size(32), 8);  // >16 -> W/4
  EXPECT_EQ(default_block_size(24), 6);
  EXPECT_EQ(default_block_size(12), 6);  // >8 -> W/2
  EXPECT_EQ(default_block_size(9), 4);
  EXPECT_EQ(default_block_size(8), 8);  // <=8 -> W
  EXPECT_EQ(default_block_size(4), 4);
  EXPECT_GE(default_block_size(1), 1);
}

TEST(abc_arith, add_all_architectures) {
  ByteOps ops;
  for (int w : {1, 2, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 32}) {
    uint64_t mask = (uint64_t{1} << w) - 1;
    std::vector<uint64_t> samples = {0, 1, 2, 3, mask, mask / 2, mask / 3, mask - 1};
    for (uint64_t a : samples) {
      for (uint64_t b : samples) {
        uint64_t A = a & mask;
        uint64_t B_ = b & mask;
        for (auto k : kKinds) {
          for (int bs : kBlocks) {
            for (int cin : {0, 1}) {
              auto r = build_add(k, bs, ops, to_bits(A, w), to_bits(B_, w), static_cast<B>(cin));
              uint64_t full = A + B_ + static_cast<uint64_t>(cin);
              uint64_t exp_sum = full & mask;
              B exp_cout = static_cast<B>((full >> w) & 1U);
              EXPECT_EQ(from_bits(r.sum), exp_sum) << "w=" << w << " A=" << A << " B=" << B_ << " cin=" << cin << " kind=" << static_cast<int>(k)
                                                   << " bs=" << bs;
              EXPECT_EQ(r.carry_out, exp_cout) << "w=" << w << " A=" << A << " B=" << B_ << " cin=" << cin;
            }
          }
        }
      }
    }
  }
}

TEST(abc_arith, brent_exhaustive_and_irregular_widths) {
  ByteOps ops;
  EXPECT_TRUE(brent_add<B>(ops, {}, {}, ops.one()).sum.empty());
  EXPECT_EQ(brent_add<B>(ops, {}, {}, ops.one()).carry_out, B{1});
  EXPECT_EQ(brent_add<B>(ops, {}, {}, ops.zero()).carry_out, B{0});
  for (int w = 1; w <= 6; ++w) {
    const auto limit = uint64_t{1} << w;
    for (uint64_t a = 0; a < limit; ++a) {
      for (uint64_t b = 0; b < limit; ++b) {
        for (B cin : {B{0}, B{1}}) {
          const auto r = brent_add(ops, to_bits(a, w), to_bits(b, w), cin);
          EXPECT_EQ(from_bits(r.sum), (a + b + cin) & (limit - 1));
          EXPECT_EQ(r.carry_out, static_cast<B>((a + b + cin) >> w));
        }
      }
    }
  }
  uint64_t seed = 0x8fbced49;
  for (int w : {7, 9, 15, 17, 31, 33, 48, 63}) {
    const auto mask = (uint64_t{1} << w) - 1;
    for (int sample = 0; sample < 64; ++sample) {
      seed = seed * 6364136223846793005ULL + 1;
      const auto a = seed & mask;
      seed = seed * 6364136223846793005ULL + 1;
      const auto b = seed & mask;
      for (B cin : {B{0}, B{1}}) {
        const auto r = brent_add(ops, to_bits(a, w), to_bits(b, w), cin);
        EXPECT_EQ(from_bits(r.sum), (a + b + cin) & mask);
        EXPECT_EQ(r.carry_out, static_cast<B>((a + b + cin) >> w));
      }
    }
  }
}

TEST(abc_arith, prefix_exhaustive_small_widths_and_empty) {
  ByteOps ops;
  EXPECT_EQ(prefix_add<B>(ops, {}, {}, ops.one()).carry_out, B{1});
  for (int w = 1; w <= 6; ++w) {
    const auto limit = uint64_t{1} << w;
    for (uint64_t a = 0; a < limit; ++a) {
      for (uint64_t b = 0; b < limit; ++b) {
        for (B cin : {B{0}, B{1}}) {
          const auto r = prefix_add(ops, to_bits(a, w), to_bits(b, w), cin);
          EXPECT_EQ(from_bits(r.sum), (a + b + cin) & (limit - 1));
          EXPECT_EQ(r.carry_out, static_cast<B>((a + b + cin) >> w));
        }
      }
    }
  }
}

TEST(abc_arith, prefix_carry_depth_is_logarithmic) {
  struct Level {
    uint32_t depth = 0;
  };
  struct Ops {
    Level zero() { return {}; }
    Level one() { return {}; }
    Level inv(Level a) { return a; }
    Level and_(Level a, Level b) { return {1 + std::max(a.depth, b.depth)}; }
    Level or_(Level a, Level b) { return and_(a, b); }
    Level xor_(Level a, Level b) { return and_(a, b); }
  } ops;
  for (uint32_t w : {1U, 3U, 7U, 16U, 31U, 64U, 127U}) {
    const std::vector<Level> inputs(w);
    const auto prefix = prefix_add(ops, inputs, inputs, Level{});
    const auto ripple = rca_add(ops, inputs, inputs, Level{});
    EXPECT_LE(prefix.carry_out.depth, 2 * std::bit_width(w - 1) + 3);
    for (bool uns : {false, true}) {
      EXPECT_LE(build_lt(Adder_kind::prefix, 0, ops, inputs, inputs, uns).depth, 2 * std::bit_width(w - 1) + 1);
    }
    if (w >= 7) {
      EXPECT_LT(prefix.carry_out.depth, ripple.carry_out.depth);
    }
  }
}

TEST(abc_arith, carry_save_multiplier_signed_unsigned_and_truncation) {
  ByteOps ops;
  for (auto adder : kKinds) {
    for (int w = 1; w <= 6; ++w) {
      const uint64_t limit = uint64_t{1} << w;
      for (uint64_t a = 0; a < limit; ++a) {
        for (uint64_t b = 0; b < limit; ++b) {
          for (bool signed_a : {false, true}) {
            for (bool signed_b : {false, true}) {
              auto av = signed_a && (a & (limit >> 1)) ? a | ~(limit - 1) : a;
              auto bv = signed_b && (b & (limit >> 1)) ? b | ~(limit - 1) : b;
              const int out_w = 2 * w;
              EXPECT_EQ(from_bits(build_mul(Mult_kind::csa, adder, 3, ops, to_bits(av, out_w), to_bits(bv, out_w), out_w)),
                        (av * bv) & ((uint64_t{1} << out_w) - 1));
            }
          }
        }
      }
    }
  }
  uint64_t rng = 748923;
  for (int out_w : {1, 3, 7, 16, 31, 63}) {
    for (int trial = 0; trial < 100; ++trial) {
      rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
      const auto a = rng;
      rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
      const auto b = rng;
      EXPECT_EQ(from_bits(build_mul(Mult_kind::csa, Adder_kind::prefix, 0, ops, to_bits(a, out_w), to_bits(b, out_w), out_w)),
                (a * b) & ((uint64_t{1} << out_w) - 1));
    }
  }
  EXPECT_TRUE(build_mul(Mult_kind::csa, Adder_kind::prefix, 0, ops, std::vector<B>{}, std::vector<B>{}, 0).empty());
}

TEST(abc_arith, carry_save_multiplier_depth) {
  struct Level {
    uint32_t depth = 0;
  };
  struct Ops {
    Level zero() { return {}; }
    Level one() { return {}; }
    Level inv(Level a) { return a; }
    Level and_(Level a, Level b) { return {1 + std::max(a.depth, b.depth)}; }
    Level or_(Level a, Level b) { return and_(a, b); }
    Level xor_(Level a, Level b) { return and_(a, b); }
  } ops;
  for (int w : {8, 16, 31, 64}) {
    const std::vector<Level> inputs(w);
    const auto csa = build_mul(Mult_kind::csa, Adder_kind::prefix, 0, ops, inputs, inputs, w);
    const auto serial = build_mul(Mult_kind::array, Adder_kind::rca, 0, ops, inputs, inputs, w);
    const auto depth = [](const auto& bits) {
      uint32_t result = 0;
      for (auto bit : bits) {
        result = std::max(result, bit.depth);
      }
      return result;
    };
    const auto sn = build_mul(Mult_kind::tdm, Adder_kind::brent, 0, ops, inputs, inputs, w);
    const auto array_brent = build_mul(Mult_kind::array, Adder_kind::brent, 0, ops, inputs, inputs, w);
    EXPECT_LT(depth(sn), depth(array_brent));
    EXPECT_LT(depth(csa), depth(serial));
    uint32_t rounds = 0;
    for (int rows = w; rows > 2; rows -= rows / 3) {
      ++rounds;
    }
    // Each 3:2 compression round costs at most three gate levels; only the
    // final two rows propagate carry through the logarithmic prefix adder.
    EXPECT_LE(depth(csa), 3 * rounds + 2 * std::bit_width(static_cast<uint32_t>(w - 1)) + 4);
  }
}

TEST(abc_arith, sn_squarer_matches_multiplier_and_is_smaller) {
  ByteOps ops;
  for (auto adder : kKinds) {
    for (int w = 1; w <= 7; ++w) {
      const uint64_t limit = uint64_t{1} << w;
      for (uint64_t a = 0; a < limit; ++a) {
        for (bool sgn : {false, true}) {
          // Native-width operands, product kept at full width (the blast path).
          const int out_w = 2 * w;
          const uint64_t av = sgn && (a & (limit >> 1)) ? a | ~(limit - 1) : a;
          const auto want = (av * av) & ((uint64_t{1} << out_w) - 1);
          EXPECT_EQ(from_bits(build_mul(Mult_kind::tdm, adder, 3, ops, to_bits(a, w), to_bits(a, w), out_w, sgn, sgn, true)), want)
              << "w=" << w << " a=" << a << " signed=" << sgn;
        }
      }
    }
  }
  // Truncated result (out_w < 2w) must also agree.
  for (int w : {5, 8}) {
    for (int out_w : {3, w, w + 2}) {
      for (uint64_t a = 0; a < (uint64_t{1} << w); ++a) {
        const uint64_t mask = (uint64_t{1} << out_w) - 1;
        EXPECT_EQ(from_bits(build_mul(Mult_kind::tdm, Adder_kind::prefix, 0, ops, to_bits(a, w), to_bits(a, w), out_w, false, false, true)), (a * a) & mask);
      }
    }
  }
  // It is a structural saving: count AND gates of the matrix.
  struct CountOps {
    size_t ands = 0;
    int zero() { return 0; }
    int one() { return 1; }
    int inv(int a) { return a; }
    int and_(int a, int b) {
      ++ands;
      return a ^ b;
    }
    int or_(int a, int b) {
      ++ands;
      return a | b;
    }
    int xor_(int a, int b) {
      ++ands;
      return a ^ b;
    }
  };
  CountOps full, sq;
  std::vector<int> in(12, 7);
  (void)build_mul(Mult_kind::tdm, Adder_kind::rca, 0, full, in, in, 24, false, false, false);
  (void)build_mul(Mult_kind::tdm, Adder_kind::rca, 0, sq, in, in, 24, false, false, true);
  EXPECT_LT(sq.ands, full.ands * 7 / 10);
}

TEST(abc_arith, subtract_via_twos_complement) {
  ByteOps ops;
  for (int w : {4, 8, 16}) {
    uint64_t mask = (uint64_t{1} << w) - 1;
    std::vector<uint64_t> samples = {0, 1, 2, mask, mask / 2, mask / 3};
    for (uint64_t a : samples) {
      for (uint64_t b : samples) {
        uint64_t A = a & mask;
        uint64_t B_ = b & mask;
        for (auto k : kKinds) {
          for (int bs : kBlocks) {
            auto r = build_add(k, bs, ops, to_bits(A, w), bv_invert(ops, to_bits(B_, w)), ops.one());
            EXPECT_EQ(from_bits(r.sum), (A - B_) & mask) << "w=" << w << " A=" << A << " B=" << B_;
          }
        }
      }
    }
  }
}

TEST(abc_arith, compare_unsigned) {
  ByteOps ops;
  for (int w : {1, 2, 4, 8}) {
    uint64_t hi = (uint64_t{1} << w) - 1;
    int W = w + 1;  // one guard bit
    for (uint64_t A = 0; A <= hi; ++A) {
      for (uint64_t B_ = 0; B_ <= hi; ++B_) {
        auto av = to_bits(A, W);
        auto bv = to_bits(B_, W);
        for (auto k : kKinds) {
          for (int bs : kBlocks) {
            EXPECT_EQ(build_lt(k, bs, ops, av, bv, /*is_unsigned=*/true) != 0, A < B_) << "A=" << A << " B=" << B_;
            EXPECT_EQ(build_lt(k, bs, ops, bv, av, /*is_unsigned=*/true) != 0, A > B_) << "A=" << A << " B=" << B_;
          }
        }
        EXPECT_EQ(build_eq<B>(ops, {to_bits(A, W), to_bits(B_, W)}) != 0, A == B_);
      }
    }
  }
}

TEST(abc_arith, compare_signed) {
  ByteOps ops;
  for (int w : {2, 4, 8}) {
    int64_t lo = -(int64_t{1} << (w - 1));
    int64_t hi = (int64_t{1} << (w - 1)) - 1;
    int W = w + 1;  // guard bit so a-b cannot overflow W bits
    for (int64_t A = lo; A <= hi; ++A) {
      for (int64_t B_ = lo; B_ <= hi; ++B_) {
        auto av = to_bits(static_cast<uint64_t>(A), W);  // two's complement, sign-extended
        auto bv = to_bits(static_cast<uint64_t>(B_), W);
        for (auto k : kKinds) {
          for (int bs : kBlocks) {
            EXPECT_EQ(build_lt(k, bs, ops, av, bv, /*is_unsigned=*/false) != 0, A < B_) << "A=" << A << " B=" << B_;
            EXPECT_EQ(build_lt(k, bs, ops, bv, av, /*is_unsigned=*/false) != 0, A > B_) << "A=" << A << " B=" << B_;
          }
        }
        EXPECT_EQ(build_eq<B>(ops, {av, bv}) != 0, A == B_);
      }
    }
  }
}

TEST(abc_arith, shift_left) {
  ByteOps ops;
  for (int aw : {1, 3, 4, 8}) {
    uint64_t amask = (uint64_t{1} << aw) - 1;
    for (int amt_w : {1, 2, 3, 4}) {
      // out_w sweeps: narrower than the value (truncating), and wide enough to
      // hold the full shift (the real bitwidth-resolved result width).
      for (int out_w : {aw, aw + 1, aw + ((1 << amt_w) - 1)}) {
        if (out_w <= 0 || out_w > 30) {
          continue;
        }
        uint64_t omask = (uint64_t{1} << out_w) - 1;
        for (uint64_t a = 0; a <= amask; ++a) {
          for (uint64_t amt = 0; amt < (uint64_t{1} << amt_w); ++amt) {
            auto r = build_shl(ops, to_bits(a, aw), to_bits(amt, amt_w), out_w);
            uint64_t exp = (amt >= 64 ? uint64_t{0} : (a << amt)) & omask;
            EXPECT_EQ(from_bits(r), exp) << "aw=" << aw << " a=" << a << " amt=" << amt << " amt_w=" << amt_w << " out_w=" << out_w;
          }
        }
      }
    }
  }
  // No amount bits at all == identity (matches the LEC's no-amount SHL path).
  EXPECT_EQ(from_bits(build_shl<B>(ops, to_bits(0x5A, 8), {}, 8)), 0x5Au);
}

TEST(abc_arith, shift_right_logical_and_arithmetic) {
  ByteOps ops;
  for (int w : {1, 2, 4, 8}) {
    uint64_t mask = (uint64_t{1} << w) - 1;
    for (int amt_w : {1, 2, 3, 4, 5}) {
      for (uint64_t a = 0; a <= mask; ++a) {
        for (uint64_t amt = 0; amt < (uint64_t{1} << amt_w); ++amt) {
          B sign = static_cast<B>((a >> (w - 1)) & 1U);
          // logical: fill 0
          {
            auto r = build_shr(ops, to_bits(a, w), to_bits(amt, amt_w), ops.zero());
            uint64_t exp = (amt >= static_cast<uint64_t>(w)) ? uint64_t{0} : (a >> amt) & mask;
            EXPECT_EQ(from_bits(r), exp) << "lsr w=" << w << " a=" << a << " amt=" << amt;
            for (int prefix = 0; prefix <= w; ++prefix) {
              auto sliced = build_shr_prefix(ops, to_bits(a, w), to_bits(amt, amt_w), ops.zero(), prefix);
              auto pmask = prefix == 0 ? uint64_t{0} : (uint64_t{1} << prefix) - 1;
              EXPECT_EQ(from_bits(sliced), exp & pmask) << "lsr prefix w=" << w << " prefix=" << prefix << " a=" << a << " amt=" << amt;
            }
          }
          // arithmetic: fill the sign bit
          {
            auto r = build_shr(ops, to_bits(a, w), to_bits(amt, amt_w), sign);
            uint64_t exp;
            if (amt >= static_cast<uint64_t>(w)) {
              exp = sign ? mask : uint64_t{0};
            } else {
              exp = (a >> amt) & mask;
              if (sign) {
                exp |= mask & ~((uint64_t{1} << (w - amt)) - 1);  // sign-replicate the vacated top `amt` bits
              }
            }
            EXPECT_EQ(from_bits(r), exp) << "asr w=" << w << " a=" << a << " amt=" << amt;
            for (int prefix = 0; prefix <= w; ++prefix) {
              auto sliced = build_shr_prefix(ops, to_bits(a, w), to_bits(amt, amt_w), sign, prefix);
              auto pmask = prefix == 0 ? uint64_t{0} : (uint64_t{1} << prefix) - 1;
              EXPECT_EQ(from_bits(sliced), exp & pmask) << "asr prefix w=" << w << " prefix=" << prefix << " a=" << a << " amt=" << amt;
            }
          }
        }
      }
    }
  }
  // No amount bits == identity.
  EXPECT_EQ(from_bits(build_shr<B>(ops, to_bits(0x5A, 8), {}, /*fill=*/0)), 0x5Au);
  // Spot-check a wider width (full enumeration is too slow at w=16).
  EXPECT_EQ(from_bits(build_shr<B>(ops, to_bits(0x8001, 16), to_bits(4, 5), /*fill=*/1)), (0x0800u | 0xF000u));  // asr
  EXPECT_EQ(from_bits(build_shr<B>(ops, to_bits(0x8001, 16), to_bits(4, 5), /*fill=*/0)), 0x0800u);              // lsr
}

TEST(abc_arith, affine_shift_right_prefix) {
  ByteOps ops;
  for (int w : {8, 17, 32}) {
    const uint64_t value = 0xD6B79A5Cu & ((uint64_t{1} << w) - 1);
    for (int index_w : {1, 2, 3}) {
      for (int64_t scale : {1, 2, 4}) {
        for (int64_t bias : {0, 1, 3}) {
          for (int out_w = 1; out_w <= std::min(w, 7); ++out_w) {
            for (uint64_t index = 0; index < (uint64_t{1} << index_w); ++index) {
              auto r = build_affine_shr_prefix(ops, to_bits(value, w), to_bits(index, index_w), ops.zero(), scale, bias, out_w);
              const uint64_t amount = index * static_cast<uint64_t>(scale) + static_cast<uint64_t>(bias);
              const uint64_t mask = (uint64_t{1} << out_w) - 1;
              const uint64_t exp = amount >= static_cast<uint64_t>(w) ? 0 : (value >> amount) & mask;
              EXPECT_EQ(from_bits(r), exp) << "w=" << w << " index=" << index << " scale=" << scale << " bias=" << bias << " out_w=" << out_w;
            }
          }
        }
      }
    }
  }
}

// An explicit per-index amount table, e.g. a wrapped `(index*8 + 8) mod 32`
// (satopt's odc narrowing of the amount): index 3 selects amount 0.
TEST(abc_arith, table_shift_right_prefix) {
  ByteOps ops;
  const int w = 32;
  const uint64_t value = 0xD6B79A5Cu;
  std::vector<uint64_t> amounts = {8, 16, 24, 0};
  for (int out_w = 1; out_w <= 8; ++out_w) {
    for (uint64_t index = 0; index < 4; ++index) {
      const uint64_t mask = (uint64_t{1} << out_w) - 1;
      auto r = build_table_shr_prefix(ops, to_bits(value, w), to_bits(index, 2), ops.zero(), amounts, out_w);
      EXPECT_EQ(from_bits(r), (value >> amounts[index]) & mask) << "index=" << index << " out_w=" << out_w;
    }
  }
  // An amount at or past the width fills.
  amounts = {32, 40, 31, 1};
  auto r = build_table_shr_prefix(ops, to_bits(value, w), to_bits(uint64_t{0}, 2), ops.one(), amounts, 4);
  EXPECT_EQ(from_bits(r), 0xFu);
  r = build_table_shr_prefix(ops, to_bits(value, w), to_bits(uint64_t{2}, 2), ops.zero(), amounts, 4);
  EXPECT_EQ(from_bits(r), (value >> 31) & 0xFu);
}

TEST(abc_arith, multiply_array) {
  ByteOps ops;
  // Operands are already extended to out_w by the caller, so this checks the
  // sign-agnostic unsigned array core: result == (A * B) mod 2^out_w, under every
  // adder architecture / block size driving the partial-product additions.
  for (int out_w : {1, 2, 4, 7, 8, 12, 16}) {
    uint64_t omask = (uint64_t{1} << out_w) - 1;
    std::vector<uint64_t> samples = {0, 1, 2, 3, omask, omask / 2, omask / 3, omask - 1, 5, 0xA, omask >> 1};
    for (uint64_t a : samples) {
      for (uint64_t b : samples) {
        uint64_t A = a & omask;
        uint64_t B_ = b & omask;
        for (auto adder : kKinds) {
          for (int bs : kBlocks) {
            auto r = build_mul(Mult_kind::array, adder, bs, ops, to_bits(A, out_w), to_bits(B_, out_w), out_w);
            EXPECT_EQ(from_bits(r), (A * B_) & omask) << "out_w=" << out_w << " A=" << A << " B=" << B_ << " adder=" << static_cast<int>(adder) << " bs=" << bs;
          }
        }
      }
    }
  }
  // Operands narrower than out_w (the builder must honor a/b sizes, not out_w):
  // 15 * 15 = 225, no truncation at out_w=8.
  EXPECT_EQ(from_bits(build_mul<B>(Mult_kind::array, Adder_kind::rca, 4, ops, to_bits(0xF, 4), to_bits(0xF, 4), 8)), 225u);
  // Truncating product: 0xFF * 0xFF = 0xFE01, low 8 bits = 0x01.
  EXPECT_EQ(from_bits(build_mul<B>(Mult_kind::array, Adder_kind::cla, 2, ops, to_bits(0xFF, 8), to_bits(0xFF, 8), 8)), 0x01u);
}

TEST(abc_arith, popcount_and_more_than_one) {
  ByteOps ops;
  const auto check = [&](const std::vector<B>& bits) {
    const auto ones = static_cast<uint64_t>(std::ranges::count(bits, 1));
    const auto some = build_any_many(ops, bits);
    ASSERT_EQ(some.any, ones > 0) << bits.size() << " bits, " << ones << " set";
    ASSERT_EQ(some.many, ones > 1) << bits.size() << " bits, " << ones << " set";
    for (auto kind : {Adder_kind::rca, Adder_kind::cla, Adder_kind::brent, Adder_kind::prefix}) {
      ASSERT_EQ(from_bits(build_popcount(kind, 0, ops, bits, 9)), ones) << bits.size() << " bits";
    }
    ASSERT_EQ(from_bits(build_popcount(Adder_kind::brent, 0, ops, bits, 3)), ones % 8) << "a truncated count";
  };
  for (int w = 0; w <= 10; ++w) {
    for (uint64_t v = 0; v < (uint64_t{1} << w); ++v) {
      check(to_bits(v, w));
    }
  }
  // No bit, every bit, every pair of bits and a few denser words at odd and wide sizes.
  uint32_t seed = 1;
  for (int w : {17, 33, 64, 100, 129}) {
    std::vector<B> bits(w, 0);
    check(bits);
    for (int i = 0; i < w; ++i) {
      for (int j = i; j < w; ++j) {
        bits[i] = bits[j] = 1;
        check(bits);
        bits[i] = bits[j] = 0;
      }
    }
    for (int round = 0; round < 50; ++round) {
      for (auto& bit : bits) {
        seed = seed * 1664525 + 1013904223;
        bit = (seed >> 24) & 1;
      }
      check(bits);
    }
    check(std::vector<B>(w, 1));
  }
}

TEST(abc_arith, eq_nary) {
  ByteOps ops;
  EXPECT_NE(build_eq<B>(ops, {}), 0);                              // 0 operands -> true
  EXPECT_NE(build_eq<B>(ops, {to_bits(5, 8)}), 0);                 // 1 operand -> true
  EXPECT_NE(build_eq<B>(ops, {to_bits(5, 8), to_bits(5, 8)}), 0);  // equal pair
  EXPECT_EQ(build_eq<B>(ops, {to_bits(5, 8), to_bits(6, 8)}), 0);
  EXPECT_NE(build_eq<B>(ops, {to_bits(7, 8), to_bits(7, 8), to_bits(7, 8)}), 0);  // n-ary all equal
  EXPECT_EQ(build_eq<B>(ops, {to_bits(7, 8), to_bits(7, 8), to_bits(8, 8)}), 0);  // one differs
}

TEST(abc_arith, eq_nary_exhaustive_small_widths) {
  ByteOps ops;
  for (int width : {0, 1, 2, 3}) {
    for (int a = 0; a < (1 << width); ++a) {
      for (int b = 0; b < (1 << width); ++b) {
        for (int c = 0; c < (1 << width); ++c) {
          EXPECT_EQ(build_eq<B>(ops, {to_bits(a, width), to_bits(b, width), to_bits(c, width)}) != 0, a == b && b == c);
        }
      }
    }
  }
}

TEST(abc_arith, reverse_barrel_and_tree_multiplier) {
  ByteOps ops;
  for (int w : {1, 3, 4, 7, 8}) {
    const uint64_t mask = (uint64_t{1} << w) - 1;
    for (uint64_t a = 0; a <= mask; ++a) {
      for (int sh = 0; sh < 32; ++sh) {
        const auto amount = to_bits(sh, 5);
        EXPECT_EQ(from_bits(build_shl(ops, to_bits(a, w), amount, w, true)), (a << sh) & mask);
        for (int prefix = 0; prefix <= w; ++prefix) {
          const auto pmask = (uint64_t{1} << prefix) - 1;
          for (B fill : {B{0}, B{1}}) {
            auto expected = sh >= w ? (fill ? mask : 0) : ((a >> sh) | (fill ? (mask ^ (mask >> sh)) : 0));
            EXPECT_EQ(from_bits(build_shr_prefix(ops, to_bits(a, w), amount, fill, prefix, true)), expected & pmask);
          }
        }
      }
    }
  }
  for (int w : {1, 3, 5, 8}) {
    const uint64_t mask = (uint64_t{1} << w) - 1;
    for (uint64_t a = 0; a <= mask; ++a) {
      for (uint64_t b = 0; b <= mask; ++b) {
        EXPECT_EQ(from_bits(build_mul(Mult_kind::tree, Adder_kind::rca, 2, ops, to_bits(a, w), to_bits(b, w), w)), (a * b) & mask);
      }
    }
  }
}

TEST(abc_arith, nary_sum_mixed_width_signed_subtract) {
  ByteOps ops;
  uint64_t rng = 918273;
  for (auto kind : kKinds) {
    for (int out_w : {1, 7, 13, 31, 63}) {
      const uint64_t mask = (uint64_t{1} << out_w) - 1;
      for (size_t count = 0; count <= 17; ++count) {
        for (int trial = 0; trial < 40; ++trial) {
          std::vector<Sum_operand<B>> operands;
          uint64_t expected = 0;
          for (size_t i = 0; i < count; ++i) {
            rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
            const int width = 1 + (rng >> 32) % 32;
            const bool sign = (rng >> 40) & 1;
            const bool sub = (rng >> 41) & 1;
            const uint64_t input_mask = (uint64_t{1} << width) - 1;
            uint64_t value = rng & input_mask;
            operands.push_back({to_bits(value, width), sign, sub});
            if (sign && (value & (uint64_t{1} << (width - 1)))) {
              value |= ~input_mask;
            }
            expected = sub ? expected - value : expected + value;
          }
          EXPECT_EQ(from_bits(build_sum(kind, 4, ops, operands, out_w)), expected & mask) << "width=" << out_w << " operands=" << count;
        }
      }
    }
  }
}

// Synthesis builds its networks like this: a signal is twice its gate plus one when inverted, constants fold and equal gates are
// one gate. Every signal carries 64 random patterns.
struct Network {
  using Bits = std::vector<uint32_t>;
  std::map<std::array<uint32_t, 3>, uint32_t> hashed;
  std::vector<uint64_t> patterns{0};  // of the constant zero, then of every input and gate
  std::vector<int> depths{0};
  uint64_t state = 5489;

  uint64_t random() {
    state ^= state << 13U;
    state ^= state >> 7U;
    state ^= state << 17U;
    return state;
  }
  uint32_t add(uint64_t pattern, int depth) {
    patterns.push_back(pattern);
    depths.push_back(depth);
    return static_cast<uint32_t>(2 * (patterns.size() - 1));
  }
  uint64_t pattern(uint32_t bit) const { return patterns[bit / 2] ^ (0 - uint64_t{bit % 2}); }
  uint32_t gate(uint32_t kind, uint32_t a, uint32_t b) {
    const auto [at, added] = hashed.try_emplace({kind, std::min(a, b), std::max(a, b)});
    if (added) {
      at->second = add(kind == 0 ? pattern(a) & pattern(b) : pattern(a) ^ pattern(b), 1 + std::max(depths[a / 2], depths[b / 2]));
    }
    return at->second;
  }
  uint32_t zero() { return 0; }
  uint32_t one() { return 1; }
  uint32_t inv(uint32_t a) { return a ^ 1U; }
  uint32_t and_(uint32_t a, uint32_t b) {
    if (std::min(a, b) < 2) {
      return std::min(a, b) == 0 ? 0 : std::max(a, b);
    }
    return a / 2 == b / 2 ? (a == b ? a : 0) : gate(0, a, b);
  }
  uint32_t or_(uint32_t a, uint32_t b) { return inv(and_(inv(a), inv(b))); }
  uint32_t xor_(uint32_t a, uint32_t b) {
    if (std::min(a, b) < 2 || a / 2 == b / 2) {
      return std::min(a, b) < 2 ? std::max(a, b) ^ std::min(a, b) : a ^ b;
    }
    return gate(1, a & ~1U, b & ~1U) ^ ((a ^ b) & 1U);
  }

  Bits signals(int width) {
    Bits bits(width);
    for (auto& bit : bits) {
      bit = add(random(), 0);
    }
    return bits;
  }
  uint64_t value(const Bits& bits, int at) const {
    uint64_t result = 0;
    for (size_t i = 0; i < bits.size(); ++i) {
      result |= (pattern(bits[i]) >> at & 1U) << i;
    }
    return result;
  }
  int64_t signed_value(const Bits& bits, int at) const {
    return static_cast<int64_t>(value(bits, at) << (64 - bits.size())) >> (64 - bits.size());
  }
  int depth(uint32_t bit) const { return depths[bit / 2]; }
  int depth(const Bits& bits) const {
    return std::ranges::max(bits | std::views::transform([&](uint32_t bit) { return depth(bit); }));
  }
  int gates() const { return static_cast<int>(hashed.size()); }
};

TEST(abc_arith, standalone_comparison_and_reduction_depth) {
  for (int width : {1, 3, 8, 13, 16, 32, 47}) {
    Network inputs;
    const auto a = inputs.signals(width), b = inputs.signals(width);
    const int levels = std::bit_width(static_cast<unsigned>(width - 1));
    for (bool uns : {false, true}) {
      for (bool swap : {false, true}) {
        auto tree = inputs;
        const auto& x = swap ? a : b;
        const auto& y = swap ? b : a;
        const auto less = build_lt(Adder_kind::brent, 4, tree, x, y, uns, true);
        for (int at = 0; at < 64; ++at) {
          const bool expected = uns ? tree.value(x, at) < tree.value(y, at) : tree.signed_value(x, at) < tree.signed_value(y, at);
          EXPECT_EQ((tree.pattern(less) >> at) & 1U, expected);
        }
        EXPECT_LE(tree.depth(less), 2 * levels + 1);
        EXPECT_TRUE(std::ranges::none_of(tree.hashed, [](const auto& gate) { return gate.first[0] != 0; })) << "carry only, no XOR";
      }
    }
    auto eq = inputs;
    const auto equal = build_eq<uint32_t>(eq, {a, b});
    EXPECT_LE(eq.depth(equal), levels + 1);
    auto bits = a;
    const auto any = balanced_reduce(bits, [&](auto x, auto y) { return eq.or_(x, y); });
    EXPECT_LE(eq.depth(any), levels);
    for (int at = 0; at < 64; ++at) {
      EXPECT_EQ((eq.pattern(equal) >> at) & 1U, eq.value(a, at) == eq.value(b, at));
      EXPECT_EQ((eq.pattern(any) >> at) & 1U, eq.value(a, at) != 0);
    }
  }
}

TEST(abc_arith, nary_sum_of_signals_and_constants) {
  Network random;
  for (const auto kind : kKinds) {
    for (int trial = 0; trial < 400; ++trial) {
      Network ops{.state = random.random()};
      const int out_w = 1 + static_cast<int>(ops.random() % 40);
      std::vector<Sum_operand<uint32_t>> operands(ops.random() % 9);
      for (auto& operand : operands) {
        operand = {ops.signals(static_cast<int>(ops.random() % 44)), (ops.random() & 1U) != 0, (ops.random() & 1U) != 0};
        for (auto& bit : operand.bits) {
          if (ops.random() % 8 == 0) {
            bit = static_cast<uint32_t>(ops.random() & 1U);
          }
        }
      }
      const auto sum = build_sum(kind, 4, ops, operands, out_w);
      ASSERT_EQ(sum.size(), static_cast<size_t>(out_w));
      for (int at = 0; at < 64; ++at) {
        uint64_t expected = 0;
        for (const auto& operand : operands) {
          if (!operand.bits.empty()) {
            const auto value = operand.is_signed ? static_cast<uint64_t>(ops.signed_value(operand.bits, at)) : ops.value(operand.bits, at);
            expected += operand.subtract ? -value : value;
          }
        }
        ASSERT_EQ(ops.value(sum, at), expected & ((uint64_t{1} << out_w) - 1)) << "operands=" << operands.size() << " width=" << out_w;
      }
    }
  }
}

TEST(abc_arith, nary_sum_pays_only_for_the_columns_an_operand_reaches) {
  constexpr int width = 32;
  Network inputs;
  const auto a = inputs.signals(width), b = inputs.signals(width), bit = inputs.signals(1), narrow = inputs.signals(8);
  struct Cost {
    int gates, depth;
  };
  const auto sum_of = [&](Adder_kind kind, const std::vector<Sum_operand<uint32_t>>& operands, int out_w) {
    auto ops = inputs;
    const auto sum = build_sum(kind, 4, ops, operands, out_w);
    return Cost{ops.gates(), ops.depth(sum)};
  };
  for (const auto kind : kKinds) {
    // One more bit is the carry into the adder, also when it is subtracted.
    auto ops = inputs;
    const auto carry = ops.depth(build_add(kind, 4, ops, a, b, bit[0]).sum);
    for (const bool subtract : {false, true}) {
      const auto sum = sum_of(kind, {{a, false, false}, {b, false, subtract}, {bit, false, subtract}}, width);
      EXPECT_EQ(sum.gates, ops.gates());
      EXPECT_EQ(sum.depth, carry);
    }
  }
  // Counting n ones takes n - popcount(n) full adders of five gates.
  std::vector<Sum_operand<uint32_t>> ones;
  for (int i = 0; i < 31; ++i) {
    ones.push_back({inputs.signals(1), false, false});
  }
  EXPECT_EQ(sum_of(Adder_kind::rca, ones, 5).gates, 26 * 5);
  // Above a narrow third operand the smallest circuit has a full adder and what a carry or a borrow takes: three gates at most.
  const std::vector<Sum_operand<uint32_t>> two{{a, false, false}, {b, false, false}};
  for (const bool subtract : {false, true}) {
    EXPECT_LE(sum_of(Adder_kind::rca, {two[0], two[1], {narrow, false, subtract}}, width).gates, 5 * (width + 8) + 3 * (width - 8));
    // In a fast one no carry runs along the operands before the final adder.
    for (const bool is_signed : {false, true}) {
      const auto three = sum_of(Adder_kind::prefix, {two[0], two[1], {narrow, is_signed, subtract}}, width);
      EXPECT_LE(three.depth, sum_of(Adder_kind::prefix, two, width).depth + 4);
    }
  }
}

TEST(abc_arith, signed_sum_takes_its_sign_from_the_carry_into_the_top_bits) {
  for (const auto kind : kKinds) {
    for (const int width : {2, 3, 9, 31, 32, 33, 40}) {
      Network inputs;
      const auto a = inputs.signals(width), b = inputs.signals(width);
      auto wrapped = inputs, ops = inputs;
      const auto low = build_sum(kind, 4, wrapped, std::vector<Sum_operand<uint32_t>>{{a, false, false}, {b, false, false}}, width);
      const auto sum = build_sum(kind, 4, ops, std::vector<Sum_operand<uint32_t>>{{a, true, false}, {b, true, false}}, width + 3);
      for (int at = 0; at < 64; ++at) {
        ASSERT_EQ(ops.signed_value(sum, at), ops.signed_value(a, at) + ops.signed_value(b, at)) << "width=" << width;
      }
      // However many copies of the sign follow, they are one signal. It costs three gates, and up to three tree nodes where
      // another carry becomes the root of the tree.
      EXPECT_EQ(sum[width], sum[width + 1]);
      EXPECT_EQ(sum[width], sum[width + 2]);
      EXPECT_LE(ops.gates(), wrapped.gates() + (kind == Adder_kind::brent ? 12 : 3)) << "width=" << width;
      EXPECT_LE(ops.depth(sum), wrapped.depth(low) + 2) << "width=" << width;
      if (kind == Adder_kind::brent) {
        // The carry into the top bit is the root of the tree: two gates per level, one below them and two for the sign.
        EXPECT_LE(ops.depth(sum[width]), 2 * std::bit_width(static_cast<unsigned>(width) - 2) + 3) << "width=" << width;
      }
    }
  }
}

TEST(abc_arith, both_differences_and_their_comparison_share_their_carries) {
  for (const auto kind : kKinds) {
    for (const int width : {1, 5, 16, 32, 37}) {
      Network inputs;
      const auto a = inputs.signals(width), b = inputs.signals(width);
      const auto difference = [&](Network& ops, const Network::Bits& x, const Network::Bits& y) {
        return build_sum(kind, 4, ops, std::vector<Sum_operand<uint32_t>>{{x, false, false}, {y, false, true}}, width);
      };
      auto one = inputs, other = inputs, all = inputs;
      difference(one, a, b);
      difference(other, b, a);
      const auto forward = difference(all, a, b), backward = difference(all, b, a);
      const auto both = all.gates();
      const auto less = build_lt(kind, 4, all, a, b, true), greater = build_lt(kind, 4, all, b, a, true);
      const auto unsigned_gates = all.gates();
      const auto signed_less = build_lt(kind, 4, all, a, b, false), signed_greater = build_lt(kind, 4, all, b, a, false);
      const auto mask = (uint64_t{1} << width) - 1;
      for (int at = 0; at < 64; ++at) {
        const auto x = all.value(a, at), y = all.value(b, at);
        ASSERT_EQ(all.value(forward, at), (x - y) & mask);
        ASSERT_EQ(all.value(backward, at), (y - x) & mask);
        ASSERT_EQ(all.pattern(less) >> at & 1U, x < y ? 1U : 0U);
        ASSERT_EQ(all.pattern(greater) >> at & 1U, x > y ? 1U : 0U);
        ASSERT_EQ(all.pattern(signed_less) >> at & 1U, all.signed_value(a, at) < all.signed_value(b, at) ? 1U : 0U);
        ASSERT_EQ(all.pattern(signed_greater) >> at & 1U, all.signed_value(a, at) > all.signed_value(b, at) ? 1U : 0U);
      }
      // The second difference finds the propagate and generate signals of the first one.
      // The comparisons are carries of the differences. The signed ones have another top bit.
      EXPECT_LE(both, one.gates() + other.gates() - 2 * width + 1) << "width=" << width;
      EXPECT_LE(unsigned_gates, both + 7) << "width=" << width;
      EXPECT_LE(all.gates(), unsigned_gates + 7) << "width=" << width;
    }
  }
}

TEST(abc_arith, sn_multiplier_signed_rectangular_and_output_widths) {
  ByteOps ops;
  const auto value = [](uint64_t bits, int width, bool sign) -> int64_t {
    return sign && (bits & (uint64_t{1} << (width - 1))) ? static_cast<int64_t>(bits) - (int64_t{1} << width) : static_cast<int64_t>(bits);
  };
  for (int aw = 1; aw <= 5; ++aw) {
    for (int bw = 1; bw <= 5; ++bw) {
      for (bool as : {false, true}) {
        for (bool bs : {false, true}) {
          for (uint64_t a = 0; a < (uint64_t{1} << aw); ++a) {
            for (uint64_t b = 0; b < (uint64_t{1} << bw); ++b) {
              for (int out_w : {1, std::max(aw, bw), aw + bw, aw + bw + 3}) {
                const auto expected = static_cast<uint64_t>(value(a, aw, as) * value(b, bw, bs));
                EXPECT_EQ(from_bits(build_mul(Mult_kind::tdm, Adder_kind::brent, 0, ops, to_bits(a, aw), to_bits(b, bw), out_w, as, bs)),
                          expected & ((uint64_t{1} << out_w) - 1));
                EXPECT_EQ(from_bits(build_mul(Mult_kind::dadda, Adder_kind::brent, 0, ops, to_bits(a, aw), to_bits(b, bw), out_w, as, bs)),
                          expected & ((uint64_t{1} << out_w) - 1));
                // The CSA branch of blast_region extends each operand to the result width first.
                const auto lhs = to_bits(static_cast<uint64_t>(value(a, aw, as)), out_w);
                const auto rhs = to_bits(static_cast<uint64_t>(value(b, bw, bs)), out_w);
                EXPECT_EQ(from_bits(build_mul(Mult_kind::csa, Adder_kind::brent, 0, ops, lhs, rhs, out_w)), expected & ((uint64_t{1} << out_w) - 1));
              }
            }
          }
        }
      }
    }
  }
  EXPECT_TRUE(build_mul(Mult_kind::tdm, Adder_kind::brent, 0, ops, to_bits(1, 1), to_bits(1, 1), 0).empty());
  EXPECT_EQ(from_bits(build_mul(Mult_kind::tdm, Adder_kind::brent, 0, ops, std::vector<B>{}, to_bits(1, 1), 8)), 0u);
}

TEST(abc_arith, matrix_rows_add_up_modulo_any_width) {
  ByteOps ops;
  for (const auto kind : {Mult_kind::tdm, Mult_kind::dadda}) {
    for (int aw = 1; aw <= 3; ++aw) {
      for (int bw = 1; bw <= 4; ++bw) {
        for (int signs = 0; signs < 4; ++signs) {
          const bool as = signs & 1, bs = signs & 2;
          // Narrower than the product, the product itself, and a sum that is wider than it.
          for (int width = 1; width <= aw + bw + 4; ++width) {
            const uint64_t mask = (uint64_t{1} << width) - 1;
            for (int a = 0; a < 1 << aw; ++a) {
              for (int b = 0; b < 1 << bw; ++b) {
                const int64_t x = as && (a >> (aw - 1)) ? a - (1 << aw) : a, y = bs && (b >> (bw - 1)) ? b - (1 << bw) : b;
                const auto rows = matrix_rows(kind, ops, to_bits(a, aw), to_bits(b, bw), as, bs, false, width);
                EXPECT_EQ((from_bits(rows[0]) + from_bits(rows[1])) & mask, static_cast<uint64_t>(x * y) & mask) << x << " * " << y << " modulo 2^" << width;
                if (aw == bw && a == b && as == bs) {
                  const auto square = matrix_rows(kind, ops, to_bits(a, aw), to_bits(a, aw), as, as, true, width);
                  EXPECT_EQ((from_bits(square[0]) + from_bits(square[1])) & mask, static_cast<uint64_t>(x * x) & mask) << x << " squared modulo 2^" << width;
                }
              }
            }
          }
        }
      }
    }
  }
}

TEST(abc_arith, sn_multiplier_random_wide_and_square) {
  ByteOps ops;
  uint64_t rng = 0xba091123ULL;
  for (int width : {7, 12, 24, 26, 28, 31, 32, 48, 63, 64}) {
    for (bool sign : {false, true}) {
      for (int trial = 0; trial < 40; ++trial) {
        rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
        auto a = rng;
        rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
        auto b = trial % 2 ? rng : a;
        if (width < 64) {
          const auto mask = (uint64_t{1} << width) - 1;
          a &= mask;
          b &= mask;
          if (sign) {
            if (a & (uint64_t{1} << (width - 1))) {
              a |= ~mask;
            }
            if (b & (uint64_t{1} << (width - 1))) {
              b |= ~mask;
            }
          }
        }
        EXPECT_EQ(from_bits(build_mul(Mult_kind::tdm, Adder_kind::brent, 0, ops, to_bits(a, width), to_bits(b, width), 64, sign, sign)), a * b);
        EXPECT_EQ(from_bits(build_mul(Mult_kind::dadda, Adder_kind::brent, 0, ops, to_bits(a, width), to_bits(b, width), 64, sign, sign, a == b)), a * b);
        EXPECT_EQ(from_bits(build_mul(Mult_kind::csa, Adder_kind::brent, 0, ops, to_bits(a, 64), to_bits(b, 64), 64)), a * b);
      }
    }
  }
}

TEST(abc_arith, remainder_exhaustive_independent_operand_signs) {
  ByteOps ops;
  for (const auto kind : kKinds) {
    for (int width = 1; width <= 5; ++width) {
      const int64_t modulus = int64_t{1} << width;
      const auto value = [&](int64_t bits, bool sign) { return sign && bits >= modulus / 2 ? bits - modulus : bits; };
      for (const bool a_signed : {false, true}) {
        for (const bool b_signed : {false, true}) {
          for (int64_t a = 0; a < modulus; ++a) {
            for (int64_t b = 0; b < modulus; ++b) {
              const auto av = value(a, a_signed), bv = value(b, b_signed);
              const auto expected = static_cast<uint64_t>(bv == 0 ? av : av % bv) & (modulus - 1);
              const auto actual = build_rem(kind, 2, ops, to_bits(a, width), to_bits(b, width), a_signed, b_signed);
              ASSERT_EQ(from_bits(actual), expected) << "w=" << width << " a=" << av << " b=" << bv;
            }
          }
        }
      }
    }
  }
}
