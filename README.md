# Blaze

Blaze is a local-first desktop application in development for organizing photos
and videos by date. It combines a C++ backend with a React interface hosted by
Tauri.

> **Development status:** Blaze is not production-ready. Test with disposable
> copies and folders, keep backups of your originals, and review the
> [known limitations](#known-limitations) before using it with real media.

## Features

- Scans folders recursively for JPEG, PNG, HEIC, MOV, and MP4 files.
- Uses ExifTool to read capture dates, falling back to file modification time
  when a capture date is unavailable.
- Organizes copies into date-based folders; source files are intended to remain
  unchanged.
- Uses SHA-256 hashes and SQLite to track processed files and skip duplicates.
- Displays sorting status and progress, and supports cancellation.
- Starts the backend as a Tauri sidecar during desktop development.

## Technology

| Component | Technology                               |
| --------- | ---------------------------------------- |
| Backend   | C++20, Drogon, SQLite, OpenSSL, ExifTool |
| Desktop   | Tauri and Rust                           |
| Frontend  | React, TypeScript, Vite                  |
| Tests     | GoogleTest and CTest                     |

## Prerequisites

The development workflow below has been exercised on **Apple Silicon macOS**.
Other platforms and distributable packages have not been verified.

- Xcode Command Line Tools and a C++20 compiler
- CMake 3.20 or newer and Git
- OpenSSL 3, SQLite, JsonCpp, c-ares, Brotli, and ExifTool
- Rust and Cargo, with the appropriate Tauri system prerequisites
- Node.js `^20.19.0` or `>=22.12.0`, and npm

CMake downloads Drogon, nlohmann/json, and GoogleTest during configuration.
Additional native libraries may be required by your local Drogon build. See
Tauri's [prerequisites](https://v2.tauri.app/start/prerequisites/) for the Rust
and platform setup.

## Development setup

Run the following commands from the repository root. On macOS with Homebrew,
the OpenSSL 3 path can be supplied explicitly:

```bash
cmake -S . -B build -DOPENSSL_ROOT_DIR="$(brew --prefix openssl@3)"
cmake --build build -j 4
```

For other environments, configure CMake with the appropriate dependency
locations instead of the Homebrew-specific option.

Tauri expects a sidecar binary named for the Rust host target. Create the
ignored sidecar directory and copy the backend into it:

```bash
mkdir -p frontend/src-tauri/binaries
cp build/Blaze "frontend/src-tauri/binaries/blaze-$(rustc -vV | sed -n 's/^host: //p')"
```

The sidecar binary is **not committed**. Rebuild and copy it again after
changing the backend; otherwise Tauri may run an outdated binary.

Install the frontend dependencies and launch the desktop app:

```bash
cd frontend
npm ci
npx tauri dev
```

Tauri starts the sidecar automatically. Do not start a second backend on port
`8080` at the same time. Vite serves the development frontend and proxies
`/api` requests to the local backend.

On first launch, both folder settings can be empty. Enter an existing source
folder and a destination path in the interface before starting sorting. The
current **Browse** buttons are disabled, so paths must be entered manually.
Use temporary test folders and disposable files while evaluating the app.

## macOS test bundle

On a native macOS build host, rebuild the backend and prepare the release
sidecar before building the app:

```bash
cmake --build build --target Blaze -j 4
cd frontend
bash scripts/prepare-macos-sidecar.sh && npx tauri build --bundles app --config src-tauri/tauri.macos-release.conf.json
```

The script uses the installed Homebrew libraries, checks their architecture and
dependencies, and stages them separately from the development sidecar. It
downloads and verifies ExifTool 13.69 when needed and caches the archive under
`build/dependencies/`. Bundled library licenses and ExifTool's original README
are included as resources. The packaged app requires `/usr/bin/perl` and uses
the bundled ExifTool for the default `exifToolPath`; an explicitly configured
path remains in effect.

The output is `frontend/src-tauri/target/release/bundle/macos/Blaze.app`.
This is an ad-hoc-signed test build, not a notarized distribution; downloaded
copies may be blocked or warned about by macOS. Hardened runtime is disabled
for this test build because ad-hoc-signed libraries do not have a developer
team identity. The macOS MVP targets macOS 26 or newer. The build has been
tested on the current Apple Silicon machine; an Intel build and clean-machine
testing have not yet been performed.

## Data and configuration

In the Tauri app, Blaze passes its application data directory to the backend
with `--data-dir`. On macOS this resolves to:

```text
~/Library/Application Support/com.stillthinking0410.blaze/
├── config/config.json
├── logs/blaze.log
└── database/blaze.db
```

The database location shown is the default. A relative configured
`databasePath` is resolved beneath the data directory; an absolute path is
used as configured. Changing the Tauri bundle identifier may change the app-data
directory. Existing databases are not automatically migrated.

Blaze creates a default configuration when its config file does not exist.
Set the source and destination in the app, or edit the generated JSON while
the backend is stopped. For example, the default settings are:

```json
{
  "sourceFolder": "",
  "destinationFolder": "",
  "databasePath": "database/blaze.db",
  "exifToolPath": "exiftool",
  "logFile": "logs/blaze.log",
  "maxThreads": 4
}
```

Set `sourceFolder` to an existing directory and `destinationFolder` to the
desired output path before sorting. `maxThreads` must be greater than zero;
`exifToolPath` can be a path to ExifTool or a command available on `PATH`.
With `--data-dir`, the backend writes its log to `logs/blaze.log` under that
directory; the `logFile` setting does not select that runtime log path.

Local runtime configs at `config/config.json` and
`frontend/config/config.json` are ignored by Git. The backend's config path
without `--data-dir` is `../config/config.json` relative to its working
directory, so its exact location depends on where it is launched. The Tauri
app's config lives in the app-data directory shown above. Avoid committing
personal folder paths or other private configuration.

To run the backend separately for development, supply an **absolute** data
directory:

```bash
./build/Blaze --data-dir /absolute/path/to/blaze-data
```

Without `--data-dir`, the backend retains its legacy working-directory-relative
paths. It listens on `127.0.0.1:8080`. Closing the Tauri app requests
cancellation of an active sort and waits for the backend to exit; cancellation
is cooperative, so the current file operation may need to finish first.

## Tests and checks

From the repository root:

```bash
cmake --build build -j 4
ctest --test-dir build --output-on-failure
```

Startup integration tests use port `8080`, and API tests use port `18080`.
Keep those ports free when running the suite.

To build or lint the frontend:

```bash
cd frontend
npm run build
npm run lint
```

To check the Tauri crate from the repository root:

```bash
cargo check --manifest-path frontend/src-tauri/Cargo.toml
```

## API overview

The backend exposes a local HTTP API:

| Method       | Path                           | Purpose                        |
| ------------ | ------------------------------ | ------------------------------ |
| `GET`, `PUT` | `/api/config`                  | Read or update folder settings |
| `POST`       | `/api/sorting/start`           | Start sorting                  |
| `GET`        | `/api/sorting/status`          | Read sorting status            |
| `GET`        | `/api/sorting/progress`        | Read progress                  |
| `GET`        | `/api/sorting/progress/stream` | Stream progress with SSE       |
| `POST`       | `/api/sorting/cancel`          | Request cancellation           |
| `POST`       | `/api/shutdown`                | Request backend shutdown       |

## Known limitations

- Packaged API connectivity has been tested on the current Apple silicon macOS only.
  Windows and Linux support is deferred beyond the macOS MVP.
- The macOS test bundle still needs clean-machine and Intel testing. DMG
  creation is blocked on the current machine by disk-image permission errors.
  Complete third-party license and redistribution review is still required.
- The shutdown lifecycle with active SSE streams requires further investigation.
- Desktop lifecycle testing has covered idle shutdown and one cancellation
  using temporary fixtures, not all failure or crash scenarios.
- The local API and sidecar lifecycle need further hardening before release.

## Project layout

```text
backend/             C++ backend headers and implementation
frontend/src/        React interface
frontend/src-tauri/  Tauri desktop host
tests/               C++ tests
```
