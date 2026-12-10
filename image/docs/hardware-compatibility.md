# Ryzen 5 3500U first-boot compatibility

The target is a laptop with an AMD Ryzen 5 3500U, 8 GB RAM and a WDC PC SN730 NVMe. Its firmware is UEFI-only and rejects the unsigned QNX EFI loader while Secure Boot is enabled, reporting only "boot fail". Use F2 for setup and F12 for the one-time boot menu. The first physical boot on 2026-12-09 reached QNX with Secure Boot disabled. QNX, as root, collected the PCI and USB inventory in a hardware log (logs/, not committed).

| Component | Hardware ID | QNX driver | Compatibility | Risk | Workaround |
|---|---|---|---|---|---|
| Ryzen 5 3500U, 4C/8T | AMD family 17h model 18h | startup-x86, procnto-smp-instr | Boots; 8 logical CPUs at 2096 MHz | Real-time behaviour still unmeasured | pidin syspage=cpuinfo |
| AMD host bridge | 1022:15d0 Raven root complex, 1022:15d1 IOMMU | pci-server, pci_hw-AMD_x86.so | Works; all 26 PCI functions enumerate | None seen | pci-tool -v |
| ACPI, APIC, RAM | Laptop UEFI tables | BSP startup-x86 | Works; 7122 MB visible (UMA carve-out reserves the rest) | None seen | pidin info, pidin syspage=asinfo |
| USB host and boot stick | 1022:15e0 and 1022:15e1 Raven USB 3.1 xHCI; Kingston DT 101 G2 0930:6545 | io-usb-otg, devu-hcd-xhci.so, devb-umass, fs-qnx6.so | Both controllers active; stick enumerates as umass0 with t179 and t239 | The stick lacks a cache-flush (SYNC) command. fs-qnx6 refuses a read/write mount with E30 unless sync=optional | /persist mounts with -o sync=optional. Power-safety is no longer guaranteed, so run shutdown -b before cutting power |
| Wired Ethernet | No built-in port. ASIX AX88772C 0b95:772b USB adapter | io-sock devs-axe.so | Works at 100 Mbit/s full duplex; DHCP lease and SSH verified | None seen | Realtek RTL8152/8153/8156 adapters use devs-ure.so (0BDA:8153 is in its table) |
| Wi-Fi | Realtek RTL8822CE 10ec:c822 | None. QNX SDP 8.0 ships Wi-Fi drivers only for Cypress/Synaptics DHD chips (Raspberry Pi, automotive modules) | Unsupported | No wireless administration; storing Wi-Fi credentials in the image has no effect | USB Ethernet, or Android USB tethering (devs-urndis.so, devs-cdce.so for NCM/ECM) |
| Power, lid and battery | ACPI lid/AC events | None. The image runs no ACPI power-management service | Lid close, unplugging AC and idle never suspend or shut QNX down | Battery depletion ends in a hard power-off | Keep the charger connected for long runs; fan control stays with the embedded controller |
| Radeon Vega 8 | 1002:15d8, HDMI audio 1002:15de | devc-con for legacy text only | The panel stays black after the firmware hands over | No local console | SSH over USB Ethernet; the leased IP also appears in the router's DHCP list as qnx-amd |
| Audio | 1022:15e2 ACP, 1022:15e3 HD Audio | None selected | Outside first-boot image | No audio | Use headless telemetry |
| WDC SN730 NVMe | 15b7:5006 | No internal storage driver launched or packaged | Deliberately excluded; detected only by PCI enumeration | Must remain isolated | Keep application and logs on USB |
| Other USB | Goodix fingerprint 27c6:5110, Realtek Bluetooth 1358:c123, Azurewave camera 13d3:56f8 | None | Enumerated only | None | Not needed |
| UART | No exposed port | devc-ser8250, devc-serusb | Not usable for early boot | No early serial log | USB serial after USB enumeration |

[Official BSP driver commands](https://www.qnx.com/developers/docs/BSP8.0/com.qnx.doc.bsp_x86_64.generic_8.0/topic/driver_commands.html) · [BSP release notes](https://www.qnx.com/developers/docs/BSP8.0/com.qnx.doc.bsp.releasenotes/topic/rel_sdp80.bsp.x86_64.generic.html)
