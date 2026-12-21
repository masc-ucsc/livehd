create_clock -name virtual -period 0.0410
set_input_delay -clock virtual 0 [all_inputs]
set_output_delay -clock virtual 0 [all_outputs]
set_load 0.0010 [get_ports n3_q]
set_load 0.0040 [get_ports n6_q]
set_load 0.0320 [get_ports n1_q]
