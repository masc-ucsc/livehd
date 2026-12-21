create_clock -name virtual -period 0.0720
set_input_delay -clock virtual 0.040 [get_ports i0]
set_input_delay -clock virtual 0.040 [get_ports i5]
set_input_delay -clock virtual 0.010 [get_ports i6]
set_input_delay -clock virtual 0.020 [get_ports i7]
set_input_delay -clock virtual 0.000 [get_ports i8]
set_output_delay -clock virtual 0 [all_outputs]
set_driving_cell -lib_cell B06 [all_inputs]
