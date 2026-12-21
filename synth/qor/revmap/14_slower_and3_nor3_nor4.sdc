create_clock -name virtual -period 0.1090
set_input_delay -clock virtual 0 [all_inputs]
set_output_delay -clock virtual 0.030 [get_ports n2_q]
set_output_delay -clock virtual 0.010 [get_ports n3_q]
set_output_delay -clock virtual 0.000 [get_ports n1_q]
set_input_transition 0.060 [all_inputs]
