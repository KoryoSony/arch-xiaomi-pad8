// yupei-dispatch: /yupei-init in init_boot (dual boot, see dualboot/PLAN.md).
//
// The bootloader always takes the kernel and its command line from boot_X,
// which carries rdinit=/yupei-init, and appends init_boot's ramdisk last. On
// a normal boot that ramdisk is HyperOS's (Magisk's) alone: run /init. On a
// recovery boot our Linux ramdisk from recovery_X is there too, marked by
// /yupei-dualboot: run the Linux first-stage init instead.
// Static, no libc dependencies beyond the syscalls (there is nothing else in
// the ramdisk yet: no /dev, no /proc).
#include <unistd.h>
int main(int argc, char **argv, char **envp)
{
	(void)argc;
	if (access("/yupei-dualboot", F_OK) == 0 && access("/yupei-linux-init", X_OK) == 0) {
		char *a[] = { "/yupei-linux-init", 0 };
		execve(a[0], a, envp);
	}
	argv[0] = "/init";
	execve("/init", argv, envp);
	return 127;   // kernel panics: nothing to run
}
