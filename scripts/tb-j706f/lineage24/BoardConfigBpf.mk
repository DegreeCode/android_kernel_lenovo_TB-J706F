# SPDX-License-Identifier: Apache-2.0
# Include only after both pinned Connectivity patches are applied.
ifeq ($(TARGET_DEVICE),J706F)
$(call soong_config_set_bool,j706f,bpf_backport,true)
endif
