Always commit and push after making changes.

Prefer using the edit tool when editing files.

Editing AGENTS.md without a strict operator order is strictly prohibited.

Do not guess. Work only from raw evidence.

Procedural choices are tiers 0–3: obvious, unscored deletions for files with no value or superseded by a better version, and they always run before Tier 4. Tier 4 is a cumulative keep-score (lower = deleted sooner) of weighted factors—objective elastic factors whose coefficients are learned from isolated single-factor Delete A/Delete B user-preference choices, with explicit transitive group preferences stored separately—plus procedural factors with fixed coefficients that are computed deterministically and never learned.

## Runtime file locations

- Database (`QStandardPaths::AppLocalDataLocation`):
  - Windows: `C:\Users\<user>\AppData\Local\Usagi-dono\usagi.sqlite`
  - WSL/Linux equivalent: `/mnt/c/Users/<user>/AppData/Local/Usagi-dono/usagi.sqlite`
- Runtime and crash log (`QStandardPaths::AppDataLocation`):
  - Windows: `C:\Users\<user>\AppData\Roaming\Usagi-dono\usagi.log`
  - WSL/Linux equivalent: `/mnt/c/Users/<user>/AppData/Roaming/Usagi-dono/usagi.log`
- Runtime `LOG(...)` output is appended to `usagi.log` (same file as crash-handler messages) as well as emitted to the UI Log tab and console. Runtime instrumentation also logs the database path at AniDBApi initialization and `DeletionQueue::rebuild()`. `MainLoopPing` writes its startup line, blocked-event-loop warnings (with stall window and phase attribution), periodic stats every 60 seconds, and quit summary to `usagi.log`.
- There are only two logging systems: the unified `Logger`/`LOG(...)` path for application logging and the isolated `CrashLog` emergency handler. Do not add per-component `logMessage` signals or other logging paths; route all regular logging through `LOG(...)`.

## Card and context-menu lifetime rules

- Never open a blocking `QMenu::exec()` nested event loop from `AnimeCard` methods. Queue rebuilds and widget refreshes can run from timers while a menu is open; deleting the card from inside its own menu call stack corrupts the heap. Create card context menus with the card as parent, set `Qt::WA_DeleteOnClose`, and show them with `QMenu::popup()`.
- `CurrentChoiceWidget::clearCards()` must close any active popup owned by the card, hide the card immediately, and retire it with `deleteLater()`. Do not synchronously `delete` cards from queue-rebuilt refresh callbacks that may run while UI event callbacks or nested event loops still reference them.

## Runtime log access

Use the exact paths above directly. Do **not** run `find` or glob searches across `AppData` or the filesystem to locate the database or logs. Do **not** read logs from the UI or rely on console output; read the pre-existing `usagi.log` file directly. If a runtime event is missing from `usagi.log`, improve the `LOG(...)` instrumentation rather than inspecting the UI.

