create_clock -name virtual -period 0.0900
set_input_delay -clock virtual 0.020 [get_ports i0]
set_input_delay -clock virtual 0.020 [get_ports i1]
set_input_delay -clock virtual 0.000 [get_ports i2]
set_input_delay -clock virtual 0.020 [get_ports i3]
set_input_delay -clock virtual 0.000 [get_ports i4]
set_output_delay -clock virtual 0.010 [get_ports n2_q]
set_output_delay -clock virtual 0.000 [get_ports n3_q]
set_output_delay -clock virtual 0.030 [get_ports n1_q]
