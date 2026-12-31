# Torrent File Mapping Plan

## Goal

When a local file is hashed, map it to the exact `.torrent` that contains its
content and store the full `.torrent` file in that file's `local_files` entry.

The mapping must be content-based. The local filename does not have to match the
torrent's filename or path.

## Scope

In scope:

- Parse v1, v2 (BEP 52), and hybrid `.torrent` files.
- Match a local file against single-file and multi-file torrents.
- Store the full raw `.torrent` bytes plus mapping metadata on the matching
  `local_files` row.
- Run matching asynchronously after hashing without blocking the UI.
- Find torrents from nearby directories and user-configured torrent locations.
- Add logging and tests.

Out of scope for the initial implementation:

- Seeding or communicating with trackers/peers.
- Downloading missing torrent files.
- Automatically deleting or rewriting `.torrent` files.
- Normalizing duplicate `.torrent` blobs into a separate blob table. This can be
  added later without changing the matcher interface.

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

Both paths must eventually enqueue a background torrent-matching job.

## Data Model

### `local_files` additions

Add these columns to `local_files`:

| Column | Type | Meaning |
|---|---|---|
| `torrent_path` | `TEXT` | Path of the source `.torrent` file on disk |
| `torrent_infohash_v1` | `TEXT` | Lowercase hex SHA-1 infohash, empty if no v1 info |
| `torrent_infohash_v2` | `TEXT` | Lowercase hex SHA-256 infohash, empty if no v2 info |
| `torrent_member_path` | `TEXT` | File path inside a multi-file torrent; empty for single-file torrents |
| `torrent_match_status` | `INTEGER` | `0=none`, `1=exact_v1`, `2=exact_v2`, `3=partial_v1` |
| `torrent_blob` | `BLOB` | Full raw bytes of the matched `.torrent` file |
| `torrent_matched_at` | `INTEGER` | Unix timestamp of latest successful mapping |

Migration rules:

- Add columns to the `CREATE TABLE local_files` definition for new databases.
- Add `ALTER TABLE local_files ADD COLUMN ...` migrations for existing
  databases, following the existing `AniDBApi` schema setup style.
- Ignore duplicate-column migration errors like the existing migrations do.

Initial storage policy:

- Store the full `.torrent` bytes in each mapped `local_files` row as requested.
- A multi-file torrent mapped to several episode files may temporarily duplicate
  the same blob across rows. If database growth becomes a concern, introduce a
  `torrent_blobs` table keyed by a blob hash and keep a foreign key/reference in
  `local_files`.

### `AniDBApi` helpers

Add a struct/method pair, for example:

```cpp
struct TorrentMatchInfo {
    QString torrentPath;
    QString infohashV1;
    QString infohashV2;
    QString memberPath;
    int matchStatus = 0; // 0=none, 1=exact_v1, 2=exact_v2, 3=partial_v1
    QByteArray torrentBlob;
    qint64 matchedAt = 0;
};

void setLocalFileTorrentMatch(const QString &localPath,
                              const TorrentMatchInfo &match);
TorrentMatchInfo getLocalFileTorrentMatch(const QString &localPath) const;
```

Also add a clear/reset helper for failed or removed matches.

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

Renaming the local file must not prevent a match.

### Multi-file v2/hybrid torrent

1. Search file tree entries with matching length.
2. Compute the local file's v2 Merkle root.
3. Compare with the member's `pieces root`.
4. Verify the corresponding `piece layers` entry.
5. Result: exact match using the single local file alone, no neighboring files
   required.

### Multi-file v1-only torrent

Because v1 has no per-file hashes, only piece hashes over the concatenated
stream exist.

1. Compute member offset from preceding file lengths, including BEP47 padding.
2. Verify all pieces fully contained in the local file.
3. Boundary pieces require bytes from neighboring files.
4. If all neighboring bytes are available in the torrent layout, assemble/stream
   the required pieces and verify them for an exact match.
5. If only the single member exists:
   - Record `partial_v1` if all fully contained pieces match and length matches.
   - Boundary pieces remain unverified; do not claim exact proof.
   - Use path/name only as a hint, not as proof.

Default initial policy for `partial_v1`: store the match with status
`partial_v1`, full torrent blob, and log that boundary pieces were not
independently verifiable. This behavior can be changed to leave such entries
unmatched if stricter policy is preferred.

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

## Background Torrent Matcher Worker

Add a `TorrentMatcher` worker/queue owned by `HasherCoordinator` (or a dedicated
QObject moved to a worker thread).

Inputs per job:

- `local_files.path`
- `file_size`
- `ed2k_hash`
- optional row index for UI updates

Worker behavior:

1. Resolve candidate torrents from discovery/index.
2. Prefilter by file/member length.
3. Parse and verify candidates according to the matching policy.
4. Choose the best exact match:
   - Prefer `exact_v2`/hybrid over `exact_v1`.
   - Prefer exact over partial.
   - Deterministic tie-breaker (e.g. sorted torrent path) if multiple identical
     exact matches exist.
5. Call `AniDBApi::setLocalFileTorrentMatch(...)` on the main/database thread
   with the full raw `.torrent` bytes.
