// SPDX-License-Identifier: GPL-2.0-only
/* Native ARM and ARM64 probes using the Android linker and Bionic from an APEX. */
#include <stddef.h>
#include <stdint.h>

#include "vm-bionic-abi.h"

/* The AArch64 Bionic linker reserves space for its TLS slots. */
_Alignas(64) static __thread int state = 17;

static void *worker(void *arg)
{
	unsigned char *data = arg;

	if (gettid() == getpid() || state != 17)
		return NULL;
	state = 23;
	for (size_t i = 0; i < 8192; i++)
		data[i] = (unsigned char)(23 * i + 7);
	return data;
}

static int exercise(int argc, char **argv, char **envp)
{
#ifdef __aarch64__
	static const char done[] = "J706F ARM64 Bionic linker, TLS, Binder and memfd passed\n";
#else
	static const char done[] = "J706F ARMv7 Bionic linker, TLS, Binder and memfd passed\n";
#endif
	long tid;
	int fd, version = 0;
	void *result = NULL;
	unsigned char *bytes;
	void *lib;
	double (*square_root)(double value);

	if (argc != 1 || !argv[0] || !envp || getauxval(6) != 4096 || getpid() <= 1)
		return 10;
	lib = dlopen("libm.so", 2);
	if (!lib)
		return 11;
	square_root = dlsym(lib, "sqrt");
	if (!square_root || square_root(81.0) != 9.0 || dlclose(lib))
		return 12;
	fd = open("/binder/hwbinder", 2);
	if (fd < 0 || ioctl(fd, 0xc0046209, &version) || version != 8 || close(fd))
		return 13;
	bytes = calloc(1, 8192);
	if (!bytes || bytes[8191])
		return 14;
	free(bytes);
	fd = memfd_create("vm-buffer", 1);
	if (fd < 0 || ftruncate(fd, 8192))
		return 15;
	bytes = mmap(NULL, 8192, 3, 1, fd, 0);
	if (bytes == (void *)-1 || close(fd))
		return 16;
	state = 44;
	if (pthread_create(&tid, NULL, worker, bytes) || pthread_join(tid, &result))
		return 17;
	if (result != bytes || state != 44)
		return 18;
	for (size_t i = 0; i < 8192; i++)
		if (bytes[i] != (unsigned char)(23 * i + 7))
			return 19;
	if (munmap(bytes, 8192))
		return 20;
	return write(1, done, sizeof(done) - 1) == sizeof(done) - 1 ? 0 : 21;
}

/* No application constructors. The linker has already initialized libc. */
_Noreturn void enter(void *stack)
{
	static const void * const callbacks[6];

	__libc_init(stack, NULL, exercise, callbacks);
}

#ifdef __aarch64__
__asm__(".text\n.global _start\n_start:\n mov x0, sp\n b enter\n");
#else
__asm__(".text\n.arm\n.global _start\n_start:\n mov r0, sp\n b enter\n");
#endif
