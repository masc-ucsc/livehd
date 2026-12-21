create_clock -name virtual -period 0.0420
set_input_delay -clock virtual 0 [all_inputs]
set_output_delay -clock virtual 0 [all_outputs]
set_driving_cell -lib_cell I09 [all_inputs]
