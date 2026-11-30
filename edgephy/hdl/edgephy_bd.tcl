# Edge PHY design for the Fishball 7010 (project fishball_edgephy), docs/EDGEPHY.md:
# PS7 + axi_ad9361 + RX DMA + TX DMA -> edgephy_bridge / edgephy_ds (EuroDOCSIS J.83-A, 4 channels)
# -> DAC, 64-bit sample counter (tick); ADC -> edgephy_usbridge / edgephy_us (upstream DDC, one
# channel, decimation by 4, timestamped blocks) -> RX DMA. No Maia, no FIR. Same addresses and interrupts as Tezuka,
# so the Tezuka devicetree is used unchanged: the edgephy_ds AXI-Lite registers sit in the
# maia-sdr UIO window (0x7C460000, 4 KB).
# Derived from the block design of the DVB-T edgeQAM image (edgeqam_bd.tcl).
#
# The PS7 / DDR / MIO / ports part is taken unchanged from pluto/system_bd.tcl (everything
# before "# ad9361 core(s)") with fishball and LVDS_ENABLE set by the project.

set ephy_here [file dirname [info script]]
set f [open [file join $ephy_here system_bd.tcl]]
set t [read $f]
close $f
set i [string first "# ad9361 core(s)" $t]
set g [open [file join $ephy_here edgephy_head_gen.tcl] w]
puts $g [string range $t 0 [expr {$i - 1}]]
close $g
source [file join $ephy_here edgephy_head_gen.tcl]

# no Maia: HP1 (spectrometer) unused. Both DMAs on HP2 (tried RX on HP1 like the ADI design on
# 11/11: no difference for the DMA stalls, which were CPU starvation of the completions, and
# 10 ps short of timing)
ad_ip_parameter sys_ps7 CONFIG.PCW_USE_S_AXI_HP1 0
ad_connect gpio_o sys_ps7/GPIO_O

# ---------------------------------------------------------------- AD9361 core (as Tezuka)
ad_ip_instance axi_ad9361 axi_ad9361
ad_ip_parameter axi_ad9361 CONFIG.ID 0
ad_ip_parameter axi_ad9361 CONFIG.CMOS_OR_LVDS_N 0
ad_ip_parameter axi_ad9361 CONFIG.MODE_1R1T 0
ad_ip_parameter axi_ad9361 CONFIG.ADC_INIT_DELAY 30
ad_ip_parameter axi_ad9361 CONFIG.TDD_DISABLE 1
ad_ip_parameter axi_ad9361 CONFIG.DAC_DDS_DISABLE 1

ad_connect rx_clk_in_p axi_ad9361/rx_clk_in_p
ad_connect rx_clk_in_n axi_ad9361/rx_clk_in_n
ad_connect rx_frame_in_p axi_ad9361/rx_frame_in_p
ad_connect rx_frame_in_n axi_ad9361/rx_frame_in_n
ad_connect rx_data_in_p axi_ad9361/rx_data_in_p
ad_connect rx_data_in_n axi_ad9361/rx_data_in_n
ad_connect tx_clk_out_p axi_ad9361/tx_clk_out_p
ad_connect tx_clk_out_n axi_ad9361/tx_clk_out_n
ad_connect tx_frame_out_p axi_ad9361/tx_frame_out_p
ad_connect tx_frame_out_n axi_ad9361/tx_frame_out_n
ad_connect tx_data_out_p axi_ad9361/tx_data_out_p
ad_connect tx_data_out_n axi_ad9361/tx_data_out_n
ad_connect enable axi_ad9361/enable
ad_connect txnrx axi_ad9361/txnrx
ad_connect up_enable axi_ad9361/up_enable
ad_connect up_txnrx axi_ad9361/up_txnrx
ad_connect axi_ad9361/tdd_sync GND
ad_connect sys_200m_clk axi_ad9361/delay_clk
ad_connect axi_ad9361/l_clk axi_ad9361/clk

