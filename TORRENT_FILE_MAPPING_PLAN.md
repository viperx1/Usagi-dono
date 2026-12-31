# Torrent File Mapping Plan

## Goal

When a local file is hashed, map it to every `.torrent` whose content matches
and attach the full raw `.torrent` bytes to that file's `local_files` entry.
If the file appears in multiple matching torrents, all of them are stored.

The mapping must be content-based. The local filename does not have to match the
torrent's filename or path.

## Scope

In scope:

- Parse v1, v2 (BEP 52), and hybrid `.torrent` files.
- Match a local file against single-file and multi-file torrents.
- Store the full raw `.torrent` bytes plus mapping metadata for every matching
  torrent, attached to the matching `local_files` row.
- Compute torrent hashes in the same sequential file read as ED2K hashing when
  candidate torrents are known (interleaved hashing).
- Run matching/evaluation asynchronously after hashing without blocking the UI.
- Find torrents from nearby directories and user-configured torrent locations.
- Add logging and tests.

Out of scope for the initial implementation:

- Seeding or communicating with trackers/peers.
- Downloading missing torrent files.
- Automatically deleting or rewriting `.torrent` files.
- Deduplicating identical `.torrent` blobs across files/matches into a shared
  blob store. Each accepted match stores its own raw `.torrent` bytes initially.

## Existing Flow and Hook Points

Relevant files and classes:

- `usagi/src/hashercoordinator.cpp` — owns the hash table UI, deferred processing
  queue, and currently calls `m_adbapi->batchUpdateLocalFileHashesWithSizes(...)`.
- `usagi/src/hasherthreadpool.cpp` / `hasherthread.cpp` — computes the ED2K hash.
- `usagi/src/anidbapi.cpp` — owns database schema creation, `local_files`
  updates, and batch helpers.
- `local_files` — per-file local entry containing path, filename, status,
  ED2K hash, binding status, and file size.

Integration points:

1. Newly hashed files: `HasherCoordinator::onFileHashed()`.
2. Already-hashed/preloaded files: deferred processing path around
   `hashesInsertRow()` / `provideNextFileToHash()`.

Both paths must prepare a torrent hash plan before hashing when possible, so
torrent hashes are computed during the same file read pass as ED2K.

## Single-Pass Hashing Architecture (ED2K + Torrent Interleaving)

The normal hashing path must read each file only once. ED2K and torrent hashes
must be computed from the same streamed buffers.

### Current behavior

`ed2k::ed2khash()` opens the file and reads 100 KiB chunks, feeding MD4 state
and emitting progress. `HasherThread` runs `ed2khash()` on the worker thread.

### Target behavior

Split file reading from hash consumers:

- Add a single-pass `FileHashSession` (or extend `ed2k` with an observer) owned
  by the hasher worker.
- The session opens the file once and reads sequential chunks.
- For every chunk, update:
  1. Existing ED2K MD4 state (`ed2k::Update`).
  2. Torrent hash accumulators for resolved candidates.
- Existing ED2K progress signals and result fields remain compatible.

### Candidate plan before reading

Before the file read begins, resolve candidate torrents from the torrent index
using file size/member-length prefiltering:

- Produce a `TorrentHashPlan` describing which hashes are needed:
  - v1 single-file piece hashes (per unique piece length)
  - v1 multi-file fully contained piece ranges (per unique piece length and
    member offset alignment)
  - v2 16 KiB leaf/block hashes and required piece-layer hashes (per unique
    piece length)
- Pass the plan with the hashing job to the worker:
  - Extend `HasherThreadPool::addFile()` / worker queue entries from a plain
    path to `{filePath, torrentHashPlan}` or provide a thread-safe resolver
    callable by `HasherThread` before `ed2khash()`.
- If the torrent index is not ready yet, hashing still proceeds with ED2K only;
  the fallback background matcher may read the file later. Once the index is
  ready, normal hashing must use the single-pass path.

### Shared work across candidates

Multiple torrents often require overlapping work:

