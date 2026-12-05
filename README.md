# tape-macos

`tape` is a command-line tool for SAS and Fibre Channel tape drives on Apple silicon Macs.
It discovers drives through macOS's SCSI task interface and selects the matching DriverKit
controller. Both drivers have been tested on an M4 Pro running macOS 26 with a Thunderbolt
PCIe enclosure and a directly attached LTO‑6 drive.

| Adapter | Tested drive | Tape operations |
| --- | --- | --- |
| LSI SAS 9207-4i4e (SAS2308), builds 6, 8 and 16 | IBM HH LTO Gen 6, scratch LTO‑5 | Fixed- and variable-block reads, streaming writes, filemarks, positioning, verified single-record append and safe-disconnect under load |
| QLogic QLE2560, version 0.19.0 | HP Ultrium 6-SCSI, firmware 25LS, 8 Gb Fibre Channel | Variable-block streaming reads and writes, filemarks, positioning, tape health and diagnostics |

The SAS driver matches PCI `1000:0087`, subsystem `1000:3030`. The FC driver matches
`1077:2532`, subsystem `1077:015c`. Both support software safe-disconnect and reconnect.
These are experimental drivers. Use scratch media when evaluating writes. See the
[SAS2308 driver guide](sas2308/README.md) and [QLE2560 compatibility notes](docs/limitations.md).

## SAS2308 streaming benchmark

On the M4 Pro and IBM HH LTO Gen 6 (firmware K4M1), each build appended 64 GiB from
`/dev/urandom` at end of data on the same scratch LTO‑5 cartridge. Each run used one
streaming write with 8 MiB records, then one streaming read from the saved starting
position. Write timing includes the terminating filemark. Read timing includes SHA‑256
hashing. Both runs returned exactly 68,719,476,736 bytes and matched their source hashes.

| Pass | Build 6 (MiB/s) | Build 8 (MiB/s) | Throughput change | Build 8 elapsed |
| --- | ---: | ---: | ---: | ---: |
| Write | 116.29 | 114.93 | -1.17% | 570.23 s |
| Read | 123.13 | 123.35 | +0.18% | 531.29 s |

Build 8 used the unified `tape` tool from commit `6670a2f`.
Its source and readback SHA‑256 was
`d7c3e19c5754ee97e201f63e053b1011cd3cec96b2e2d557ce6377dc28afe5f1`.
Separate build 8 hardware checks covered interrupts, filemark spacing, software
reconnect and recovery after a timed-out seek.

## SAS2308 build 16 safe-disconnect

Build 16 flushes the selected tape LUN first, even when the driver has recorded no writes
to it. The disconnect deadline starts when the driver accepts the request and includes time
spent waiting for earlier I/O. On the M4 Pro, the IBM HH LTO Gen 6 produced these results
with the scratch LTO‑5 cartridge on LUN 0.

| Hardware test | Result |
| --- | --- |
| Disconnect with no outstanding I/O | The driver reported a clean disconnect in 3 ms. Software reconnect succeeded. |
| Disconnect with 12 writes outstanding | The driver spent 182 ms waiting in the queue and completed the disconnect in 6.070 s total. The drive acknowledged all twelve 4 MiB records. |
| Readback after software reconnect | All 48 MiB matched byte for byte, in order, at logical objects 159489 through 159500. |
| 30 ms disconnect timeout with 12 reads outstanding | The caller received a timeout after 30 ms. The drive remained ready, and the test restored partition 0 to end of data at object 159501. |

The cable stayed connected throughout the build 16 tests. [Hardware test instructions](sas2308/README.md#tape-tools-and-hardware-tests)

## Build and use the unified CLI

From the root of this repository on a Mac with Xcode installed, run:

```sh
make
build/tape --help
build/tape list
build/tape status
build/tape position
```

Install and activate the driver for your adapter before running `list`. Each row shows the
registry ID, adapter and drive model. With one drive connected, commands select it
automatically. With multiple drives, pass the ID reported by `list`, for example
`build/tape --device ID status`. IDs can change when hardware reattaches.

`read` streams from the current position through the next filemark or end of data.
Redirect binary output to a file. `rewind` and `seek OBJECT` change tape position.
For a software cycle, run `build/tape safe-disconnect` and wait for success, then run
`build/tape reconnect` and check `build/tape status` before resuming tape I/O.

### Writing to scratch media

On either adapter, `tape write` streams stdin at the current position and ends the file
with one synchronous filemark. Writing before end of data can replace later files.
To append a file and read it back, run:

```sh
tape eod
tape position              # Save partition and object before writing.
tape write < archive.tar
tape seek OBJECT           # Use the object printed above.
tape read > restored.tar
shasum -a 256 archive.tar restored.tar
```

`filemark N` writes N marks, `flush` writes zero marks to commit buffered data, and
`fsf`, `bsf`, `fsr` and `bsr` space by files or records. Use `limits` to inspect
the drive's record size range. Streaming defaults to 8 MiB records and accepts a
short final record. `--block-size BYTES` overrides the default.

The SAS-only `append-record FILE` command appends and verifies one record. It is
intended for individual record tests. [SAS2308 commands and tests](sas2308/README.md)

Unexpected removal during writing can leave an incomplete backup. Neither driver
automatically replays a failed write. Verify the data after recovery.

## Build, sign and activate a driver

Driver builds require full Xcode with the DriverKit and SCSIControllerDriverKit SDKs.
The projects target macOS 26 and DriverKit 25.5. To build both unsigned apps:

```sh
/bin/sh scripts/build.sh
make -C sas2308 all
```

For hardware use, open the project for the adapter in Xcode. Select your development
team for the app and extension targets, and use App IDs and provisioning profiles
with the required entitlements. The app needs system-extension installation. The
extension needs DriverKit, PCI transport and SCSI controller access. The development
PCI entitlement is broader than the hardware match.

| Adapter | Xcode project | App scheme | App and extension identifiers |
| --- | --- | --- | --- |
| QLE2560 | [QLE2560Driver.xcodeproj](QLE2560Driver.xcodeproj) | `QLE2560DriverApp` | `org.iiyume.qle2560`, `org.iiyume.qle2560.driver` |
| SAS2308 | [SAS2308Driver.xcodeproj](sas2308/SAS2308Driver.xcodeproj) | `SAS2308DriverApp` | `org.iiyume.sas2308`, `org.iiyume.sas2308.driver` |

If you change the extension identifier, update the containing app's activation request
to match. Install the signed app in `/Applications`, activate the extension in the app and
approve it in macOS. Power on the drive before attaching the adapter. Confirm that
`build/tape list` displays the drive. Both standalone tools, `qle-tape` and `sas-tape`,
also build with their respective drivers.

## Tests

Run `make test` with Python 3 and ripgrep installed. It exercises unified CLI routing
and the driver protocol and transport suites, including simulated DMA replies, discovery,
timeouts and shutdown. The QLE build verifies its pinned firmware hash. The test command
runs locally without tape hardware. The [SAS2308 guide](sas2308/README.md) includes
separate commands for testing readback and reconnect on a real cartridge.

## License and provenance

Driver and CLI code are licensed under [GPL-2.0-only](LICENSE). See the
[QLE2560 reference sources](references/upstream/SOURCE.txt) and
[SAS2308 source notes](sas2308/README.md#source). The SAS2308 uses on-card firmware.
The QLogic firmware is separately licensed for QLogic-authorized products. Its
[license](firmware/LICENCE.qla2xxx) and [provenance](firmware/SOURCE.txt) are included
in the QLE2560 app.
