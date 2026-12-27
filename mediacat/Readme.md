# mediacat

A lightweight, high-performance command-line media cataloger and duplicate finder written in C for Linux.
Designed for indexing large offline and multi-host collections of audio, video, and e-books stored across
multiple internal and removable hard drives.

## Features

- **Multi-Host & Offline Storage Indexing**: Tracks files by `(host, disk_label, rel_path)` in a centralized
  SQLite database (`WAL` mode). Supports merging databases scanned independently on different machines
  (`--merge`).
- **Fast Incremental Rescans**: Skips reading, hashing, and metadata extraction for unchanged files (`size` +
  `mtime`) while automatically pruning deleted files from the database upon scan completion.
- **7-Point Partial SHA-256 Hashing**: Computes a fast partial hash from the file size and seven 4K-aligned
 64 KB chunks distributed across the file (full hash for files ≤ 448 KB), eliminating false collisions in
 container headers without reading entire multi-gigabyte video files.
- **Rich Metadata Extraction**:
  - **Audio** (`mp3`, `ogg`, `flac`, `ape`, `m4a`, `opus`): Extracts artist, album, track title, year, and
    duration via `libavformat`.
  - **Video** (`mkv`, `mp4`, `avi`, `mov`, `wmv`, `ts`, `m4v`): Verifies actual video streams
    (`AVMEDIA_TYPE_VIDEO`), reads container duration and embedded titles via `libavformat`, parses release years
    from filenames, and optionally resolves localized/original titles and IDs via TMDB API (`-DTMDB=ON`).
  - **E-Books & Documents** (`fb2`, `epub`, `odt`, `pdf`, `txt`, `doc`, `djvu`): Extracts title, author, year,
    and ISBN using `libxml2` (`fb2`/`epub`/`odt`) and `poppler-glib` (`pdf`, with fallback to first-page text
    extraction when PDF Info metadata is empty).
- **Archive Inspection**: Transparently indexes books inside `.zip`, `.7z`, `.gz`, `.tar`, and non-solid
  `.rar` archives via `libarchive`. By default, scans only archives whose path contains `book` or `книг`
  (case-insensitive); override with `-a` / `--all`.
- **Automatic Legacy Charset Conversion**: Detects non-UTF-8 text encodings (`KOI8-R`, `CP1251`, `CP866`,
  etc.) using `libenca` and converts tags, filenames, and plain-text books to UTF-8 via `iconv`.