# ---------------------------------------------------------------- sample clock (l_clk / 4 or 2)
ad_ip_instance xlconcat util_ad9361_divclk_sel_concat
ad_ip_parameter util_ad9361_divclk_sel_concat CONFIG.NUM_PORTS 2
ad_connect axi_ad9361/adc_r1_mode util_ad9361_divclk_sel_concat/In0
ad_connect axi_ad9361/dac_r1_mode util_ad9361_divclk_sel_concat/In1
ad_ip_instance util_reduced_logic util_ad9361_divclk_sel
ad_ip_parameter util_ad9361_divclk_sel CONFIG.C_SIZE 2
ad_connect util_ad9361_divclk_sel_concat/dout util_ad9361_divclk_sel/Op1
ad_ip_instance util_clkdiv util_ad9361_divclk
ad_ip_parameter util_ad9361_divclk CONFIG.SEL_0_DIV 4
ad_ip_parameter util_ad9361_divclk CONFIG.SEL_1_DIV 2
ad_connect util_ad9361_divclk_sel/Res util_ad9361_divclk/clk_sel
ad_connect axi_ad9361/l_clk util_ad9361_divclk/clk
ad_ip_instance proc_sys_reset util_ad9361_divclk_reset
ad_connect sys_rstgen/peripheral_aresetn util_ad9361_divclk_reset/ext_reset_in
ad_connect util_ad9361_divclk/clk_out util_ad9361_divclk_reset/slowest_sync_clk

# ---------------------------------------------------------------- RX: fifo -> cpack -> DMA
ad_ip_instance util_wfifo util_ad9361_adc_fifo
ad_ip_parameter util_ad9361_adc_fifo CONFIG.NUM_OF_CHANNELS 4
ad_ip_parameter util_ad9361_adc_fifo CONFIG.DIN_ADDRESS_WIDTH 4
ad_ip_parameter util_ad9361_adc_fifo CONFIG.DIN_DATA_WIDTH 16
ad_ip_parameter util_ad9361_adc_fifo CONFIG.DOUT_DATA_WIDTH 16
ad_connect axi_ad9361/l_clk util_ad9361_adc_fifo/din_clk
ad_connect axi_ad9361/rst util_ad9361_adc_fifo/din_rst
ad_connect util_ad9361_divclk/clk_out util_ad9361_adc_fifo/dout_clk
ad_connect util_ad9361_divclk_reset/peripheral_aresetn util_ad9361_adc_fifo/dout_rstn

ad_ip_instance util_cpack2 util_ad9361_adc_pack { NUM_OF_CHANNELS 4 SAMPLE_DATA_WIDTH 16 }
ad_connect util_ad9361_divclk/clk_out util_ad9361_adc_pack/clk
ad_connect util_ad9361_divclk_reset/peripheral_reset util_ad9361_adc_pack/reset
ad_connect util_ad9361_adc_fifo/dout_valid_0 util_ad9361_adc_pack/fifo_wr_en
ad_connect util_ad9361_adc_pack/fifo_wr_overflow util_ad9361_adc_fifo/dout_ovf

set adc_ch {i0 q0 i1 q1}
for {set i 0} {$i < 4} {incr i} {
  set c [lindex $adc_ch $i]
  ad_connect axi_ad9361/adc_enable_$c util_ad9361_adc_fifo/din_enable_$i
  ad_connect axi_ad9361/adc_valid_$c util_ad9361_adc_fifo/din_valid_$i
  ad_connect axi_ad9361/adc_data_$c util_ad9361_adc_fifo/din_data_$i
  ad_connect util_ad9361_adc_fifo/dout_enable_$i util_ad9361_adc_pack/enable_$i
  ad_connect util_ad9361_adc_fifo/dout_data_$i util_ad9361_adc_pack/fifo_wr_data_$i
}

