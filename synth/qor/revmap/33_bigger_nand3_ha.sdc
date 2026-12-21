create_clock -name virtual -period 0.0630
set_input_delay -clock virtual 0.000 [get_ports i0]
set_input_delay -clock virtual 0.010 [get_ports i1]
set_input_delay -clock virtual 0.000 [get_ports i2]
set_output_delay -clock virtual 0 [all_outputs]
set_load 0.0040 [get_ports n1_q]
set_load 0.0160 [get_ports n2_q]
set_load 0.0040 [get_ports n0_q]
