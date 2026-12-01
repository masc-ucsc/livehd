# LiveHD PnR Path Forward (`pnrpath.md`)

## 0. Goal, Ranking Contract & Staged Roadmap

The objective is a fast, self-contained LiveHD Place-and-Route flow (`lhd synth --set synth.route=true`) that routes harder 4/5-layer technologies like **Sky130HD** with the same zero-open reliability, extracted frequency, and 10–50× runtime advantage already achieved on **ASAP7**—eliminating the slow (1,500+ s) and partially unsuccessful maze/rip-up recovery tail.

All design choices are evaluated in strict priority order ([3p-pnrflow.html](file:///lscratch/renau/livehd/todo/livehd/3p-pnrflow.html#L27-L29)):
1. **Unrouted nets** (`0` opens target across Sky130HD & ASAP7 benchmarks)
2. **Independent DRC markers** (`drt::check_drc` + native `lhd route verify`)
3. **Extracted frequency** (OpenSTA + RCX, propagated clocks, setup & hold)
4. **CPU / wall time** (target: Pass-0 speed without multi-minute recovery churn)

### Staged Execution & Git Plan

```
  [Current Uncommitted WIP]
              │
              ▼
  ┌─────────────────────────────────────────────────────────────────────┐
  │ STAGE 0: Fix 7 Concrete Bugs/Mismatches in Current Flow (Section 1) │
  │   • Fix met5 wide-pad DRC bug & sync GR/DR layer stacks             │
  │   • Span-based layer promotion (stop 1.1 mm runs on met1)           │
  │   • Extend Sky130 reservation from met1 pad to met2 exit            │
  │   • Tighten gcell_cell_margin (1 -> 0) so hints stay valid          │
  │   • Hard-pin cell padding, pre-GR cap/slew/fanout, 4-edge IO spread │
  │   ──► Run full Sky130 + ASAP7 benchmark suite ──► GIT COMMIT        │
  └─────────────────────────────────────────────────────────────────────┘
              │
              ▼
  ┌─────────────────────────────────────────────────────────────────────┐
  │ STAGE 1 (PRIMARY): Option 3 Architecture (Section 2)                │
  │   1. Single-Grid 2.5D GR Gate + Fast D&C / Closed-Form Inflation    │
  │   2. Route & Freeze Clocks + Top 10–20% Critical Slice              │
  │   3. Incremental 2.5D GR on Remaining 80–90% + Tiered Cell-Spill    │
  │   4. Elastic Route-Legalize (Stretch/L-Jog Metric, final_passes=0)  │
  │   5. Surgical Regional + In-Memory Netlist ECO (Pin Swap/Gate Split)│
  │   ──► Measure vs Stage 0 & OpenROAD                                 │
  └─────────────────────────────────────────────────────────────────────┘
              │
              ├───► Wins on Opens / DRC / MHz / CPU ──► KEEP & COMMIT
              │
              ▼ (Only if Option 3 hits a ceiling on hard Sky130 runs)
  ┌─────────────────────────────────────────────────────────────────────┐
  │ STAGE 2 (BACKUP): Option 1 Architecture (Section 3)                 │
  │   • Add 1D Panel / Gcell-Border Track Assignment ("Virtual Pins")   │
  │   • Parallel Checkerboard Per-Gcell Siting + Local Escape Routing   │
  │   ──► Compare Stage 0 vs Option 3 vs Option 1; keep the winner      │
  └─────────────────────────────────────────────────────────────────────┘
```

---

## 1. Stage 0: Concrete Issues Found & Baseline Fixes (Implement First, Benchmark, Commit)

Code inspection across [lhd_kernel_synth.cpp](file:///lscratch/renau/livehd/lhd/lhd_kernel_synth.cpp), [route_tech.cpp](file:///lscratch/renau/livehd/pass/route/route_tech.cpp), [legroute_grid.cpp](file:///lscratch/renau/livehd/pass/place/legroute_grid.cpp), [legroute_plan.cpp](file:///lscratch/renau/livehd/pass/place/legroute_plan.cpp), and [route.cpp](file:///lscratch/renau/livehd/pass/route/route.cpp) alongside [3p-pnrflow.html](file:///lscratch/renau/livehd/todo/livehd/3p-pnrflow.html) and [routeideas.md](file:///lscratch/renau/livehd/routeideas.md) identified seven concrete issues in the current flow.

### Fix 0.1 — Synchronize GR/DR Layer Stack & Fix `met5` Wide-Pad Spacing Bug on Sky130HD
* **Problem:**
  * [route_tech.cpp](file:///lscratch/renau/livehd/pass/route/route_tech.cpp#L308-L316) drops `met5` whenever `route.upper_wide_pads` is `false` (`M4M5_PR`'s `1.18 µm` pad on `met4` exceeds the `0.92 µm` track pitch), and [lhd_kernel_synth.cpp](file:///lscratch/renau/livehd/lhd/lhd_kernel_synth.cpp#L5992-L6042) never passes `--upper-wide-pads`. Detailed routing runs on **4 layers (`met1..met4`)**.
  * Meanwhile, [legroute_grid.cpp](file:///lscratch/renau/livehd/pass/place/legroute_grid.cpp#L382-L395) includes `met5` (`routing_layers[1..6]`) in `cap_h`, budgeting phantom horizontal tracks that `route.cpp` refuses to touch.
  * When `upper_wide_pads` was tested on Minimax ([routeideas.md](file:///lscratch/renau/livehd/routeideas.md#L45)), it produced **55 wide-spacing DRC findings** because `pad_clear_of_wires` ([route.cpp](file:///lscratch/renau/livehd/pass/route/route.cpp#L560-L583)) and `wire_clear_of_pads` ([route.cpp](file:///lscratch/renau/livehd/pass/route/route.cpp#L586-L614)) check `s = ly.spacing` (`0.30 µm`) instead of `wide_spacing(ly, std::min(phi - plo, ahi - alo))` for the `1.18 µm` wide `M4M5_PR` pad, `wire_clear_of_pads` skips `o.net < 0` (missing fixed/PG pads), and `pad_clear_of_wires` skips any neighbor track inside `[plo, phi]` instead of only the via's center track.
* **Action:**
  1. Fix `pad_clear_of_wires` and `wire_clear_of_pads` in [route.cpp](file:///lscratch/renau/livehd/pass/route/route.cpp#L560-L614) to use `wide_spacing(ly, pad_span)`, check `o.net < 0` obstacles, and skip only the via's exact center track.
  2. Add an explicit `Tech_policy::route` for `sky130hd()` in [tech_profile.cpp](file:///lscratch/renau/livehd/inou/lefdef/tech_profile.cpp#L105-L131) (`access = {"li1", "met1", "mcon"}`, `branch_layer = "met2"`, `branch_cut = "via"`, `signal_layers = {"met1", "met2", "met3", "met4", "met5"}`), test `upper_wide_pads` via `--set` once clean on Minimax/Ternip (flipping the default only with explicit user approval), and charge wide-via neighbor-track blockage in GR capacity. (Whenever `upper_wide_pads` is disabled, GR must drop unfit top layers identically to `derive_tech_stack`.)

### Fix 0.2 — Span-Based Layer Promotion Without Starving `met3`
* **Problem:**
  * Because `L.size() <= 4`, [route.cpp](file:///lscratch/renau/livehd/pass/route/route.cpp#L1220-L1228) lowers `L[0]` (`met1`) cost to `1.2` and `L[1]` (`met2`) to `1.0` globally, letting long nets span `1.43 mm` with **`1.1 mm` on resistive `met1`** and inflating wirelength to **1.35× box** vs OpenROAD's **1.13×** ([3p-pnrflow.html](file:///lscratch/renau/livehd/todo/livehd/3p-pnrflow.html#L78-L84)).
  * At the same time, Sky130's `met3` (`0.68 µm` pitch) and `met5` (`3.40 µm` pitch with PG straps) **cannot carry all horizontal wire on dense designs**: on `sha3`, raw `met3 + met5` supply over the whole die is only **781 mm** vs ~790 mm horizontal demand even at `1.13×` box (`met3` already saturates at 71% used). Short 1–2-gcell hops *must* be able to use free `met1` so `met3`/`met5` stay open for long trunks.
* **Action:**
  1. Use **span-based** layer pricing: branches spanning ≥3 gcells (or >30–50 µm) pay `>= 3.0×` on `met1` and higher on `met2` outside 1–2 row heights of their endpoints (promoting long trunks to `met3..met5`), while short 1–2-gcell hops remain able to use free `met1` in gcells that are not hard-pin-crowded.
  2. In [legroute_grid.cpp](file:///lscratch/renau/livehd/pass/place/legroute_grid.cpp#L499-L519), keep `met1`'s residual crossing capacity on Sky130 (remembering GR agreed with OpenROAD on `sha3` only with `met1` counted), deducting `CORE` standard-cell internal `met1` obstructions (`line 518`), pin stubs, and wide `M1_LI`/`M1M2` pad blockage in addition to the power rails already subtracted.

### Fix 0.3 — Extend Sky130 Pin Reservation from `met1` Pad (`esc_pad_only`) to a Reachable `met2` Exit
* **Problem:**
  * On Sky130 (`L[0].bump > 0`), [route.cpp](file:///lscratch/renau/livehd/pass/route/route.cpp#L1280-L1293) sets `esc_pad_only = true`, reserving only a `met1` pad over `li1`. Passing `met2` segments legally cross right over that pad and seal all `M1M2_PR` transitions (Minimax `_4087_/A2` in [routeideas.md](file:///lscratch/renau/livehd/routeideas.md#L36): flood reached 8 `met1` states and 0 `met2` states).
* **Action:**
  1. Turn the Minimax `_4087_/A2` (`0.125 µm` `met1` jog to `M1M2_PR`) pocket into a unit regression test and verify zero false rejections on short jog + `M1M2` enclosure/cut rules.
  2. Extend `reserve_cell` and `pin_guard` on 1-track `li1` input pins (`height <= 1.2 * L[0].pitch`) to reserve/guard **at least one complete `li1 -> met1 -> met2` vertical exit** (direct or ±1-track jog), not just the `met1` landing pad.

### Fix 0.4 — Tighten `gcell_cell_margin` (`1 -> 0`) So Route-First Stops Invalidating 40% of GR Trees
* **Problem:**
  * [3p-pnrflow.html](file:///lscratch/renau/livehd/todo/livehd/3p-pnrflow.html#L165-L168) notes **40% of nets with a pin outside their GR Steiner tree** in the routed DEF. In [lhd_kernel_synth.cpp](file:///lscratch/renau/livehd/lhd/lhd_kernel_synth.cpp#L6040-L6041) and [route.cpp](file:///lscratch/renau/livehd/pass/route/route.cpp#L3568-L3574), `gcell_cell_margin = 1` on a `4×2` gcell lets `settle_joint` place a cell anywhere in a **`3×3` gcell block (`12 rows × 6 flops`)**, pulling pins out of their planned corridors and overloading neighbor gcells.
* **Action:**
  1. Test `gcell_cell_margin = 0` via `--set` (proposing it as default once validated) so cells settle inside the exact `4×2` gcell `legroute` budgeted for them, widening to `1` *only* when the home gcell has zero legal sites.
  2. Activate a small `joint_access` penalty in `settle_joint` specifically when a candidate site leaves a 1-track `li1` input pin with `< 2` usable `met2` exits.

### Fix 0.5 — Per-Cell Hard-Pin Footprint Padding + Pre-GR Electrical/Fanout Repair
* **Problem:**
  * Complex Sky130 gates (`a222oi_1`, `o221ai_1`, `o211ai_1`, `nand4_1`) pack 0.86–1.0 connected pins per site and are **4×–80× over-represented** in failures ([3p-pnrflow.html](file:///lscratch/renau/livehd/todo/livehd/3p-pnrflow.html#L180-L185)); 157 of `sha3`'s 199 opens have ≥4 pins; >1,100 drivers exceed Liberty slew/cap tables (`x1` driving 16 loads / `1.5 mm`) because the 1.5% sizing budget (`0.05 * 0.3`) blocks upsizing, **and `pass.place.repair_electrical` (`growth.electrical = 0.3` in [lhd_kernel_synth.cpp](file:///lscratch/renau/livehd/lhd/lhd_kernel_synth.cpp#L5418-L5422)) is gated on `*wns >= 0`**, so it never runs on `liteeth` or `NVDLA_a` and only invokes `repair_buffers`, not driver sizing.
* **Action:**
  1. Add intrinsic cell-width bloat (1–2 sites) on cells with ≥3 one-track `li1` inputs (and test pin-density padding on 1–2 hard-pin gates inside gcells near `hard_pin_limit`) during GP/legroute density accounting when core utilization permits.
  2. Allow Liberty max-cap / max-slew repair (`resize.pick=cover` + spatially clustered buffer splits on >10–12-sink signal nets) even when `wns < 0`, *before* final `legroute` so GR sees short subtrees instead of 17-pin webs.

### Fix 0.6 — Legal 4-Edge Track-Capacity IO Bus Partitioning + PCRS Root-Buffer Proximity
* **Problem:**
  * Sky130 Ternip failed pre-route legalization because 1,169 signal IOs were placed on only 2 edges (777 left, 392 right; [routeideas.md](file:///lscratch/renau/livehd/routeideas.md#L38)); Sky130 `liteeth`'s two clock roots sit `2.8 mm` and `4.3 mm` from their ports ([3p-pnrflow.html](file:///lscratch/renau/livehd/todo/livehd/3p-pnrflow.html#L209-L212)).
* **Action:**
  1. Spread wide IO buses across all 4 die edges bounded by legal `io_pin_layers` track capacity after PG/macro keepouts, preserving contiguous bit order.
  2. Constrain PCRS root buffers to legal sites near their clock port before long trunk branches.

### Fix 0.7 — Fail-Fast Guard on Hopeless Recovery & Post-Atomic Queue Churn (Stage 0 Baseline Speedup)
* **Problem:**
  * On Sky130 `sha3`, 130 of 210 leftover nets cross a median of **35 routed nets**; `no-path`/`budget` nets with `crossing_victims > recover_victims` (`8`) are not marked hopeless across passes, and once `recover_atomic` finishes ([route.cpp](file:///lscratch/renau/livehd/pass/route/route.cpp#L7306-L7310)), `atomic_pass` flips to `false` and the remaining `final_passes` fall back into the old non-atomic rip-up queue—losing hundreds of nets before `keep_best` discards the pass and restores its `Router` copy.
* **Action:**
  1. *(Note in `0.0` before Stage 0 sweeps: restore `route.post_size` to `false`—the last user-approved default before today's unmeasured flip—repair the corrupted disk-full line in `runs/summary.jsonl`, and re-run the 10-run `0.0` control.)*
  2. On `no-path`/`budget` failures where `crossing_victims(ni).size() > opt.recover_victims`, mark the net hopeless across passes; test `hopeless_repeats` (`6–8`); skip the post-`atomic` non-atomic queue when `> 20` nets remain unrouted; cap total recovery **search expansions** at `<= 2×` Pass-0 expansions (a strictly deterministic count, not wall/CPU seconds).

---

## 2. Stage 1 (Primary Architecture): Option 3 — Gate-First, Critical-Anchored, Elastic Route-Legalize + Surgical Gcell/Netlist ECO

Option 3 preserves LiveHD's core strength—**cells are NOT pre-legalized before routing, allowing real routed wires to drive pin alignment and optimal cell sites inside each gcell**—while removing both greediness in cell siting and the 1,500s maze recovery tail.

### End-to-End Option 3 Flow

```
  [GP + Pre-GR Electrical/Fanout Repair + PCRS Clock Tree]
                             │
                             ▼
  (Step 1) Single-Grid 2.5D GR Feasibility Gate + Fast D&C Inflation
           • Must prove a capacity- & density-feasible plan BEFORE any routing starts
           • Analytical / bracketed inflation (2–3 steps, not 18 incremental steps)
                             │
                             ▼
  (Step 2) Wave 1: Route & Legalize Clocks + Top 10–20% Critical Nets -> FREEZE
           • Empty-chip alignment on fast layers (met3..met5 for >1-gcell spans)
           • Fix critical cell sites & routed metal; remove from GR search space
                             │
                             ▼
  (Step 3) Incremental 2.5D GR on Remaining 80–90% Nets + Tiered Spill
           • Exact critical metal & sites deducted from gcell capacities
           • Tier A: Direct ms-level Gcell Cell-Spill of non-critical cells
           • Tier B (if pushed too far): Short DREAMPlace GP (critical 10–20% FIXED)
           • Tier C (rare): Whole-region analytical jump if critical wave blocks a cut
                             │
                             ▼
  (Step 4) Wave 2: Elastic Route-Legalize on Remaining 80–90% (final_passes = 0)
           • Bound to 2.5D GR corridors & layer hints; gcell_cell_margin = 0
           • Non-greedy re-siting (1D wire stretch + L-jog + local stub reroute)
           • ZERO recover_atomic / multi-net maze rip-up chains (~15–35 s total)
                             │
                             ▼ (If >0 opens remain where GR passed)
  (Step 5) Surgical In-Memory Regional + Netlist ECO (1–2 Fast Passes, <5% Die)
           • Patch rip + neighbor cell-spill + local 2.5D GR edge cut/re-guide
           • In-memory Liberty-equivalent input pin swaps (placed.graph + floorplan)
           • In-memory 5–6-pin AOI/OAI gate split or local fanout buffer insertion
```

---

### 2.1 Single-Grid 2.5D Per-Layer Global Router (`legroute`) & Scalable Gcell Size

Instead of a 2D router (`cap_h`, `cap_v`) or maintaining two separate grids, upgrade `legroute` on **one shared gcell grid** whose size can scale up once local escape rules are active:

1. **Per-Layer Directional Capacities (2.5D):**
   * Replace summed `cap_h`/`cap_v` in [legroute_plan.cpp](file:///lscratch/renau/livehd/pass/place/legroute_plan.cpp#L60-L82) with per-layer edge capacities across all routed layers via fast DP layer assignment per Steiner tree.
   * **Technology-aware `L[0]` crossing capacity:** On 6+ signal-layer stacks (`ASAP7`, 5 layers above `M2`), `L[0]` (`M2`) gets `0` inter-gcell crossing capacity. On 4/5-layer stacks (`Sky130`, where raw `met3 + met5` supply on `sha3` is 781 mm vs ~790 mm horizontal demand), `L[0]` (`met1`) **keeps its discounted residual crossing capacity** after subtracting rails, `CORE` cell `met1` metal, local intra-gcell nets, pin-escape stubs, and wide via pads (and throttled in hard-pin-dense gcells). In the DP, long horizontal trunks take `met3`/`met5` first, while short 1–2-gcell hops spill onto residual `met1` where `met3` is full.
   * Account for via blockage (`~1.5` track-pitches per layer transition) and wide-pad neighbor-track blockage on `met4`/`met5`.
2. **Scaling the Single Grid Larger (`4×2` → `6×3` or `6×4`) for Faster GR & Better Alignment:**
   * Larger gcells shrink the GR graph quadratically ($N_{\text{gcells}} \propto 1/(W \cdot H)$) and give cells a wider horizontal/vertical box to align straight onto tracks.
   * **Sub-gcell clump guard:** To prevent larger gcells from hiding corner clumping (the reason `4×4` previously hurt congested Sky130 `sha3`), add a lightweight $2\times 2$ quadrant check *inside* each gcell during density/hard-pin evaluation (`max_quadrant_use` alongside `mean_gcell_use`), plus a fast intra-gcell wish spreader when cells bunch in one corner of a half-empty gcell.
3. **Richer `gcell::Hints` Handoff:**
   * Extend [gcell_hints.hpp](file:///lscratch/renau/livehd/pass/place/gcell_hints.hpp) so each `Hints::Net` carries not only its `gcells` and `Steiner_topology`, but also the **assigned layer band per tree edge** (e.g., local `met1/met2` vs trunk `met3/met4/met5`).

---

### 2.2 Step 1 — Pre-Route 2.5D GR Feasibility Gate & Divide-and-Conquer Inflation

**Rule:** Never begin detailed routing—**not even the Top 10–20% critical slice**—until the 2.5D Global Router confirms a feasible path and pin/cell density solution exists. If overall or regional density is impossible, locking critical wires early would trap the design.

Replace today's slow, 18-round fixed-step inflation creep (`tile_budget_parts = 18` in [lhd_kernel_synth.cpp](file:///lscratch/renau/livehd/lhd/lhd_kernel_synth.cpp#L735)) with **direct demand-ratio sizing + divide-and-conquer adjustment (2–4 rounds max)**:

1. **Direct Closed-Form / Analytical Inflation Estimate:**
   * After one 2.5D GR pass, every gcell $g$ has an exact worst-ratio $r_g = \max(\text{edge\_demand}_g / \text{edge\_cap}_g,\; \text{hard\_pins}_g / L_{\text{hard}},\; \text{pins}_g / L_{\text{pin}},\; \text{density}_g / L_{\text{dens}})$.
   * Compute required cell area expansion directly: $\text{inflate}_g = \text{clamp}(r_g^{\alpha}, 1.0, R_{\max})$ (protecting the 10% most critical cells unless $r_g$ is driven by critical cells themselves).
2. **Divide-and-Conquer Scaling Instead of 18 Baby Steps:**
   * Jump directly to `scale = 1.0` of the analytical map in DREAMPlace GP resume.
   * If `scale = 1.0` overshoots (oscillates or degrades timing), bisect (`0.5` / `0.75`); if it under-clears, bracket upward (`1.5`)—converging in **2–3 GP resumes** instead of 18.
3. **Immediate Cut-Saturation Detection (No Stalling on Uniform Overflow):**
   * Sum total free placeable whitespace vs total required inflation $\sum_g \max(0, \text{demand}_g - \text{cap}_g)$, and check min-cut track supply vs crossing nets across macro channels and die bisections.
   * When overflow is global/cut-bound (as on Sky130 `sha3` where 3 rounds make zero progress at 2,005 overflow tracks), immediately stop GP inflation and trigger **wirelength-oriented resynthesis** (spending positive setup slack to shrink high-degree cones) or a **single analytical `Placement_area_restart`** sized directly from the excess demand ratio.

---

### 2.3 Step 2 — Wave 1: Route & Legalize Clocks + a Measured Critical Slice, Then Freeze

Once Step 1's GR Gate passes:

1. **Sweep the Critical Cohort (`route.crit_slice_frac` at `0`, `0.05`, `0.15`):**
   * Include all PCRS clock nets (flops and clock buffers snapped/fixed as in `clock_stage`) plus a parameterized worst-slack signal slice, measured at **`0` (clocks only), `5%`, and `15%`** (since `hard_first` and `clock_stage` alone previously hurt Sky130 and pre-route slack estimates can differ from routed RC).
2. **Route & Site Bound to 2.1 / 2.2 Corridors and Span Rule:**
   * Combinational cells touched by the critical slice take optimal aligned legal sites inside their gcell (`gcell_cell_margin = 0`).
   * **Sky130 Safeguards During Wave 1:**
     * Follow the **exact same span rule as `0.2` and `2.1`**: branches of **≥3 gcells** promote onto `met3..met5`, while short **1–2-gcell hops** may use free `met1`/`met2` where pins are not crowded so scarce `met3` tracks on `sha3` are not exhausted early.
     * `room_wait` (site budget reserved for unplaced cells in the gcell) and `pin_guard` / `hard_pin` checks remain active so critical cells do not consume 100% of a dense gcell's `li1 -> met2` escapes.
3. **Freeze & Subtract from Search Space:**
   * Mark sited critical cells `FIXED` and their routed wires fixed obstacles (`adopted = false`).
   * Remove all routed Wave-1 nets from `legroute`'s net list.

---

### 2.4 Step 3 — Incremental 2.5D GR on Remaining 80–90% + Tiered Spill Escalation

Run one fast 2.5D GR pass on the remaining 80–90% non-critical nets with the **exact** Wave-1 cell sites and per-layer metal segments subtracted from gcell capacities. Because these cells/nets have timing slack, any residual crowding created by the frozen critical wave is cleared via a **3-tier escalation**:

* **Tier A — Fast Direct Gcell Cell-Spill (Milliseconds, Default First Action):**
  * For any gcell over its `hard_pin`, `cell_density`, or per-layer track limit, solve a fast local min-cost flow / greedy spill moving excess *floating non-critical* cells (prioritizing hard-pin masters like `a222oi_1` with ample slack) into under-full 1-ring neighbor gcells, then incrementally re-route only the moved cells' GR trees.
* **Tier B — Short DREAMPlace GP Resume with Critical Slice FIXED (Seconds, Triggered on Large Push):**
  * If Tier A requires pushing cells farther than `max_spill_dist` (e.g., `> 1.5–2` gcells, or a cluster of several full gcells), invoke a short DREAMPlace GP resume **keeping the Wave-1 critical cells and wires FIXED**, using a direct analytical inflation jump on the congested region.
* **Tier C — Whole-Region Re-open (Rare Safety Valve):**
  * Only if Tier B needs inflation beyond `max_inflate` because the frozen Wave-1 critical path itself chokes a narrow channel, unfreeze the local Wave-1 critical nets in that channel and re-inflate the whole region in one jump.

---

### 2.5 Step 4 — Wave 2: Non-Greedy Elastic Route-Legalize

Route the remaining nets in a **single fast constructive pass** (at most 1 cheap zero-rip retry rung for exact-run cut spacing), bound strictly to Step 3's 2.5D GR corridors and layer bands (`gcell_cell_margin = 0`). While `2.5` and `2.6` are brought up, keep bounded transactional recovery (under `0.7`'s deterministic `2×` expansion cap) as a backstop behind them so the already-complete designs (where route-first alone leaves 47 nets on ASAP7 `sha3` and 127 on ASAP7 `liteeth` today) never lose a net; **removing transactional recovery with 0 opens on the complete designs is Stage 1's exit gate.**

To avoid greedy first-net lock-in, **already-settled non-critical cells remain movable/elastic inside their gcell** when later nets connect to them:

1. **Allowed Cell Adjustments (`reposition_settled_cell`):**
   * **1D Wire Stretch/Shrink:** Slide cell $C$ along its row (or ±1 row) by extending or trimming the terminal `Seg{lo, hi}` interval of its already-routed pin wires in $O(1)$ when the track delta is clear.
   * **Short L-Jog Extension:** Add a 1-bend (`met1`/`met2` or `met2`/`met3`) stub from the existing wire end to $C$'s shifted pin landing.
   * **Local Stub Rip-and-Reconnect:** Rip and re-route *only* $C$'s own non-critical connections within its gcell corridor at the new site (bounded to $C$'s incident nets—never cascading to foreign nets).
2. **Decision Metric (When to Move vs Keep Current Site):**
   Define the local physical resource cost of siting $C$ at candidate $(x, y)$ across its routed nets $R(C)$ plus the incoming net $n_{\text{new}}$:
   $$J(x, y) = \sum_{e \in R(C) \cup \{n_{\text{new}}\}} \Big( w_{\text{layer}}(e)\cdot \text{len}(e) + c_{\text{via}} \cdot \text{vias}(e) \Big) + \lambda_{\text{esc}} \cdot \text{missing\_met2\_exits}(C, \mathcal{N}_{\text{row}}(C))$$
   * **Case 1 — Proactive Alignment (`n_new` already has a legal route at $C$'s current pose $(x_0, y_0)$):**
     Accept $(x, y) \neq (x_0, y_0)$ **if and only if** $J(x, y) < J(x_0, y_0) - \epsilon$ and no net's slack crosses the critical threshold.
     *(Consequence: a pure 1D stretch that aligns $n_{\text{new}}$ straight eliminates a bend/via so $\Delta J < 0$ → **accepted**. Moving $C$ when 2 pins are already orthogonal adds L-jogs/vias on existing pins so $\Delta J > 0$ → **automatically rejected** without wasting metal!)*
   * **Case 2 — Failure Unblocking (`n_new` fails at $(x_0, y_0)$ with `source-blocked` / `pocket-blocked` / `no-path`):**
     Accept $(x, y)$ (allowing L-jogs or local stub reroute of $R(C)$) **if and only if** all nets in $R(C) \cup \{n_{\text{new}}\}$ connect ($\Delta\text{routed} = +1$) and every unrouted hard pin on $C$ and its row neighbors retains $\ge 1$ usable `met2` exit.

---

### 2.6 Step 5 — Surgical In-Memory Regional + Netlist ECO (Replacing Recovery 1 & 2)

When Step 1's GR Gate passed, Step 4 routes >98–99.9% of nets in **15–35 seconds**. Instead of running 1,500s of `recover_atomic` / maze rip-up on the remaining failures, run **1–2 fast in-memory Gcell ECO passes** over the failing gcells recorded in `gcell_fail.tsv` (typically <2–4% of gcells), combining **(2) Regional Patch Re-route** and **(3) In-Memory Netlist Micro-Edits**:

1. **In-Memory Liberty-Equivalent Input Pin Swaps (Tried First — Zero Displacement, Zero Extra Metal):**
   * Precompute per-master equivalent input groups from Liberty boolean functions (e.g., symmetric pairs/groups on `a222oi_1`, `o221ai_1`, `o211ai_1`, `nand4_1`, `nor4_1`, `xor2_1`).
   * When a net fails on an input pin $p_a$ while an equivalent input pin $p_b$ on the same instance (routed to net $n_b$) can swap so *both* nets connect cleanly inside their corridors, swap the connections in **both** `placed.floorplan`, `placed.graph` (LGraph pin edges), and `placed.parasitics` in memory.
2. **Surgical Regional Patch Rip + Cell-Spill + Local GR Re-Guide:**
   * Form a small patch around each remaining failed gcell $g$ ($g$ plus its 1-ring of 8 neighbor gcells).
   * Release *only* non-critical nets touching the patch (Wave-1 critical nets and rest-of-chip metal stay untouched).
   * Inflate the failed cell's site footprint (+1–2 sites), spill 1–2 non-critical / hard-pin cells out of $g$ into the least-loaded neighbor in the patch, apply a local capacity cut to any gcell edge where Step 4 hit `no-path`/`budget`, incrementally reroute affected GR trees around $g$, and re-run Step 4's fast constructive router **on the patch nets alone**.
3. **In-Memory Complex-Gate Decomposition & High-Fanout Split (For Persistently Starved Gcells):**
   * Because `lhd synth` holds the mapped `hhds::Graph` in memory alongside `placed.floorplan`:
     * **Complex gate split:** If a gcell still fails on a 5–6-pin AOI/OAI cell (`a222oi_1`, `o221ai_1`) due to `li1` hard-pin starvation, decompose that single cell in `placed.graph` into two 2–3-input library gates (e.g. `nand2`/`nor2` + `aoi21`), place the extracted gate in an adjacent under-full gcell, and route the 1 new internal wire + split inputs cleanly.
     * **High-fanout local buffer split:** If a ≥10-pin net fails on corridor congestion or long span, insert one buffer (`sky130_fd_sc_hd__buf_2` / `BUFx2_ASAP7`) near the sink cluster centroid, legalize it in the patch, and route the two shorter sub-nets.
   * **Local equivalence check:** Verify every netlist edit (pin swap, gate decomposition, buffer split) by local combinational-cone LEC before committing it to `placed.graph`.
   * Verify patch legality & DRC incrementally against surrounding fixed metal (using the whole-DEF subset verify check in [lhd_kernel_synth.cpp](file:///lscratch/renau/livehd/lhd/lhd_kernel_synth.cpp#L6200-L6205)).
   * **Stage 1 exit gate:** Once `2.5` + `2.6` close every complete design to `0` opens and beat Stage 0 across the 10-run scorecard with transactional recovery turned off, drop transactional recovery from `lhd synth` (retaining it only in standalone `lhd route`).

---

## 3. Stage 2 (Backup Only): Option 1 — Boundary/Panel Track Assignment + Parallel Gcell Routing

> [!NOTE]
> **Keep in reserve.** Build Stage 2 **only** if Stage 1 (Option 3) fails to reach 0 opens, clean DRC, competitive MHz, and fast runtime on the hardest Sky130 designs (`sha3`, `liteeth`, `Minimax`).

If Option 3's sequential net-by-net corridor search still suffers from cross-gcell track fragmentation or A\* runtime on large multi-macro chips, upgrade Step 4 by inserting **1D Panel Track Assignment** between the 2.5D Global Router and Gcell Siting:

1. **1D Panel Track Assignment Across Gcell Borders ("Virtual Boundary Pins"):**
   * Sweep horizontal rows and vertical columns of gcells (`met2..met5`). Assign every gcell-crossing Steiner segment to a concrete track interval using a fast 1D interval-packing / minimum-overlap panel solver (microseconds per row/column, `~1.10–1.13×` box wirelength, zero A\* search on long nets).
   * Where a trunk crosses a gcell boundary, record a concrete **virtual boundary terminal `(layer, track, stop)`**.
2. **Parallel Checkerboard Per-Gcell Joint Siting + Local Escape Routing:**
   * Partition gcells into a 4-color checkerboard ($2\times 2$ stride) so same-color gcells share no boundary.
   * Across `lhd.jobs` worker threads, solve each gcell independently: all incoming crossing trunks already have exact `(layer, track)` coordinates on the gcell border, so the ~10–25 floating cells inside the gcell settle to align directly under their assigned `met3`/`met4` trunk tracks and connect via tiny gcell-bounded `li1 -> met1 -> met2` escapes.

---

## 4. Implementation Order & Verification Scorecard

### Step-by-Step Build & Ablation Sequence
1. **Stage 0 Fixes (One measurable step at a time on Current Flow → Commit):**
   * `0.1` Fix `pad_clear_of_wires` / `wire_clear_of_pads` wide-spacing check + sync `sky130hd` `Tech_profile` & `met5` between `legroute_grid` and `route_tech`. Verify 0 wide-spacing findings on Sky130 `Minimax`.
   * `0.2` Add span-based `L[0]`/`L[1]` promotion so multi-gcell wires leave `met1`/`met2` for `met3..met5`; measure `wl_over_bbox` (target `< 1.18×` from `1.35×`) and `met1` wire share.
   * `0.3` Add Minimax `_4087_/A2` regression + `li1 -> met1 -> met2` exit reservation on 1-track hard pins.
   * `0.4` Set `gcell_cell_margin = 0` + `joint_access` on hard pins; verify stale-hint rate drops from `40%` to `< 3%`.
   * `0.5–0.7` Add hard-pin cell padding, pre-GR electrical/fanout repair, 4-edge IO bus spread (verify Sky130 `Ternip` passes), PCRS root proximity, and hopeless-victim recovery guard.
   * **Run full benchmark table below → `git commit` Stage 0 baseline.**
2. **Stage 1 (Option 3 Prototype & Comparison vs Stage 0):**
   * Build `2.1 + 2.2` (Single-grid 2.5D per-layer `legroute` + 2–3 step D&C analytical inflation gate; test scaling gcell from `4×2` to `6×3`).
   * Build `2.3 + 2.4` (Wave-1 Clocks + Top 15% critical route-and-freeze → fast incremental 2.5D GR + Tier A/B/C gcell spill).
   * Build `2.5` (Wave-2 constructive route-legalize with `final_passes = 0` and $\Delta J$ stretch/L-jog re-siting metric).
   * Build `2.6` (In-memory pin-swap + regional patch rip/spill + complex-gate/fanout split ECO).
   * **Compare Stage 1 vs Stage 0 & OpenROAD**; only pull in Section 3 (Option 1) if Stage 1 falls short.

### Benchmark Scorecard (Tracked Across Stage 0, Stage 1, and OpenROAD Referee)

| Platform | Design | Unrouted Nets | `drt` DRC Markers | WL / Box | Long-Net `met1` (>2 gcells) | OpenSTA Setup / MHz | OpenSTA Hold | Pass-0 CPU (s) | ECO / Recov CPU (s) | Total Flow Wall (s) |
| :--- | :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **Sky130HD** | `sha3` | target `0` (was `130–635`) | | `<1.18×` | `<5%` (overall per `met3+5` supply) | `≥ OpenROAD` | `≥ 0 ps` | `<40 s` | `<15 s` | |
| **Sky130HD** | `liteeth` | target `0` (was `40–144`) | | `<1.18×` | `<5%` | `≥ OpenROAD` | `≥ 0 ps` | `<30 s` | `<10 s` | |
| **Sky130HD** | `NVDLA_a` | `0` | | `<1.18×` | `<5%` | `≥ OpenROAD` | `≥ 0 ps` | `<45 s` | `<10 s` | |
| **Sky130HD** | `Ternip` | `0` (was IO fail) | `≤ 2` | | | `~130 MHz` | `≥ 0 ps` | `<20 s` | `<5 s` | |
| **Sky130HD** | `Minimax` | `0` (was `1–213`) | `0` | | | `~122 MHz` | `≥ 0 ps` | `<25 s` | `<10 s` | |
| **ASAP7** | `sha3` | `0` | | | | `≥ 1,850 MHz` | `≥ 0 ps` | `≤ 50 s` | `0 s` | |
| **ASAP7** | `liteeth` | `0` | | | | `≥ 830 MHz` | `≥ 0 ps` | `≤ 55 s` | `0 s` | |
| **ASAP7** | `NVDLA_a` | `0` | | | | `≥ 860 MHz` | `≥ 0 ps` | `≤ 120 s` | `0 s` | |
| **ASAP7** | `Ternip` / `Minimax` | `0` | `< 30` | | | `≥ OpenROAD` | `≥ 0 ps` | `≤ 35 s` | `0 s` | |