- v2 16 KiB block hashes are fixed-size and can be computed once per file and
  reused for every v2/hybrid candidate regardless of torrent piece length.
- v1 piece hashes for the same `(piece length, member offset alignment)` can be
  shared across candidates.
- Derive v2 roots and multiple piece layers from the same leaf-hash stream.

### Streaming memory bounds

Do not retain whole files or all leaf hashes in memory for huge files:

- Use streaming Merkle reduction stacks per required tree/layer
  (O(log N) state per tree/layer).
- Use streaming SHA-1 contexts per active v1 piece.
- Handle 100 KiB ED2K reads not being aligned to 16 KiB v2 blocks or torrent
  piece boundaries: keep small carry buffers per active hashing schedule.
- Buffer sizes are bounded by the largest piece length plus 16 KiB, not by file
  size.

### Result and fallback

The worker emits `TorrentHashResult` data:

- Per-candidate computed v1 pieces or v2 root/piece layers.
- Hash computation status (complete/stopped/error).

The matcher compares these results with candidate metadata and stores all
accepted matches without re-reading the file.

Fallback second-pass verification is allowed only when:

- no candidate plan existed before hashing (index not ready/new torrent added),
- an explicit manual re-match is requested, or
- hashing was interrupted/incomplete.

Log whether a file used single-pass interleaved verification or fallback.

## Data Model

### `local_file_torrents` table (one-to-many)

A local file can match multiple torrents, so store matches in a child table
attached to the `local_files` entry rather than as single columns on
`local_files`.

```sql
CREATE TABLE IF NOT EXISTS `local_file_torrents` (
    `id` INTEGER PRIMARY KEY AUTOINCREMENT,
    `local_file_id` INTEGER NOT NULL,
    `torrent_path` TEXT NOT NULL,
    `torrent_infohash_v1` TEXT DEFAULT '',
    `torrent_infohash_v2` TEXT DEFAULT '',
    `torrent_member_path` TEXT DEFAULT '',
    `torrent_member_offset` INTEGER DEFAULT 0,
    `torrent_match_status` INTEGER DEFAULT 0,
    `torrent_blob` BLOB NOT NULL,
    `torrent_matched_at` INTEGER NOT NULL,
    UNIQUE(`local_file_id`, `torrent_path`, `torrent_member_path`)
);
CREATE INDEX IF NOT EXISTS `idx_local_file_torrents_local_file_id`
    ON `local_file_torrents`(`local_file_id`);
```

Field meanings:

| Column | Meaning |
|---|---|
| `local_file_id` | References `local_files.id` for the hashed file |
| `torrent_path` | Path of the source `.torrent` file on disk |
| `torrent_infohash_v1` | Lowercase hex SHA-1 infohash, empty if no v1 info |
| `torrent_infohash_v2` | Lowercase hex SHA-256 infohash, empty if no v2 info |
| `torrent_member_path` | File path inside a multi-file torrent; empty for single-file torrents |
| `torrent_member_offset` | Byte offset of this file's start in the torrent's piece-aligned/v1 stream (`0` for single-file) |
| `torrent_match_status` | `0=unmatched`, `1=exact_v1`, `2=exact_v2`, `3=assumed_v1` |
| `torrent_blob` | Full raw bytes of the matched `.torrent` file |
| `torrent_matched_at` | Unix timestamp of latest successful mapping |

Migration rules:

- Create `local_file_torrents` and its index in `AniDBApi` schema setup.
- No changes are required to existing `local_files` columns.
- Delete child rows when a `local_files` row is removed, either via an explicit
  cleanup helper or `ON DELETE CASCADE` when foreign keys are enabled.

Initial storage policy:

- Store one child row per accepted matching torrent, including the full raw
  `.torrent` bytes.
- A `.torrent` containing multiple local files gets one child row per mapped
  file, each with its own `torrent_member_path` and full `.torrent` blob.
- If the same local file matches multiple `.torrent` files, all matches are
  stored.

