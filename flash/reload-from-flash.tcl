set root [file dirname [file normalize [info script]]]
open_hw_manager
if {[catch {connect_hw_server -url localhost:3121}]} { connect_hw_server }
set t [get_hw_targets -quiet *Digilent/REPLACE_WITH_YOUR_CABLE_SERIAL]
if {[llength $t] != 1} {error "Expected reviewed target"}
current_hw_target [lindex $t 0]
set_property PARAM.FREQUENCY 6000000 [current_hw_target]
open_hw_target
set dev [lindex [get_hw_devices xc7k325t_0] 0]
current_hw_device $dev
refresh_hw_device $dev
boot_hw_device $dev
after 4000
refresh_hw_device $dev
puts "DONE=[get_property REGISTER.CONFIG_STATUS.BIT14_DONE_PIN $dev]"
close_hw_target
exit
