create_clock -name virtual -period 0.0920
set_input_delay -clock virtual 0 [all_inputs]
set_output_delay -clock virtual 0 [all_outputs]
set_load 0.0010 [get_ports n1_q]
set_load 0.0160 [get_ports n2_q]
set_load 0.0320 [get_ports n0_q]
set_driving_cell -lib_cell B17 [all_inputs]