- **UTF-8 Case-Insensitive Matching & 5-Tier Duplicate Detection**:
  1. **Exact Copies**: Byte-identical files matched by `(size, partial_hash)`.
  2. **Online Movie Matches**: Different rips/languages sharing the same `tmdb_id` (when built with `-DTMDB=ON`).
  3. **Audio Duplicates**: Tracks grouped by case-insensitive `(artist, title)` within ± 3s duration, keeping
     the largest file (e.g., lossless) as primary.
  4. **Offline Movie Matches**: Films matched by normalized/embedded title within ± 15% duration (catching 
     theatrical vs. director's cuts) or identical duration (± 5s) with matching year.
  5. **Book Duplicates**: Books (including archive entries) matched by `(ISBN, title)` or `(title, author)`.
- **Shell-Escaped Duplicate Export**: Exports duplicate file lists (`--export`) with POSIX shell escaping
  (`\ `, `\'`, `\(`, etc.), marking the largest/primary copy as `# KEEP`.

---

## Dependencies

### Required
- C11 compiler (`gcc` or `clang`) and `CMake >= 3.16`
- [`libusefull_macros`](https://github.com/eddyem/snippets_library) (CLI parsing, memory helpers, colored TTY output)
- `sqlite3` (`libsqlite3`)
- `FFmpeg` (`libavformat`, `libavutil`)
- `OpenSSL` (`libcrypto` for `EVP_sha256`)
- `libarchive`
- `libxml2` (`libxml-2.0`)
- `poppler-glib`
- `libmagic` (`sys-apps/file`)
- `libenca`

### Optional (`-DTMDB=ON`)
- `libcurl`
- `libcjson`

---

## Building & Installation

### Offline Build (Default, No Network Dependencies)
```bash
mkdir build && cd build
cmake ..
make -j$(nproc)
```

### Online Build (With TMDB API Support)
```bash
mkdir build && cd build
cmake -DTMDB=on ..
make -j$(nproc)
```

### CMake Options

| Option | Default | Description |
| :--- | :---  | :--- |
| `-DTMDB=on`  | `off` | Enable `USE_TMDB` macro and link `libcurl` + `libcjson` for TMDB movie lookup |
| `-DDEBUG=on` | `off` | Build in debug-mode |

---

## Command-Line Usage

```text
mediacat [options]
```

### Options

| Flag | Long Option | Argument | Description |
| :--- | :--- | :--- | :--- |
| `-a` | `--all` | None | Scan all archives (not only paths containing `book` or `книг`) |
| `-d` | `--db` | `<path>` | Path to SQLite database (default: `mediacat.db`) |
| `-s` | `--scan` | `<dir>` | Directory path to scan recursively |
| `-l` | `--label` | `<name>` | Disk label / volume identifier (required with `--scan`) |
| `-H` | `--host` | `<name>` | Machine hostname (default: system `gethostname()`) |
| `-k` | `--tmdb` | `<key>` | TMDB API v3 key *(only when built with `-DTMDB=ON`)* |
| `-p` | `--proxy` | `<url>` | HTTP/SOCKS5 proxy URL for TMDB, e.g. `socks5h://127.0.0.1:1080` *(only with `-DTMDB=ON`)* |
| `-m` | `--merge` | `<file>` | Merge external `.db` file into master database (repeatable) |
| `-f` | `--find` | `<query>` | Search catalog by title, original title, author/artist, or filename |
| `-D` | `--dups` | None | Analyze database and print all 5 categories of duplicates |
| `-e` | `--export` | `<file>` | Export shell-escaped duplicate paths to a text file |
| `-L` | `--list` | `[type]` | List database contents (`audio`, `video`, `books`, or omit for all) |

---

## Examples

### 1. Indexing Drives
Scan a local media drive (only scanning archives in book-related directories):
```bash
./mediacat -s /mnt/hdd_media -l "WD_4TB_01" -d /var/db/mediacat.db
```

Scan a dedicated archive drive checking every archive regardless of directory name:
```bash
./mediacat -s /mnt/archives -l "Books_Backup" -a -d /var/db/mediacat.db
```

Scan with TMDB lookup via SOCKS5 proxy *(requires `-DTMDB=ON`)*:
```bash
./mediacat -s /mnt/movies -l "Movies_2TB" -k "YOUR_TMDB_KEY" -p "socks5h://127.0.0.1:1080" -d pc2.db
```

### 2. Merging Databases Across Machines
Combine databases collected on remote hosts (`pc2.db`, `laptop.db`) into the master catalog:
```bash
./mediacat -d /var/db/mediacat.db -m pc2.db -m laptop.db
```
*(Existing records for any `(host, disk_label)` present in the imported database are atomically replaced.)*

### 3. Searching & Listing
Search across all indexed disks (including disconnected drives):
```bash
./mediacat -d /var/db/mediacat.db -f "Die Hard"
./mediacat -d /var/db/mediacat.db -f "Желязны"
```

List indexed entries by category:
```bash
./mediacat -d /var/db/mediacat.db --list
./mediacat -d /var/db/mediacat.db --list=audio
./mediacat -d /var/db/mediacat.db --list=video
./mediacat -d /var/db/mediacat.db --list=books
```

### 4. Finding & Exporting Duplicates
Print duplicate report to terminal and export shell-escaped paths to `dups.txt`:
```bash
./mediacat -d /var/db/mediacat.db -D -e dups.txt
```

Sample output in `dups.txt`:
```text
### SECTION 3: AUDIO TRACKS WITH SAME METADATA & DURATION ###

# Audio: Marillion & The Positive Light - Estonia (dance remix) (x2)
# KEEP (11:44, 28.60 MB): eddy:locdb/01\ -\ Estonia\ dance remix.m4a
eddy:locdb/Est.mp3  # 11:44, 11.06 MB
```

---

## Project Architecture

| File | Responsibility |
| :--- | :--- |
| `main.c` | CLI option parsing (`sl_parseargs`), recursive filesystem traversal (`fts`), MIME pre-filtering (`libmagic`), and scan orchestration. |
| `extractors.h` / `extractors.c` | 7-point partial SHA-256 hashing, `libenca` + `iconv` UTF-8 normalization, `libavformat` header/tag reader, `libxml2`/`poppler` book parsers, `libarchive` stream reader, and optional TMDB HTTP client. |
| `db.h` / `db.c` | SQLite schema management, custom `UTF8_NOCASE` collation (`mbrtowc`/`towlower`), `scan_token` pruning, database merging, search, duplicate grouping queries, and POSIX path escaping. |
| `CMakeLists.txt` | Build configuration and `pkg-config` dependency resolution. |

---

## Database Schema (`files` table)

| Column | Type | Description |
| :--- | :--- | :--- |
| `id` | `INTEGER` | Primary key |
| `host` | `TEXT` | Hostname where the drive was scanned |
| `disk_label` | `TEXT` | User-assigned volume/disk label |
| `rel_path` | `TEXT` | Path relative to the scanned root directory |
| `filename` | `TEXT` | Base filename |
| `inner_path` | `TEXT` | Path inside archive (empty string for standalone files) |
| `media_type` | `INTEGER` | `1` = Audio, `2` = Video, `3` = Book |
| `size` | `INTEGER` | File size in bytes |
| `mtime` | `INTEGER` | Last modification timestamp (Unix epoch) |
| `partial_hash` | `TEXT` | 64-character hex SHA-256 digest of sampled file blocks |
| `title` | `TEXT` | Track title, localized/cleaned movie title, or book title |
| `orig_title` | `TEXT` | Original movie title (from container tag or TMDB) |
| `artist_author` | `TEXT` | Track artist or book author |
| `album` | `TEXT` | Audio album name |
| `year` | `INTEGER` | Release or creation year |
| `duration_sec` | `INTEGER` | Media duration in seconds |
| `tmdb_id` | `INTEGER` | TMDB movie ID (`0` if unresolved/offline) |
| `isbn` | `TEXT` | Book ISBN (from `fb2` or `epub` metadata) |
| `scan_token` | `INTEGER` | Session timestamp used to prune deleted files on rescan |
