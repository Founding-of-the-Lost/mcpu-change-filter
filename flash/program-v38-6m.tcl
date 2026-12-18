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
set mem [create_hw_cfgmem -hw_device $dev [lindex [get_cfgmem_parts mx25l25673g-spi-x1_x2_x4] 0]]
set_property PROGRAM.ADDRESS_RANGE use_file $mem
set_property PROGRAM.FILES [list [file join $root c11-v38-fast.mcs]] $mem
set_property PROGRAM.PRM_FILE [file join $root c11-v38-fast.prm] $mem
set_property PROGRAM.UNUSED_PIN_TERMINATION pull-none $mem
set_property PROGRAM.BLANK_CHECK 0 $mem
set_property PROGRAM.ERASE 1 $mem
set_property PROGRAM.CFG_PROGRAM 1 $mem
set_property PROGRAM.VERIFY 1 $mem
set_property PROGRAM.CHECKSUM 0 $mem
create_hw_bitstream -hw_device $dev [get_property PROGRAM.HW_CFGMEM_BITFILE $dev]
program_hw_devices $dev
refresh_hw_device $dev
program_hw_cfgmem -hw_cfgmem $mem
puts "C11_v38_FLASH_PROGRAM_VERIFY_PASS"
boot_hw_device $dev
refresh_hw_device $dev
puts "AFTER_BOOT.DONE_PIN=[get_property REGISTER.CONFIG_STATUS.BIT14_DONE_PIN $dev]"
puts "AFTER_BOOT.CRC_ERROR=[get_property REGISTER.CONFIG_STATUS.BIT00_CRC_ERROR $dev]"
close_hw_target