### `AniDBApi` helpers

Add a struct and one-to-many helpers, for example:

```cpp
struct TorrentMatchInfo {
    QString torrentPath;
    QString infohashV1;
    QString infohashV2;
    QString memberPath;
    qint64 memberOffset = 0; // byte offset in torrent/v1 aligned stream; 0 for single-file
    int matchStatus = 0; // 0=unmatched, 1=exact_v1, 2=exact_v2, 3=assumed_v1
    QByteArray torrentBlob;
    qint64 matchedAt = 0;
};

void replaceLocalFileTorrentMatches(const QString &localPath,
                                    const QList<TorrentMatchInfo> &matches);
void addLocalFileTorrentMatch(const QString &localPath,
                              const TorrentMatchInfo &match);
QList<TorrentMatchInfo> getLocalFileTorrentMatches(const QString &localPath) const;
void clearLocalFileTorrentMatches(const QString &localPath);
```

`replaceLocalFileTorrentMatches` is used for a completed matching pass so stale
matches are removed while all current matches are inserted together in one
transaction.

## Torrent Metadata Module

Create a dedicated component, e.g.:

- `usagi/src/torrentmetadata.h`
- `usagi/src/torrentmetadata.cpp`

Responsibilities:

- Minimal bencode decoder/encoder.
- Parse only required metadata:
  - `info.name`
  - `info.piece length`
  - `info.meta version`
  - v1: `info.length` or `info.files`, `info.pieces`
  - v2/hybrid: `info.file tree`, per-file `length` and `pieces root`
  - top-level `piece layers`
- Expose a normalized model:

```cpp
struct TorrentFileEntry {
    QString memberPath;
    qint64 length = 0;
    QByteArray piecesRoot; // v2 only, 32 bytes
    qint64 offset = 0;     // v1/v2 logical offset where applicable
    bool isPadding = false;
};

struct TorrentMetadata {
    QString name;
    qint64 pieceLength = 0;
    int metaVersion = 1;
    QList<TorrentFileEntry> files;
    QByteArray v1Pieces;
    QHash<QByteArray, QByteArray> pieceLayers; // root -> layer hashes
    QString infohashV1;
    QString infohashV2;
    bool hasV1() const;
    bool hasV2() const;
};
```

### Hashing algorithms

- v1 info-hash: `SHA1(bencoded info dictionary)`.
- v2 info-hash: `SHA256(bencoded info dictionary)`.
- v1 pieces: SHA-1 of each `piece length` chunk of the stream.
- v2 file root:
  - Split the file into 16 KiB blocks.
  - SHA-256 each block; last block may be shorter.
  - Pad leaf list with 32 zero bytes to a power-of-two leaf count.
  - Parent hash = `SHA256(left || right)`.
  - Root is the final single 32-byte hash.
- v2 piece layers:
  - Layer index = `log2(piece length / 16384)`.
  - Include hashes for `ceil(file length / piece length)` pieces.
  - Hash entries exclusively covering data beyond file end are omitted.
- Hybrid:
  - v1 `pieces` covers the aligned stream; use BEP47 padding files where
    necessary to match v2 file/piece boundaries.
  - Validate both v1 pieces and v2 roots/layers when both are present.

## Matching Policy

Match by data, not filename. File length and candidate path are prefilters only.

### Single-file torrent

1. Prefilter by file length equals torrent `length`.
2. For v1: verify every SHA-1 piece hash.
3. For v2: verify the file Merkle root and piece layer.
4. Result: exact match (`exact_v1` or `exact_v2`).

Renaming the local file must not prevent a match. Every matching torrent is
accepted and stored; do not stop after the first match.

### Multi-file v2/hybrid torrent

1. Search file tree entries with matching length.
2. Compute the local file's v2 Merkle root.
3. Compare with the member's `pieces root`.
4. Compute `torrent_member_offset` from the sum of piece-aligned lengths of
   preceding files in the torrent's piece address space.
