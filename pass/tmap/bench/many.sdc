create_clock -name clk -period 0.12 [get_ports clk]
set_input_delay -clock clk 0 [get_ports {a* b* sel*}]
set_output_delay -clock clk 0 [all_outputs]
