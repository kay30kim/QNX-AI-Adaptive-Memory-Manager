# Bring-up troubleshooting

Follow the rows in boot order. Keep the last serial output, the target inventory and the image checksum with each report. Persistent logging starts after the QNX6 volume is available.

| Symptom | Likely cause | Evidence and corrective action |
|---|---|---|
| USB absent or returns to firmware | USB boot disabled, damaged copy or partition unreadable | Recheck readback and EFI/BOOT/BOOTX64.EFI. Select the one-time UEFI entry or use another direct USB port. |
| Security violation | Firmware does not trust the EFI signature | Record the firmware message and follow the Secure Boot and recovery steps in boot-instructions.md. |
| Blank panel | Native panel lacks a legacy text path, or boot failed earlier | Seek early serial, a DHCP lease and an authenticated SSH response. A blank panel alone proves nothing. |
| Startup stalls, panic or reset | Firmware memory map, APIC, ACPI, CPU capabilities or kernel fault | Save the complete serial transcript, exception and last instruction address with the exact EFI and symbols. Isolate peripherals. Compare startup library APIC/ACPI paths and firmware version before changing a startup option. |
| CPU count or memory differs | Disabled SMT, UMA carve-out or firmware reservations | Compare pidin info, pidin syspage=cpuinfo and pidin syspage=asinfo with target inventory. Compare physical ranges before attributing missing memory to the allocator. |
| PCI devices absent | Host bridge module or config resource failed | Check pci-tool -v, pidin ar and slog2info. Check all PCI_HW_MODULE assignments in the built configuration and the packed AMD module. |
| USB absent after EFI boot | OS controller driver failed to attach | Inspect usb, pci-tool -v, /dev/usb and slog2info. Try another controller/port and a known mass-storage stick. |
| /persist absent, slog shows fs-qnx6 E30 "hardware lack of SYNC" | The USB stick does not support cache flush; fs-qnx6 mounts read/write only with sync=optional | The storage script now mounts with -o sync=optional. Check mount and slog2info. |
| /persist absent | Boot device enumerated differently, filesystem check failed or stick is slow | Inspect USB nodes, mount, df and slog2info. Verify type 179 and volume marker on the image. Re-test with only the boot stick. Never substitute an internal disk. |
| No wired interface | Unsupported PCI/USB ID, PCI service unavailable or PHY issue | Inspect ifconfig -a, pci-tool -v, usb and slog2info. Match exact NIC ID to a driver; try a documented USB Ethernet adapter. |
| DHCP fails | Link, VLAN or DHCP server unavailable | Inspect ifconfig -a, netstat -rn, DHCP leases and slog2info. Check cable and switch; test against a known DHCP network. |
| SSH refused or denied | Mismatched client key, no IP address or daemon config error | Check pidin ar, mount, sshd -t -f /etc/qnx-sshd.conf (or /etc/qnx-sshd-volatile.conf when /persist is absent), slog2info and client ssh -v. Use qnxuser and the configured key. |
| ssh qnx-amd cannot resolve the name | dns-sd registration not running, mDNS blocked or client on another subnet. This mdnsd build never advertises the host name on its own. | The leased address is printed on the local console as `qnx-amd: <interface> <ip>` and appears in the router's DHCP list as qnx-amd. Connect with ssh qnxuser@IP. |
| SSH warns that the host key changed | /persist did not mount, so sshd generated a temporary host key for this boot | Compare with the `SSH host key:` fingerprint printed on the console, then run ssh-keygen -R qnx-amd.local. Fix persistence to get a stable key. |
| Loader reports a missing library | Application needs a different SONAME or interpreter | Inspect ntox86_64-readelf -ld on Windows and compare with logs/ifs.txt; include the QNX target version of the missing dependency and rebuild. |

Record telemetry with pidin mem, pidin syspage=asinfo and slog2info. The bounded smoke program exercises timing and FIFO permission; its elapsed time includes fork and scheduling. Use physical target data for jitter measurements. For interactive debugging, the BSP provides qconn for a trusted isolated lab. Start it deliberately on the local console and stop it after use.
