// SPDX-License-Identifier: GPL-2.0-only
/* Freestanding virt guest for signed test modules, with no physical bus. */
#include <asm/errno.h>
#include "vm-common.h"

#ifdef VM_POWER
#include "vm-power-sysfs.h"
#endif

void _start(void)
{
	long fd, rc;

	mount_fs("sysfs", "/sys");
	fd = open_file("/unsigned.ko", O_RDONLY);
	rc = call(finit_module, fd, "", 0, 0, 0);
	check("reject unsigned module", rc == -EKEYREJECTED ? 0 : -EINVAL);
	call(close, fd, 0, 0, 0, 0);
	fd = open_file("/signed.ko", O_RDONLY);
	check("signed test module", call(finit_module, fd, "", 0, 0, 0));
	call(close, fd, 0, 0, 0, 0);
#ifdef VM_POWER
	power_files();
#endif
	check("unload test module", call(delete_module, VM_MODULE, O_NONBLOCK, 0, 0, 0));
#ifdef VM_POWER
	absent(PACK "type");
	absent(INPUT "type");
#endif
	write_str("J706F MODULE PASS\n");
	finish();
}
