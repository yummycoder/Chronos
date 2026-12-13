# Chronos changes of the chronos-sn-v2 N3IWF bed (branch `exp1/n3iwf`)

This branch is the Chronos source release (`db5a69cdb309173cce08c8e8315aa0fa4f76d78e`,
netsys-edinburgh/Chronos `main`, "Chronos source release (MobiCom '26)") plus the Chronos-specific changes the
N3IWF bed used for the chronos-sn-v2 campaign and Experiment 1. `main` of this fork is the unmodified release.

The changes run Chronos on FABRIC VMs (nested KVM on AMD EPYC, Ubuntu 22.04, kernel `5.15.0-185-generic`) and
connect it to a 5G core and an IPsec non-3GPP access path. Code that is specific to that testbed is **not** here:
the gated delay queue `cq` (satellite-link emulation, ESP handling, radio engine), the L25GC+ core patches and the
run/validation tooling live in the private testbed repository and are referenced by SHA below.

Every commit message names its origin: a file and commit in the private testbed repo
(yummycoder/ntn-testbed, branch `feat/shm-merge-ntn`) or a peer patch.

## What ran in Experiment 1 and what is optional

Experiment 1 measured TCP over the SN leg (UE guest -> delay queue -> N3IWF/UPF guest -> DN guest). The UE was registered
and the SN leg added through an OAI MN cell (gNB + nrUE) in the guest chronos0 on mn3-gnb, so the coordinator, proxy-v3
and mn3-gnb's custom_tsc were part of the run's control path even though no measured packet crossed them.

| Component | Path | Commit(s) on this branch | In the Exp1 path? | Deployed evidence |
|---|---|---|---|---|
| KVM supervisor patch | `code/supervisor/chronos-kernel.patch` | release, unchanged | yes, every Chronos host | applied unmodified to Ubuntu tag `Ubuntu-5.15.0-185.195` (the release names 118.128; the patch applies unchanged to 185.195); loaded kvm srcversion `19B38B…`, kvm_amd `D1E557…` |
| custom_tsc D003 (held_div, trace) | `code/slot_monitor/custom_tsc.c` | `1d60104d` | yes, control path: mn3-gnb, host of the OAI cell guest chronos0 (MN gNB + nrUE for registration and SN-Add; no measured traffic) | source sha256 `80e36dc560d1c32a…` = source on the hosts; the .ko loaded on mn3-gnb (srcversion `DC7AA3…`) was built 2026-12-06 from an earlier, uncommitted D003 source (this file rebuilds to srcversion `CB0701D1…`) |
| custom_tsc D038 (one 'S' per round) | same | `9b3beca0` | yes: ue, dn, cn, sn-gnb (all guest hosts), held_div=100000 | .ko sha256 `faf4f697…`, srcversion `CA49E1…` |
| Global coordinator: NTN barrier + 8 N3IWF patches | `code/middlebox/src/timeout_handling_sc_global.c` | `4b0c4833` … `583d7a1a` (9 commits, one per patch) | yes, final state (`583d7a1a`) on mn3-gnb | final file sha256 `f643a407d94562b1…` = deployed source; sn-gnb holds an idle older build = state after `25c7fbf9` (`8be4d854…`) |
| Per-host slot checker | `deployment/provisioning/scripts/slotcheckerservice.c` | `dc38ead9` … `ecbe6520` (10 revisions) | yes: `b38342a0` on ue, dn, cn, mn3-gnb (`9faa751d…`); `ecbe6520` on sn-gnb (`7f28ec05…`, adds the delay-queue round barrier) | sources byte-identical to the hosts |
| NR proxy on the OAI v3 nFAPI codec (proxy-v3) | `code/middlebox/{src,pnf,compat}`, `Makefile.nr-v3` | `98462984` | yes, control path: the OAI MN cell in chronos0 attached through it (component of the coordinator, not a required proxy: `CHRONOS_REQUIRED_PROXIES=0`); the measured SN data path does not cross it | deployed sources on mn3-gnb byte-identical (26 files); run with an `LD_PRELOAD` that turns `sched_setscheduler` into a no-op |
| netem for a virtual-time delay guest | `code/supervisor/netem/` | `501c4458` | no: optional (the satq0 guest was idle in Exp1) | patches apply to linux-5.15.y `sch_netem.c` |

