# IG_Sorter

IG_Sorter is a Qt 6 desktop application for reviewing, identifying, sorting, and renaming downloaded media. It supports Instagram-style downloads and several other filename formats, then lets the user assign image groups to configured output folders.

## What it does

- Cleans up numbering in configured output folders and flags names that are not in the selected people database.
- Groups source files by account and post, with support for Instagram downloads, Facebook and Twitter timestamps, TikTok slideshow IDs, selected Android screenshots, and conservative grouping of otherwise unknown files saved close together in the same folder.
- Combines posts from known Personal accounts after the source scan completes; Curator and IRL-only posts stay separate so each can receive its own sorting name. Image previews appear in configurable batches.
- Supports Personal, Curator, and IRL-only database entries, unknown-account handling, and account cleanup.
- Normalizes person names with Unicode NFKC and trims surrounding whitespace, including compatibility-styled letters such as Instagram's mathematical alphabet.
- For Curator batches, lets you enter the person shown and choose the person’s account type beside **Add Person**; adding a person does not treat the curator’s source account as the person’s account.
- Tracks favorite-name quick-fill counts by successfully handled photos, corrects them after partial failures, and favors less recently used names when counts tie. Buttons stay on one row and hide entries that do not fit the available width.
- Requires a database identity before moving files: Personal batches need a recognized account or person name; Curator and IRL-only batches need the person in the photos listed by name. Confirming a new IRL-only person adds a name-only database entry.
- Recognizes Curator and IRL-only source accounts without requiring a stored name. Account cleanup supports searching, filtering entries without names, editing multiple entries, and removing a selected entry.
- Runs output-directory cleanup concurrently and supports the mouse Back button across application screens.
- Includes a Duplicate Finder for reviewing likely matches in configured output folders, with a detailed image-similarity verification step, user-confirmed Recycle Bin deletion, and undo. The sorting pipeline also removes some exact-byte source duplicates automatically; see [duplicate handling](docs/ARCHITECTURE.md#duplicate-matching-and-file-removal).
- Stores preferences with `QSettings`; logs and the duplicate scan cache use the platform application-data location.

## Build

Requirements:

- CMake 3.16 or newer
- A C++17 compiler
- Qt 6 with Core, Widgets, Gui, and Concurrent components

Configure and build from the repository root:

```powershell
cmake -S IG_Sorter_Qt -B build -DCMAKE_PREFIX_PATH="C:/Qt/6.x.x/msvc2022_64"
cmake --build build --config Release
```

Replace the Qt path with the kit installed on your machine. For a single-configuration generator, omit `--config Release` if desired. The executable name is `IG_Sorter_Qt` (with the platform-specific executable suffix).

## First run

1. Launch the application and open **Settings**.
2. Select the source folder that contains files to sort.
3. Add and order the output folders. Their labels become the sorting buttons.
4. Select your local `ig_people.json` database.
5. Set the preview batch size and theme, then save.
6. Start the sorting flow. Review directory cleanup, assign files in the preview screen, and inspect the report when the run completes.

The account database is a JSON array. Each record uses `name`, `account`, and `type`; `account` is `null` for IRL-only entries. A minimal example is:

```json
[
  { "name": "Example Person", "account": "example.account", "type": "personal" },
  { "name": "Example Model", "account": "feature.page", "type": "curator" },
  { "name": "Another Person", "account": null, "type": "irl_only" }
]
```

Treat the database as private user data. Keep it outside the repository and select it in Settings.

Before a batch can be sorted, its account or the person name entered for the batch must identify someone in the selected database. For a new IRL-only person, use **Add Person** to create the name-only entry; typing a name alone does not add it. See [the sorting workflow](docs/ARCHITECTURE.md#workflow) for details.

## Duplicate handling and file removal

The sorting pipeline checks for exact-byte duplicates when a batch is sorted. A match is removed directly from the source rather than sent to the Recycle Bin. The Sorting screen's Undo action can restore a removed duplicate by copying it from the matching file in the output folder; if that output copy is unavailable, Undo reports the failure and keeps it available to retry. Undo applies to the most recent Sort action, including all files handled by that action. The separate Duplicate Finder screen is for manual review; files deleted there go to the Recycle Bin and can be restored with its own undo workflow.

## Repository layout

- `IG_Sorter_Qt/` — CMake project and Qt application source, resources, and themes.
- `docs/` — architecture, coding guidance, implementation status and roadmap, and changelog.
- `AGENTS.md` — repository-specific instructions for automated tools.

See [the documentation index](docs/README.md) for the guide list. The architecture and coding guides describe the current application structure and conventions.

## Private data

This repository intentionally excludes `ig_people.json`, downloader scripts, credentials, session files, download history, and downloaded media. Keep those in a separate private project or local-only location. Configure the database path in the application rather than copying private data into the repository.



