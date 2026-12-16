//==============================================================================
//      File:           $URL$
//      Version:        $Revision$
//      Author:         Jose Renau  (http://masc.cse.ucsc.edu/)
//                      Elnaz Ebrahimi
//      Copyright:      Copyright 2004-2012 UC Santa Cruz
//==============================================================================
//      Copyright (c) 2004-2012, Regents of the University of California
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

package retry_common;

  typedef logic          BoolType;

  // Just for debugging and characterize the stage
  typedef logic [64-1:0] StageDataType;
  typedef logic [8-1:0]  SampleAddrType;
  typedef logic [32-1:0] SampleDataType;

  // Stage Re-clocking Enable and Re-clocking Timing Failure
  typedef logic [4-1:0] ReclkCmdType;  //MSB = enables/disables chaining reclock signals through stages
    
  typedef struct packed{
    BoolType clk;
    ReclkCmdType cmd;
  }ReclkIOType;

  const ReclkCmdType Reclock_Nop       = 4'b0000; // NOP should be zero
  const ReclkCmdType Reclock_Enable    = 4'b0001;  
  const ReclkCmdType Reclock_Disable   = 4'b0010; 
  const ReclkCmdType Reclock_Freeze    = 4'b0011; // Don't change your state, hold the retry to the previous stage, propagate the command.
  const ReclkCmdType Reclock_Ready     = 4'b0100;
  const ReclkCmdType Reclock_Clear     = 4'b0101;
  const ReclkCmdType Reclock_Reset     = 4'b0110; // Must be passed before starting execution
  const ReclkCmdType Reclock_Read      = 4'b0111; // starts gathering statistics 
  const ReclkCmdType Reclock_Learn     = 4'b1000; 
  const ReclkCmdType Reclock_StatMode0 = 4'b1001; // gathers statistics, no failure  
  const ReclkCmdType Reclock_StatMode1 = 4'b1010; // gathers statistics, one failure
  const ReclkCmdType Reclock_SlowMode  = 4'b1011; // Only for testing, frequency modifier
  const ReclkCmdType Reclock_FastMode  = 4'b1100; // Only for testing, frequency modifier
  //const ReclkCmdType Reclock_Keep      = 4'b1100;
  const ReclkCmdType Reclock_ReadAll   = 4'b1101; // Only for testing
  const ReclkCmdType Reclock_EnableAll = 4'b1110; // Only for testing
  const ReclkCmdType Reclock_DisableAll= 4'b1111; // Only for testing

endpackage

