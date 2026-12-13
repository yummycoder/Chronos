# ntn-exp1: Chronos changes used by the NTN bed in Experiment 1

This directory holds the changes to Chronos that the NTN bed of the Chronos-SN project ran in Experiment 1 (formal TCP DL/UL cells, 2026-12-11, chain d066).
The base is upstream Chronos `db5a69cdb3` ("Chronos source release (MobiCom '26)"). The rest of this branch is that base, unchanged. `main` of this fork stays pristine.

The OAI gNB/UE side is not here. It lives in the OAI fork (see "Related revisions"). The bed tooling (deploy, guest recipes, run chain and handoff) is in the private bed repository. See `PROVENANCE.md` for every revision, binary hash and build flag.

## Layout

| Path | What it is | Upstream origin | Change type |
|---|---|---|---|
| `proxy-v3/` | Chronos NR proxy (middlebox), ported to the OAI v3.0.0 nFAPI codec, with the NTN P4 hold/round logic (`src/ntn_p4.cc`) and the coordinator barrier | `code/middlebox` | Source snapshot of proxy-v3 `e1-align` 0d9c252329 (29 commits, listed in `proxy-v3/HISTORY.txt`) |
| `proxy-v3/src/timeout_handling_sc_global.c` | Global slot checker (coordinator), also built alone as `global_slotchecker` | `code/middlebox/src/timeout_handling_sc_global.c` | In the snapshot. The deployed binary `global_slotchecker.d035` is this file at proxy-v3 `5cb66c9` (byte-identical in `e1-align`) |
| `slot_checkers/host/slotcheckerservice.c` | Per-host slot checker service (`slotcheckerservice.d034`) | `deployment/provisioning/scripts/slotcheckerservice.c` | Full source + `slotcheckerservice.upstream.patch` |
| `custom_tsc_fd2/` | `custom_tsc` kernel module, "fd2" variant (`freeze_div`: TSC advance divisor while the guest is held) | `code/slot_monitor/custom_tsc.c` | Full source + Makefile + `custom_tsc.upstream.patch` |
| `kvm/Kbuild` | Out-of-tree Kbuild that builds only `kvm-amd.ko` from `arch/x86/kvm` | (new) | The KVM source change is the **unmodified** upstream `code/supervisor/chronos-kernel.patch` |
| `tsc_init` | Guest TSC init helper | `code/slot_monitor/init.c` | **No change.** Built from upstream as-is |

## Build (Ubuntu 22.04, gcc 11.4.0, kernel 5.15.0-185-generic)

The paths below are relative to the root of this repository.

```bash
# 1. Host slot checker, global slot checker, tsc_init (flags match the deployed binaries, see PROVENANCE.md)
gcc -O2 -pthread -o slotcheckerservice ntn-exp1/slot_checkers/host/slotcheckerservice.c
gcc -O2 -o global_slotchecker ntn-exp1/proxy-v3/src/timeout_handling_sc_global.c
gcc -O2 -o tsc_init code/slot_monitor/init.c

# 2. custom_tsc fd2 (needs linux-headers-$(uname -r))
(cd ntn-exp1/custom_tsc_fd2 && make)        # not 'make -C': the Makefile uses M=$(PWD)
#    load as on the bed: sudo insmod ntn-exp1/custom_tsc_fd2/custom_tsc.ko freeze_div=100000   (dilation stays 1)

# 3. Patched kvm-amd for the running kernel
mkdir -p /tmp/kbuild && cd /tmp/kbuild                  # outside the repository; R = path of this repository
apt-get download linux-source-5.15.0=5.15.0-185.195      # the base used by the bed (may leave the archive later)
dpkg-deb -x linux-source-5.15.0_5.15.0-185.195_all.deb x && tar -xjf x/usr/src/linux-source-5.15.0/linux-source-5.15.0.tar.bz2
cd linux-source-5.15.0 && patch -p1 < $R/code/supervisor/chronos-kernel.patch   # applies with 13-16 line offsets
cp -r arch/x86/kvm ../kvm-amd-chronos && cp $R/ntn-exp1/kvm/Kbuild ../kvm-amd-chronos/Kbuild && cd ..
make -C /lib/modules/$(uname -r)/build M=$PWD/kvm-amd-chronos modules
#    swap in (no VM running): sudo rmmod kvm_amd && sudo insmod kvm-amd-chronos/kvm-amd.ko nested=1

# 4. proxy-v3 (needs an OAI v3.0.0 build tree for libnfapi_*; see PROVENANCE.md)
make -C ntn-exp1/proxy-v3 B=/path/to/oai/build     # B is the OAI cmake build dir; edit oai-flags.txt -I paths to your OAI checkout
```

The bed applies the modules and the clock setup with its own guarded scripts, and in a fixed order: custom_tsc before the kvm_amd swap, and no VM running.
Those scripts are in the private bed repository (`rebuild/ntn`, `docs/handoff/NTN.md`).

## Notes

- `proxy-v3/oai-flags.txt` and `proxy-v3/Makefile` record the absolute paths of the original build host (`/home/ubuntu/...`). Override `B=` and edit the `-I` paths for another host. `oai-flags.txt` names both the OAI source tree (`~/src/oai/...`) and the OAI build tree (`.../ntn/p3/build`, `build/common/utils/T`, `build/openair2/RRC/{LTE,NR}/MESSAGES`). Point the build-tree paths at the same directory as `B`.
- `proxy-v3/src/ntn_p4.cc` has a diagnostic packet scanner that matches the bed's lab-private data-network address (192.168.50.2, RFC 1918) as byte constants. Change it for a bed with other addressing. It affects only the diagnostic CSV.
- These are the redistributable source changes only. No keys, credentials, subscriber data, captures or binaries are included.
- The licenses and notices of the upstream files stay in force (see the repository `LICENSES/` and `code/middlebox/LICENSE`). Files derived from OAI keep their OAI Public License headers.

## Related revisions

- OAI fork (private; not readable from this public fork), `yummycoder/openairinterface5g`: `e1-tmpl-gnb` 10310ef549 (gNB), `e1-tmpl-ue` 2829c17650 (UE), `ntn-vphy-p3` 49594c7d61 (virtual PHY base).
- L25GC+: `yummycoder/L25GC-plus` `exp1/ntn` 2e437e0615 (SMF 8763856f88, onvm-upf 6984c485d7).
- Shared radio-resource bundle: `yummycoder/chronos-sn-coordination`, tag `e1-shared-v1.4` (2d84c8abfa).
