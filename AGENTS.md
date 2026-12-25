# emu68-nvme-driver

Notes for work on the `nvme.device` driver. Paths without a link are relative to `nvme.device/`.

## What this is

`nvme.device` is the AmigaOS block-storage driver for PCIe NVMe SSDs on PiStorm/Emu68 (Pi 4B/CM4). Its protocol core was ported from the Linux 7.0 NVMe host driver onto the AmigaOS model: Exec tasks/message ports instead of blk-mq/workqueues, `pcie.library` for PCIe, `gic400.library` for MSI, `emu68-common` DMA pools instead of the Linux DMA API.

Exec units map 1:1 to NVMe **namespaces** — a two-namespace drive is two units sharing one controller.

The `pci.c` harvest inventory and the open backlog: [`README-internal.md`](nvme.device/src/nvme/README-internal.md) (local only, gitignored — not shipped). User-facing docs: [`README.md`](README.md), [`README-nvmeadm.md`](README-nvmeadm.md), [`RELEASE-NOTES.md`](RELEASE-NOTES.md).

## Build

From the stack root, only through the container wrapper: `scripts/docker-build.sh --target emu68-nvme-driver` (CMake target `nvme.device`, installs to `DEVS:`; flags and sources in [`CMakeLists.txt`](nvme.device/CMakeLists.txt)). It builds the test programs too. Debug defines come via `emu68_debug_definitions()` (sink `EMU68_DEBUG_BACKEND`, tier `EMU68_TIER`) — see emu68-common; the same `CMakeLists.txt` maps the tier onto the `mounter` submodule's own `MOUNTER_LOG`/`MOUNTER_TRACE` switches. ROM-able, asserted at link time by `emu68_module_layout()`'s layout script. **Always build after C edits and confirm 0 errors / 0 warnings before reporting done.**

## Tests

`tests/run.sh host` runs the driver's own sources under vamos: half a minute, no Amiga ([`tests/README.md`](tests/README.md)). Run it after a change to anything that hands the drive an address; a new such place gets a case in `tests/logic/dma.c`.

## Addresses for the drive

- **Every address the drive gets goes through `nvme_bus_addr()`** ([`nvme_ctrl.h`](nvme.device/include/nvme/nvme_ctrl.h)): a queue's base, a PRP entry, a list pointer, the Host Memory Buffer. It adds `ctrl->dma_offset`, which `hw_init()` asks `pcie.library` for once per controller start (`PRM_DMAOffset`; an old library leaves the 0). `nvme_ram_ptr()` is the way back. The offset is 0 on every present machine, so a place that forgets it works everywhere but in the tests. The rule: R5 and R6 in `docs/devicetree-contract.md` of emu68-driver-stack; the tag: section 10 of `emu68-pcie-library`'s `developer-guide.md`.
- **Which RAM the drive reaches** comes with the offset (`PRM_DMAWindow`; an old library leaves all of it). `hw_init()` drops the other blocks from `ctrl->dma_ctx`, by which `dmaPool` and `nvme_needs_bounce()` go: no other place has to know the window.
- The offset is a multiple of the page size, so page arithmetic gives the same on both sides. Bus addresses are `bus_addr_t`, 64 bits: a transfer may cross 4 GiB on the bus.
- **What the drive reads or writes comes from `ctrl->dmaPool`,** or was checked with `nvme_needs_bounce()`; never from a stack or `metaPool`, which can be in RAM the drive does not reach.
- **An admin command has PRP1 and PRP2 alone,** so its data may touch two pages (`nvme_stage_admin_prps()`). Passthrough refuses more than `NVME_PASSTHRU_MAX_BYTES` (8192) and copies a buffer that touches three. From the third page on the drive would take PRP2 for a list (NVMe Base 2.1 §4.1.1).
- `build_prps()` runs for every I/O: the offset is added once, before the loop over the entries. Compare its disassembly after a change.

## Source layout

**Device layer (`src/`)** — the AmigaOS wrapper: `device*.c` (Open/Close/Expunge/`BeginIO`/`AbortIO`), [`unit.c`](nvme.device/src/unit.c) (open/close = refcount bump; controller bringup is at probe time), [`unit_task.c`](nvme.device/src/unit_task.c) (per-controller task: drains completions, watchdog, reset, AEN handling), [`admin_task.c`](nvme.device/src/admin_task.c) (AdminWorker: passthrough messages, and the `enum nvme_admin_work` jobs asked for with `nvme_admin_queue()`: scan, firmware activation, Ctrl-Amiga-Amiga shutdown, drive clock), [`irq.c`](nvme.device/src/irq.c) (MSI handler), `unit_commands*.c` (trackdisk/NSCMD/SCSI-emulation dispatch), `mounter/mount/mounter.c` (RDB automount, the A4091 `mounter` fork).

**NVMe core (`src/nvme/`)** — the ported protocol, one file per subsystem: `nvme_probe.c` (discovery/bringup, one `NVMeUnit` per namespace), `nvme_ctrl.c` (lifecycle/registers/state machine), `nvme_admin.c` (queue setup, enable/disable, reset), `nvme_queue.c` (SQ/CQ rings, doorbells, watchdog), `nvme_io.c` (I/O submission, PRPs, sync-waiter idiom), `nvme_completion.c` (CQE disposition), `nvme_identify.c`/`nvme_scan.c` (Identify + namespace scan), `nvme_passthru.c` (admin passthrough), `nvme_fw.c`/`nvme_hmb.c`/`nvme_aen.c`/`nvme_quirks.c`/`nvme_constants.c` (firmware, Host Memory Buffer, async events, quirks, status strings), `kcompat.c` + [`kcompat.h`](nvme.device/include/nvme/kcompat.h) (the Linux-API shim — shim new unported Linux calls here).

Headers: `include/devices/nvme.h` (public passthrough ABI) and `include/nvme/nvme_defs.h` (spec defs), both installed; private internals in [`device.h`](nvme.device/include/device.h), `nvme/kcompat.h`, `nvme/nvme_io.h`, `nvme/nvme_completion.h`.

## `pci.c` is NOT part of the driver

[`pci.c`](nvme.device/src/nvme/pci.c) is the original Linux PCIe transport, kept verbatim as a read-only reference quarry — not in the build, never compiled into `nvme.device`. Its logic was reimplemented across `nvme_admin.c`, `nvme_queue.c`, `nvme_io.c`, `nvme_probe.c`, and [`irq.c`](nvme.device/src/irq.c). Editing `pci.c` does nothing to the driver — consult it only when harvesting more reference logic. Per-function harvest verdict + deletion plan: `README-internal.md`.

## Harvesting more from the Linux source

The upstream source (Linux 7.0.1, `drivers/nvme/host/`) is kept as a local reference checkout outside this repo — reference only, not buildable here (objtool needs `libelf-dev`). Port additional logic into the matching `src/nvme/` file and shim any new Linux calls in `kcompat.h`.
