//==============================================================================
//      File:           $URL$
//      Version:        $Revision$
//      Author:         Jose Renau  (http://masc.cse.ucsc.edu/)
//                      Elnaz Ebrahimi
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
      This is the top level retry stage.

****************************************************************************/

import retry_common::*;

//`define STAGE_LATCH_RETRY 1  
//`define STAGE_LATCH_RECLOCK 1  
`define STAGE_FLOP_RETRY 1  
//`define STAGE_FLOP_TEST1 1  
//`define STAGE_FLOP_RECLOCK 1  

//`ifndef ASIC
`ifdef STAGE_LATCH_RECLOCK
`define RECLOCK_INPUTS 1
`elsif STAGE_FLOP_RECLOCK
`define RECLOCK_INPUTS 1
`endif
//`endif

module stage
  #(parameter Size=1)
    (input   BoolType          clk
     ,input  BoolType          reset
     // Retry pipeline signals
     ,input  logic [Size-1:0]  din
     ,input  BoolType          dinValid
     ,output BoolType          dinRetry

     ,output logic [Size-1:0]  q
     ,input  BoolType          qRetry
     ,output BoolType          qValid
     //Re-clocking signals
     ,input  ReclkIOType    rci 
     ,output ReclkIOType   rco
     );
  logic [Size-1:0]  din_fake;
  logic             dinValid_fake;
  logic             qRetry_fake;

  logic             dinRetry_int;

`ifdef RECLOCK_INPUTS
reclock_fake_inputs #(.Size(Size)) rfi
    (.clk           (clk)
    ,.reset         (reset)

    ,.rci           (rci)
    ,.din           (din)
    ,.dinValid      (dinValid)
    ,.qRetry        (qRetry)
  ,.dinRetry_int  (dinRetry_int)

    ,.din_fake      (din_fake)
    ,.dinValid_fake (dinValid_fake)
    ,.qRetry_fake   (qRetry_fake)
  ,.dinRetry      (dinRetry)
    );
`else
  assign din_fake      = din;
  assign dinValid_fake = dinValid;
  assign qRetry_fake   = qRetry;
  assign dinRetry      = dinRetry_int;
`endif

`ifdef STAGE_LATCH_RETRY
stage_latch_retry #(.Size(Size)) stg
`elsif STAGE_FLOP_RETRY
stage_flop_retry #(.Size(Size)) stg
`elsif STAGE_FLOP_TEST1
stage_flop_test1 #(.Size(Size)) stg
`elsif STAGE_FLOP_RECLOCK
stage_flop_reclock #(.Size(Size)) stg
`elsif STAGE_LATCH_RECLOCK
stage_latch_reclock #(.Size(Size)) stg
`endif
    (.clk          (clk)
    ,.reset        (reset)
     // Retry pipeline signals
    ,.din          (din_fake)
    ,.dinValid     (dinValid_fake)
    ,.dinRetry     (dinRetry_int)

    ,.q            (q)
    ,.qRetry       (qRetry_fake)
    ,.qValid       (qValid)

     // Re-clocking signals
    ,.rci          (rci) 
    ,.rco          (rco)
    );

endmodule 

module stage_wire
  #(parameter Size=1)
    (input   BoolType          clk
     ,input  BoolType          reset
     // Retry pipeline signals
     ,input  logic [Size-1:0]  din
     ,input  BoolType          dinValid
     ,output BoolType          dinRetry

     ,output logic [Size-1:0]  q
     ,input  BoolType          qRetry
     ,output BoolType          qValid
     //Re-clocking signals
     ,input  ReclkIOType    rci 
     ,output ReclkIOType   rco
     );

     assign q = din;
     assign dinRetry = qRetry;
     assign qValid   = dinValid;

endmodule