6. Log result and emit a signal for optional UI update.

Safety:

- Do not perform file hashing or torrent parsing on the UI thread.
- Respect hasher stop/clear operations.
- If a queued job belongs to a row that was removed, discard the result.
- Handle unreadable files/torrents, malformed bencode, missing piece layers,
  and truncated `.torrent` data gracefully with logging.

## Hashing Integration Details

### Newly hashed files

In `HasherCoordinator::onFileHashed()` after the ED2K hash is available:

- Keep existing ED2K UI and `HashingTask` behavior.
- Enqueue a torrent-match job with the file path and size.
- Existing `batchUpdateLocalFileHashesWithSizes(...)` remains responsible for
  creating/updating the `local_files` row.
- Matching job updates that row when complete.

### Already-hashed/preloaded files

When a row has a preloaded hash and goes through deferred processing:

- Also enqueue torrent matching once per file.
- Avoid duplicate jobs for the same path during a single hashing run.

### Matching completion

When matcher completes:

- Write match columns and blob via `AniDBApi`.
- Update row tooltip/status in the hashes table if present.
- Do not block hashing completion waiting for unmatched files; track pending
  match jobs separately so `hashingFinished` still means ED2K hashing is done
  while torrent matching can finish asynchronously (or optionally wait for
  matching if UI semantics require it).

## UI

Minimal initial UI:

- Show a short torrent status in an existing hashes row tooltip or optional
  column:
  - `Torrent: exact v2`
  - `Torrent: exact v1`
  - `Torrent: partial v1`
  - torrent name/path and infohash
- No new blocking dialogs.

Optional later:

- Detail dialog showing the stored `.torrent` metadata.
- Context action to export/copy the stored `.torrent` blob.
- Filter by torrent mapping status.

## Logging

Use only the existing unified `LOG(...)` / `Logger` path.

Log:

- Torrent search root/index count.
- Candidate count for a hashed file.
- Verification result per candidate at debug level (length, piece/root match).
- Final match status, chosen torrent path, infohash v1/v2, member path.
- Partial-v1 reason (missing neighbor files/boundary pieces).
- Parse/IO errors and skipped malformed torrents.

Do not log full `.torrent` binary data.

## Performance and Reliability

- Reuse candidate index across files; avoid rescanning directories for every
  file.
- Prefilter by length before reading/hashing candidate content.
- Compute SHA-1/SHA-256 piece/root hashes streaming; never load entire media
  files into memory.
- Avoid duplicate verification if multiple local files map to the same torrent:
  cache parsed metadata and, where safe, per-root/per-piece results.
- Keep UI responsive with batched DB updates and deferred queue.
- Use transactions for batch updates where appropriate.
- Handle `.torrent` changes on disk by checking mtime/size before using cached
  data.

## Tests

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
     - interior pieces match
     - boundary pieces reported unverified/partial
     - full neighbor set allows exact verification
4. Policy:
   - multiple matches choose expected preference
   - deterministic tie breaker
   - partial-v1 status stored as configured

### Database/migration tests

- New DB has `local_files` torrent columns.
- Existing DB migration adds columns.
- `setLocalFileTorrentMatch` stores full raw `.torrent` blob and all metadata.
- Clearing/overwriting match works.

### Integration tests

- Hash a real/temp file with a matching `.torrent` in same dir/parent/config
  directory.
- Verify `local_files` row receives full `.torrent` bytes after hashing.
- Verify `hashingFinished` behavior with asynchronous matching.
- Verify invalid/missing torrent leaves local file row unmatched without error.

### Experimental fixture validation

Include generated fixtures matching the earlier proof concept:

- `proof_v2_multi.torrent`
- `proof_hybrid_multi.torrent`

These test the exact v2 per-file root and hybrid v1+BEP47 alignment cases.

## Implementation Phases

1. **Schema and DB API**
   - Add `local_files` columns/migrations.
   - Add `TorrentMatchInfo` and `AniDBApi` setter/getter.
2. **Torrent parser/verifier**
   - Implement `TorrentMetadata` bencode parser and v1/v2/hybrid verifiers.
   - Add unit tests.
3. **Torrent discovery/index**
   - Add search path settings and candidate discovery.
   - Add lightweight metadata cache.
4. **Background matcher worker**
   - Add worker queue, matching policy, DB persistence.
5. **HasherCoordinator integration**
   - Enqueue on new and preloaded hashes.
   - Handle stop/clear/removal.
6. **UI/logging/tests**
   - Row status/tooltip.
   - End-to-end tests and validation on existing data.

## Acceptance Criteria

- Hashing a file with a matching `.torrent` eventually populates the corresponding
  `local_files` row with:
  - full raw `.torrent` bytes
  - torrent path
  - v1 and/or v2 infohash
  - member path for multi-file torrents
  - exact/partial match status
- A renamed local file still matches by content.
- A single member of a v2/hybrid multi-file torrent is verified exactly without
  needing the other files.
- v1-only multi-file matching accurately reports boundary-piece limitations
  instead of claiming false certainty.
- Matching does not block the UI thread or delay normal ED2K hashing more than
  necessary.
