/* SPDX-License-Identifier: GPL-2.0-only */
/* Small C ABI surface used by both Bionic guest probes without an NDK. */
#ifndef TB_J706F_VM_BIONIC_ABI_H
#define TB_J706F_VM_BIONIC_ABI_H
#include <stddef.h>

_Noreturn void __libc_init(void *stack, void *unused,
			 int (*start)(int argc, char **argv, char **envp),
			 const void *callbacks);
int getpid(void);
int gettid(void);
unsigned long getauxval(unsigned long type);
long write(int fd, const void *buf, size_t len);
int open(const char *path, int flags, ...);
int close(int fd);
int ioctl(int fd, unsigned long request, ...);
void *calloc(size_t count, size_t bytes);
void free(void *ptr);
int pthread_create(long *tid, const void *attr, void *(*fn)(void *arg), void *data);
int pthread_join(long tid, void **result);
void *dlopen(const char *file, int flags);
void *dlsym(void *handle, const char *name);
int dlclose(void *handle);
int memfd_create(const char *name, unsigned int flags);
int ftruncate(int fd, long size);
void *mmap(void *addr, size_t length, int prot, int flags, int fd, long off);
int munmap(void *addr, size_t length);

#endif