The NTN bed's coordinator barrier patch (`4b0c4833`) was written on the NTN bed and is carried here unchanged. proxy-v3 also comes from the NTN bed; it was ported with the deviations listed in `98462984` (fuzz-applied, one NTN-only hunk skipped, hold/HARQ changes not imported).

## Build and install (as done on the N3IWF bed)

Run on every Chronos host (Ubuntu 22.04, the running kernel's headers installed, GRUB pinned to that kernel):

```bash
git clone -b exp1/n3iwf https://github.com/yummycoder/Chronos.git && cd Chronos
TAG=Ubuntu-$(awk '{print $2}' /proc/version_signature | sed 's/-generic//')   # Ubuntu-5.15.0-185.195 on the bed
git clone --depth 1 --filter=blob:none --sparse --branch "$TAG" \
  https://git.launchpad.net/~ubuntu-kernel/ubuntu/+source/linux/+git/jammy linux
git -C linux sparse-checkout set arch/x86/kvm virt/kvm
(cd linux && patch -p1 < ../code/supervisor/chronos-kernel.patch && mkdir -p tinc/a)
make -C /lib/modules/$(uname -r)/build M=$PWD/linux/arch/x86/kvm \
  KCFLAGS="-I$PWD/linux/arch/x86/kvm -I$PWD/linux/tinc/a" modules        # kvm.ko, kvm-amd.ko
(cd code/slot_monitor && make && gcc -O2 init.c -o init && gcc -O2 shared.c -o shared)   # custom_tsc.ko
gcc -O2 -o slotchecker deployment/provisioning/scripts/slotcheckerservice.c
gcc -O2 -o global_slotchecker code/middlebox/src/timeout_handling_sc_global.c -lpthread   # coordinator host only
```

Load, with no VMs running: `rmmod kvm_amd kvm custom_tsc; insmod custom_tsc.ko held_div=100000 trace=1;
insmod kvm.ko; insmod kvm-amd.ko nested=1; ./init`. Guests boot with
`no-kvmclock clocksource=tsc tsc=reliable tsc_early_khz=<host TSC kHz>`.

The slot checker takes the coordinator address as `argv[2]` and its own component address as `argv[3]`. The
coordinator reads `CHRONOS_HOLD_MS`, `CHRONOS_HOLD_PROBE`, `CHRONOS_REQUIRED_PROXIES`, `CHRONOS_MIN_ROUND_US`,
`CHRONOS_EVENT_LOG` and a component-ips file (`ip` or `ip=id` per line); see the commit messages.
The wrappers that start them on the bed (`host_kvm.sh`, `host_sc.sh`, `guest.sh`, the freezer fence) and the full
from-zero procedure are in the private testbed handoff (`docs/handoff/N3IWF.md` on branch `rebuild/n3iwf`).

proxy-v3: `make -C code/middlebox -f Makefile.nr-v3 OAI=<OAI tree built by build_oai>`, with OAI from
yummycoder/openairinterface5g `exp/chronos-sn-v2/dc-emul1` (`8c83ef2b9b`, private; any OAI tree built with `build_oai` that provides the v3 nFAPI libraries works the same way).

## Licences

Unchanged from the release (see `LICENSES.md`): `code/supervisor/` and `code/slot_monitor/` GPL-2.0,
`code/middlebox/` EpiSci Public License 1.1 (the copied open-nFAPI `pnf/` keeps its Apache-2.0 headers),
`deployment/` MIT. All file headers and notices are kept.
