# Deferred physical memory at a native EFI handoff

AXRM is an experimental ACPI contract between AuxOS and a cooperating
operating system. Some boot libraries can process only a small physical
memory map before their heap exists. A kexec handover can have thousands
of usable runs separated by pages owned by the previous system.

## Producer

For a native handoff with a validated unusable bitmap, the EFI producer
appends one AXRM table to a copy of the XSDT. It updates the XSDT and
RSDP checksums. The boot preflight creates the tables before asking for
the map. The formatter tries to stay below 700 descriptors, leaving
room for subsequent allocations under a 768-entry preflight limit.
Windows 10.0.28000's boot manager and OS loader keep 1024 static
descriptors before their heap exists (KB4020050's 512 is Windows 10's),
but on Warsaw a map of up to 960 ended in automatic repair, twice.

The loader needs conventional memory before ExitBootServices. Folding
every small free block into host boot services data can starve it when
RAM is fragmented. Under descriptor pressure the formatter compares the
cheapest foldable free block and the cheapest host data run beside a
matching reservation. When at most 24 free runs are left, it prefers to
defer the host data run. If no such run exists, a fold can still be
necessary. A fold requires matching attributes and contiguous host boot
services data. Blocks of 256 MiB or more are folded only when nothing
else shortens the map.

When the producer defers a run, it checks the complete run against the usable bitmap and
kexec reservations. The bootstrap descriptor covers it as reserved,
and AXRM contains its exact address and length, excluding both adjacent
reservations. EFI allocations and address gaps are never candidates.
A full table keeps the largest runs. The others stay reserved, and one
warning gives their number and size: the next OS goes without them, but
its loader still gets a map it can take.

The short map does not depend on AXRM. After a kexec handover every loader
gets the same one, whatever limit it states; without a table each run it
withholds counts as lost in that warning. The run that costs the fewest pages
for each descriptor saved goes first, and no run is too large to go. EFI
allocations cannot be left out: a map that stays above 768 descriptors
because of them is reported as an error.

`efi_axrm=0` on the AuxOS command line leaves the table out. The next OS
then has the map alone, which shows what it gets without a consumer.

## Revision 1

All integers are little endian. The ACPI checksum covers all 131112
bytes. Only the first Count records are significant.

| Offset | Bytes | Contents |
| ---: | ---: | --- |
| 0 | 36 | ACPI header, AXRM, revision 1, OEM CLSFUN, table ID AUXOSRAM |
| 36 | 4 | Count from 0 to 8192 |
| 40 | 131072 | 8192 pairs of 64-bit unsigned integers, physical address in bytes then number of 4096-byte pages |

## Consumer and validation

Use the table supplied by trusted firmware for the current boot only.
A checksum detects corruption and does not authenticate a producer.
The consumer validates the entire list before changing memory ownership.
It rejects wraparound, overlaps, empty runs, unaligned addresses and
partial intersections with current physical RAM. On a subsequent load
it skips runs already wholly online. Changes take effect immediately.
If Windows rejects a run, the driver stops and pages already accepted
stay online until reboot.

Run the offline cross-check before admitting a new firmware build. Save
the live FDT before launching the OS. After boot, capture AXRM from
GetSystemFirmwareTable and the hexadecimal .Translated physical memory
resource list before running the driver. The three artifacts must come
from one boot. The verified memory increase in KiB should equal four
times the sum of the counts. The initial EFI log may report a different
list than the final handoff because the loader also allocates memory.

These builds are experimental. Use demand start for qualification.
The firmware still needs integration testing of concurrent map readers,
failed map requests, hibernation and resume. An OS without the consumer
cannot use the deferred runs.

### Matching a measured cold boot

For qualification, the service key can contain an optional REG_QWORD
named TargetVisibleKiB. Measure Win32_OperatingSystem.TotalVisibleMemorySize
on the same hardware with the same kernel booted directly. Use this value
in KiB. Without it, the driver still requests all eligible ranges.

The driver sums live physical RAM and computes the pages required to
reach the target. It never removes memory. It rejects a non-page-aligned
or unreachable target before requesting additional pages. On a repeat
load at the target, no pages are added. The sorted AXRM list is consumed
in ascending address order, shortening the last run if needed. The
remaining pages stay offline. The registry supplies no addresses.
Reboot before changing the target after a partial run has been added.

Pass the same value to verify.py with --target-kib and the boot-time
resource list. Verify the accepted run count and KiB in the kernel
debugger and the final visible KiB independently in Windows. Recheck
the reference after changing the firmware, kernel or board memory.
