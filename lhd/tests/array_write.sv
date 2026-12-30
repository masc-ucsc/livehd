// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
//
// Writes to arrays at indexes that are known only at run time (lhd_array_write_test.sh). Every output is an array after its writes.

// Fields of an entry in both arms of an if. The index has more values than the array has entries.
module aw_fields (input [59:0] a, input [2:0] i, input [2:0] j, input [11:0] d, input [1:0] c, output [59:0] q);
  typedef struct packed { logic [6:0] value; logic [3:0] kind; logic busy; } entry_t;
  entry_t [4:0] n;
  always_comb begin
    n = a;
    if (c[0]) begin
      n[i] = d;
    end else begin
      n[j].kind = d[3:0];
      if (c[1]) n[j].value = d[10:4];
    end
  end
  assign q = n;
endmodule

// Ports one after the other. Each reads the entry that it writes, which the ports before it may have changed.
module aw_ports (input [35:0] a, input put, input [1:0] at, input [11:0] e, input [1:0] valid, input [1:0][1:0] id, input [1:0][6:0] d, input flush, output [35:0] q);
  typedef struct packed { logic [6:0] value; logic [3:0] kind; logic busy; } entry_t;
  entry_t [2:0] n;
  always_comb begin
    n = a;
    if (put) n[at] = e;
    for (int k = 0; k < 2; k++) begin
      if (valid[k] && n[id[k]].busy) begin
        n[id[k]].value = d[k];
        if (n[id[k]].kind == 4'd3) n[id[k]].kind = n[id[k]].value[3:0];
        n[id[k]].busy = 1'b0;
      end
    end
    if (flush) for (int k = 0; k < 3; k++) n[k].busy = 1'b0;
  end
  assign q = n;
endmodule

// Arrays in arrays, a dimension that counts up from 1, a signed index and a part of the innermost element.
module aw_nested (input [71:0] a, input [34:0] b, input [1:0] i, input [2:0] j, input signed [3:0] s, input k, input [4:0] d, output [71:0] q, output [34:0] p);
  logic [2:0][1:4][5:0] n;
  logic signed [4:0] m[-3:3];
  always_comb begin
    n = a;
    for (int e = 0; e < 7; e++) m[e - 3] = b[e*5 +: 5];
    n[i][j][k*3 +: 3] = d[2:0];
    m[s] = d;
    m[s - 1][0] = 1'b1;
  end
  assign q = n;
  for (genvar e = 0; e < 7; e++) assign p[e*5 +: 5] = m[e - 3];
endmodule

// Part selects of a vector: whole entries, a window across two of them and a part of one. Then an index with far too many bits.
module aw_parts (input [41:0] a, input [3:0] i, input [3:0] j, input [38:0] w, input [6:0] d, input [1:0] c, output logic [41:0] q, output logic [5:0][6:0] p);
  always_comb begin
    q = a;
    q[i*7 +: 7] = d;
    if (c[0]) q[i*7 + 10 -: 7] = ~d;
    if (c[1]) q[j*7 + 2 +: 3] = d[2:0];
    p = q;
    p[w][5:1] = d[4:0];
  end
endmodule

// Arms that write different windows, the whole array or nothing.
module aw_case (input [39:0] a, input [39:0] b, input [2:0] i, input [1:0] s, input [7:0] d, output [39:0] q, output [39:0] p);
  logic [4:0][7:0] n, m;
  always_comb begin
    n = a;
    case (s)
      2'd0   : n[i] = d;
      2'd1   : n[i][3:0] = d[3:0];
      2'd2   : n = b;
      default: ;
    endcase
    m = '0;
    unique case (s)
      2'd0: m[i][7:4] = d[3:0];
      2'd1: m[0] = d;
      2'd2: m[i] = n[i];
      2'd3: m = n;
    endcase
  end
  assign q = n;
  assign p = m;
endmodule

// Words and bytes of a field. The end of each window could lie past the field, so its size depends on the index until that is ruled out.
module aw_line (input [1:0] i, input [15:0] d, input [1:0] be, output [70:0] q, output [70:0] p);
  typedef struct packed { logic [4:0] tag; logic [63:0] data; logic valid; logic dirty; } line_t;
  line_t n, m;
  logic [5:0] at;
  always_comb begin
    at = i << 4;
    n = '0;
    n.data[at +: 16] = d;
    n.valid = 1'b1;
    m = '0;
    for (int k = 0; k < 2; k++) if (be[k]) m.data[(at + k*8) +: 8] = d[k*8 +: 8];
  end
  assign q = n;
  assign p = m;
endmodule

// Registers: single bits that are set and cleared, and entries that keep their value.
module aw_state (input clk, input rst, input we, input clr, input [2:0] i, input [2:0] j, input [5:0] d, output [5:0] o, output logic [6:0] used);
  typedef struct packed { logic [3:0] value; logic [1:0] count; } entry_t;
  entry_t [6:0] q, n;
  logic [6:0] used_n;
  always_comb begin
    n = q;
    used_n = used;
    if (clr) used_n[j] = 1'b0;
    if (we) begin
      used_n[i] = 1'b1;
      n[i].value = d[5:2];
      if (!(&n[i].count)) n[i].count = n[i].count + 2'd1;
    end
  end
  always_ff @(posedge clk) begin
    if (rst) begin
      q <= '0;
      used <= '0;
    end else begin
      q <= n;
      used <= used_n;
    end
  end
  assign o = j < 3'd7 ? q[j] : 6'd0;
endmodule
