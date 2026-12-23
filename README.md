# freetnu-nvidia

The driver for NVIDIA GPUs of [FreeTNU](https://github.com/tnuproject/freetnu),
whose kernel is written in Rust. FreeTNU has this repository as the submodule
`kernel/compat/nvidia` and makes two driver images of it: `nvidia.kmod` and
`nvidia-modeset.kmod`.

| Directory | What it is |
|---|---|
| `src/` | the part of NVIDIA's [open kernel modules](https://github.com/NVIDIA/open-gpu-kernel-modules) that does not depend on an operating system, unchanged; only the files the build reads |
| `kernel-open/` | headers of the interface between them, and the list of settings |
| `freetnu/` | FreeTNU's own part: what NVIDIA's code asks of a system (memory, locks, threads, interrupts, PCI), the devices `/dev/nvidia*` |

GTX 16, RTX 20 and later (Turing and newer): they run NVIDIA's GSP firmware,
which comes with the packages `nvidia-firmware` and `nvidia-driver` of
[universev2](https://github.com/tnuproject/universev2) and must have the
version in `version.mk`.

This is not built alone. In a checkout of FreeTNU: `git submodule update
--init && make kernel kmods`.

## Licences

NVIDIA's files are used under the MIT licence (see [COPYING](COPYING) and the
top of each file). `freetnu/` is under the MIT licence too.
