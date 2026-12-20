Always commit and push after making changes.

Procedural choices are tiers 0–3: obvious, unscored deletions for files with no value or superseded by a better version, and they always run before Tier 4. Tier 4 is a cumulative keep-score (lower = deleted sooner) of weighted factors—objective elastic factors whose coefficients are learned from isolated single-factor Delete A/Delete B user-preference choices, with explicit transitive group preferences stored separately—plus procedural factors with fixed coefficients that are computed deterministically and never learned.

## Runtime file locations

- Database (`QStandardPaths::AppLocalDataLocation`):
  - Windows: `C:\Users\<user>\AppData\Local\Usagi-dono\usagi.sqlite`
  - WSL/Linux equivalent: `/mnt/c/Users/<user>/AppData/Local/Usagi-dono/usagi.sqlite`
- Crash log (`QStandardPaths::AppDataLocation`):
  - Windows: `C:\Users\<user>\AppData\Roaming\Usagi-dono\usagi.log`
  - WSL/Linux equivalent: `/mnt/c/Users/<user>/AppData/Roaming/Usagi-dono/usagi.log`
- Runtime `LOG(...)` output is emitted to the UI Log tab and console; `usagi.log` only receives crash-handler messages. Runtime instrumentation now also logs the database path at AniDBApi initialization and `DeletionQueue::rebuild()`.

## Runtime log access

Use the exact paths above directly. Do **not** run `find` or glob searches across `AppData` or the filesystem to locate the database or logs. Runtime `LOG(...)` output is not persisted to disk — read the UI Log tab or the running process's console (for example, attach to its Windows console buffer); `usagi.log` contains only crash-handler output.

