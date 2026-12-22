# Quest 1 live hardware reference

These files capture the live hardware description and kernel configuration from
one Meta Quest 1 running SteamOS on the vendor kernel `4.4.205-perf+`.

* `live-fdt.dts` is a source-form rendering of `/sys/firmware/fdt`.
* `vendor-4.4.config` is `/proc/config.gz` expanded to plain text.

The FDT rendering omits boot arguments, KASLR and RNG seeds, initramfs
addresses, serial numbers, and MAC addresses. It preserves the board and SoC
identifiers and the other hardware properties from that boot.

These are bring-up references from the 4.4 system. The config is not a 7.2
defconfig, and the decompiled tree has not been adapted to Linux 7.2 device-tree
bindings. Use them to compare hardware details while writing the upstream-style
device tree and 7.2 configuration.
