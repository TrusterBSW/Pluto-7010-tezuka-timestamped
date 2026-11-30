# vitis_hls -f run_hls.tcl   env: STEP=csim|synth|export|all  SPS=6  VEC=<dir of gen_ref.py vectors>
set step [expr {[info exists ::env(STEP)] ? $::env(STEP) : "csim"}]
set sps [expr {[info exists ::env(SPS)] ? $::env(SPS) : 6}]
set vec [expr {[info exists ::env(VEC)] ? $::env(VEC) : "[pwd]/vec$sps"}]
open_project -reset edgephy_ds_prj$sps
set_top edgephy_ds
add_files edgephy_ds.cpp -cflags "-DEDGEPHY_SPS=$sps -I$vec"
add_files -tb tb.cpp -cflags "-DEDGEPHY_SPS=$sps -I$vec"
open_solution -reset sol1 -flow_target vivado
set_part xc7z010clg400-1
create_clock -period 10 -name default
set_clock_uncertainty 1.5
config_export -format ip_catalog -vendor fishball -library edgephy -version 1.0 -ipname edgephy_ds_s$sps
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
