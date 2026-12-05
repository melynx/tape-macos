# SAS2308 tape driver for macOS

Experimental arm64 DriverKit SCSI controller for the LSI SAS 9207-4i4e
(PCI 1000:0087, subsystem 1000:3030) in a Thunderbolt PCIe enclosure.
The controller discovers one directly attached SSP tape target and remembers its
SAS address across reconnects. Build 7 repeats discovery if the drive powers on
after the controller attaches. It qualifies additional logical units with
INQUIRY before accepting tape I/O on them. The physical test drive uses LUN 0.

The extension uses MPI2 IOC Facts and IOC Init, MPI2 request and reply rings,
Port Enable, SAS Device Page 0 and SCSI INQUIRY. macOS receives a tape target
with up to 32 framework requests. The worker submits tape commands in order
with one data request on the wire and a separate firmware request slot for recovery.
Build 8 uses reply interrupts when macOS provides an edge-triggered source and
checks the ring on a timer if an interrupt is unavailable or missed. The SCSI transport supports reads, positioning,
streaming WRITE(6), synchronous WRITE FILEMARKS(6), EOD spacing, unload,
and MODE SELECT(6) for block mode. Each write transfers one tape record.

## Build and test

Run `make test all` on an Apple silicon Mac with Xcode and the DriverKit SDK.
The build targets macOS 26 / DriverKit 25.5. The tests simulate firmware handshakes,
discovery, request and reply frames, SCSI status and autosense, a bad reply address,
timeouts, write direction and length checks, and rejection of unsupported commands.

For a hardware build select the SAS2308DriverApp scheme in Xcode. Both targets
need signing by the development team. The containing app ID is
`org.iiyume.sas2308` with system-extension installation. The extension ID
is `org.iiyume.sas2308.driver` with DriverKit, PCI transport, and SCSI controller
capabilities. Install the signed containing app in Applications, activate the
extension and approve it in macOS. Check attachment with `build/sas-tape list`.

## Tape tools and hardware tests

The [combined tape CLI](../README.md) detects drives on either SAS2308 or QLE2560.
Run `tape list` with the installed tool to see each drive and its adapter.
With build 6 attached, use the unified `tape write` to stream a file and write
its terminating filemark. `tape eod` positions for append. `tape position`
reports the logical object needed for readback with `tape seek OBJECT` and
`tape read`. The unified tool also supports spacing, flush, limits, inquiry,
TapeAlert and log pages.

The CLI source lives in `tools/sas-tape.cpp`. Build it with
`make build/sas-tape` and run `build/sas-tape --help` from this directory.
The QLE2560 project uses the same layout for `tools/qle-tape.cpp` and
`build/qle-tape`. The signed apps in `/Applications` manage driver activation.

`status` checks drive readiness. `position` reports the partition and logical
object. `seek OBJECT` locates and verifies a logical object in the current
partition. These commands use the same names as the QLE2560 CLI.

Run the hardware test in `scripts/` with a known record and its reference file.
It verifies the bytes before and after a software cycle and checks that ordinary
SCSI I/O fails while disconnected. To append one new record at end of data,
use the second form with a scratch cartridge.

```sh
python3 scripts/test-reconnect.py --object OBJECT reference.bin
python3 scripts/test-reconnect.py --append reference.bin
```

To test disconnect under load, use a scratch cartridge in variable-block mode.
Run the following from the `sas2308` directory, using the numeric ID from
`tape list` and the logical object from `tape position` after `tape eod`.

```sh
make build/disconnect-load
build/disconnect-load --scratch DEVICE_ID EXPECTED_EOD_OBJECT
```

The test checks the partition and EOD before submitting twelve random 4 MiB
records and a disconnect on one exclusive session. It records acknowledgements,
checks that ordinary I/O fails while offline, reconnects in software and compares
each record byte for byte. It leaves the tape at EOD without adding a filemark.

After this test, `build/disconnect-load --read-timeout DEVICE_ID NEW_EOD_OBJECT`
queues reads of the same twelve records ahead of a disconnect with a 30 ms
timeout. It records the control completion time separately from the data
callbacks, checks drive readiness and returns to the same EOD.

## Read a tape

The CLI discovers sequential-access devices under SAS2308Driver. Reading and
rewinding change the current position. The reader queries the current block mode
and supports fixed and variable records up to 8 MiB.

```sh
build/sas-tape list
build/sas-tape rewind
build/sas-tape read-record > first-record.bin
file first-record.bin
```

`read-file` streams from the current position through the next filemark or
end of data. For a tape identified as a tar archive, rewind, then run
`build/sas-tape read-file | tar -tf -` to list names. LTFS and proprietary
backup formats require their own index readers. A failed transfer is never
replayed. If the controller times out it closes the PCI session. Use
`build/sas-tape reconnect` to rediscover the target before continuing.

## Disconnect and reconnect with the cable attached

With build 5 or later attached, finish the current tape operation and run
`build/sas-tape safe-disconnect`. The command takes exclusive access, flushes
any outstanding writes with a synchronous zero-filemark command, disables PCI
bus mastering, and closes the PCI session. Wait for a successful exit before
planned removal. On a flush failure the command reports failure.

Leave the cable attached and run `build/sas-tape reconnect` to reopen the
controller and rediscover the tape drive at its original SAS address. The
control endpoint stays visible in `list` while offline. Ordinary tape commands
resume after reconnect. Neither command positions the tape.

## Shutdown and recovery

Software disconnect starts a single deadline when the
driver admits the request. Previously admitted I/O, synchronous flushes and the
PCI shutdown share 60 seconds, or the caller's timeout if shorter. The driver
rejects later I/O while the disconnect is pending. It flushes the selected tape
LUN even if this driver instance saw no writes, and flushes every other dirty
LUN once. The selected LUN is flushed first. A failed flush or expired deadline
makes the disconnect fail. Build 16 times out the control independently. An
already-issued SCSI command keeps its DMA mapping until completion or its normal
error recovery. A flush that finishes after the deadline cannot close the adapter.

Sleep and stop use their own ten-second deadline. The driver logs flush
failures and fences controller DMA during forced shutdown.

A timed-out SCSI I/O first gets an MPI2 abort when the IOC has a high-priority
credit. Both the management response and original completion must retire before
the data buffer can be reused. On missing or malformed replies the driver fences
the controller. Subsequent inquiry or readiness probes can rediscover the same
SAS address. The driver also handles framework abort, abort-set, clear-set,
clear ACA, logical-unit reset and target reset requests.

## Append and verify one record

`build/sas-tape append-record FILE` appends one record at the end of data in
the current partition. It checks write protection and block mode, holds
exclusive drive access, flushes buffered data, locates the saved logical
object, and compares the readback byte-for-byte with the file. It creates no
filemark. The file must contain 1 byte to 8 MiB and, in fixed-block mode,
exactly one drive block. After a successful verification the tape is positioned
after the new record. A failure after submission may leave the record on tape.

## Source

GPL-2.0-only. DriverKit packaging, DMA allocation, and SCSI task access are
adapted from the QLE2560 project at the repository root. The MPI2 reference was FreeBSD
[releng/14.3 mps](https://github.com/freebsd/freebsd-src/tree/releng/14.3/sys/dev/mps),
including its Broadcom MPI2 definitions. The SAS2308 uses on-card firmware.
