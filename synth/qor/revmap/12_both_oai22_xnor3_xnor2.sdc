create_clock -name virtual -period 0.0400
set_input_delay -clock virtual 0 [all_inputs]
set_output_delay -clock virtual 0 [all_outputs]
set_load 0.0080 [get_ports n1_q]
set_load 0.0040 [get_ports n0_q]
set_input_transition 0.010 [all_inputs]
