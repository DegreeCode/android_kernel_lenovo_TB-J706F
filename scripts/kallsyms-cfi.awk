# SPDX-License-Identifier: GPL-2.0-only
# Clang CFI can label a jump-table entry with both the destination and a
# compiler-generated type name longer than KSYM_NAME_LEN. Keep the function
# name at that address. Never remove a type label with no matching entry.
# Input is nm -n. Neither the ELF symbol table nor System.map is changed.
function flush(    i) {
	for (i = 1; i <= count; i++) {
		if (!jump || !typeid_label[i])
			print line[i]
	}
	jump = count = 0
}
{
	if ($1 != addr)
		flush()
	addr = $1
	line[++count] = $0
	typeid_label[count] = ($2 ~ /^[tT]$/ && $3 ~ /^__typeid__.+_global_addr$/)
	if ($2 ~ /^[tT]$/ && $3 ~ /\.cfi_jt$/)
		jump = 1
}
END { flush() }
