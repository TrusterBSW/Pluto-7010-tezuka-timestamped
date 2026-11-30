# edgephy_bridge: synchronisers and quasi-static values between sys_cpu_clk and the AD9361 divided clock
set_false_path -to [get_cells -hier -filter {NAME =~ */edgephy_bridge/inst/en_d_m_reg[0]}]
set_false_path -to [get_cells -hier -filter {NAME =~ */edgephy_bridge/inst/started_m_reg[0]}]
set_false_path -to [get_cells -hier -filter {NAME =~ */edgephy_bridge/inst/unf_gray_m1_reg[*]}]
set_false_path -to [get_cells -hier -filter {NAME =~ */edgephy_bridge/inst/snap_m_reg[0]}]
# t0 / tick_snap (d_clk) read by gpio_in (s_clk) only while stable
set_false_path -from [get_cells -hier -filter {NAME =~ */edgephy_bridge/inst/t0_reg[*]}]
set_false_path -from [get_cells -hier -filter {NAME =~ */edgephy_bridge/inst/tick_snap_reg[*]}]
# edgephy_usbridge: enable synchroniser (the ADC sample FIFO is an xpm_fifo_async with its own constraints)
set_false_path -to [get_cells -hier -filter {NAME =~ */edgephy_usbridge/inst/en_d_m_reg[0]}]
