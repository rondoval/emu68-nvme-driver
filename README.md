# emu68-nvme-driver

> **Releases:** this component ships as part of the
> [emu68-driver-stack](https://github.com/rondoval/emu68-driver-stack) — the downloadable
> `.lha` and bundled documentation are published there. This repository is source-only
> and versioned via git tags.

`emu68-nvme-driver` provides `nvme.device`, an AmigaOS block-storage driver for NVMe SSDs on
Emu68 systems with PCIe: a Compute Module 4, or the external PCIe connector of a Raspberry Pi 5.

The driver is ported from the Linux 7.0 NVMe host driver and then heavily adapted to AmigaOS:
Linux blk-mq, sysfs, and kernel service layers are replaced with Amiga tasks, message ports,
Exec memory management, and an Amiga-facing block-device API.

> Warning: this is still a new driver. Data loss, corruption, and other storage failures are still
> possible. Use it at your own risk and keep current backups of anything you care about.

---

## Scope

`nvme.device` is intended as a local PCIe NVMe block driver for Emu68 systems, not as a full port
of the entire Linux NVMe subsystem.

The best-supported devices are consumer or datacenter PCIe SSDs whose active namespaces are plain
NVM block namespaces with:

- command set identifier `NVM`
- no metadata payload
- no protection information
- 512-byte, 1 KiB, 2 KiB, or 4 KiB logical block sizes

DRAM-less SSDs that advertise Host Memory Buffer can also work; the driver will attempt to
configure HMB when the controller exposes it and the requested allocation fits within the Amiga
system's available memory budget.

The following areas are intentionally outside the scope of this driver:

- NVMe over Fabrics transports other than PCIe, including TCP, RDMA, Fibre Channel, and loop
- NVMe target mode
- non-NVM command sets such as Zoned Namespace and Key-Value storage
- Linux block-layer integration such as blk-mq request queues, tag sets, and block queue policy
- sysfs, hwmon, uevents, and other Linux kernel object / filesystem reporting surfaces
- Linux ioctl-based control paths
- host multipath and ANA plumbing as implemented by the Linux NVMe subsystem
- multi-controller namespace management as implemented by the Linux NVMe subsystem

---

## Requirements

- AmigaOS 3.x running under Emu68
- PiStorm accelerator with a CM4 or a Raspberry Pi 5, and Emu68 26.0 or later
- `pcie.library` 3.0 or later in `LIBS:`, with the host-bridge module for your Pi
  (`bcm2711-pcie.hostbridge` for a CM4, `bcm2712-pcie.hostbridge` for a Pi 5), for PCIe bring-up,
  BAR assignment, and interrupt allocation
- `interrupt.library` or `gic400.library` for interrupts: Emu68 carries one of them
- an NVMe SSD on that PCIe port

For building from source you also need:

- Bebbo's m68k AmigaOS cross toolchain in `/opt/m68k-amigaos`
- a common install prefix containing the companion packages used by this driver stack
- the `mounter` submodule checked out (`git submodule update --init`)

---

## Installation

If you install from the packaged driver stack output, the relevant files are:

| File | Destination |
|---|---|
| `nvme.device` | `DEVS:` |
| `nvmeadm` | `C:` |

Runtime companion files that must already be present:

| File | Destination |
|---|---|
| `pcie.library` | `LIBS:` |
| `bcm2711-pcie.hostbridge` (CM4, Pi 4) or `bcm2712-pcie.hostbridge` (Pi 5) | `LIBS:` |

Optional, and only needed to automount non-Amiga partitions on MBR/GPT/superfloppy disks — the
driver loads these from `L:` when the dostype is not already registered in `FileSystem.resource`:

| File | Destination |
|---|---|
| `fat95` | `L:` |
| `NTFileSystem3G` | `L:` |
| `exFATFileSystem` | `L:` |

`nvme.device` is a local storage driver. It does not require a separate filesystem-specific
configuration file, but it does depend on the PCIe and interrupt libraries above being installed
first.

Copying the files is not quite enough for partitions to appear at boot: something has to load the
driver. See [Getting the driver loaded](#getting-the-driver-loaded).

### Automount

Automount and autoboot use the [`mounter`](https://github.com/rondoval/mounter) submodule (branch
`neptune-fixes`, a fork of the A4091 project's mounter), shared with the Neptune USB stack's
mass-storage class. Every probed namespace is scanned when the driver initializes:

- **RDB** partitions mount with the filesystem, handler, DOS name and environment (MaxTransfer,
  Mask, Buffers, …) their RDB carries, and boot by RDB boot priority. Only a name that collides
  with an existing device is renamed.
- **MBR, GPT and superfloppy** disks mount their FAT, NTFS and exFAT filesystems as `NVME0:`,
  `NVME1:`, … (collisions bumped), through `fat95` / `NTFileSystem3G` / `exFATFileSystem` — the
  same three recipes `massstorage.class` uses, so a drive moved between a USB enclosure and an
  NVMe slot mounts the same way. A filesystem whose handler is not installed is skipped rather
  than mounted dead. Unrecognized boot sectors are skipped. A partition flagged active is
  registered at boot priority 0, others at -1 — the same rule the RDB path follows.

The recipes driving the second case — dostype, handler file, DOS name, buffer count, MaxTransfer,
handler stack — are `NVME_*` constants in [`nvme.device/include/config.h`](nvme.device/include/config.h), so a build
can retarget them at a different filesystem.

### Virtual drives

An MBR partition of type `0x76` (primary or logical) or a GPT partition of Emu68's type
`3F82EEBC-87C9-4097-8165-89D6540557C0` holds a whole RDB disk, as on Emu68's SD card. Each one,
within the limits below, becomes a unit of a second device, `nvmevd.device`, created when the
first is found:

- **Unit numbers** are namespace unit × 10 + the partition's order among that namespace's virtual
  drives (0–9). The first virtual drive on unit 0 is `nvmevd.device` unit 0, the second unit 1;
  the first on unit 1 is unit 10. HDToolBox shows them as address 0–9, LUN = namespace unit.
- **The RDB inside** mounts and boots from there, exactly as on the SD card, with its own names
  and boot priorities. Positions count from the partition start, so a volume reads the same here
  and under Emu68; SmartFilesystem, which checks its own position, accepts it.
- **On the namespace**, a virtual drive's blocks are read-only: writes, Write Zeroes, TRIM and
  SCSI WRITE/UNMAP into them fail with `TDERR_WriteProt` (DATA PROTECT in the SCSI sense). Edit it
  through `nvmevd.device`; HDToolBox finds it with the tooltype
  `SCSI_DEVICE_NAME=nvmevd.device`. While any namespace holds one, `nvmeadm` cannot Format,
  Sanitize or delete a namespace.
- Up to ten virtual drives per namespace get a unit, each at most 2^32 blocks. One past the
  tenth, or larger, gets none and stays an ordinary, writable partition of the namespace.

### Getting the driver loaded

The mount pass runs exactly once, at the moment `nvme.device` initializes. When that happens
depends on where the driver lives:

- **Built into a custom Kickstart ROM** — the driver initializes during cold start, before DOS.
  Partitions are registered as boot nodes, so the machine can boot from the NVMe drive, and
  nothing else has to be set up. Leave `gic400.library` and Emu68's other built-in modules
  (`devicetree.resource`, `mailbox.resource`, `68040.library`, ...) out of the image: Emu68
  supplies them from its own ROM, and a second copy of one does not help.
- **Installed in `DEVS:`** — AmigaOS does not load a device driver from `DEVS:` on its own; it is
  loaded the first time something opens it. Until then the driver is not in memory and **no NVMe
  partition appears**, however correct the partition table is. Opening HDToolBox makes them show
  up, because HDToolBox opens the device — which is why a drive can look fine there and still be
  missing from Workbench after a reboot.

For a `DEVS:` installation, make something open the device on every boot. Either of these does it:

- **A `DEVS:DOSDrivers` entry** (or mountlist) for one partition, with `Device = nvme.device` and
  `Activate = 1` — the standard AmigaOS way. Starting that partition's filesystem opens the
  device, the driver loads, and its mount pass brings up every *other* partition on its own.
  Without `Activate = 1` the driver is only loaded when the entry's DOS name is first accessed.
  The mount pass leaves alone a partition that is already mounted, recognized by device, unit,
  `LowCyl` and `HighCyl` — so the entry's geometry must match what the RDB says. An entry whose
  cylinder range differs is not recognized, and the same blocks get mounted a second time under
  a renamed device.
- **One line in `S:User-Startup`**, with no mount entry at all:

  ```
  C:nvmeadm units >NIL:
  ```

  `nvmeadm units` only lists the units, but opening `nvme.device` to do so loads the driver, and
  the partitions mount right there — the volumes are available to every line that follows. Put
  it ahead of anything that uses them. Nothing has to be kept in step with the partition table.

Two consequences of the mount pass running once per boot:

- A drive that has just been partitioned (or repartitioned) in HDToolBox needs a reboot before
  the new partitions appear; they then show up unformatted, ready for `Format`.
- With the driver in `DEVS:` the machine cannot boot *from* the NVMe drive, since the driver
  itself has to be read from the boot volume first. Booting from NVMe needs the ROM build.

### Partition settings: MaxTransfer and Mask

These apply to RDB partitions, where you set them in HDToolBox; the MBR/GPT recipes already carry
suitable values.

- **MaxTransfer** — use `0x00FFFFFF` or larger. `nvme.device` imposes no transfer-size limit on its
  callers: a request bigger than one command carries (the controller's MDTS, at most 8 MiB) is
  split inside the driver. The `0x1FE00` value often recommended
  for IDE drives is not needed here and is expensive — it makes the filesystem chop every transfer
  into pieces of about 128 KB.
- **Mask** — no restriction is needed for correctness; `0x7FFFFFFE` is fine. PCIe DMA cannot reach
  Chip RAM or Fast RAM that Emu68 does not provide, and needs 64-byte-aligned buffers, but the
  driver checks every request and stages those it cannot transfer directly through a bounce
  buffer of its own.

Raw device throughput is a little over 400 MB/s depending on the drive; what a filesystem
delivers on top of that is lower and varies with the filesystem.

---

## Features

### Core driver functionality

- PCIe-attached NVMe controller discovery and initialization through `pcie.library`
- controller reset, reinitialization, and basic failure recovery
- interrupt handling through `pcie.library`'s typed multi-vector API, preferring MSI-X, then
  MSI, then INTx; with no interrupt at all, the driver polls for completions on a timer
- admin queue plus I/O queue operation adapted to the AmigaOS task model
- namespace discovery for supported NVM namespaces
- namespace filtering so only plain block namespaces are exposed as Amiga units
- support for namespaces using 512-byte, 1 KiB, 2 KiB, and 4 KiB logical block sizes
- device-specific quirk handling carried over from Linux where it is relevant to this port
- Host Memory Buffer setup for DRAM-less controllers that expose HMB capability
- automount of RDB partitions, plus FAT, NTFS and exFAT filesystems on MBR/GPT/superfloppy disks
- Emu68 virtual drives (an RDB disk inside a partition) as units of `nvmevd.device`, see
  [Virtual drives](#virtual-drives)
- can be built into a custom Kickstart ROM, so the machine can boot from an NVMe volume

### Block I/O functionality

- `CMD_READ`, `CMD_WRITE`, `TD_READ64`, `TD_WRITE64`, and newstyle 64-bit read/write commands
- `TD_FORMAT` and `TD_FORMAT64` compatibility through the normal write path
- native `NSCMD_NVME_WRITE_ZEROES` support for controller-backed zero-fill requests
- native `NSCMD_NVME_TRIM` support for explicit logical-block deallocate requests
- flush / cache synchronization
- discard / trim support through both `NSCMD_NVME_TRIM` and `HD_SCSICMD` SCSI UNMAP translation to NVMe Dataset Management
- PRP-based data transfer handling, including multi-page transfers
- internal bounce-buffer staging when the caller's buffer is not directly DMA-safe


Discard is not exposed as a standard trackdisk command. Native callers may use the
private `NSCMD_NVME_TRIM` command from `devices/nvme.h`, where `io_Data` points to an array of
`struct NVMeTrimRange` entries expressed in logical blocks of the unit's sector size. Callers that
start from byte ranges should first query `TD_GETGEOMETRY.dg_SectorSize` and convert bytes to LBAs
and block counts. The current native trim ABI accepts up to 256 ranges per request. Generic
storage clients can also use the SCSI emulation path: issue SCSI UNMAP via `HD_SCSICMD`, and the
driver translates that into NVMe Dataset Management / Deallocate.

### Controller and media diagnostics

- admin-command passthrough for userland tooling through `NSCMD_NVME_ADMIN_PASS`
- drive identity, health (SMART), logs, self-tests, firmware updates, and
  maintenance are surfaced through the bundled `nvmeadm` tool — see
  [README-nvmeadm.md](README-nvmeadm.md)

### Internal controller behavior

- asynchronous event handling for namespace-change, firmware-activation, SMART/error, and persistent-error notifications

Async Event Notification is used internally by the driver. Namespace-change notices trigger a
rescan, firmware-activation notices trigger the reset path, and persistent internal error events
trigger controller recovery. This is support for NVMe AEN handling inside the driver, not a broad
AmigaOS event-notification API.

---

## Limitations

The following areas are not currently implemented in `nvme.device`:

- I/O passthrough through `NSCMD_NVME_IO_PASS`
- metadata-buffer handling in the public passthrough ABI
- admin passthrough with more than 8 KiB of data in one command (`NVME_PASSTHRU_MAX_BYTES`): it fails
  with `IOERR_BADLENGTH`
- protection information data paths
- Controller Memory Buffer queue placement and related CMB optimizations
- the broader Linux timeout and error-recovery machinery beyond the Amiga-specific restart model

Namespaces are intentionally not exposed as Amiga block units when any of the following is true:

- the namespace command set is not `NVM`
- the active LBA format carries metadata
- the namespace uses protection information
- the active logical block size is outside 512-byte through 4 KiB support

That means drives whose namespaces are formatted for metadata, end-to-end protection, Zoned
Namespace operation, Key-Value storage, or other non-plain-block formats may still enumerate at the
controller level, but those namespaces will not be exposed as usable Amiga storage units.

---

## Planned features

These are under consideration rather than committed; none is required for the driver to function,
and there is no fixed timeline:

- **Controller Memory Buffer (CMB) queue placement** — placing the I/O submission queue in
  controller-side memory.
- **Shadow Doorbell Buffer** — when the controller advertises Doorbell Buffer Config support
  (`OACS.DBBUF`), keep shadow doorbell and event-index buffers in host memory so most MMIO
  doorbell writes (costly on the PiStorm PCIe path) can be elided. Only effective on controllers
  that support it; `nvmeadm identify` reports whether a given drive does.
- **`nvmeadm` namespace management** — `create-ns` / `delete-ns` / `attach-ns` / `detach-ns`, so
  drives can be repartitioned at the namespace level from AmigaOS.

The broader machinery intentionally left out of scope (NVMe over Fabrics, target mode, non-NVM
command sets) is not on this list and is not planned.

---

## Included Tools

Two CLI tools are built and installed with the component:

- `nvmeadm` is the release-facing administration and diagnostics utility — drive
  identification, health reporting, logs, self-tests, firmware updates, and
  maintenance (format, sanitize). See [README-nvmeadm.md](README-nvmeadm.md) for
  the full user guide.
- `nvmeinfo` is a lower-level helper and development tool for passthrough-oriented
  inspection.

The `nvmeadm` subcommand surface is intentionally narrower than Linux `nvme-cli`:
the goal is the most useful local diagnostics first, without inventing new driver
ABI just for userland reporting.

---

## Building

Build the component standalone against a populated install prefix:

```sh
cmake -S . -B build \
  -DCMAKE_TOOLCHAIN_FILE=cmake/toolchain.cmake \
  -DCMAKE_PREFIX_PATH=/path/to/emu68-driver-stack/install
cmake --build build
cmake --install build
```

From the superbuild root, the usual validation target is:

```sh
cmake --build build --target emu68-nvme-driver
```

Debug backend: append `-DEMU68_DEBUG_BACKEND=serial` (default `pistorm` | `serial` | `off`) — selected stack-wide via `emu68-common`. `pistorm` writes to Emu68's debug port; `serial` routes to the AmigaOS serial console (`debug.lib`, not ROM-able); `off` compiles debug out. Verbosity is `-DEMU68_TIER` (`off` | `profile` | `debug` | `trace`, default `debug`); the `mounter` submodule's automount diagnostics follow it too — its error/status output appears at `debug` tier, its per-step tracing only at `trace`.

Cache ops: DMA cache maintenance emits Emu68's private LINE-F range opcode inline. Append `-DEMU68_FORCE_LVO_CACHE_OPS=ON` to route it through the exec `CachePreDMA` / `CachePostDMA` LVOs instead, which is needed when running against an Emu68 build that lacks the opcode.

The install step places `nvme.device` in `DEVS:` and the utilities in `C:` inside the install
tree produced by the driver stack.

Host tests of the driver's own sources, without an Amiga: `tests/run.sh host`, see
[tests/README.md](tests/README.md).

---

## Notes On Design

This driver is a Linux port, but it is not a Linux compatibility layer pretending to be a full
kernel NVMe subsystem. The transport, queueing, interrupt, and memory-management pieces have been
reshaped around AmigaOS constraints:

- controller work is driven by Amiga tasks and message ports rather than Linux workqueues and blk-mq
- DMA-capable buffers use the common Emu68 allocation helpers, and the drive gets their addresses
  with the DMA offset that `pcie.library` reports, 0 on today's machines
- PCIe access and interrupt allocation go through `pcie.library`
- user-facing diagnostics are exposed through Amiga device commands and small CLI tools, not sysfs

That keeps the code close enough to Linux to reuse mature NVMe logic where it helps, while still
behaving like an AmigaOS driver package.

## Licence

nvme.device and its tools are under the GNU General Public License, version 2
(see [LICENSE](LICENSE)); the per-file SPDX headers are authoritative.

nvme.device links the [`mounter`](https://github.com/rondoval/mounter)
submodule (`nvme.device/mounter`), which is under the 2-clause BSD licence (see
its LICENSE). Its notice follows, as binaries must carry it:

```text
Copyright (c) 2021-2022, Toni Wilen
Copyright (c) 2022-2023, Stefan Reinauer and Chris Hooper (legacy.h)
Copyright (c) 2026, rondoval

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

1. Redistributions of source code must retain the above copyright notice, this
   list of conditions and the following disclaimer.

2. Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
```
