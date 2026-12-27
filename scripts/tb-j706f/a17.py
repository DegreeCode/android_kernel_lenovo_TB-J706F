# SPDX-License-Identifier: GPL-2.0-only
"""Verify incremental Android compatibility features independently of ROW."""
import re

NETWORK = """
BPF_SYSCALL BPF_JIT BPF_JIT_ALWAYS_ON CGROUP_BPF NET_CLS_BPF NET_ACT_BPF
NET_CLS_MATCHALL NET_ACT_POLICE NET_SCH_TBF XFRM_MIGRATE NETFILTER_XT_MATCH_BPF
""".split()
NET_SYMBOLS = """
cls_mall_init bpf_init_module police_init_module tbf_module_init
__cgroup_bpf_query __cgroup_bpf_run_filter_sock_addr
""".split()


def verify(out, config, stage, linked):
    if stage == "row":
        return
    if stage != "net":
        raise ValueError("Unknown Android compatibility stage")
    required = set(NETWORK)
    symbols = set(NET_SYMBOLS)
    values = set(config.splitlines())
    for key in sorted(required):
        if f"CONFIG_{key}=y".encode() not in values:
            raise ValueError(f"{stage} requires CONFIG_{key}=y")
    if linked:
        table = (out / "System.map").read_text().splitlines()
        found = {m.group(1) for line in table if
                 (m := re.fullmatch(r"[0-9a-f]+ [Tt] (\w+)", line))}
        if symbols - found:
            raise ValueError(f"Missing {stage} symbols: {sorted(symbols - found)}")
        print(f"Verified {stage} profile with {len(required)} options and "
              f"{len(symbols)} linked functions")
