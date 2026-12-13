# netem changes for a virtual-time satellite-link guest (optional, not in Experiment 1)

Two alternative patches to `net/sched/sch_netem.c` of Linux 5.15.y, built as an out-of-tree
module for the satq0 delay guest of the N3IWF bed. They are **not** part of the Experiment 1
path: Experiment 1 used the host-side gated delay queue (cq, private testbed) and satq0 was idle.

| Patch | Change | Origin |
|---|---|---|
| `sch_netem-chronos-d052-batchclock.patch` | dequeue clock cache: one clock read per dequeue batch (a clock read traps to the host in a custom_tsc guest, about 10 us) | ntn-testbed `477d3e3` |
| `sch_netem-chronos-d053-ingress.patch` | eligibility from a tc-BPF ingress timestamp (ordered parallel forwarding); applies to the base, alternative to D052 | ntn-testbed `34a6e57` |

Base: `sch_netem.c` from linux-5.15.y (sha256 prefix `3bb12089776ca2ea`, SPDX GPL-2.0-only); both patches apply with
`patch -p1` in a kernel tree at that revision. Build in a directory holding the patched `sch_netem.c` (copy it out of the tree, or apply with `patch -p3` to a standalone copy) against the guest's kernel headers, for example
`make -C /lib/modules/$(uname -r)/build M=$PWD obj-m=sch_netem.o modules`.