ad_ip_instance axi_dmac axi_ad9361_adc_dma
ad_ip_parameter axi_ad9361_adc_dma CONFIG.DMA_TYPE_SRC 2
ad_ip_parameter axi_ad9361_adc_dma CONFIG.DMA_TYPE_DEST 0
ad_ip_parameter axi_ad9361_adc_dma CONFIG.CYCLIC 0
ad_ip_parameter axi_ad9361_adc_dma CONFIG.SYNC_TRANSFER_START 0
ad_ip_parameter axi_ad9361_adc_dma CONFIG.AXI_SLICE_SRC 0
ad_ip_parameter axi_ad9361_adc_dma CONFIG.AXI_SLICE_DEST 0
ad_ip_parameter axi_ad9361_adc_dma CONFIG.DMA_2D_TRANSFER 0
ad_ip_parameter axi_ad9361_adc_dma CONFIG.DMA_DATA_WIDTH_SRC 64
# with the upstream DDC (ephy_us = 1, default) the DMA takes the edgephy_us blocks (through the
# edgephy_usbridge FIFO, still on the sample clock) instead of the raw cpack samples (end of this file)
if {![info exists ephy_us]} { set ephy_us 1 }
ad_connect util_ad9361_divclk/clk_out axi_ad9361_adc_dma/fifo_wr_clk
if {!$ephy_us} {
  ad_connect axi_ad9361_adc_dma/fifo_wr util_ad9361_adc_pack/packed_fifo_wr
}
ad_connect sys_cpu_resetn axi_ad9361_adc_dma/m_dest_axi_aresetn

# ---------------------------------------------------------------- TX: DMA -> upack -> fifo -> DAC
ad_ip_instance axi_dmac axi_ad9361_dac_dma
ad_ip_parameter axi_ad9361_dac_dma CONFIG.DMA_TYPE_SRC 0
ad_ip_parameter axi_ad9361_dac_dma CONFIG.DMA_TYPE_DEST 1
ad_ip_parameter axi_ad9361_dac_dma CONFIG.CYCLIC 1
ad_ip_parameter axi_ad9361_dac_dma CONFIG.AXI_SLICE_SRC 0
ad_ip_parameter axi_ad9361_dac_dma CONFIG.AXI_SLICE_DEST 0
ad_ip_parameter axi_ad9361_dac_dma CONFIG.DMA_2D_TRANSFER 0
ad_ip_parameter axi_ad9361_dac_dma CONFIG.DMA_DATA_WIDTH_DEST 64
ad_connect util_ad9361_divclk/clk_out axi_ad9361_dac_dma/m_axis_aclk
ad_connect sys_cpu_resetn axi_ad9361_dac_dma/m_src_axi_aresetn

ad_ip_instance util_upack2 util_ad9361_dac_upack { NUM_OF_CHANNELS 4 SAMPLE_DATA_WIDTH 16 }
ad_connect util_ad9361_divclk/clk_out util_ad9361_dac_upack/clk
ad_connect util_ad9361_divclk_reset/peripheral_reset util_ad9361_dac_upack/reset
ad_connect axi_ad9361_dac_dma/m_axis util_ad9361_dac_upack/s_axis

ad_ip_instance util_rfifo axi_ad9361_dac_fifo
ad_ip_parameter axi_ad9361_dac_fifo CONFIG.DIN_DATA_WIDTH 16
ad_ip_parameter axi_ad9361_dac_fifo CONFIG.DOUT_DATA_WIDTH 16
ad_ip_parameter axi_ad9361_dac_fifo CONFIG.DIN_ADDRESS_WIDTH 4
ad_connect axi_ad9361/l_clk axi_ad9361_dac_fifo/dout_clk
ad_connect axi_ad9361/rst axi_ad9361_dac_fifo/dout_rst
ad_connect util_ad9361_divclk/clk_out axi_ad9361_dac_fifo/din_clk
ad_connect util_ad9361_divclk_reset/peripheral_aresetn axi_ad9361_dac_fifo/din_rstn
ad_connect axi_ad9361_dac_fifo/dout_unf axi_ad9361/dac_dunf
ad_connect util_ad9361_dac_upack/fifo_rd_underflow axi_ad9361_dac_fifo/din_unf
ad_connect axi_ad9361_dac_fifo/din_valid_0 util_ad9361_dac_upack/fifo_rd_en

set dac_ch {i0 q0 i1 q1}
for {set i 0} {$i < 4} {incr i} {
  set c [lindex $dac_ch $i]
  ad_connect axi_ad9361_dac_fifo/dout_enable_$i axi_ad9361/dac_enable_$c
  ad_connect axi_ad9361_dac_fifo/dout_valid_$i axi_ad9361/dac_valid_$c
  ad_connect axi_ad9361_dac_fifo/dout_data_$i axi_ad9361/dac_data_$c
  ad_connect axi_ad9361_dac_fifo/din_enable_$i util_ad9361_dac_upack/enable_$i
  ad_connect util_ad9361_dac_upack/fifo_rd_data_$i axi_ad9361_dac_fifo/din_data_$i
  ad_connect util_ad9361_dac_upack/fifo_rd_valid axi_ad9361_dac_fifo/din_valid_in_$i
}

