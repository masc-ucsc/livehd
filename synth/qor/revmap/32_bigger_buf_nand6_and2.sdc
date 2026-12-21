create_clock -name virtual -period 0.0480
set_input_delay -clock virtual 0 [all_inputs]
set_output_delay -clock virtual 0 [all_outputs]
set_driving_cell -lib_cell I32 [all_inputs]
