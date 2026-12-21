create_clock -name virtual -period 0.0670
set_input_delay -clock virtual 0 [all_inputs]
set_output_delay -clock virtual 0 [all_outputs]
set_input_transition 0.060 [all_inputs]
