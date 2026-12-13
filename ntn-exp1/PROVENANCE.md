# Provenance: NTN Experiment 1 binaries -> sources in this directory

Each line says how the source was tied to the binary that Experiment 1 ran (chain d066 `pins.json`). "Disassembly-identical" means that `objdump -d` with addresses and immediates normalized has zero differing lines between the deployed binary and a rebuild of the listed source.
Byte-identical rebuilds are not possible: the build host's gcc package moved from `11.4.0-1ubuntu1~22.04.3` to `~22.04.4` after the binaries were built, and the embedded source path differs. Those two strings are the only differences in `strings -a`.

| Deployed artifact | Pinned hash | Source here | Source sha256/16 | Tie |
|---|---|---|---|---|
| `global_slotchecker.d035` (sn-gnb) | 4755f5d4b73f44f2 | `proxy-v3/src/timeout_handling_sc_global.c` (proxy-v3 `5cb66c9`, unchanged up to `e1-align` 0d9c252329) | ef7bea224f8b51d4 | Disassembly-identical with `gcc -O2` (`.text` 7087 B). No other proxy-v3 revision or `-O` level matches |
| `slotcheckerservice.d034` (Chronos hosts) | 4f7f7ecc1e2085d5 | `slot_checkers/host/slotcheckerservice.c` | 689ce8d9acd0d49f | Disassembly-identical with `gcc -O2 -pthread` |
| `tsc_init` (guests) | df268b5ad22e3c8d | upstream `code/slot_monitor/init.c` (no change) | f5a3e51cdb9db9b8 | Disassembly-identical with `gcc -O2` |
| `custom_tsc_fd2.ko` (loaded as `custom_tsc`) | srcversion EB0D7D32E7235A4FA58090E | `custom_tsc_fd2/custom_tsc.c` | 70249d8e90dd4164 | The `.ko` built from this directory has the same srcversion as the module loaded on cn. Loaded parameters: `freeze_div=100000`, `dilation=1` |
| `kvm-amd.ko` (Chronos hosts) | srcversion D1E5574C3EE1E6DB1E625B1 | linux-source-5.15.0 `5.15.0-185.195` + upstream `code/supervisor/chronos-kernel.patch` + `kvm/Kbuild` | - | The patched tree reverse-applies the upstream patch cleanly (6/6 hunks), so it holds no other change. The module built from it has the same srcversion as the module loaded on cn |
| `proxy-v3.e1a` (NR proxy, both gNBs) | 73516f17 (pins.json) | `proxy-v3/` = proxy-v3 `e1-align` 0d9c252329 | - | Built from `e1-align` by the bed build script. It links OAI v3.0.0 nFAPI static libraries (`ntn-vphy-p3` does not change `nfapi/`) |

Delay trace pin `e54d8b28` and the radio-resource bundle are in the coordination repository (`e1-shared-v1.4`), not here.
