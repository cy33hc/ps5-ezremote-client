# Port Plan: Resumable + Parallel Thread Background Downloads — ps5-ezremote-server

**Source:** `ps4-ezremote-server` (`/home/cyee/ps4projects/ps4-ezremote-client/ps4-ezremote-server`)
**Target:** `ps5-ezremote-server` (`/home/cyee/ps5projects/ps5-ezremote-client/ps5-ezremote-server`)
**Date:** 2026-12-20
**Companion doc:** `PORT_PLAN_parallel_download.md` (client-side port; its "scope boundaries"
explicitly excludes the server payload's background downloader — this plan covers it).

---

## 1. Current state

### What ps5-ezremote-server already has

- **Background download queue**: `bg_download_list` (deque of `BgDownloadData`) driven by
  `DownloadFilesThread()` (`source/server/http_server.cpp` ~L346), with rest-mode pause
  (`in_rest_mode` + `download_pause_mutex/cond`, toggled by `main.cpp`'s
  `SCE_SYSTEM_SERVICE_EVENT_BEFORE_SLEEP/ON_RESUME` → `PauseDownloadThread/ResumeDownloadThread`).
- **Single-stream resumable download, inline**: `STATE_PENDING` → `RemoteClient::Get(dest.tmp, src)`;
  `STATE_DOWNLOADING/RESUMED/FAILED (failed_attempts < 5)` → resume from `<dest>.tmp` size via
  `Get(dest.tmp, src, offset)`; FTP progress via `g_bytes_transfered`/`g_dl_offset` +
  `DownloadFtpCallback`. No retries counter beyond 5 attempts, no backoff slices, no cancel-aware sleep.
- **Endpoints**: `POST /download_url`, `GET /get_download_state`, `POST /clear_download_history`
  (with `remove_requested` deferred-erase pattern) — already identical in shape to ps4's.
- **Client pool**: `AcquireRemoteClient(host_info, reusable)` / `ReleaseRemoteClient(client, success)`
  (~L214–343), mutex-protected and safe to call from multiple threads; `ResetTransferState()` exists.
- **Range-read client API — already ported**: `RemoteClient::GetRange(path, DataSink&, size, offset)`
  is declared pure-virtual and implemented in `BaseClient` (httplib), `FtpClient`, `SFTPClient`,
  `NfsClient`, `SmbClient`; WebDAV/ArchiveOrg inherit `BaseClient`'s. (ps5 has no gdrive client —
  ps4's server does; nothing to port there.)
- **Notifications**: `Util::Notify()` and `Util::RichNotify(id, ...)` (ps5's bg-download thread uses
  `RichNotify` per item).

### What ps4 adds (the delta to port)

The ps4 server carries the parallel pipeline that was ported from its client's `actions.cpp`
(git: `3e9955d initial multi thread download`, `8b6751e adjust memory caps`, `8ef41c5 remove debug logs`),
all inside `source/server/http_server.cpp`:

1. **Parallel partitioned downloads** (`DownloadFileParallel`, L1144–1461):
   - Splits the file into N = `num_of_threads` static partitions of `ceil(total/N)` bytes; one worker
     thread per partition streams its range through its own pooled connection
     (`GetRange` → `DataSink`), with per-worker retry + cancel-aware 1 s backoff (100 ms slices).
   - A staging buffer publishes each finished 128 KB piece to a capped FIFO
     (`1 × threads` pieces in flight; blocking publish = backpressure throttling the socket).
   - One writer thread lands pieces at absolute offsets (any order) under the allocation coordinator
     lock; the part file is only ever grown (`truncate()` zero-fill up to a partition's start offset
     before its request opens), never shrunk.
   - A `.part.state` **resume sidecar** (magic `EZPD`, version, partition count, total size,
     per-partition landed prefix) survives failures/rest mode/shutdowns; a leftover single-stream
     `.part`/`.tmp` prefix (no sidecar) is remapped onto the current partitions; a sidecar from a
     different layout is discarded with the part file.
   - Single global pipeline (`parallel_job_mutex` held for the whole run); a second concurrent
     parallel download queues instead of racing.
   - Return contract `1` = done+renamed, `0` = failed/stopped (part file kept for resume),
     `2` = no worker reached the source (item left untouched, attempt not counted).
2. **Sidecar-aware single-stream fallback** (`DownloadFileResumable`, L996–1141): downloads into
   `<dest>.part` (migrating legacy `<dest>.tmp`), honors per-download retries, finishes a
   complete-but-unrenamed part file, discards untrusted `.part`+`.state` pairs.
3. **Router** `DownloadBgFile()` (L1463): parallel when `file_size > 0 && threads > 1`, else
   single-stream resumable.
4. **`DownloadFilesThread` rewrite** (L1489–1585): drives items through `DownloadBgFile` with the
   1/0/2 contract instead of inline transfer code.
5. **Per-download transfer settings**: `BgDownloadData.retries` / `.num_of_threads` (`-1` = unset →
   server defaults `EZ_SERVER_PARALLEL_DOWNLOAD_THREADS 3`, `EZ_SERVER_PARALLEL_DOWNLOAD_RETRIES 3`,
   max 6), parsed in `/download_url` (optional JSON fields, backward compatible) and persisted in
   the bg-download history JSON.
6. **Client plumbing for it** (`SetReadBufferSize` on pooled clients, 206-range validation in
   `BaseClient::GetRange`, smaller per-connection read buffers) — see §2.

---

## 2. Key ps4 → ps5 adaptations (not copy-paste)

| Area | ps4 | ps5 adaptation |
|---|---|---|
| **FS layer** | POSIX fd-based `FS` (commit `8c4a9b7` converted the whole fs: `int Create/OpenUpdate/…`, `Seek(int fd,…)`) | ps5 fs is **`FILE*`-based**. Do **not** port the fs overhaul — keep ps5's API and adapt the pipeline: `part_fd`/`state_fd` become `FILE*`. Add only `FS::OpenUpdate()` (`fopen(path, "r+b")`: fails if missing, no truncate) and `FS::SetSize(path, size)` (`truncate()`; `<unistd.h>` already included in fs.cpp). |
| **`FS::Seek` semantics** | `lseek()` returns the new position; the ported writer checks `FS::Seek(fd, offset) == (int64_t)offset` | ps5's `Seek` returns `fseek`'s 0/-1. **No other caller exists in the ps5 server** (verified) → change ps5 `FS::Seek` to return the resulting position (`fseek` + `ftell`) so the ported check works verbatim. |
| **stdio buffering vs sidecar** | `write()` is unbuffered: the sidecar can never claim bytes that aren't on disk | With `FILE*`/`fwrite`, a piece can still sit in the stdio buffer when the sidecar is rewritten → a kill in that window would skip missing bytes on resume and **corrupt the file**. Add `FS::Flush(FILE*)` (one-liner) and flush the part file after each piece write and the sidecar after each rewrite in `ParallelWriterThread`. ps5-only requirement. |
| **`BaseClient::GetRange`** | Validates the response: rejects non-206 (except 200 at offset 0) with "Unexpected HTTP status %d for range request" (baseclient.cpp L152–165) | ps5's version (baseclient.cpp L117–138) has **no status check** — a source ignoring `Range` would land wrong bytes at wrong offsets. Port the validation; it is required for parallel correctness. |
| **`SetReadBufferSize`** | `virtual void SetReadBufferSize(uint32_t){}` on `RemoteClient`; overrides in Base/Ftp/Nfs/Sftp/Smb (64 KB members); ps4's httplib is patched with `set_read_buffer_size` (httplib.h L90 default 512K, ClientImpl member + setter, `read_content` arg) | Add the no-op virtual to ps5 `remote_client.h` + the five overrides, switching their download-path buffer allocations to a `read_buffer_size` member (ps5 today: ftp 1 MB constant, smb `max_read_size` 1 MB, nfs `BUF_SIZE`, sftp `FTP_CLIENT_BUFSIZ`). **Skip the httplib patch first**: `ParallelSinkWrite` accepts any chunk size, so ps5's stock 16 KB `CPPHTTPLIB_RECV_BUFSIZ` works; the httplib patch (or a `-DCPPHTTPLIB_RECV_BUFSIZ=` bump in CMakeLists) is an optional throughput follow-up. |
| **Notifications** | `Util::Notify("Started download %s", …)` | ps5's bg-download thread uses `Util::RichNotify(item.id, …)` — keep `RichNotify` everywhere in the ported code. |
| **Rest mode** | `ParallelStopped() = stop_download \|\| in_rest_mode` | Identical globals exist in ps5 (`in_rest_mode` set by `main.cpp`'s system-event thread) — port verbatim. Workers poll it; the queue/publish waits already end on it. |
| **gdrive / refresh_token** | ps4 server has a gdrive client; `/download_url` parses `refresh_token` | ps5 server has no gdrive client — skip that field (note the omission). |
| **Memory constants** | `PARALLEL_DOWNLOAD_CHUNK_SIZE` 128 KB, `QUEUE_CHUNKS_PER_THREAD` 1 (ps4 payload heap is small), `DOWNLOAD_READ_BUFFER_SIZE` 128 KB | Keep ps4's tuned values as the starting point; they bound peak pipeline memory at ≈ threads × (staging + queued + read buffer) ≈ 1–2 MB for 3 workers. Tunable later if PS5 heap allows. |
| **Includes** | http_server.cpp already includes `<atomic> <chrono> <condition_variable> <stdarg.h>` | Add them to ps5's http_server.cpp (it has `<mutex> <vector> <string> <map>` + pthread/unistd). |

---

## 3. Phases

### Phase 1 — FS foundations (`source/fs.h` / `source/fs.cpp`) — ✅ DONE 2026-12-20

- `FILE *OpenUpdate(const std::string &path);` — `fopen(path, "r+b")` (fails when the file does not
  exist; never truncates). Mirror ps4 `fs.cpp` L111–117 comment.
- `int SetSize(const std::string &path, uint64_t size);` — `truncate(path.c_str(), (off_t)size)`
  (growing zero-fills the tail). Mirror ps4 `fs.cpp` L183–189.
- `void Flush(FILE *f);` — `fflush(f)` (new; see §2 stdio-buffering row).
- Change `FS::Seek` to return the resulting position (`fseek` then `ftell`; -1 on error) — safe,
  no existing callers.

### Phase 2 — Client API finishing (`source/clients/*`) — ✅ DONE 2026-12-20

- `remote_client.h`: add `virtual void SetReadBufferSize(uint32_t size) {}` next to
  `ResetTransferState()`.
- `baseclient.h/.cpp`: `uint32_t read_buffer_size = 65536;` member + override (ps4 baseclient.h
  L26/L38, baseclient.cpp L229–234 — omit the `client->set_read_buffer_size()` call, see §2).
  Port the **206 validation** into `GetRange` (ps4 baseclient.cpp L152–165).
- `ftpclient.h/.cpp`: `read_buffer_size` member (default 65536) + override (ps4 ftpclient.h
  L101/L109); use the member in `FtpGet` and `GetRange(path, DataSink…)` read-buffer allocations
  instead of the `FTP_CLIENT_BUFSIZ` constant (ps4 ftpclient.cpp L1248+).
- `nfsclient.h` (L26/L33), `sftpclient.h` (L22/L30): same member + override; switch their
  `GetRange` `malloc(BUF_SIZE / FTP_CLIENT_BUFSIZ)` to the member.
- `smbclient.h`: port ps4's block — `SetReadBufferSize` override setting `max_read_size`,
  default `65536` (ps5 currently 1 MB); `GetRange` already caps at the negotiated max.

### Phase 3 — Data model + config (`source/config.h`, `source/config.cpp`, `/download_url`) — ✅ DONE 2026-12-20

- `config.h` `BgDownloadData`: add
  `int32_t retries = -1;` and `int32_t num_of_threads = -1;` with ps4's comment block
  (ps4 config.h L69–73).
- `http_server.cpp` `/download_url` (~L583): parse optional `"retries"` and `"num_of_threads"`
  (cap threads at `MAX_PARALLEL_DOWNLOAD_THREADS`); ps4 http_server.cpp L1723–1736 is the template.
  Skip ps4's `refresh_token` (no gdrive).
- `config.cpp` `LoadBgDownloadData`/`SaveBgDownloadData`: read/write both fields
  (ps4 config.cpp L264–269, L322–323). Old saved histories lack the fields → sentinel `-1` →
  server defaults. Backward compatible.

### Phase 4 — Parallel pipeline + downloader rewrite (`source/server/http_server.cpp`, ~1100 lines) — ✅ DONE 2026-12-20

Port ps4 http_server.cpp L399–1585 into ps5's `namespace HttpServer`, adapting per §2:

- **Constants** (ps4 L425–440): `PARALLEL_DOWNLOAD_CHUNK_SIZE (128*1024)`,
  `PARALLEL_DOWNLOAD_QUEUE_CHUNKS_PER_THREAD 1`, `PARALLEL_STATE_MAGIC 0x455A5044u` ("EZPD"),
  `PARALLEL_STATE_VERSION 1u`, `MAX_PARALLEL_DOWNLOAD_THREADS 6`,
  `EZ_SERVER_PARALLEL_DOWNLOAD_THREADS 3`, `EZ_SERVER_PARALLEL_DOWNLOAD_RETRIES 3`,
  `DOWNLOAD_READ_BUFFER_SIZE (128*1024)`, `MIN(a,b)`.
- **Structs** (L442–501): `ParallelJob` (note: `FILE *part_file; FILE *state_file;` instead of
  fds), `ParallelPartArg`, `ParallelPendingChunk`, `ParallelState`, `ParallelStreamCtx`.
- **Globals** (L504–534): queue + mutex/CV, `parallel_abort`, allocation coordinator
  (`parallel_alloc_mutex`, `parallel_allocated`), `parallel_workers_remaining`,
  `parallel_workers_acquired`, single-instance `parallel_job_mutex`, `parallel_error`.
- **Helpers** (L538–947): `ParallelStopped`, `ParallelJobError`, `ParallelStop`,
  `ParallelReportProgress` (writes `job->item->bytes_transfered` — feeds the existing
  `/get_download_state` bar), `ParallelEnsureAllocated` (`FS::SetSize`), `ParallelPublish`
  (ownership-transferring FIFO with 250 ms capacity wait), `ParallelSinkWrite` (staging → publish,
  backpressure), `ParallelPartRun` (attempt loop, retry backoff in 100 ms slices, resume after the
  last queued piece), `ParallelPartThread`, `ParallelWriterThread` — plus the **ps5-only flushes**:
  `FS::Flush(part)` after each piece write and `FS::Flush(state)` after each sidecar rewrite.
- `PartialPath()` / `MigrateLegacyTmpFile()` (L949–965): migrate ps5's existing `<dest>.tmp`
  leftovers onto `<dest>.part` so old interrupted downloads resume instead of restarting.
- `BgDownloadThreads()` / `BgDownloadRetries()` (L967–994): clamp client-provided or default values
  (threads 1–6, retries 0–20).
- `DownloadFileResumable(BgDownloadData&)` (L996–1141): sidecar-aware single-stream path —
  `.tmp` migration; complete-sidecar → finish rename; untrusted pair → discard both; retries loop
  with cancel-aware backoff; `file_size` sanity (offset > size → restart); `FS::MkDirs`; FTP
  progress callback wiring (`g_bytes_transfered`/`g_dl_offset`/`DownloadFtpCallback` — already in
  ps5); returns 1/0/2.
- `DownloadFileParallel(BgDownloadData&)` (L1144–1461): pipeline-mutex wait; sidecar validation
  (magic/version/part-count/size; all-landed → rename; mismatch → discard); legacy-prefix remap;
  fresh start (create `.part` + zeroed `.state`; fall back to `DownloadFileResumable` on FS or
  `pthread_create` failure); allocator init from on-disk size; spawn writer + workers
  (`pthread_create`, claim worker slots before start); join; rename on complete, else keep
  `.part`+`.state`. Workers use ps5's `AcquireRemoteClient(job->host_info, true)` /
  `ReleaseRemoteClient(client, streamed)` and `client->SetReadBufferSize(DOWNLOAD_READ_BUFFER_SIZE)`.
- `DownloadBgFile(BgDownloadData&)` router (L1463–1468).
- **`DownloadFilesThread` rewrite** (L1489–1585): replace the inline transfer code with
  `DownloadBgFile` + 1/0/2 handling (`1` → `STATE_SUCCESS`; `0` → `STATE_FAILED` +
  `failed_attempts++` + `sleep(failed_attempts * 5)`; `2` → leave item untouched); keep the
  rest-mode pause gate, the `remove_requested` sweep, and ps5's `Util::RichNotify(item.id, …)`
  notifications; `size_t` loop index.
- Add includes: `<atomic>`, `<chrono>`, `<condition_variable>`, `<stdarg.h>`, `<cstring>`.

### Phase 5 — Build & verify (build ✅ 2026-12-20; device test checklist pending)

- No `CMakeLists.txt` changes (no new translation units). Rebuild `ezremote-server.elf` in the
  existing `ps5-ezremote-server/build/` cmake dir and package the payload as usual.
- Test checklist:
  1. Web-UI "download to console" of a >100 MB file from an HTTP source: several concurrent
     connections, `.part` + `.part.state` appear, `/get_download_state` bar advances
     (aggregate `bytes_transfered`), final rename, sidecar removed.
  2. Kill the payload mid-download, relaunch → per-partition resume completes.
  3. Rest mode mid-download (`BEFORE_SLEEP` pauses the thread; running workers see `in_rest_mode`
     via `ParallelStopped`) → `ON_RESUME` continues without corruption.
  4. Thread count changed between runs (3 → 6): legacy-prefix remap completes the file; a
     sidecar from a different layout is discarded and the download restarts cleanly.
  5. Leftover `<dest>.tmp` from the current ps5 build is migrated and resumed, not restarted.
  6. `size == 0` (unknown) or threads = 1 → single-stream resumable path (`.part` resume, no
     sidecar) still works.
  7. A source that ignores `Range` (answers 200) → `GetRange` rejects it; the part file is not
     polluted; download fails with the "Unexpected HTTP status" message.
  8. FTP, SFTP, SMB, NFS sources each complete a parallel download (covers every `GetRange`
     implementation + `SetReadBufferSize` override).
  9. Two queued downloads: the second waits on `parallel_job_mutex` (one pipeline at a time),
     both finish correctly.
  10. Peak memory bounded (~threads × 3 × 128 KB + client buffers); no OOM with 3 workers.
  11. Old `bg_download_history` JSON without the new fields loads; defaults (3 threads / 3
      retries) apply; new fields persist across restarts.

### Phase 6 — Client-side follow-up — ✅ DONE 2026-12-20 (uncommitted; client per-server config already landed)

The server works standalone with its defaults (3 threads / 3 retries). To let the client choose
per download, ps4 has (port later, together with the client plan's Phase 2 per-server config):

- `ps4-ezremote-client/source/actions.cpp` L1815–1817: `DownloadToConsole` adds
  `retries` + `num_of_threads` from `remote_settings` to the server `/download_url` body.
- `ps4-ezremote-client/source/server/http_server.cpp` L4855–4871 + L4929–4932: the client's
  `/__local__/download_url` forwards optional `retries`/`num_of_threads` from the web UI.
- `ps4-ezremote-client/web/src/App.tsx` L1586 + `web/src/api/client.ts` L27: web UI dialog field
  `numOfThreads`.

---

## 4. Scope boundaries

- **In scope:** the server payload's background downloader (`/download_url` queue): parallel
  partitioned download, `.part`/`.part.state` resume, retries, per-download tuning fields, and the
  client-API/FS pieces they need.
- **Out of scope:** the pkg-install streaming paths (separate logic in both codebases; ps4's
  `PKG_INSTALL_READ_BUFFER_SIZE` tuning is not ported), ps4's gdrive client and `refresh_token`
  field (ps5 has no gdrive), ps4's httplib `set_read_buffer_size` patch (optional perf follow-up),
  ps4's whole-fs POSIX conversion (ps5 keeps `FILE*`), and everything in the client-side plan
  (`PORT_PLAN_parallel_download.md`).
- **Concurrency:** one global pipeline instance; a second concurrent parallel download waits on
  `parallel_job_mutex` — behavior preserved from ps4.
- **Memory bound:** 3 workers × (1 staging + 1 queued + 128 KB client read buffer) ≈ 1.5 MB plus
  the part file itself.

## 5. Reference map (ps4 → ps5)

| ps4 location | What | ps5 target |
|---|---|---|
| `source/server/http_server.cpp` L399–421 | pipeline design comment | same file, above the constants |
| L425–440 | constants (chunk 128K, EZPD, defaults 3/3, max 6) | same |
| L442–501 | `ParallelJob`/`ParallelPartArg`/`ParallelPendingChunk`/`ParallelState`/`ParallelStreamCtx` | same (fds → `FILE*`) |
| L504–534 | pipeline globals | same |
| L538–594 | `ParallelStopped`/`ParallelJobError`/`ParallelStop`/`ParallelReportProgress`/`ParallelEnsureAllocated` | same |
| L601–648 | `ParallelPublish` | same |
| L650–704 | `ParallelSinkWrite` | same |
| L706–827 | `ParallelPartRun` (worker + retry loop) | same |
| L829–843 | `ParallelPartThread` | same |
| L845–947 | `ParallelWriterThread` | same + `FS::Flush` after piece/sidecar writes |
| L949–965 | `PartialPath` / `MigrateLegacyTmpFile` | same |
| L967–994 | `BgDownloadThreads` / `BgDownloadRetries` | same |
| L996–1141 | sidecar-aware `DownloadFileResumable` (1/0/2) | replaces ps5 inline resume in `DownloadFilesThread` |
| L1144–1461 | `DownloadFileParallel` | same (pool/notify/FS adaptations per §2) |
| L1463–1468 | `DownloadBgFile` router | same |
| L1489–1585 | `DownloadFilesThread` rewrite | same (use `RichNotify(item.id, …)`) |
| L1697–1745 | `/download_url` with `retries`/`num_of_threads` | ps5 `/download_url` ~L583 (skip `refresh_token`) |
| `source/config.h` L59–77 | `BgDownloadData` + tuning fields | ps5 config.h L53–66 |
| `source/config.cpp` L264–269, L322–323 | history JSON persistence | ps5 config.cpp `Load/SaveBgDownloadData` |
| `source/fs.cpp` L111–117, L183–189 | `OpenUpdate`, `SetSize` | ps5 fs.h/fs.cpp (`FILE*` style) + new `Flush` |
| `source/clients/remote_client.h` L37 | `SetReadBufferSize` virtual | ps5 remote_client.h |
| `source/clients/baseclient.cpp` L139–174 (206 check L152–165), L229–234; `baseclient.h` L26, L38 | `GetRange` validation + read buffer | ps5 baseclient.cpp L117–138 (add check), baseclient.h |
| `source/clients/ftpclient.h` L101/L109; `ftpclient.cpp` L1248+ | FTP read-buffer member + `GetRange` | ps5 ftpclient |
| `source/clients/nfsclient.h` L26/L33; `sftpclient.h` L22/L30; `smbclient.h` L29 | protocol read-buffer overrides | ps5 nfs/sftp/smb clients |
| `source/http/httplib.h` L90; `httplib.cpp` L5760–5762, L7023–7025 | httplib read-buffer patch | **optional follow-up only** |