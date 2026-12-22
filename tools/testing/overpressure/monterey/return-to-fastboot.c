// SPDX-License-Identifier: GPL-2.0-only
/* Request the bootloader explicitly. Never fall back to an ordinary reboot. */
#include <nolibc.h>
#include <linux/reboot.h>

int main(void)
{
	if (syscall(__NR_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
		    LINUX_REBOOT_CMD_RESTART2, "bootloader") < 0)
		perror("reboot to bootloader");
	return 1;
}
