create_clock -name virtual -period 0.0790
set_input_delay -clock virtual 0 [all_inputs]
set_output_delay -clock virtual 0.000 [get_ports n1_q]
set_output_delay -clock virtual 0.030 [get_ports n2_q]
set_output_delay -clock virtual 0.010 [get_ports n4_q]
set_output_delay -clock virtual 0.010 [get_ports n5_q]
set_output_delay -clock virtual 0.010 [get_ports n6_q]
set_output_delay -clock virtual 0.000 [get_ports n3_q]
