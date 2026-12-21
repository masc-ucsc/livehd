create_clock -name virtual -period 0.0520
set_input_delay -clock virtual 0 [all_inputs]
set_output_delay -clock virtual 0.030 [get_ports n0_q]
set_output_delay -clock virtual 0.000 [get_ports n1_q]
set_output_delay -clock virtual 0.000 [get_ports n2_q]
