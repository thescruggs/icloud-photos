# Nimbus Photos

A native KDE Plasma 6 app for viewing and downloading your iCloud Photos
library. Thumbnails are cached on disk; originals are downloaded on demand to
`~/Pictures`.

Built with C++20, Qt 6, KDE Frameworks 6 and Kirigami. Licensed
GPL-3.0-or-later (see `LICENSE`).

Nimbus Photos is an unofficial app. It is not made by, endorsed by or
affiliated with Apple, and it talks to iCloud through the private interface
of icloud.com, which Apple may change or block at any time. iCloud is a
trademark of Apple Inc.

## Install (Arch Linux)

```sh
cd packaging/arch && makepkg -si
```

## Build

Requirements: CMake, Ninja, a C++20 compiler, extra-cmake-modules, Qt 6
(base, declarative, multimedia), KDE Frameworks 6 (Kirigami, Kirigami Addons,
I18n, CoreAddons, Config, Notifications, KIO, Crash, DBusAddons, IconThemes,
qqc2-desktop-style), QtKeychain (Qt 6), OpenSSL and SQLite.

```sh
scripts/build.sh          # configure into build/, build, run the tests
```

## Run

```sh
./build/bin/nimbusphotos
```

To install system-wide on Arch, commit your changes and run
`makepkg -si` in `packaging/arch/`. The package contains the app only: the
developer CLIs and the fake iCloud mode below are not built into it or
installed.

### Where your data goes

Each signed-in account gets its own library database and thumbnail cache:

```
~/.local/share/nimbusphotos/accounts/<key>/library.sqlite
~/.cache/nimbusphotos/accounts/<key>/thumbnails/
```

`<key>` is an HMAC-SHA256 of the account's id under a random per-installation
salt (`accounts/.salt`, mode 0600), so the directory name does not reveal the
account. Signing out deletes that account's library and thumbnails (never the
originals you downloaded to `~/Pictures`). Signing in to a different account
removes the previous account's local data. The session itself is kept in the
KDE Wallet.

### Shared albums

Shared albums you own or joined are listed under *Shared* in the sidebar,
below the Shared Library, with their item counts. Open one to browse it, view
its photos and videos and download them. They are **read-only** here: no
posting, comments, likes, favorites, album edits or uploads; those actions are
disabled with the reason in the tooltip. They are not part of *Library*,
*Favorites* and the other library views.

