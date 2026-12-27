# SPDX-License-Identifier: GPL-2.0
hostprogs-y	:= mdp
HOST_EXTRACFLAGS += \
	-I$(srctree)/include/uapi -I$(srctree)/include \
	-I$(srctree)/security/selinux/include

# Keep the host class list identical to the target kernel's list.
ifdef CONFIG_USERFAULTFD
HOST_EXTRACFLAGS += -DCONFIG_USERFAULTFD
endif

always		:= $(hostprogs-y)
clean-files	:= policy.* file_contexts
