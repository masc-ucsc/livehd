create_clock -name virtual -period 0.0950
set_input_delay -clock virtual 0.020 [get_ports i1]
set_input_delay -clock virtual 0.020 [get_ports i2]
set_input_delay -clock virtual 0.060 [get_ports i4]
set_output_delay -clock virtual 0 [all_outputs]
set_load 0.0080 [get_ports n1_q]
set_load 0.0010 [get_ports n2_q]
set_load 0.0080 [get_ports n0_q]
set_input_transition 0.010 [all_inputs]