5. Verify the corresponding `piece layers` entry.
6. Result: exact match using the single local file alone, no neighboring files
   required. Every matching torrent is accepted and stored.

### Multi-file v1-only torrent

Because v1 has no per-file hashes, only piece hashes over the concatenated
stream exist.

1. Compute member offset from preceding file lengths, including BEP47 padding.
2. Verify all pieces fully contained in the local file.
3. Boundary pieces require bytes from neighboring files.
4. If all neighboring bytes are available in the torrent layout, assemble/stream
   the required pieces and verify them for an exact match.
5. If only the single member exists:
   - The member's first and/or last piece may be unverifiable because they span
     bytes from missing neighboring files.
   - If every other fully contained piece matches and the length matches, accept
     the file as a match.
   - Store the match with status `assumed_v1`, the full `.torrent` blob, and log
     which boundary pieces were unverifiable.
   - Use path/name only as a hint, not as proof beyond the piece checks.
   - If there are zero fully verifiable interior pieces (for example, a tiny
     file spans only boundary pieces), do not treat it as accepted without
     additional evidence.

All accepted v1-only matches — exact and assumed — are stored, even when
multiple torrents match.

## Torrent Discovery and Indexing

Do not scan an entire drive on every hash.

Search locations:

1. Directory containing the hashed file.
2. Limited ancestor directories (default up to 3 levels) to find torrents stored
   one or more levels above extracted folders.
3. User-configured torrent library directories, e.g.
   `D:/download/torrent`.

Add a persistent setting for torrent search paths.

### Lightweight index/cache

Avoid repeatedly parsing all `.torrent` files:

- Maintain a lightweight in-memory and/or DB cache keyed by torrent path,
  mtime, and size.
- Store enough metadata for candidate prefiltering:
  - torrent path, file size, mtime
  - v1/v2 infohash, name, piece length
  - candidate file lengths/member paths and v2 roots
- Parse `.torrent` files lazily or in a background worker.
- For very large `.torrent` files (some library torrents are hundreds of
  megabytes), use a bounded/streaming parser that extracts only required fields
  instead of building giant in-memory tree structures.

## Torrent Matching Worker (Result Evaluation + Fallback)

Use a `TorrentMatcher` component responsible for candidate resolution,
comparing `TorrentHashResult` data against torrent metadata, and the fallback
second-pass path when no precomputed results exist.

Inputs per evaluation job:

- `local_files.path`
- `file_size`
- `ed2k_hash`
- `TorrentHashResult` from single-pass hashing when available
- optional row index for UI updates

Behavior:

1. Resolve candidate torrents from discovery/index.
2. Prefilter by file/member length.
3. Normal path: use `TorrentHashResult` from the interleaved ED2K pass; do not
   reopen the file.
4. Fallback path only when precomputed results are unavailable: perform the
   second-pass verification in a background worker.
5. Evaluate candidates according to the matching policy.
6. Collect **all** accepted matches:
   - `exact_v2` (including hybrid with valid v2 root)
   - `exact_v1`
   - `assumed_v1` (v1 boundary pieces unverifiable, all other pieces matched)
   - Do not pick only one; multiple matching torrents must all be retained.
   - Sort the result deterministically for logging/storage consistency, but do
     not discard matches.
7. Call `AniDBApi::replaceLocalFileTorrentMatches(...)` on the main/database
   thread with every accepted match and its full raw `.torrent` bytes.
8. Log all matches, single-pass/fallback mode, and emit a signal for optional
   UI update.

Safety:

- Do not perform file hashing or torrent parsing on the UI thread.
- Respect hasher stop/clear operations.
- If a queued job belongs to a row that was removed, discard the result.
- Handle unreadable files/torrents, malformed bencode, missing piece layers,
  and truncated `.torrent` data gracefully with logging.

## Hashing Integration Details

### Newly hashed files

Before a file is dispatched to `HasherThreadPool`:

- Resolve the `TorrentHashPlan` from the torrent index using the file size and
  candidate member lengths.