# ---------------------------------------------------------------- CPU interconnect, memory, irq
ad_cpu_interconnect 0x79020000 axi_ad9361
ad_cpu_interconnect 0x7C400000 axi_ad9361_adc_dma
ad_cpu_interconnect 0x7C420000 axi_ad9361_dac_dma
ad_mem_hp2_interconnect sys_cpu_clk sys_ps7/S_AXI_HP2
ad_mem_hp2_interconnect sys_cpu_clk axi_ad9361_adc_dma/m_dest_axi
ad_mem_hp2_interconnect sys_cpu_clk axi_ad9361_dac_dma/m_src_axi
ad_cpu_interrupt ps-13 mb-13 axi_ad9361_adc_dma/irq
ad_cpu_interrupt ps-12 mb-12 axi_ad9361_dac_dma/irq

# ---------------------------------------------------------------- tick: 64-bit sample counter
# counts ADC samples (same strobe as cpack; DAC and ADC share the sample rate on the AD9361)
ad_ip_instance c_counter_binary counter_tick
ad_ip_parameter counter_tick CONFIG.Output_Width 64
ad_ip_parameter counter_tick CONFIG.CE true
ad_connect util_ad9361_divclk/clk_out counter_tick/CLK
set tick_ce_net [get_bd_nets -of_objects [get_bd_pins util_ad9361_adc_pack/fifo_wr_en]]
connect_bd_net -net $tick_ce_net [get_bd_pins counter_tick/CE]

# ---------------------------------------------------------------- edge PHY downstream
set ephy_ip [file normalize [file join $ephy_here ../../ip/edgephy]]
set_property ip_repo_paths [concat [get_property ip_repo_paths [current_project]] [list $ephy_ip]] [current_project]
update_ip_catalog -rebuild
add_files -norecurse [file join $ephy_here edgephy_bridge.v]
add_files -fileset constrs_1 -norecurse [file join $ephy_here edgephy_constr.xdc]
update_compile_order -fileset sources_1
if {![info exists ephy_ipname]} { set ephy_ipname edgephy_ds_s6 }
create_bd_cell -type ip -vlnv fishball:edgephy:${ephy_ipname}:1.0 edgephy_ds
create_bd_cell -type module -reference edgephy_bridge edgephy_bridge

# nets that the bridge takes over
delete_bd_objs [get_bd_intf_nets -of_objects [get_bd_intf_pins axi_ad9361_dac_dma/m_axis]]
foreach i {0 1 2 3} {
  delete_bd_objs [get_bd_nets -of_objects [get_bd_pins axi_ad9361_dac_fifo/din_data_$i]]
}
delete_bd_objs [get_bd_nets -of_objects [get_bd_pins axi_ad9361_dac_fifo/din_valid_in_0]]

# clocks and resets: the HLS core is never reset outside the system reset (AXI-Lite slave);
# its data path restarts through its epoch register
ad_connect sys_cpu_clk edgephy_bridge/s_clk
ad_connect sys_cpu_resetn edgephy_bridge/s_resetn
ad_connect util_ad9361_divclk/clk_out edgephy_bridge/d_clk
ad_connect counter_tick/Q edgephy_bridge/tick
ad_cpu_interconnect 0x7C460000 edgephy_ds

# control / status through the DAC GPIO registers
ad_connect axi_ad9361/up_dac_gpio_out edgephy_bridge/gpio_out
ad_connect edgephy_bridge/gpio_in axi_ad9361/up_dac_gpio_in

