#!/bin/bash
# Build the CVA6 ariane_testharness Verilator model, target cv64a6_imafdc_sv39,
# with a per-commit RVFI trace (+rvfi_trace=<file>), from a clean copy of
# CVA6 commit aa4f5a54, for LIFT's RV64 comparison (../rv64_cva6_test.sh, README_RV64.md).
# Everything is written under $CVA6_WORK; the CVA6 checkout is only read.
#
#   CVA6_WORK=<dir> CVA6_CHECKOUT=<cva6 clone with submodules> SPIKE_SRC=<riscv-isa-sim with build/libfesvr.a> \
#     bash build.sh                full rebuild: fresh copy, patch, verilate, compile
#   SKIP_COPY=1 ... bash build.sh  reuse $CVA6_WORK/src, verilate and compile only
#
# Env knobs: VERILATOR (default verilator; 5.048 builds it, Debian's 5.032 stops with an internal
# fault on stock aa4f5a54), JOBS (default 8). About 3.5 min and 3.3 GB at -j8.
# The local changes (this folder): cva6_rvfi_trace.patch (a second tracer's instance and a
# top->final() call), rvfi_commit_tracer.sv (the per-commit trace) and fesvr_dpi_port.cc (CVA6's
# ELF-loading DPI functions, from its Spike fork, on upstream Spike's libfesvr).
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT=${CVA6_WORK:?CVA6_WORK (the build folder) is not set}
CHECKOUT=${CVA6_CHECKOUT:?CVA6_CHECKOUT (a CVA6 clone with its submodules, read-only) is not set}
COMMIT=aa4f5a54
SRC=$ROOT/src
MDIR=$ROOT/work-ver
SPIKE=${SPIKE_SRC:?SPIKE_SRC (riscv-isa-sim sources with build/libfesvr.a) is not set}
VERILATOR=${VERILATOR:-verilator}
JOBS=${JOBS:-8}

export TMPDIR=$ROOT/tmp
mkdir -p "$TMPDIR"

# Submodule working trees used by the Verilator build (all clean, at the
# commits recorded in aa4f5a54; checked with `git submodule status`).
SUBMODULES="
core/cvfpu
core/cache_subsystem/hpdcache
corev_apu/axi_mem_if
corev_apu/register_interface
corev_apu/riscv-dbg
corev_apu/rv_plic
corev_apu/src/axi_riscv_atomics
corev_apu/tb/common_verification
corev_apu/fpga/src/axi2apb
corev_apu/fpga/src/apb_timer
corev_apu/fpga/src/axi_slice
corev_apu/fpga/src/apb_uart
corev_apu/fpga/src/apb
corev_apu/fpga/src/gpio
verif/core-v-verif
"

if [ "${SKIP_COPY:-0}" != 1 ]; then
  echo "[build] fresh copy of $COMMIT -> $SRC"
  rm -rf "$SRC"
  mkdir -p "$SRC"
  # committed tree only (the checkout has uncommitted edits we must not use)
  git -C "$CHECKOUT" archive "$COMMIT" | tar -x -C "$SRC"
  for s in $SUBMODULES; do
    mkdir -p "$SRC/$s"
    rsync -a --exclude=.git "$CHECKOUT/$s/" "$SRC/$s/"
  done
  # local changes: second tracer + its instance, top->final() in the tb main,
  # and an ELF-loader DPI port for upstream Spike's libfesvr
  (cd "$SRC" && patch -p1 < "$HERE/cva6_rvfi_trace.patch")
  cp "$HERE/rvfi_commit_tracer.sv" "$SRC/corev_apu/tb/"
  cp "$HERE/fesvr_dpi_port.cc"     "$SRC/corev_apu/tb/dpi/"
fi

# The Flist files expand these from the environment (override any inherited
# values that point at the read-only checkout).
export CVA6_REPO_DIR=$SRC
export TARGET_CFG=cv64a6_imafdc_sv39
export HPDCACHE_DIR=$SRC/core/cache_subsystem/hpdcache

cd "$SRC"

