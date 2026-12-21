create_clock -name virtual -period 0.0910
set_input_delay -clock virtual 0.000 [get_ports i2]
set_input_delay -clock virtual 0.000 [get_ports i3]
set_input_delay -clock virtual 0.060 [get_ports i4]
set_input_delay -clock virtual 0.040 [get_ports i5]
set_input_delay -clock virtual 0.020 [get_ports i6]
set_output_delay -clock virtual 0 [all_outputs]