- Pass the plan with the file into the hashing worker.

During `ed2k::ed2khash()` / `FileHashSession`:

- Feed each read chunk to ED2K and all torrent hash accumulators.
- Emit the ED2K result first so existing UI/DB behavior continues.
- Emit `TorrentHashResult` when the single read finishes.

After hashing:

- `HasherCoordinator::onFileHashed()` keeps existing ED2K UI and `HashingTask`
  behavior.
- Existing `batchUpdateLocalFileHashesWithSizes(...)` remains responsible for
  creating/updating the `local_files` row.
- Enqueue/match using the `TorrentHashResult` with no extra file read in the
  normal path.

### Already-hashed/preloaded files

When a row has a preloaded hash and goes through deferred processing:

- No file read happens for ED2K because the hash is already known.
- Resolve a torrent hash plan and run matching once per file (single-pass file
  read for torrent hashes only), or use the fallback matcher.
- Avoid duplicate jobs for the same path during a single hashing run.

### Matching completion

When matcher completes:

- Replace all stored matches for that local file in one transaction via
  `AniDBApi::replaceLocalFileTorrentMatches(...)`.
- Store one `local_file_torrents` row per accepted torrent, each with full
  `.torrent` bytes.
- Update row tooltip/status in the hashes table if present.
- Do not block hashing completion waiting for unmatched files; track pending
  match jobs separately so `hashingFinished` still means ED2K hashing is done
  while torrent matching can finish asynchronously (or optionally wait for
  matching if UI semantics require it).

## UI

Minimal initial UI:

- Show a short torrent status in an existing hashes row tooltip or optional
  column:
  - `Torrents: 2 matches` when multiple
  - per-match status: `exact v2`, `exact v1`, `assumed v1`
  - each matched torrent name/path and infohash
- No new blocking dialogs.

Optional later:

- Detail dialog showing all stored `.torrent` matches and metadata.
- Context action to export/copy a stored `.torrent` blob.
- Filter by torrent mapping status/count.

## Logging

Use only the existing unified `LOG(...)` / `Logger` path.

Log:

- Torrent search root/index count.
- Candidate count for a hashed file.
- Verification result per candidate at debug level (length, piece/root match).
- All accepted matches, their status, torrent path, infohash v1/v2, member
  path, and member offset.
- Whether hashing used single-pass interleaving or fallback.
- Assumed-v1 reason (first/last boundary piece unverifiable due to missing
  neighbor files).
- Parse/IO errors and skipped malformed torrents.

Do not log full `.torrent` binary data.

## Performance and Reliability

- Reuse candidate index across files; avoid rescanning directories for every
  file.
- Prefilter by length before reading/hashing candidate content.
- **Read each file in one sequential pass** for ED2K + all torrent hashes when a
  candidate plan is available. Do not re-open/re-read the file for normal
  matching.
- Compute SHA-1/SHA-256 piece/root hashes streaming with bounded carry buffers;
  never load entire media files into memory.
- Share v2 16 KiB leaf/root work and identical v1 piece schedules across all
  candidate torrents for the same file.
- Use streaming Merkle reduction stacks so v2 state is O(log N) per required
  layer rather than O(file size).
- Avoid duplicate verification if multiple local files map to the same torrent:
  cache parsed metadata and, where safe, per-root/per-piece results.
- Keep UI responsive with batched DB updates and deferred queue.
- Use transactions for batch updates where appropriate.
- Handle `.torrent` changes on disk by checking mtime/size before using cached
  data.

## Tests

### Full red test: single file read -> ED2K + torrent + offset

Add this end-to-end test **before** implementing the single-pass hasher so it
fails first for the missing behavior, then passes when implementation is done.

Proposed target: `tests/test_torrent_hashing_single_pass.cpp`
(`testSinglePassHashingOutputsEd2kAndTorrentWithOffset`).

#### Fixture

Create a deterministic temp fixture:

