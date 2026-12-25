# nvme.device test suite

Host tests: the driver's own sources, built as m68k programs and run under vamos. They touch no
register and need no Amiga. What only hardware shows (the drive itself, interrupts, caches, speed)
is not covered here.

```sh
tests/run.sh host                 # everything, half a minute
tests/run.sh host -k passthrough  # pytest options go through
```

The suite builds on the stack's common test harness (emu68-common's `testing/README.md`), which it takes
from the stack's install tree, so build this component first, from the root of the stack:
`scripts/docker-build.sh --target emu68-nvme-driver`. It also needs vamos. The first run makes
`tests/.venv`. For a build in other folders set `EMU68_TESTING` to `<install dir>/share/emu68-testing`
and give `--build-dir` and `--install-dir`.

| Part | What it covers |
|---|---|
| `logic/dma.c`, `test_dma.py` | `LogicDma`: every address the drive gets, from the queues to the Host Memory Buffer |
| `logic/start.c`, `test_start.py` | `LogicStart`: what a controller's start asks of `pcie.library`, on a fake of it |
| `logic/drive.c` | The drive that `LogicDma` runs against |
| `logic/execmem.c` | What the harness's fake Exec lacks: `Allocate()`, signals, and a check of the address of each cache operation |
| `logic/stubs.c` | Driver functions a program does not build |
| `gates/` | Kernel-doc and complexity of the programs; no peripheral address written into the component's source |

**The drive has a drive's knowledge.** It gets its registers and the distance between the bus and the
68k's RAM from the test, never from the driver. It takes the commands from the rings, follows the PRP
entries and lists as the NVMe Base Specification 2.1 says (4.1.1, 4.3.1), moves the data and posts the
completions. An address that lacks the offset leads it to no RAM, and the test fails with `strays`.

**The offsets** are 0, as on today's machines, one below 4 GiB, one past 32 bits, and one that puts the
4 GiB boundary inside a transfer. Every test of `test_dma.py` runs with each.

**The place `far`** is a range of addresses with no memory behind it, for transfers larger than vamos's
8 MiB. The drive compares addresses there and moves nothing.

**A step after another shows what is left behind:** `held` is what the driver holds of its DMA pool, and
goes back to the value before the step.