# HLS core streams
ad_connect edgephy_bridge/ts_data edgephy_ds/ts_in_TDATA
ad_connect edgephy_bridge/ts_valid edgephy_ds/ts_in_TVALID
ad_connect edgephy_ds/ts_in_TREADY edgephy_bridge/ts_ready
ad_connect edgephy_ds/iq_out_TDATA edgephy_bridge/iq_data
ad_connect edgephy_ds/iq_out_TUSER edgephy_bridge/iq_user
ad_connect edgephy_ds/iq_out_TVALID edgephy_bridge/iq_valid
ad_connect edgephy_bridge/iq_ready edgephy_ds/iq_out_TREADY

# TX DMA stream: to the core or, when disabled, to upack as before
ad_connect axi_ad9361_dac_dma/m_axis_data edgephy_bridge/dma_data
ad_connect axi_ad9361_dac_dma/m_axis_valid edgephy_bridge/dma_valid
ad_connect edgephy_bridge/dma_ready axi_ad9361_dac_dma/m_axis_ready
ad_connect edgephy_bridge/up_data util_ad9361_dac_upack/s_axis_data
ad_connect edgephy_bridge/up_valid util_ad9361_dac_upack/s_axis_valid
ad_connect util_ad9361_dac_upack/s_axis_ready edgephy_bridge/up_ready

# DAC FIFO input
ad_connect axi_ad9361_dac_fifo/din_valid_0 edgephy_bridge/dac_req
foreach i {0 1 2 3} {
  ad_connect util_ad9361_dac_upack/fifo_rd_data_$i edgephy_bridge/in_d$i
  ad_connect edgephy_bridge/dac_d$i axi_ad9361_dac_fifo/din_data_$i
  ad_connect edgephy_bridge/dac_valid axi_ad9361_dac_fifo/din_valid_in_$i
}
ad_connect util_ad9361_dac_upack/fifo_rd_valid edgephy_bridge/in_valid

# ---------------------------------------------------------------- edge PHY upstream (DDC)
# ADC I0/Q0 + tick (d_clk) -> edgephy_usbridge FIFO -> edgephy_us (s_clk) -> FIFO -> RX DMA FIFO
# port (d_clk, one word per sample clock at most, as in the original design).
# AXI-Lite at 0x7C480000 (free in the Tezuka devicetree; the daemon maps it through /dev/mem).
if {$ephy_us} {
  add_files -norecurse [file join $ephy_here edgephy_usbridge.v]
  update_compile_order -fileset sources_1
  create_bd_cell -type ip -vlnv fishball:edgephy:edgephy_us:1.0 edgephy_us
  create_bd_cell -type module -reference edgephy_usbridge edgephy_usbridge
  ad_cpu_interconnect 0x7C480000 edgephy_us

  ad_connect sys_cpu_clk edgephy_usbridge/s_clk
  ad_connect sys_cpu_resetn edgephy_usbridge/s_resetn
  ad_connect util_ad9361_divclk/clk_out edgephy_usbridge/d_clk
  ad_connect axi_ad9361/up_dac_gpio_out edgephy_usbridge/gpio_out
  ad_connect counter_tick/Q edgephy_usbridge/tick
  ad_connect util_ad9361_adc_fifo/dout_valid_0 edgephy_usbridge/adc_valid
  ad_connect util_ad9361_adc_fifo/dout_data_0 edgephy_usbridge/adc_i
  ad_connect util_ad9361_adc_fifo/dout_data_1 edgephy_usbridge/adc_q

  ad_connect edgephy_usbridge/in_data edgephy_us/in_s_TDATA
  ad_connect edgephy_usbridge/in_valid edgephy_us/in_s_TVALID
  ad_connect edgephy_us/in_s_TREADY edgephy_usbridge/in_ready
  ad_connect edgephy_us/out_s_TDATA edgephy_usbridge/out_data
  ad_connect edgephy_us/out_s_TVALID edgephy_usbridge/out_valid
  ad_connect edgephy_usbridge/out_ready edgephy_us/out_s_TREADY

  ad_connect edgephy_usbridge/dma_wr_en axi_ad9361_adc_dma/fifo_wr_en
  ad_connect edgephy_usbridge/dma_wr_din axi_ad9361_adc_dma/fifo_wr_din
  if {[get_bd_pins -quiet axi_ad9361_adc_dma/fifo_wr_sync] ne ""} {
    ad_connect edgephy_usbridge/dma_wr_sync axi_ad9361_adc_dma/fifo_wr_sync
  }
}
