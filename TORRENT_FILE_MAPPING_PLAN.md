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
- Run matching asynchronously after hashing without blocking the UI.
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

Both paths must eventually enqueue a background torrent-matching job.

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
4. Verify the corresponding `piece layers` entry.
5. Result: exact match using the single local file alone, no neighboring files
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
4. Collect **all** accepted matches:
   - `exact_v2` (including hybrid with valid v2 root)
   - `exact_v1`
   - `assumed_v1` (v1 boundary pieces unverifiable, all other pieces matched)
   - Do not pick only one; multiple matching torrents must all be retained.
   - Sort the result deterministically for logging/storage consistency, but do
     not discard matches.
5. Call `AniDBApi::replaceLocalFileTorrentMatches(...)` on the main/database
   thread with every accepted match and its full raw `.torrent` bytes.
6. Log all matches and emit a signal for optional UI update.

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
- All accepted matches, their status, torrent path, infohash v1/v2, and member
  path.
- Assumed-v1 reason (first/last boundary piece unverifiable due to missing
  neighbor files).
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
- Each row stores full raw `.torrent` blob and all metadata.
- `replaceLocalFileTorrentMatches` replaces old matches atomically.
- Clearing matches removes child rows without affecting the `local_files` row.

### Integration tests

- Hash a real/temp file with a matching `.torrent` in same dir/parent/config
  directory.
- Verify `local_files` row receives all matching full `.torrent` blobs after
  hashing, including multiple matching torrents.
- Verify an `assumed_v1` multi-file match is stored and reported as accepted.
- Verify `hashingFinished` behavior with asynchronous matching.
- Verify invalid/missing torrent leaves local file row unmatched without error.

### Experimental fixture validation

Include generated fixtures matching the earlier proof concept:

- `proof_v2_multi.torrent`
- `proof_hybrid_multi.torrent`

These test the exact v2 per-file root and hybrid v1+BEP47 alignment cases.

## Implementation Phases

1. **Schema and DB API**
   - Create `local_file_torrents` table and index/migration.
   - Add `TorrentMatchInfo` and one-to-many `AniDBApi` add/replace/get/clear
     helpers.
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

- Hashing a file with matching `.torrent` files eventually attaches **all**
  matches to the corresponding `local_files` entry, each with:
  - full raw `.torrent` bytes
  - torrent path
  - v1 and/or v2 infohash
  - member path for multi-file torrents
  - match status (`exact_v1`, `exact_v2`, or `assumed_v1`)
- A renamed local file still matches by content.
- A single member of a v2/hybrid multi-file torrent is verified exactly without
  needing the other files.
- A single member of a v1-only multi-file torrent is accepted as `assumed_v1`
  when all verifiable pieces match and only the first and/or last boundary piece
  is unverifiable because neighboring files are missing.
- Matching does not block the UI thread or delay normal ED2K hashing more than
  necessary.
