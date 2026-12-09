# Ledger format 1

This page is the normative description of the bytes CHRONOS writes. It is
written against `include/chronos/ledger/segment.hpp` and
`src/ledger/segment.cpp`; the constants quoted here are the ones the code
compiles in, not a paraphrase.

All integers are **little-endian**. All lengths are in bytes unless stated.

## Whole-file layout

```text
+----------------------+  offset 0
| file header          |  64 B
+----------------------+
| label                |  label_length B
+----------------------+
| clock table          |  clock_count records
+----------------------+
| block 0              |  16 B header + payload
| block 1              |
| ...                  |
+----------------------+
| index                |  8 B + 24 B x block_count
+----------------------+
| footer               |  32 B
+----------------------+
```

A file without a valid footer is reported as `truncated`, never as complete.

## File header (64 B)

| Offset | Size | Field | Value |
| --- | --- | --- | --- |
| 0 | 8 | `magic` | `0x01534F4E4F524843` — ASCII `CHRONOS` followed by `\x01` |
| 8 | 4 | `version` | `1` (`kLedgerFormatVersion`) |
| 12 | 4 | `header_bytes` | `64` |
| 16 | 8 | `segment_id` | unique per segment; defaults to creation time in ns |
| 24 | 8 | `created_ns` | signed, ns since the Unix epoch |
| 32 | 2 | `clock_count` | number of clock-domain records that follow |
| 34 | 2 | reserved | `0` |
| 36 | 4 | `label_length` | bytes of label text after the header |
| 40 | 8 | reserved | `0` |
| 48 | 4 | `header_crc` | CRC-32 of bytes 0..47 |
| 52 | 4 | reserved | `0` |
| 56 | 8 | reserved | `0` |

The CRC covers exactly the first 48 bytes, so a reader can validate the header
before trusting any length field in it.

## Clock table

One record per domain, in the order the writer registered them:

| Size | Field |
| --- | --- |
| 2 | `domain_id` |
| 2 | `name_length` |
| n | `name` (UTF-8, not NUL-terminated) |
| 8 | `resolution_ns` |
| 8 | `base_uncertainty_ns` |
| 4 | `calibration_count` |
| 56 × count | calibration records |

Fixed part: 24 B plus the name. Each calibration record is exactly 56 B:

| Size | Field |
| --- | --- |
| 4 | `id` |
| 8 | `anchor_ticks` |
| 8 | `anchor_ref_ns` |
| 8 | `drift_ppb` |
| 8 | `uncertainty_ns` |
| 8 | `valid_for_ns` |
| 8 | `extrapolation_ppb` |
| 4 | reserved (`0`) |

Clock calibration travels **inside the trace** so the trace is interpretable on
a machine that never saw the capture host.

## Blocks

```text
+----------------+----------------+----------------+----------------+
| magic  u32     | bytes  u32     | events u32     | crc32  u32     |
+----------------+----------------+----------------+----------------+
| payload: `events` event records, back to back
```

- `magic` is `0x4B4C4243` (`CBLK`).
- `bytes` is the payload size, excluding the 16-byte header.
- `crc32` is the CRC-32 of the payload only.
- Limits: payload ≤ `kMaxBlockBytes` = 16 MiB, `events` ≤ `kMaxBlockEvents` =
  65536. A reader rejects any block header outside these bounds *before*
  allocating, because the length field is attacker- and corruption-controlled.

A block is the unit of integrity and of recovery: it is read whole or reported
unread, and the scan stops at the first bad one.

## Event record

Fixed part 60 B (`kEventFixedBytes`), then `payload_size` bytes of payload:

| Size | Field | Notes |
| --- | --- | --- |
| 8 | `id` | monotone within the segment; assigned by the writer |
| 4 | `stream` | sequence numbers are per stream |
| 4 | `source` | venue or process id |
| 8 | `source_sequence` | `0xFF..FF` (`kNoSequence`) when the feed does not number |
| 4 | `schema` | `SchemaId`; `0` = none |
| 4 | `payload_size` | ≤ `kMaxPayloadBytes` = 4096 |
| 8 | `payload_hash` | FNV-1a 64 of the payload |
| 4 | `quality` | `Quality` bit flags |
| 2 | `clock_domain` | index into the clock table |
| 2 | reserved | `0` |
| 4 | `calibration_id` | calibration current at capture |
| 8 | `raw_ticks` | signed raw stamp in the domain's ticks |

`TimeInterval` is **not** stored. It is derived at read time from `raw_ticks`,
`clock_domain` and the calibration history, so a trace can be re-interpreted
under corrected calibration without rewriting a byte.

## Index

After the last block:

```text
magic  u32 = 0x58444E43 ("CNDX")
count  u32 = number of entries
count x {
  first_event_id  u64
  block_offset    u64   absolute file offset of the block header
  block_bytes     u32   payload bytes
  event_count     u32
}
```

Entry size is 24 B. The index exists for seeking; a sequential scan does not
require it, which is why a missing index (footer-less file) still yields the
events that survived.

## Footer (32 B)

| Size | Field |
| --- | --- |
| 4 | `magic` = `0x444E4543` (`CEND`) |
| 4 | `version` = 1 |
| 8 | `event_count` |
| 8 | `block_count` |
| 4 | `index_count` |
| 4 | `crc32` of the preceding 28 bytes |

## Checksums

- **CRC-32**: IEEE 802.3 polynomial `0xEDB88320` (reflected `0x04C11DB7`),
  init and final XOR `0xFFFFFFFF`. The standard check value holds:
  `crc32("123456789") == 0xCBF43926`. Used for accidental-corruption
  detection, not as a security primitive.
- **FNV-1a 64**: offsets `0xCBF29CE484222325`, prime `0x100000001B3`. Used for
  payload hashes, fingerprints and digests.

Neither is a MAC. A trace is evidence of what was recorded, not proof against
an adversary who can rewrite the file.

## Schema identifiers

| Id | Name | Id | Name |
| --- | --- | --- | --- |
| 0 | `none` | 6 | `order_ack` |
| 1 | `book_add` | 7 | `order_fill` |
| 2 | `book_update` | 8 | `order_cancel` |
| 3 | `book_delete` | 9 | `order_cancel_ack` |
| 4 | `trade` | 10 | `decision` |
| 5 | `order_new` | 11 | `timer` |

Ids at and above `0x80000000` are reserved for vendor schemas. The ledger stores
the id as an opaque integer, so a third-party schema needs no format change.

## Compatibility

Any change to a field offset, size, or the meaning of a field requires bumping
`kLedgerFormatVersion`. A reader that meets a newer version returns
`Status::unsupported` and the CLI exits 4; it never guesses at a layout it does
not know.