- Multi-file hybrid torrent with piece length `262144` (256 KiB).
- Layout:
  - `collection/before.bin` — small file before target
  - `collection/target.bin` — target file, e.g. `700123` bytes (deliberately not
    a multiple of 100 KiB ED2K chunk, 16 KiB v2 block, or 256 KiB piece);
    spans multiple v1 pieces, v2 blocks, and ED2K parts
  - `collection/after.bin` — optional file after target
- Build exact v1 `files` with BEP47 padding and v2 `file tree` /
  `piece layers` for the fixture so the torrent is valid hybrid v1+v2.
- Put `target.bin` only in the local hashing dataset/row (neighbors may exist in
  fixture data for torrent construction, but the target must be processable by
  its own content/root).

#### Read instrumentation

Provide a counting `QIODevice`/file source wrapper used by the hash session in
the test:

- Counts file open operations.
- Counts total bytes read from `target.bin`.
- Fails if any additional open/read of `target.bin` occurs during matching.

This ensures a naive implementation that reads the file once for ED2K and again
for torrent verification cannot pass.

#### Execution

1. Seed the torrent index/resolver with the fixture `.torrent` so a
   `TorrentHashPlan` is available before hashing starts.
2. Hash `collection/target.bin` through the normal single-pass hashing path.
3. Wait for both ED2K result and torrent evaluation/match persistence to finish.

#### Assertions

1. **Single read only**
   - `target.bin` open count == `1`.
   - bytes read from `target.bin` == target file size.
   - no matcher/fallback second read occurred.
2. **ED2K output**
   - returned/stored ED2K hash equals independently computed expected ED2K hash
     for the fixture bytes.
3. **Torrent + offset output**
   - exactly one match is returned/stored for the target (or all matches if
     fixture includes duplicates).
   - matched `torrent_path` equals fixture `.torrent` path.
   - `torrent_blob` equals the exact raw fixture `.torrent` bytes.
   - `torrent_member_path` equals `collection/target.bin`.
   - `torrent_member_offset` equals the computed byte offset of `target.bin` in
     the hybrid/v1 aligned stream (including padding before target).
   - v1 and v2 infohashes equal expected fixture values.
   - match status is `exact_v2` for the hybrid fixture (or expected status per
     policy).
4. **Boundary correctness**
   - interleaved piece/Merkle results match the standalone offline verifier for
     the same fixture; the unaligned 100 KiB ED2K read boundaries did not corrupt
     torrent hashes.

#### Initial red expectation

Before implementation, the test must run and fail on the missing torrent match /
`torrent_member_offset` output (and must not be weakened to ignore read count).
After implementation it must pass with the single-open/single-pass assertions.

### Unit tests

1. Bencode parser/encoder:
   - integers, strings, lists, sorted dictionaries
   - binary values including 32-byte hashes
   - malformed/truncated inputs
2. Torrent metadata parsing:
   - single-file v1
   - single-file v2
   - single-file hybrid
   - multi-file v1
   - multi-file v2
   - multi-file hybrid with BEP47 padding
   - v1/v2 infohash computation
3. Verification:
   - v1 single-file all pieces match
   - v2 file root and piece layer match
   - hybrid both v1 and v2 match
   - renamed file still matches
   - one-byte mutation fails
   - v2 single member of multi-file matches without neighbor files
   - v1 single member of multi-file:
     - all interior pieces match while first/last boundary piece is unverifiable
       → accepted as `assumed_v1`
     - full neighbor set allows exact `exact_v1` verification
     - zero verifiable interior pieces is not accepted
4. Policy:
   - same file matching several torrents stores all matches
   - no match is dropped because another exact/assumed match exists
   - deterministic ordering in stored/logged results
   - `assumed_v1` matches are stored with full torrent blob
   - re-matching replaces stale matches atomically

### Database/migration tests

- New DB creates `local_file_torrents` and its index.
- Existing DB migration creates the table/index safely.
- Multiple matches stored for one `local_files` row.
- Each row stores full raw `.torrent` blob, member offset, and all metadata.
- `replaceLocalFileTorrentMatches` replaces old matches atomically.
- Clearing matches removes child rows without affecting the `local_files` row.

