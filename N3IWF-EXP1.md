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

| Component | Path | Commit(s) on this branch | In the Exp1 path? | Deployed evidence |
|---|---|---|---|---|
| KVM supervisor patch | `code/supervisor/chronos-kernel.patch` | release, unchanged | yes, every Chronos host | applied unmodified to Ubuntu tag `Ubuntu-5.15.0-185.195` (the release names 118.128; the patch applies unchanged to 185.195); loaded kvm srcversion `19B38B…`, kvm_amd `D1E557…` |
| custom_tsc D003 (held_div, trace) | `code/slot_monitor/custom_tsc.c` | `55e32994` | mn3-gnb only (coordinator host, no guest in Exp1) | source sha256 `80e36dc560d1c32a…`, .ko srcversion `DC7AA3…` |
| custom_tsc D038 (one 'S' per round) | same | `a67c9d62` | yes: ue, dn, cn, sn-gnb (all guest hosts), held_div=100000 | .ko sha256 `faf4f697…`, srcversion `CA49E1…` |
| Global coordinator: NTN barrier + 8 N3IWF patches | `code/middlebox/src/timeout_handling_sc_global.c` | `1f55c750` … `12c0fe74` (9 commits, one per patch) | yes, final state (`12c0fe74`) on mn3-gnb | final file sha256 `f643a407d94562b1…` = deployed source; sn-gnb holds an idle older build = state after `45d72643` (`8be4d854…`) |
| Per-host slot checker | `deployment/provisioning/scripts/slotcheckerservice.c` | `9e065aad` … `fb8637ab` (10 revisions) | yes: `df8c1706` on ue, dn, cn, mn3-gnb (`9faa751d…`); `fb8637ab` on sn-gnb (`7f28ec05…`, adds the delay-queue round barrier) | sources byte-identical to the hosts |
| NR proxy on the OAI v3 nFAPI codec (proxy-v3) | `code/middlebox/{src,pnf,compat}`, `Makefile.nr-v3` | `107fc0ec` | no: optional OAI virtual cell (Exp1 used no proxies) | from the NTN bed's proxy-v3; see `code/middlebox/pnf/MODIFIED.md` |
| netem for a virtual-time delay guest | `code/supervisor/netem/` | `ab31597f` | no: optional (the satq0 guest was idle in Exp1) | patches apply to linux-5.15.y `sch_netem.c` |

The NTN bed's coordinator barrier patch (`1f55c750`) and proxy-v3 were written on the NTN bed and are carried here unchanged.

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

Optional proxy-v3: `make -C code/middlebox -f Makefile.nr-v3 OAI=<OAI tree built by build_oai>`, with OAI from
yummycoder/openairinterface5g `exp/chronos-sn-v2/dc-emul1` (`8c83ef2b9b`).

## Licences

Unchanged from the release (see `LICENSES.md`): `code/supervisor/` and `code/slot_monitor/` GPL-2.0,
`code/middlebox/` EpiSci Public License 1.1 (the copied open-nFAPI `pnf/` keeps its Apache-2.0 headers),
`deployment/` MIT. All file headers and notices are kept.