What iCloud keeps for a shared album is a copy, which for photos is usually a
smaller JPEG than the owner's original. The viewer's details say so ("Shared
album copy"). Downloads go to their own folder per album instead of the
year/month folders:

```
~/Pictures/Shared Albums/<album name>/IMG_1234.JPG
```

The album name is made safe as a file name (no slashes); files with the same
name get " (1)", " (2)"… as elsewhere. An album you leave, or that its owner
deletes, disappears at the next sync (files you downloaded stay). When the
shared albums cannot be reached, the rest of the library syncs as usual and
the albums from the last sync stay.

Both kinds of shared album are synced: the ones iCloud keeps as CloudKit zones
(`SharedCollection-…`, albums created on iOS 18 / macOS 15 and later) and the
older albums of the "shared streams" service (`webgetassets`). A stream is
read again only when its change tag differs from the last sync; its download
links expire and are fetched again when a thumbnail or download needs one.

When iCloud cannot be reached at start-up, the app shows the library from the
last sync with an "Offline" status and retries on its own (15 s, doubling up to
5 minutes), or at once with *Try Again*.

### Changing your library

Viewing and downloading never change anything in iCloud. The app can also
make a few changes, which reach all your devices:

- **Favorites**: the star on a photo (hover or keyboard focus in the grid,
  the viewer's toolbar, the context menu, or `.` in the grid and viewer). The
  star changes only once iCloud has confirmed it.
- **Albums**: *New Album…* in the sidebar; rename or delete from an album's
  context menu (deleting an album keeps its photos in your library; folders
  cannot be deleted); *Add to Album* for the selection or the photo in the
  viewer; *Remove from Album* while an album is shown.
- **Upload**: *Upload…* in the toolbar menu, or drop image and video files on
  the grid (into the album shown, if any). Progress, per-file results ("already
  in your library" for a file iCloud has) and *Cancel* are on the *Transfers*
  page; one notification says when a batch is done.

There is no delete, hide or edit of photos.

These features use an unofficial interface to iCloud that Apple may change at
any time, so they are **off by default**: turn on *Settings → Changes to
iCloud → Allow changes to my iCloud library*. While it is off the actions are
hidden or disabled with a pointer to that setting. Items of a Shared Library
you joined and shared albums are read-only; their actions are disabled with
the reason in the tooltip.

## Developer modes and tools

None of these talk to Apple except the two CLIs, which you run yourself
against your own account.

```sh
# A generated throwaway library (no account, no network), in a temp directory.
./build/bin/nimbusphotos --demo-library 20000

# The real pipeline (sign-in restore, sync engine, media fetcher, caches)
# against a scripted iCloud and CDN with a generated library. Needs a build
# configured with -DNIMBUS_FAKE_ICLOUD=ON (scripts/build.sh does that).
./build/bin/nimbusphotos --fake-icloud 3000
#   --fake-dir DIR       keep the fake account's wallet, library, cache and
#                        downloads in DIR across runs (default: a temp dir)
#   --fake-latency MS    delay of every iCloud answer (default 150)
#   --fake-shared N      also a Shared Library with N items
#   --fake-shared-albums N  also N shared albums of 18 items (photos as
#                        album copies, without an original)
#   --fake-shared-unavailable  the shared database answers 503 (shared
#                        albums and the Shared Library cannot be listed)
#   --fake-offline       iCloud is unreachable (shows the offline state)
```

Run the same `--fake-dir` twice to see a restart that resumes or updates,
then once with `--fake-offline`. Both modes accept `--screenshot FILE
--screenshot-delay MS` and `--window-size WxH`. The fake iCloud also accepts
the write actions and uploads (an upload of the same file twice is reported as
already in the library).

### Testing without a visible window

`src/app/dev/run-headless.sh` runs a command against a private, invisible KWin
(virtual backend) on a private D-Bus session with no audio, so no window,
sound or notification reaches your desktop. With `--dev-script FILE` a build
with `-DNIMBUS_FAKE_ICLOUD=ON` drives the window from a script (keys, clicks,
typing, waiting on QML expressions, screenshots; the commands are listed in
`src/app/dev/devscript.h`):

```sh
src/app/dev/run-headless.sh ./build/bin/nimbusphotos --fake-icloud 3000 \
    --window-size 1280x800 --dev-script my-steps.txt
```

The QML tests run by ctest use `QT_QPA_PLATFORM=offscreen`.

`build/bin/nimbus-auth-cli` tries the sign-in (password, two-factor code) from
a terminal and can save the session with `--session-file`.
`build/bin/nimbus-sync-cli --session-file …` restores that session and runs a
read-only sync into a scratch database (`--library PATH` to keep it), printing
a summary with no personal names unless asked (`--names`). Both are developer
tools: they are built in `build/bin/` but have no install rule.

`nimbus-sync-cli` also has one-shot write commands, one per run:

| Command | Change |
|---|---|
| `--favorite RECORD on\|off` | set a photo's favorite flag |
| `--create-album NAME` | create a top-level album |
| `--rename-album RECORD NAME` | rename an album |
| `--delete-album RECORD` | delete an album (only an empty one, or one this tool created with the same `--library`) |
| `--album-add ALBUM ASSET…` | add photos to an album |
| `--album-remove ALBUM ASSET…` | remove photos from an album |
| `--upload FILE [--album ALBUM]` | upload a photo or video |

Each prints its plan and sends nothing unless you add
`--yes-modify-my-library`; with `--dry-run` it prints the scrubbed request
instead. Record names come from a sync run with `--names --albums`.

Shared albums, read-only (these commands send no change):

| Command | What it does |
|---|---|
| `--shared-albums` | list the CloudKit shared albums and the legacy shared streams with their item counts, owners (masked) and the share fields and album keys the client does not know |
| `--shared-album NAME_OR_ID --limit N [--thumbs N] [--download ID]` | sync one shared album (title, zone name, stream guid, or `#N` from the `--shared-albums` listing; titles compare case-insensitively) into the scratch database the way the app does, report the renditions iCloud offers, and optionally fetch thumbnails or download one item into `OUT/Shared Albums/<name>/` |

Titles stay hidden without `--names`; `--dump DIR` writes their scrubbed raw
JSON like any other request.

### Testing against a real account

The write protocol was built from public descriptions and checked against the
scripted iCloud only. Try it on your own account in this order, stopping at the
first surprise:

1. `nimbus-auth-cli --session-file ~/nimbus-session` once (password and
   two-factor code).
2. A read-only sample: `nimbus-sync-cli --session-file ~/nimbus-session
   --library ~/nimbus-scratch.sqlite --limit 100 --dump ~/nimbus-dump`.
3. The full index: the same with `--limit 0`.
4. Changes since then: the same with `--changes`.
5. Shared albums, read-only: `nimbus-sync-cli --session-file ~/nimbus-session
   --shared-albums --dump ~/nimbus-dump-shared` (add `--names` to see the
   titles and ids), then one album with `--library ~/nimbus-shared-scratch.sqlite
   --shared-album ID --limit 20 --thumbs 5`.
6. One favorite on a test photo: `--favorite RECORD on` with `--dry-run`, then
   with `--yes-modify-my-library`; check it on another device; turn it off again.
7. A throwaway album: `--create-album`, `--album-add`, `--album-remove`,
   `--rename-album`, `--delete-album`, each checked on another device.
8. Upload last, with a test picture: `--upload FILE`.

Only then turn on *Allow changes to my iCloud library* in the app.

## How the pieces fit

```
 QML (src/app/qml)  ──  AppController ── AccountController ── icloud::Session
                          │    │                                 (SRP, 2FA, cookies,
                          │    │                                  trust token, wallet)
                          │    ├─ PhotoModel / AlbumsModel ── store::Library (SQLite)
                          │    ├─ WriteController / UploadQueue (favorites, albums, uploads)
                          │    ├─ ThumbnailImageProvider → ThumbnailBroker → ThumbnailSource
                          │    └─ EngineSyncStatus (footer, "Try Again")
                          │
                          └─ while signed in:
                               icloud::PhotosClient (CloudKit queries, private and shared db)
                               sync::SyncEngine   → full index, then incremental changes,
                                                     written to store::Library on a worker thread
                                                     (shared albums too: one album per
                                                     SharedCollection zone or legacy
                                                     stream, read-only)
                               sync::MediaFetcher → thumbnails into store::ThumbnailCache,
                                                     originals into ~/Pictures, stream URLs
                               sync::Mutator      → favorite and album changes (records/modify)
                               sync::Uploader     → uploads, then the new asset into the store
```

`AppController` builds the pipeline when the session is signed in, stops it on
sign-out or session expiry and rebuilds it after re-authentication. Without a
pipeline (offline, restoring) thumbnails come from the cache only.

## Layout

```
CMakeLists.txt                          top-level project, dependency checks
src/icloud/                             `icloud` static library: iCloud web API client
  icloud/*.h                            public headers, included as <icloud/xxx.h>
src/store/                              `store` static library: SQLite metadata and thumbnail cache
  store/*.h                             public headers, included as <store/xxx.h>
src/sync/                               `sync` static library: SyncEngine, Mapper, MediaFetcher, Mutator, Uploader
  sync/*.h                              public headers, included as <sync/xxx.h>
src/app/                                `nimbusphotos` executable and QML module org.thescruggs.nimbusphotos
  main.cpp
  core/                                 `nimbusapp_core`: controllers, models, thumbnail provider,
                                        account storage, pipeline adapters
  dev/                                  `nimbusapp_fake`: scripted iCloud for --fake-icloud and tests,
                                        --dev-script driver, run-headless.sh
  qml/                                  QML UI
src/tools/                              nimbus-auth-cli, nimbus-sync-cli (developer tools, not installed)
tests/                                  QtTest unit and integration tests, run by ctest
  icloud/fakeapple.h, fakephotos.h      scripted Apple sign-in and photos container
scripts/build.sh                        configure, build and test
packaging/arch/PKGBUILD                 -git package built from this checkout
org.thescruggs.nimbusphotos.desktop     desktop entry
org.thescruggs.nimbusphotos.metainfo.xml  AppStream metadata
nimbusphotos.notifyrc                   KNotification events
```