### Integration tests

- Hash a real/temp file with a matching `.torrent` in same dir/parent/config
  directory.
- Verify `local_files` row receives all matching full `.torrent` blobs after
  hashing, including multiple matching torrents.
- Verify an `assumed_v1` multi-file match is stored and reported as accepted.
- Run the full red test described above before implementing the single-pass
  hasher; verify it fails for missing torrent/offset output without relaxing its
  single-read assertion.
- Verify single-pass interleaving:
  - hashing a file with known torrent candidates reads the file once
  - interleaved v1/v2/hybrid hash results match the standalone verifier exactly
  - 100 KiB ED2K chunks crossing 16 KiB block and piece boundaries produce
    correct hashes
  - output includes expected ED2K hash, full `.torrent` bytes, and member offset
  - multiple candidate torrents with different piece lengths are computed from
    the same read pass
- Verify fallback path is used only when no torrent plan was available.
- Verify `hashingFinished` behavior with asynchronous matching.
- Verify invalid/missing torrent leaves local file row unmatched without error.

### Experimental fixture validation

Include generated fixtures matching the earlier proof concept:

- `proof_v2_multi.torrent`
- `proof_hybrid_multi.torrent`

These test the exact v2 per-file root and hybrid v1+BEP47 alignment cases.

## Implementation Phases

0. **Red test first**
   - Add `testSinglePassHashingOutputsEd2kAndTorrentWithOffset` with the
     counting file-source wrapper and fixture as specified above.
   - Confirm it fails red before implementation, without weakening its
     single-read/offset assertions.
1. **Schema and DB API**
   - Create `local_file_torrents` table and index/migration.
   - Add `TorrentMatchInfo` and one-to-many `AniDBApi` add/replace/get/clear
     helpers.
2. **Torrent parser/verifier**
   - Implement `TorrentMetadata` bencode parser and v1/v2/hybrid verifiers.
   - Add unit tests.
3. **Torrent discovery/index**
   - Add search path settings and candidate discovery.
   - Add lightweight metadata cache and `TorrentHashPlan` resolution.
4. **Single-pass hash session**
   - Feed ED2K + torrent hash accumulators from one file read.
   - Add streaming v1 piece / v2 Merkle tree state and result types.
   - Add boundary-crossing and multi-candidate tests.
5. **Matcher worker + fallback**
   - Evaluate `TorrentHashResult` against candidate metadata.
   - Add fallback second-pass path when no plan/result exists.
   - Matching policy and DB persistence.
6. **HasherCoordinator integration**
   - Pass torrent plans into hasher jobs.
   - Enqueue matching on new and preloaded hashes.
   - Handle stop/clear/removal.
7. **UI/logging/tests**
   - Row status/tooltip.
   - End-to-end single-pass and fallback tests and validation on existing data.

## Acceptance Criteria

- Hashing a file with matching `.torrent` files eventually attaches **all**
  matches to the corresponding `local_files` entry, each with:
  - full raw `.torrent` bytes
  - torrent path
  - v1 and/or v2 infohash
  - member path for multi-file torrents
  - member byte offset in the torrent/v1 aligned stream
  - match status (`exact_v1`, `exact_v2`, or `assumed_v1`)
- A renamed local file still matches by content.
- A single member of a v2/hybrid multi-file torrent is verified exactly without
  needing the other files.
- A single member of a v1-only multi-file torrent is accepted as `assumed_v1`
  when all verifiable pieces match and only the first and/or last boundary piece
  is unverifiable because neighboring files are missing.
- Normal hashing with known torrent candidates performs **one sequential read**
  of the file, computing ED2K and all torrent hashes interleaved from the same
  buffers.
- A second file read occurs only in the documented fallback cases.
- Matching does not block the UI thread or delay normal ED2K hashing more than
  necessary.
