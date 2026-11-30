//==============================================================================
//      File:           $URL$
//      Version:        $Revision$
//      Author:         Jose Renau  (http://masc.cse.ucsc.edu/)
//      Copyright:      Copyright 2011 UC Santa Cruz
//==============================================================================

//==============================================================================
//      Section:        License
//==============================================================================
//      Copyright (c) 2011, Regents of the University of California
//      All rights reserved.
//
//      Redistribution and use in source and binary forms, with or without modification,
//      are permitted provided that the following conditions are met:
//
//              - Redistributions of source code must retain the above copyright notice,
//                      this list of conditions and the following disclaimer.
//              - Redistributions in binary form must reproduce the above copyright
//                      notice, this list of conditions and the following disclaimer
//                      in the documentation and/or other materials provided with the
//                      distribution.
//              - Neither the name of the University of California, Santa Cruz nor the
//                      names of its contributors may be used to endorse or promote
//                      products derived from this software without specific prior
//                      written permission.
//
//      THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
//      ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
//      WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
//      DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE FOR
//      ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
//      (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
//      LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON
//      ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
//      (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
//      SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
//==============================================================================

/****************************************************************************
    Description:

****************************************************************************/

import retry_common::*; 

`define IF_IT_STILL_FAILS_SET_THIS_AND_TRY_TO_DEBUG_UNTIL_PROBLEM_SOLVED_AND_UNCOMMENT_AFTERWARDS 1
module stage_latch_retry
  #(parameter Size=1)
    (input   BoolType          clk
     ,input  BoolType          reset

     ,input  logic [Size-1:0]  din
     ,input  BoolType          dinValid
     ,output BoolType          dinRetry

     ,output logic [Size-1:0]  q
     ,input  BoolType          qRetry
     ,output BoolType          qValid

     // Re-clocking signals
     ,input  ReclkIOType   rci  
     ,output ReclkIOType  rco 
     );

  // {{{1 Private variable priv_*i, failure, and shadowq declaration
  // Output private signals
  logic [Size-1:0] shadowq;
  logic c1;
  logic c2;
  logic shadowValid;

	logic rand_enable;
	logic rand_disable;
	logic rand_unset;
	logic [Size-1:0]  q2;
	logic [Size-1:0]  din2;


  assign rco.cmd = rci.cmd; 
  assign rco.clk = rci.clk;

`ifdef ASIC
  assign rand_enable  = 0;
	assign rand_disable = 0;
	assign rand_unset   = 0;

	assign q    = q2;
	assign din2 = din;
`else
  integer random;
	always @(posedge clk) begin
		random = $random();
`ifdef IF_IT_STILL_FAILS_SET_THIS_AND_TRY_TO_DEBUG_UNTIL_PROBLEM_SOLVED_AND_UNCOMMENT_AFTERWARDS
    random = 0;
`endif

		#5

		rand_unset = random[2:0] == 3;

		rand_enable  = random[12:2] == 1;
		rand_disable = random[14:4] == 1;
		if (rand_enable && rand_disable) begin
			rand_enable  = 0;
			rand_disable = 0;
		end
	end

	always @(*) begin
		if (qValid) begin
			q = q2;
		end else begin
			//q = 'bx;
		end
	end

	always @(*) begin
		if (dinValid) begin
			din2 = din;
		end else begin
			//din2 = 'bx;
		end
	end
`endif 


  // psl default clock = rose(clk);

  BoolType          priv_qValid;
  always @(*) begin
    qValid = priv_qValid & (~rand_unset);
  end
  BoolType          priv_dinRetry;
  always_comb begin
    dinRetry = priv_dinRetry;
  end

  // Inputs private signals
  BoolType          priv_qRetry;
  always @(*) begin
    priv_qRetry = qRetry | rand_unset;
  end
  BoolType          priv_dinValid;
  always @(*) begin
    priv_dinValid = dinValid;
  end
  // 1}}}

  // {{{1 cond1 and cond2
  always @(*) begin
    c1 = (priv_qValid & priv_qRetry); // resend (even with failure, we can have a resend) 
    c2 = priv_dinValid | shadowValid; // pending
  end
  // 1}}}

  // {{{1 shadowValid
  logic shadowValid_nclk;

  always_latch begin
    if (~clk) begin
      shadowValid_nclk = (c1 & c2);
    end
  end
  // synopsys async_set_reset "reset"
  always @(reset or clk or shadowValid_nclk) begin
    if (reset) begin
      shadowValid  = 'b0;
    end else if (clk) begin
      shadowValid  = shadowValid_nclk;
    end
  end
  // 1}}}

  // {{{1 shadowq
  always_latch begin
    if (clk == 0 && shadowValid==0) begin
      shadowq <= din2;
    end
  end
  // 1}}}

   // {{{1 q
  logic q_enable;
  always @(*) begin
    if (~clk) begin
       q_enable  = !c1; // | shadowValid; 
    end
  end

  always_latch begin
    if (clk && q_enable) begin
      q2 <= shadowq;
    end
  end
  // 1}}}

  // {{{1 priv_qValid (qValid internal value)
  BoolType priv_qValidla;
  BoolType priv_qValidla2;
  always_latch begin
    if (~clk) begin
      priv_qValidla     = (c1 | c2);
    end
  end

  
  // synopsys async_set_reset "reset"
  always @(reset or clk or priv_qValidla) begin
    if (reset) begin
      priv_qValidla2 = 'b0;
    end else if (clk) begin
      priv_qValidla2 = priv_qValidla;
    end
  end

  always @(*) begin
    priv_qValid  = priv_qValidla2;
  end
  // 1}}}

  // {{{1 priv_dinRetry (dinRetry internal value)

`ifndef AREA_OPTIMIZED
  always_comb begin
    priv_dinRetry  = shadowValid | reset;
  end
`else
  // Not as area efficient but better for timing
  logic dinRetry_p1;
  // synopsys async_set_reset "reset"
  always @(reset or clk or shadowValid) begin : infer
    if (reset) begin
      dinRetry_p1 = 'b1;
    end else if (~clk) begin
      dinRetry_p1 = shadowValid;
    end
  end

  always_comb begin
    priv_dinRetry  = dinRetry_p1;
  end
`endif
  // 1}}}

endmodule 

