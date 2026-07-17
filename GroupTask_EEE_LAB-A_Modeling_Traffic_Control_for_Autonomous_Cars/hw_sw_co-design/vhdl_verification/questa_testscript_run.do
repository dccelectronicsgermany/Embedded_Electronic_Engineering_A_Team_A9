transcript on
if {[file exists work]} {vdel -lib work -all}
vlib work
vmap work work

vcom -2008 intersection_conflict_checker.vhd
vcom -2008 tb_intersection_conflict_checker.vhd
vsim -voptargs=+acc work.tb_intersection_conflict_checker

add wave -divider {Clock and Reset}
add wave sim:/tb_intersection_conflict_checker/clk
add wave sim:/tb_intersection_conflict_checker/reset_n
add wave -divider {FreeRTOS-style Request}
add wave -radix binary sim:/tb_intersection_conflict_checker/request_valid
add wave -radix binary sim:/tb_intersection_conflict_checker/request_zone_mask
add wave -radix binary sim:/tb_intersection_conflict_checker/occupied_zone_mask
add wave -divider {Hardware Decision}
add wave sim:/tb_intersection_conflict_checker/grant
add wave sim:/tb_intersection_conflict_checker/conflict_detected
add wave sim:/tb_intersection_conflict_checker/collision_flag

run -all
wave zoom full
