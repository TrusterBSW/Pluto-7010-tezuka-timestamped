# vitis_hls -f run_hls.tcl   env: STEP=csim|synth|export|all  VEC=<dir of gen_vec.py vectors>
set step [expr {[info exists ::env(STEP)] ? $::env(STEP) : "csim"}]
set vec [expr {[info exists ::env(VEC)] ? $::env(VEC) : "[pwd]/vec"}]
open_project -reset edgephy_us_prj
set_top edgephy_us
add_files edgephy_us.cpp
add_files -tb tb.cpp
open_solution -reset sol1 -flow_target vivado
set_part xc7z010clg400-1
create_clock -period 10 -name default
set_clock_uncertainty 3.0
config_op mul -impl dsp -latency 3
config_export -format ip_catalog -vendor fishball -library edgephy -version 1.0 -ipname edgephy_us
if {$step eq "csim" || $step eq "all"} {
  csim_design -argv "$vec"
}
if {$step eq "synth" || $step eq "all" || $step eq "export"} {
  csynth_design
}
if {$step eq "export" || $step eq "all"} {
  export_design -rtl verilog -format ip_catalog
}
if {$step eq "ooc"} {
  csynth_design
  export_design -flow syn -rtl verilog -format ip_catalog
}
exit