# Same file list and flags as `make verilate target=cv64a6_imafdc_sv39` in the
# CVA6 Makefile (verilate_command), without SPIKE_TANDEM, with yaml-cpp /
# libriscv / libdisasm dropped from the link and fesvr linked statically.
ARIANE_PKG="
corev_apu/tb/ariane_axi_pkg.sv
corev_apu/tb/axi_intf.sv
corev_apu/register_interface/src/reg_intf.sv
corev_apu/tb/ariane_soc_pkg.sv
corev_apu/riscv-dbg/src/dm_pkg.sv
corev_apu/tb/ariane_axi_soc_pkg.sv
"
SRCS="
core/cva6_rvfi.sv
corev_apu/src/ariane.sv
$(ls corev_apu/bootrom/*.sv)
$(ls corev_apu/clint/*.sv)
$(ls corev_apu/fpga/src/axi2apb/src/*.sv)
$(ls corev_apu/fpga/src/apb_timer/*.sv)
$(ls corev_apu/fpga/src/axi_slice/src/*.sv)
$(ls corev_apu/src/axi_riscv_atomics/src/*.sv)
$(ls corev_apu/axi_mem_if/src/*.sv)
$(ls corev_apu/riscv-dbg/src/*.sv | grep -v -e dm_obi_top.sv -e dm_pkg.sv -e dmi_vjtag_tap.sv -e dmi_vjtag.sv)
corev_apu/rv_plic/rtl/rv_plic_target.sv
corev_apu/rv_plic/rtl/rv_plic_gateway.sv
corev_apu/rv_plic/rtl/plic_regmap.sv
corev_apu/rv_plic/rtl/plic_top.sv
corev_apu/riscv-dbg/debug_rom/debug_rom.sv
corev_apu/register_interface/src/apb_to_reg.sv
vendor/pulp-platform/axi/src/axi_multicut.sv
vendor/pulp-platform/common_cells/src/rstgen_bypass.sv
vendor/pulp-platform/common_cells/src/rstgen.sv
vendor/pulp-platform/common_cells/src/addr_decode.sv
vendor/pulp-platform/common_cells/src/stream_register.sv
vendor/pulp-platform/axi/src/axi_cut.sv
vendor/pulp-platform/axi/src/axi_join.sv
vendor/pulp-platform/axi/src/axi_delayer.sv
vendor/pulp-platform/axi/src/axi_to_axi_lite.sv
vendor/pulp-platform/axi/src/axi_id_prepend.sv
vendor/pulp-platform/axi/src/axi_atop_filter.sv
vendor/pulp-platform/axi/src/axi_err_slv.sv
vendor/pulp-platform/axi/src/axi_mux.sv
vendor/pulp-platform/axi/src/axi_demux.sv
vendor/pulp-platform/axi/src/axi_xbar.sv
vendor/pulp-platform/common_cells/src/cdc_2phase.sv
vendor/pulp-platform/common_cells/src/spill_register_flushable.sv
vendor/pulp-platform/common_cells/src/spill_register.sv
vendor/pulp-platform/common_cells/src/deprecated/fifo_v1.sv
vendor/pulp-platform/common_cells/src/deprecated/fifo_v2.sv
vendor/pulp-platform/common_cells/src/stream_delay.sv
vendor/pulp-platform/common_cells/src/lfsr_16bit.sv
vendor/pulp-platform/tech_cells_generic/src/deprecated/cluster_clk_cells.sv
vendor/pulp-platform/tech_cells_generic/src/deprecated/pulp_clk_cells.sv
vendor/pulp-platform/tech_cells_generic/src/rtl/tc_clk.sv
corev_apu/instr_tracing/ITI/include/iti_pkg.sv
corev_apu/instr_tracing/rv_tracer-main/include/te_pkg.sv
corev_apu/instr_tracing/rv_encapsulator-main/src/include/encap_pkg.sv
corev_apu/tb/ariane_testharness.sv
corev_apu/tb/ariane_peripherals.sv
corev_apu/tb/rvfi_tracer.sv
corev_apu/tb/rvfi_commit_tracer.sv
corev_apu/tb/common/uart.sv
corev_apu/tb/common/SimDTM.sv
corev_apu/tb/common/SimJTAG.sv
corev_apu/instr_tracing/ITI/cva6_iti/iti.sv
corev_apu/instr_tracing/ITI/cva6_iti/block_retirement.sv
corev_apu/instr_tracing/ITI/cva6_iti/single_retirement.sv
corev_apu/instr_tracing/ITI/cva6_iti/itype_detector.sv
vendor/pulp-platform/common_cells/src/counter.sv
vendor/pulp-platform/common_cells/src/sync.sv
vendor/pulp-platform/common_cells/src/sync_wedge.sv
vendor/pulp-platform/common_cells/src/edge_detect.sv
corev_apu/instr_tracing/rv_tracer-main/rtl/lzc.sv
corev_apu/instr_tracing/rv_tracer-main/rtl/te_branch_map.sv
corev_apu/instr_tracing/rv_tracer-main/rtl/te_filter.sv
corev_apu/instr_tracing/rv_tracer-main/rtl/te_packet_emitter.sv
corev_apu/instr_tracing/rv_tracer-main/rtl/te_priority.sv
corev_apu/instr_tracing/rv_tracer-main/rtl/te_reg.sv
corev_apu/instr_tracing/rv_tracer-main/rtl/te_resync_counter.sv
corev_apu/instr_tracing/rv_tracer-main/rtl/rv_tracer.sv
vendor/pulp-platform/common_cells/src/fifo_v3.sv
corev_apu/instr_tracing/DPTI/slicer_DPTI.sv
corev_apu/instr_tracing/rv_encapsulator-main/src/rtl/encapsulator.sv
"
INCDIRS="
vendor/pulp-platform/common_cells/include/
vendor/pulp-platform/axi/include/
corev_apu/register_interface/include/
corev_apu/tb/common/
verif/core-v-verif/lib/uvm_agents/uvma_rvfi/
verif/core-v-verif/lib/uvm_components/uvmc_rvfi_reference_model/
verif/core-v-verif/lib/uvm_components/uvmc_rvfi_scoreboard/
verif/core-v-verif/lib/uvm_agents/uvma_core_cntrl/
verif/tb/core/
core/include/
corev_apu/instr_tracing/ITI/include
"
INC_ARGS=""
for d in $INCDIRS; do INC_ARGS="$INC_ARGS +incdir+$SRC/$d"; done

CFLAGS="-std=c++17 -I$SRC/corev_apu/tb/dpi -O3 -DVL_DEBUG -I$SPIKE -I$SPIKE/build"
LDFLAGS="-L$SPIKE/build -Wl,-Bstatic -lfesvr -Wl,-Bdynamic -lpthread"

echo "[build] $($VERILATOR --version)"
rm -rf "$MDIR"
T0=$(date +%s)
nice -n 10 "$VERILATOR" --no-timing verilator_config.vlt \
  -f core/Flist.cva6 \
  $ARIANE_PKG \
  $SRCS \
  +define+ \
  corev_apu/tb/common/mock_uart.sv \
  +incdir+corev_apu/axi_node \
  --unroll-count 256 \
  -Wall -Werror-PINMISSING -Werror-IMPLICIT -Wno-fatal \
  -Wno-PINCONNECTEMPTY -Wno-ASSIGNDLY -Wno-DECLFILENAME -Wno-UNUSED \
  -Wno-UNOPTFLAT -Wno-BLKANDNBLK -Wno-style \
  -DPRELOAD=1 \
  -LDFLAGS "$LDFLAGS" \
  -CFLAGS "$CFLAGS" \
  --cc --vpi \
  $INC_ARGS --top-module ariane_testharness \
  --threads-dpi none \
  --Mdir "$MDIR" -O3 \
  --exe corev_apu/tb/ariane_tb.cpp corev_apu/tb/dpi/SimDTM.cc corev_apu/tb/dpi/SimJTAG.cc \
        corev_apu/tb/dpi/remote_bitbang.cc corev_apu/tb/dpi/msim_helper.cc \
        corev_apu/tb/dpi/fesvr_dpi_port.cc \
  > "$ROOT/verilate.log" 2>&1 || { tail -40 "$ROOT/verilate.log"; exit 1; }
T1=$(date +%s)
echo "[build] verilate done in $((T1-T0)) s (log: $ROOT/verilate.log)"

# OBJCACHE= : do not use ccache (it would write to ~/.cache)
nice -n 10 make -C "$MDIR" -j"$JOBS" -f Variane_testharness.mk OBJCACHE= > "$ROOT/compile.log" 2>&1 \
  || { tail -40 "$ROOT/compile.log"; exit 1; }
T2=$(date +%s)
echo "[build] C++ compile done in $((T2-T1)) s (log: $ROOT/compile.log)"
echo "[build] binary: $MDIR/Variane_testharness"
