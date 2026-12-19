/* SPDX-License-Identifier: GPL-2.0-only */
/* The two power supplies exist only in the disposable ARM virt guest. */
#define SUPPLY "/sys/class/power_supply/"
#define PACK SUPPLY "bq27541-0/"
#define INPUT SUPPLY "pm6150-usb/"

static void attribute(const char *path, const char *want)
{
	char buf[64];
	long fd, rc, i;

	fd = open_file(path, O_RDONLY);
	rc = call(read, fd, buf, sizeof(buf), 0, 0);
	call(close, fd, 0, 0, 0, 0);
	if (rc <= 0 || rc >= sizeof(buf))
		check(path, -EIO);
	for (i = 0; i < rc && want[i]; i++)
		if (buf[i] != want[i])
			check(path, -EINVAL);
	if (i != rc || want[i])
		check(path, -EBADMSG);
}

static void absent(const char *path)
{
	long ret = call(openat, AT_FDCWD, path, O_RDONLY, 0, 0);

	if (ret != -ENOENT)
		check(path, -EEXIST);
}

static void power_files(void)
{
	attribute(INPUT "type", "USB\n");
	attribute(INPUT "present", "1\n");
	attribute(INPUT "online", "1\n");
	attribute(INPUT "usb_type", "Unknown [SDP] DCP CDP\n");
	attribute(PACK "type", "Battery\n");
	attribute(PACK "present", "1\n");
	attribute(PACK "health", "Good\n");
	attribute(PACK "status", "Charging\n");
	attribute(PACK "capacity", "80\n");
	attribute(PACK "capacity_level", "Normal\n");
	attribute(PACK "technology", "Li-ion\n");
	attribute(PACK "voltage_now", "3956000\n");
	attribute(PACK "current_now", "120000\n");
	attribute(PACK "current_avg", "120000\n");
	attribute(PACK "charge_now", "6400000\n");
	attribute(PACK "charge_full", "8000000\n");
	attribute(PACK "charge_full_design", "8400000\n");
	attribute(PACK "temp", "233\n");
	attribute(PACK "cycle_count", "98\n");
	/* A relative counter is not a measure of remaining charge. */
	absent(PACK "charge_counter");
	absent(INPUT "input_current_limit");
	absent(INPUT "voltage_max");
	absent(INPUT "charge_control_limit");
	write_str("J706F SYSFS PASS 19 power attributes, no fabricated counter or limits\n");
}
