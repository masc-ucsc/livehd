#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
# A stalled collapsed induction attempt must yield to flat BMC without extending
# the original grant. Keep all fixtures local and run no external simulator.
set -euo pipefail
LHD=./bazel-bin/lhd/lhd
if [ ! -x "$LHD" ]; then LHD=./lhd/lhd; fi
W="${TEST_TMPDIR:-$(mktemp -d)}/bmc_reserve"
mkdir -p "$W"
python3 - "$LHD" "$W" <<'PY'
import json,os,pathlib,re,subprocess,sys,time
lhd=sys.argv[1];w=pathlib.Path(sys.argv[2])
(w/'cell.v').write_text('module budget_cell(input A, output Y); assign Y=A; endmodule\n')
src='''module leaf(input clk, input rst, input d, output reg q);
always @(posedge clk) if (rst) q <= 0; else q <= d;
endmodule
module top(input clk, input rst, input d, input a, output y);
wire q;
leaf u(.clk(clk), .rst(rst), .d(d), .q(q));
assign y = q ^ a;
endmodule
'''
(w/'ref.v').write_text(src)
# Also break the child. The top's concrete flat counterexample should stand
# even if the separately checked child fails to discharge.
(w/'bad.v').write_text(src.replace('q ^ a','q ^ ~a').replace('q <= d','q <= ~d'))
with (w/'compile.log').open('w') as log:
 subprocess.run([lhd,'compile',str(w/'cell.v'),'--top','budget_cell','--emit-dir',f'lg:{w}/models','--workdir',str(w/'cell-work')],stdout=log,stderr=subprocess.STDOUT,check=True,timeout=10)
# The collapsed induction racer (id 0) spends its whole induction share (1 of the 2
# work units) up front: the deterministic stand-in for a stalled attempt.
env=dict(os.environ,LHD_LEC_RACER_SPEND_UNITS='1',LHD_LEC_RACER_STALL_ONLY='0')
for tag,impl,verdict in [('equal','ref.v','proven-bounded'),('bug','bad.v','refuted-cex')]:
 cmd=[lhd,'lec','--set','formal.effort=proof','--ref',str(w/'ref.v'),'--impl',str(w/impl),'--top','top','--lib',f'lg:{w}/models','--workdir',str(w/tag),'--result-json',str(w/(tag+'.json'))]
 # Test the solver's reserved budget, not counterexample testbench generation:
 # simfail_run=false still recompiles both inputs to emit the Pyrope replay.
 for setting in ['formal.lec.semdiff=none','lhd.jobs=2','formal.work_budget=2','formal.lec.int_blast=off','formal.simfail=false']:
  cmd+=['--set',setting]
 start=time.monotonic()
 with (w/(tag+'.log')).open('w') as log:
  result=subprocess.run(cmd,stdout=log,stderr=subprocess.STDOUT,env=env,timeout=240)  # a hang guard only
 text=(w/(tag+'.log')).read_text();data=json.loads((w/(tag+'.json')).read_text());lec=data.get('lec',{})
 # The allowance is counted work (owner rule 2026-12-02), not wall time: bound the work the run reports
 # (2 units for the collapsed attempt + flat BMC, a 1-unit floor each, 250,000 counted steps per unit).
 assert 0<lec.get('work_units',0)<=6*250000,(tag,lec,text)
 assert lec.get('verdict')==verdict,(tag,data,text)
 assert result.returncode==(0 if verdict.startswith('proven') else 10),(tag,result.returncode,text)
 assert re.search(r"(TIMEOUT|UNSUPPORTED|UNDISCHARGED|UNCONFIRMED|UNPAIRED|UNCHECKED|VACUOUS|UNEXPLAINED) under collapse", text) and "-> flat retry" in text,(tag,text)
 assert 'reserved budget goes directly to BMC' in text,(tag,text)
 if verdict.startswith('proven'):assert lec.get('bounded'),(tag,lec)
 print(f'{tag}: collapsed induction stalled, flat BMC returned {verdict}')
PY
