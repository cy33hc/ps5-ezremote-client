#include <string.h>
#include <stdlib.h>
#include <pthread.h>
#include <errno.h>
#include <stdarg.h>
#include <json-c/json.h>
#include "json_object_ref.h"
#include "activity.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>

#include "remote_pool.h"
#include <lexbor/html/parser.h>
#include <lexbor/dom/interfaces/element.h>
#include <minizip/unzip.h>
#include "clients/smbclient.h"
#include "clients/webdav.h"
#include "clients/apache.h"
#include "clients/github.h"
#include "clients/archiveorg.h"
#include "clients/ftpclient.h"
#include "clients/sftpclient.h"
#include "clients/myrient.h"
#include "clients/nginx.h"
#include "clients/npxserve.h"
#include "clients/nfsclient.h"
#include "clients/iis.h"
#include "clients/rclone.h"
#include "clients/remote_client.h"
#include "filehost/filehost.h"
#include "server/http_server.h"
#include "common.h"
#include "fs.h"
#include "config.h"
#include "windows.h"
#include "util.h"
#include "lang.h"
#include "actions.h"
#include "installer.h"
#include "sfo.h"
#include "zip_util.h"
#include "sceSystemService.h"

namespace Actions
{
    #define PARALLEL_DOWNLOAD_CHUNK_SIZE (1024 * 1024)
    // Pieces in flight (queued, waiting to be written to disk) are capped at this
    // many times the number of worker threads. Each worker additionally holds one
    // staging buffer, so download memory stays bounded at roughly three chunk
    // sizes per thread no matter how large the file is.
    #define PARALLEL_DOWNLOAD_QUEUE_CHUNKS_PER_THREAD 2

    // Resume sidecar format. The version, partition count and file size must all
    // match the current configuration, otherwise the sidecar - and the part file -
    // is discarded and the download starts over.
    #define PARALLEL_STATE_MAGIC 0x455A5044u // "EZPD"
    #define PARALLEL_STATE_VERSION 1u

    // -----------------------------------------------------------------------
    // Parallel partitioned downloads.
    //
    // The file is split into N = parallel_download_threads static partitions
    // of ceil(total/N) bytes. One worker thread per partition streams its
    // range through a single long-lived request; a staging buffer publishes
    // each finished 1 MB piece to a capped FIFO queue; one writer thread
    // lands the pieces at their absolute offsets and keeps the resume
    // sidecar up to date.
    //
    // A monotonic coordinator owns the part file's allocated size: worker i
    // grows the file up to its start offset (zero-filled) before opening its
    // request, the writer bumps the same counter under the same lock after
    // each piece, and the file is never shrunk - so no connection can idle
    // during zero-fill and no extension can cut off bytes another thread
    // already landed.
    // -----------------------------------------------------------------------

    struct ParallelJob
    {
        const char *src;
        std::string part_path; // target of the staggered pre-allocation
        uint64_t total_size;
        uint64_t num_parts;
        uint64_t part_size;    // partition width; the last one may be smaller
        uint64_t total_landed; // bytes written to the part file so far
        uint64_t landed[MAX_PARALLEL_DOWNLOAD_THREADS]; // bytes landed per partition
        char error[256];  // first failure reason, for the status message
        uint64_t activity_id; // the job's activity: progress and cancel checks
        int part_fd;       // shared part-file descriptor
        int state_fd;      // shared progress sidecar descriptor, -1 when absent
        int retries;       // extra attempts after the first, from the site settings
        RemoteSettings *settings; // site settings: worker connections and retries
        ParallelProgressFn progress_fn; // optional caller-side progress hook
        void *progress_arg;
    };

    // One worker per partition. resume_at is the first byte still missing in
    // the partition (start + the landed prefix from the state sidecar).
    struct ParallelPartArg
    {
        ParallelJob *job;
        int index;
        uint64_t start;
        uint64_t end;
        uint64_t resume_at;
    };

    struct ParallelPendingChunk
    {
        uint64_t part;   // partition the piece belongs to
        uint64_t offset; // absolute file offset of the piece
        uint64_t size;
        char *data; // malloc'd piece buffer owned by the queue
        ParallelPendingChunk *next;
    };

    // Resume sidecar: the landed prefix of every partition.
    struct ParallelState
    {
        uint32_t magic;
        uint32_t version;
        uint32_t num_parts;
        uint32_t reserved;
        uint64_t total_size; // the file this sidecar describes
        uint64_t landed[MAX_PARALLEL_DOWNLOAD_THREADS];
    };

    // Per-worker streaming context handed to the range callback.
    struct ParallelStreamCtx
    {
        ParallelJob *job;
        int part;
        uint64_t start;        // file offset the current attempt streams from
        uint64_t published;    // bytes of this attempt already queued for writing
        char *staging;         // worker-owned staging buffer; handed to the
                               // queue piece by piece (nullptr once consumed)
        uint64_t staging_fill;
        bool aborted;          // the consumer asked to stop (cancel or abort)
    };

    static std::mutex parallel_mutex;
    static char parallel_error[256];
    static std::mutex parallel_queue_mutex;
    static std::condition_variable parallel_queue_cv;
    static ParallelPendingChunk *parallel_queue_head;
    static ParallelPendingChunk *parallel_queue_tail;
    static uint64_t parallel_queue_count;
    static uint64_t parallel_queue_cap;
    static std::atomic<bool> parallel_abort{false};

    // Staggered pre-allocation coordinator. The part file is only ever grown
    // (zero-filled up to a partition's start offset), never shrunk, and the
    // writer keeps allocated in step with its writes under the same lock, so
    // a late extension can never cut off bytes another thread already wrote.
    static std::mutex parallel_alloc_mutex;
    static uint64_t parallel_allocated;

    // Workers that have not finished yet. The writer exits when the queue is
    // empty and no worker is left to feed it, even if the file is incomplete.
    static std::atomic<int> parallel_workers_remaining{0};

    // The partitioned pipeline (queue, abort flag, allocator) is one global
    // instance, so this lock is held for the whole run of a parallel
    // download. A second concurrent job waits for the lock - its activity
    // reports "Pending" - instead of racing on the shared state.
    static std::mutex parallel_job_mutex;

    // Per-operation inputs handed to worker threads, so a second operation
    // cannot change what a running one works on.
    struct TransferJob
    {
        std::vector<DirEntry> files;
        std::string target; // destination folder for copy/move
    };

    // Per-operation inputs, so two archive jobs cannot overwrite each other.
    struct ArchiveJob
    {
        std::vector<DirEntry> files;
        std::string target; // zip path or extract folder
    };

    // Remote transfers block inside Get, so a watcher feeds the activity's
    // progress from the connection's own counters.
    struct ProgressWatch
    {
        RemoteClient *client;
        uint64_t activity_id;
        std::atomic<bool> done;
    };

    static void *ProgressWatchThread(void *argp)
    {
        ProgressWatch *watch = (ProgressWatch *)argp;
        while (!watch->done)
        {
            Activities::Progress(watch->activity_id, watch->client->TransferredBytes(), watch->client->TotalBytes());
            usleep(200000);
        }
        delete watch;
        return NULL;
    }

    static std::vector<DirEntry> TakeSelection(const std::set<DirEntry> &multi, const DirEntry &single)
    {
        std::vector<DirEntry> files;
        if (multi.size() > 0)
            std::copy(multi.begin(), multi.end(), std::back_inserter(files));
        else
            files.push_back(single);
        return files;
    }

    static int FtpCallback(int64_t xfered, void *arg)
    {
        // The owning client is passed as the callback argument so progress stays
        // per-connection instead of going through the shared global.
        if (arg != nullptr)
            static_cast<FtpClient *>(arg)->SetTransferredBytes((uint64_t) xfered);
        return 1;
    }

    void RefreshLocalFiles(bool apply_filter)
    {
        // These fill the native file lists; headless has no UI to feed and the
        // web UI lists directories through its own endpoints.
        if (headless_mode)
            return;

        multi_selected_local_files.clear();
        local_files.clear();
        int err;
        if (strlen(local_filter) > 0 && apply_filter)
        {
            std::vector<DirEntry> temp_files = FS::ListDir(local_directory, &err);
            std::string lower_filter = Util::ToLower(local_filter);
            for (std::vector<DirEntry>::iterator it = temp_files.begin(); it != temp_files.end();)
            {
                std::string lower_name = Util::ToLower(it->name);
                if (lower_name.find(lower_filter) != std::string::npos || strcmp(it->name, "..") == 0)
                {
                    local_files.push_back(*it);
                }
                ++it;
            }
            temp_files.clear();
        }
        else
        {
            local_files = FS::ListDir(local_directory, &err);
        }
        DirEntry::Sort(local_files);
        if (err != 0)
            sprintf(status_message, "%s", lang_strings[STR_FAIL_READ_LOCAL_DIR_MSG]);
    }

    void RefreshRemoteFiles(bool apply_filter)
    {
        // Same as above; the null check also protects callers that run before
        // the console ever connected.
        if (headless_mode || remoteclient == nullptr)
            return;

        if (!remoteclient->Ping())
        {
            remoteclient->Quit();
            sprintf(status_message, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
            return;
        }

        std::string strList;
        multi_selected_remote_files.clear();
        remote_files.clear();
        if (strlen(remote_filter) > 0 && apply_filter)
        {
            std::vector<DirEntry> temp_files = remoteclient->ListDir(remote_directory);
            std::string lower_filter = Util::ToLower(remote_filter);
            for (std::vector<DirEntry>::iterator it = temp_files.begin(); it != temp_files.end();)
            {
                std::string lower_name = Util::ToLower(it->name);
                if (lower_name.find(lower_filter) != std::string::npos || strcmp(it->name, "..") == 0)
                {
                    remote_files.push_back(*it);
                }
                ++it;
            }
            temp_files.clear();
        }
        else
        {
            remote_files = remoteclient->ListDir(remote_directory);
        }
        DirEntry::Sort(remote_files);
    }

    void HandleChangeLocalDirectory(const DirEntry entry)
    {
        if (!entry.isDir)
            return;

        if (strcmp(entry.name, "..") == 0)
        {
            std::string temp_path = std::string(entry.directory);
            if (temp_path.size() > 1)
            {
                if (temp_path.find_last_of("/") == 0)
                {
                    sprintf(local_directory, "%s", "/");
                }
                else
                {
                    sprintf(local_directory, "%s", temp_path.substr(0, temp_path.find_last_of("/")).c_str());
                }
            }
            sprintf(local_file_to_select, "%s", temp_path.substr(temp_path.find_last_of("/") + 1).c_str());
        }
        else
        {
            sprintf(local_directory, "%s", entry.path);
        }
        RefreshLocalFiles(false);
        if (strcmp(entry.name, "..") != 0)
        {
            sprintf(local_file_to_select, "%s", local_files[0].name);
        }
        selected_action = ACTION_NONE;
    }

    void HandleChangeRemoteDirectory(const DirEntry entry)
    {
        if (!entry.isDir)
            return;

        if (!remoteclient->Ping())
        {
            remoteclient->Quit();
            sprintf(status_message, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
            return;
        }

        if (strcmp(entry.name, "..") == 0)
        {
            std::string temp_path = std::string(entry.directory);
            if (temp_path.size() > 1)
            {
                if (temp_path.find_last_of("/") == 0)
                {
                    sprintf(remote_directory, "%s", "/");
                }
                else
                {
                    sprintf(remote_directory, "%s", temp_path.substr(0, temp_path.find_last_of("/")).c_str());
                }
            }
            sprintf(remote_file_to_select, "%s", temp_path.substr(temp_path.find_last_of("/") + 1).c_str());
        }
        else
        {
            sprintf(remote_directory, "%s", entry.path);
        }
        RefreshRemoteFiles(false);
        if (strcmp(entry.name, "..") != 0)
        {
            sprintf(remote_file_to_select, "%s", remote_files[0].name);
        }
        selected_action = ACTION_NONE;
    }

    void HandleRefreshLocalFiles()
    {
        int prev_count = local_files.size();
        RefreshLocalFiles(false);
        int new_count = local_files.size();
        if (prev_count != new_count)
        {
            sprintf(local_file_to_select, "%s", local_files[0].name);
        }
        selected_action = ACTION_NONE;
    }

    void HandleRefreshRemoteFiles()
    {
        if (remoteclient != nullptr)
        {
            int prev_count = remote_files.size();
            RefreshRemoteFiles(false);
            int new_count = remote_files.size();
            if (prev_count != new_count)
            {
                sprintf(remote_file_to_select, "%s", remote_files[0].name);
            }
        }
        selected_action = ACTION_NONE;
    }

    void CreateNewLocalFolder(char *new_folder)
    {
        sprintf(status_message, "%s", "");
        std::string folder = std::string(new_folder);
        folder = Util::Rtrim(Util::Trim(folder, " "), "/");
        std::string path = FS::GetPath(local_directory, folder);
        FS::MkDirs(path);
        RefreshLocalFiles(false);
        sprintf(local_file_to_select, "%s", folder.c_str());
    }

    void CreateNewRemoteFolder(char *new_folder)
    {
        sprintf(status_message, "%s", "");
        std::string folder = std::string(new_folder);
        folder = Util::Rtrim(Util::Trim(folder, " "), "/");
        std::string path = remoteclient->GetPath(remote_directory, folder.c_str());
        if (remoteclient->Mkdir(path.c_str()))
        {
            RefreshRemoteFiles(false);
            sprintf(remote_file_to_select, "%s", folder.c_str());
        }
        else
        {
            sprintf(status_message, "%s - %s", lang_strings[STR_FAILED], remoteclient->LastResponse());
        }
    }

    void RenameLocalFolder(const char *old_path, const char *new_path)
    {
        sprintf(status_message, "%s", "");
        std::string new_name = std::string(new_path);
        new_name = Util::Rtrim(Util::Trim(new_name, " "), "/");
        std::string path = FS::GetPath(local_directory, new_name);
        FS::Rename(old_path, path);
        RefreshLocalFiles(false);
        sprintf(local_file_to_select, "%s", new_name.c_str());
    }

    void RenameRemoteFolder(const char *old_path, const char *new_path)
    {
        sprintf(status_message, "%s", "");
        std::string new_name = std::string(new_path);
        new_name = Util::Rtrim(Util::Trim(new_name, " "), "/");
        std::string path = FS::GetPath(remote_directory, new_name);
        if (remoteclient->Rename(old_path, path.c_str()))
        {
            RefreshRemoteFiles(false);
            sprintf(remote_file_to_select, "%s", new_name.c_str());
        }
        else
        {
            sprintf(status_message, "%s - %s", lang_strings[STR_FAILED], remoteclient->LastResponse());
        }
    }

    // Only one overwrite question is shown at a time; the answer belongs to the
    // operation that asked it.
    static std::mutex confirm_mutex;

    static void PromptOverwrite(const char *dest)
    {
        // Headless has no dialog to answer, so blocking here would freeze the
        // worker for good; skip instead of overwriting blindly.
        if (headless_mode)
        {
            confirm_state = CONFIRM_NO;
            return;
        }

        std::lock_guard<std::mutex> lock(confirm_mutex);
        confirm_kind = CONFIRM_KIND_OVERWRITE;
        sprintf(confirm_message, "%s %s?", lang_strings[STR_OVERWRITE], dest);
        confirm_state = CONFIRM_WAIT;
        action_to_take = selected_action;
        while (confirm_state == CONFIRM_WAIT)
        {
            usleep(100000);
        }
        selected_action = action_to_take;
    }

    // "Always overwrite" covers the rest of this activity only: the thread's
    // policy is switched, and it dies with the thread. Cancel stops the whole
    // activity, which the loops notice through Activities::Stopped().
    static bool OverwriteAllowed()
    {
        if (confirm_state == CONFIRM_CANCEL)
        {
            Activities::Cancel(activity_current_id);
            return false;
        }

        if (confirm_state == CONFIRM_ALL)
        {
            Activities::SetOverwriteType(OVERWRITE_ALL);
            confirm_state = CONFIRM_YES;
        }

        return confirm_state == CONFIRM_YES;
    }

    static std::string PartialPath(const std::string &path)
    {
        return path + ".part";
    }

    static void SetRetryMessage(int retry, int total_retries)
    {
        char message[256];
        snprintf(message, sizeof(message), "%s (%d/%d)", lang_strings[STR_RETRYING], retry, total_retries);
        Activities::MessageCurrent(message);
    }

    static void SetResumeMessage(uint64_t downloaded)
    {
        char message[256];
        if (downloaded >= 1024ull * 1024ull * 1024ull)
            snprintf(message, sizeof(message), "%s (%.2f GB)", lang_strings[STR_RESUMING_DOWNLOAD], downloaded / (1024.0 * 1024.0 * 1024.0));
        else if (downloaded >= 1024ull * 1024ull)
            snprintf(message, sizeof(message), "%s (%.2f MB)", lang_strings[STR_RESUMING_DOWNLOAD], downloaded / (1024.0 * 1024.0));
        else if (downloaded >= 1024ull)
            snprintf(message, sizeof(message), "%s (%.2f KB)", lang_strings[STR_RESUMING_DOWNLOAD], downloaded / 1024.0);
        else
            snprintf(message, sizeof(message), "%s (%llu B)", lang_strings[STR_RESUMING_DOWNLOAD], (unsigned long long)downloaded);
        Activities::MessageCurrent(message);
    }

    // Retry backoff in 100 ms slices, so a cancel request ends the wait
    // immediately instead of after the full sleep. Returns false when the
    // activity should stop, true when the whole interval elapsed.
    static bool SleepUnlessStopped(uint64_t microseconds)
    {
        while (microseconds > 0)
        {
            if (Activities::Stopped())
                return false;
            uint64_t slice = MIN((uint64_t)100000, microseconds);
            usleep((useconds_t)slice);
            microseconds -= slice;
        }
        return true;
    }

    // True when the job should stop: process shutdown or the user cancelled
    // the job's activity. Worker threads do not own the activity, so the id
    // is captured by the job instead of using the thread-local Stopped().
    static bool ParallelStopped(const ParallelJob *job)
    {
        return Activities::ShutdownRequested() || Activities::IsCancelled(job->activity_id);
    }

    static void ParallelJobError(ParallelJob *job, const char *fmt, ...)
    {
        parallel_mutex.lock();
        if (job->error[0] == '\0')
        {
            va_list args;
            va_start(args, fmt);
            vsnprintf(job->error, sizeof(job->error), fmt, args);
            va_end(args);
        }
        parallel_mutex.unlock();
    }

    // Stops the pipeline and wakes every thread waiting on the queue.
    static void ParallelStop()
    {
        parallel_abort = true;
        parallel_queue_mutex.lock();
        parallel_queue_cv.notify_all();
        parallel_queue_mutex.unlock();
    }

    // Feeds the job's activity with the aggregate landed count, so the UI
    // shows one progress bar for the whole file instead of per-worker counts.
    // When the caller supplied a progress hook (web copy jobs) it replaces
    // the activity update, so the two cannot fight over the same counters.
    static void ParallelReportProgress(const ParallelJob *job)
    {
        if (job->progress_fn != nullptr)
        {
            job->progress_fn(job->progress_arg, job->total_landed);
            return;
        }

        if (job->activity_id != 0)
            Activities::Progress(job->activity_id, job->total_landed, job->total_size);
        else
            Activities::ProgressCurrent(job->total_landed, job->total_size);
    }

    static void ParallelSetRetryMessage(const ParallelJob *job, int retry, int total_retries)
    {
        char message[256];
        snprintf(message, sizeof(message), "%s (%d/%d)", lang_strings[STR_RETRYING], retry, total_retries);
        if (job->activity_id != 0)
            Activities::Message(job->activity_id, message);
        else
            Activities::MessageCurrent(message);
    }

    // Coordinator: extends the part file so that target is inside it. It only
    // ever grows the file (never shrinks it) and is serialized with the
    // writer's piece writes under the same lock, so parallel_allocated always
    // equals the true file size. truncate() zero-fills the new tail, which is
    // what keeps the not-yet-landed regions free of garbage on any filesystem.
    static bool ParallelEnsureAllocated(ParallelJob *job, uint64_t target)
    {
        std::lock_guard<std::mutex> lk(parallel_alloc_mutex);
        if (target <= parallel_allocated)
            return true;

        if (FS::SetSize(job->part_path, target) != 0)
            return false;

        parallel_allocated = target;
        return true;
    }

    // FS::Write is a single write() call; the kernel can split a 1 MB piece,
    // so the writer keeps going until the whole piece has landed.
    static bool WriteAll(int fd, const void *data, uint64_t size)
    {
        const char *p = (const char *)data;
        uint64_t remaining = size;
        while (remaining > 0)
        {
            int written = FS::Write(fd, p, (uint32_t)remaining);
            if (written <= 0)
                return false;
            p += written;
            remaining -= (uint64_t)written;
        }
        return true;
    }

    // Publishes one piece to the FIFO write queue, blocking while the queue
    // is at capacity so download memory stays bounded. Pieces do not have to
    // be published in order: the writer lands each piece at its absolute
    // offset. Takes ownership of data on every path - it is queued on
    // success, or freed here when the job is stopping or memory ran out -
    // so the caller must not free or reuse it afterwards. Returns false when
    // the piece was not queued (the job is stopping, or memory ran out); the
    // caller then stops the transfer.
    static bool ParallelPublish(ParallelJob *job, uint64_t part, uint64_t offset,
                                char *data, uint64_t size)
    {
        // Allocate outside the queue lock so an out-of-memory stop does not
        // re-enter the queue mutex through ParallelStop().
        ParallelPendingChunk *node = (ParallelPendingChunk *)malloc(sizeof(ParallelPendingChunk));
        if (node == nullptr)
        {
            free(data);
            free(node);
            ParallelJobError(job, "worker out of memory (queue piece)");
            ParallelStop();
            return false;
        }

        {
            std::unique_lock<std::mutex> lk(parallel_queue_mutex);
            while (parallel_queue_count >= parallel_queue_cap && !parallel_abort && !ParallelStopped(job))
                parallel_queue_cv.wait_for(lk, std::chrono::milliseconds(250));

            if (parallel_abort || ParallelStopped(job))
            {
                // Job stopping: the piece was never queued, so drop it here.
                free(node);
                free(data);
                return false;
            }

            node->part = part;
            node->offset = offset;
            node->size = size;
            node->data = data;
            node->next = nullptr;
            if (parallel_queue_tail != nullptr)
                parallel_queue_tail->next = node;
            else
                parallel_queue_head = node;
            parallel_queue_tail = node;
            parallel_queue_count++;
            parallel_queue_cv.notify_all();
        }
        return true;
    }

    // Range callback: stages received bytes and publishes each finished
    // PARALLEL_DOWNLOAD_CHUNK_SIZE piece. Blocking here while the queue is
    // full is the backpressure - the transfer stalls reading the socket,
    // which throttles the connection instead of buffering in memory. Each
    // full piece is handed to the queue as-is (no copy) and a fresh staging
    // buffer is malloc'd for the next piece, so the buffer the writer lands
    // is owned by the queue from the moment it is published.
    static int ParallelStreamData(void *ctxp, const void *data, uint64_t len)
    {
        ParallelStreamCtx *ctx = (ParallelStreamCtx *)ctxp;
        const char *src = (const char *)data;
        uint64_t remaining = len;

        if (parallel_abort || ParallelStopped(ctx->job))
        {
            ctx->aborted = true;
            return 0;
        }

        while (remaining > 0)
        {
            uint64_t take = MIN(PARALLEL_DOWNLOAD_CHUNK_SIZE - ctx->staging_fill, remaining);
            memcpy(ctx->staging + ctx->staging_fill, src, (size_t)take);
            ctx->staging_fill += take;
            src += take;
            remaining -= take;

            if (ctx->staging_fill == PARALLEL_DOWNLOAD_CHUNK_SIZE)
            {
                if (!ParallelPublish(ctx->job, (uint64_t)ctx->part, ctx->start + ctx->published,
                                     ctx->staging, PARALLEL_DOWNLOAD_CHUNK_SIZE))
                {
                    // Publish took ownership of the buffer (and freed it).
                    ctx->staging = nullptr;
                    ctx->aborted = true;
                    return 0;
                }
                ctx->published += PARALLEL_DOWNLOAD_CHUNK_SIZE;
                ctx->staging_fill = 0;

                // The staging buffer is now owned by the queue: take a fresh
                // one for the next piece.
                ctx->staging = (char *)malloc(PARALLEL_DOWNLOAD_CHUNK_SIZE);
                if (ctx->staging == nullptr)
                {
                    ParallelJobError(ctx->job, "worker out of memory (staging)");
                    ParallelStop();
                    ctx->aborted = true;
                    return 0;
                }
            }
        }

        return (int)len;
    }

    // Worker body: streams one partition through its range request and
    // publishes the pieces. Runs under ParallelPartThread, which accounts for
    // the worker slot on the way out.
    static void ParallelPartRun(ParallelPartArg *arg)
    {
        ParallelJob *job = arg->job;

        // Nothing to do for a partition beyond the file size, or one the
        // state sidecar already fully landed.
        if (arg->resume_at >= arg->end)
            return;

        // Staggered pre-allocation: extend the part file up to this
        // partition's start offset before any connection is opened, so the
        // range request never idles while the disk zero-fills. The
        // coordinator only grows the file, so extensions running out of
        // order are harmless.
        if (!ParallelEnsureAllocated(job, arg->start))
        {
            ParallelJobError(job, "part %d: cannot pre-allocate to %llu: %s",
                             arg->index, (unsigned long long)arg->start, strerror(errno));
            ParallelStop();
            return;
        }

        char *staging = (char *)malloc(PARALLEL_DOWNLOAD_CHUNK_SIZE);
        if (staging == nullptr)
        {
            ParallelJobError(job, "worker %d out of memory (staging)", arg->index);
            return;
        }

        // One pooled connection for the whole partition, across its attempts.
        RemoteClient *client = RemotePool::Acquire(*job->settings);
        if (client == nullptr)
        {
            // This partition cannot be downloaded; the job ends incomplete
            // and the part file stays behind for the next resume.
            ParallelJobError(job, "no connection available for worker %d", arg->index);
            free(staging);
            return;
        }

        const int attempts = job->retries + 1;
        uint64_t next_offset = arg->resume_at;
        bool streamed = false;

        for (int attempt = 0; attempt < attempts && !streamed; attempt++)
        {
            if (ParallelStopped(job) || parallel_abort)
                break;

            // A previous attempt may have handed staging to the queue; take
            // a fresh buffer in that case.
            if (staging == nullptr)
            {
                staging = (char *)malloc(PARALLEL_DOWNLOAD_CHUNK_SIZE);
                if (staging == nullptr)
                {
                    ParallelJobError(job, "worker %d out of memory (staging)", arg->index);
                    break;
                }
            }

            ParallelStreamCtx ctx;
            ctx.job = job;
            ctx.part = arg->index;
            ctx.start = next_offset;
            ctx.published = 0;
            ctx.staging = staging;
            ctx.staging_fill = 0;
            ctx.aborted = false;

            int rc = client->GetRangeStream(job->src, &ctx, next_offset, arg->end - next_offset,
                                            ParallelStreamData);
            // The callback hands full pieces to the queue as-is and keeps a
            // fresh buffer in ctx.staging; adopt whichever buffer the worker
            // still owns (nullptr once it has been consumed) so the local
            // pointer never goes stale.
            staging = ctx.staging;

            if (rc == 1)
            {
                // Publish the tail piece; it is partial only at the file end.
                bool tail_ok = true;
                if (ctx.staging_fill != 0)
                {
                    tail_ok = (ctx.staging != nullptr) &&
                              ParallelPublish(job, (uint64_t)arg->index, ctx.start + ctx.published,
                                              ctx.staging, ctx.staging_fill);
                    staging = nullptr; // handed off: queued, or freed inside Publish
                }
                if (tail_ok)
                    streamed = true;
                break;
            }

            if (ctx.aborted || ParallelStopped(job) || parallel_abort)
                break; // cancelled or aborted, not a transfer failure

            ParallelJobError(job, "part %d at %llu: %s",
                             arg->index, (unsigned long long)next_offset, client->LastResponse());
            if (attempt + 1 < attempts)
            {
                ParallelSetRetryMessage(job, attempt + 1, job->retries);
                // Cancel-aware backoff: the job's stop flag ends the wait
                // early instead of sleeping the full second.
                for (int slice = 0; slice < 10; slice++)
                {
                    if (ParallelStopped(job) || parallel_abort)
                        break;
                    usleep(100000);
                }
            }

            // Resume after the last piece that reached the queue; the writer
            // still lands those pieces, so the retry only covers the gap.
            next_offset = ctx.start + ctx.published;
        }

        free(staging);
        // A partition that streamed cleanly leaves a healthy connection for
        // the pool; a failed one is dropped instead of handed back.
        RemotePool::Release(client, streamed);
    }

    static void *ParallelPartThread(void *argp)
    {
        ParallelPartRun((ParallelPartArg *)argp);

        // Account for this worker before waking the writer: once the queue is
        // empty and no worker is left, the job cannot finish any further.
        parallel_workers_remaining.fetch_sub(1);
        std::lock_guard<std::mutex> lk(parallel_queue_mutex);
        parallel_queue_cv.notify_all();
        return nullptr;
    }

    // Consumer: lands pieces as they arrive, in any order. Each piece is
    // written at its absolute offset under the allocation coordinator lock,
    // which keeps the allocated size in step with the writes so a staggered
    // pre-allocation can never shrink the file underneath landed data.
    static void *ParallelWriterThread(void *argp)
    {
        ParallelJob *job = (ParallelJob *)argp;
        ParallelState state;
        state.magic = PARALLEL_STATE_MAGIC;
        state.version = PARALLEL_STATE_VERSION;
        state.num_parts = (uint32_t)job->num_parts;
        state.reserved = 0;
        state.total_size = job->total_size;

        while (true)
        {
            ParallelPendingChunk *node = nullptr;
            {
                std::unique_lock<std::mutex> lk(parallel_queue_mutex);
                while (!parallel_abort && !ParallelStopped(job) &&
                       job->total_landed < job->total_size &&
                       parallel_queue_head == nullptr &&
                       parallel_workers_remaining.load() > 0)
                    parallel_queue_cv.wait_for(lk, std::chrono::milliseconds(250));

                if (parallel_abort || ParallelStopped(job) || job->total_landed >= job->total_size)
                    break;
                if (parallel_queue_head == nullptr)
                    break; // no worker left and nothing queued: job stays incomplete

                // Plain FIFO: pieces may land out of order; each write is
                // self-contained at its own offset.
                node = parallel_queue_head;
                parallel_queue_head = node->next;
                if (parallel_queue_head == nullptr)
                    parallel_queue_tail = nullptr;
                parallel_queue_count--;
                // A slot just opened: workers blocked in ParallelPublish can
                // continue.
                parallel_queue_cv.notify_all();
            }

            uint64_t offset = node->offset;
            uint64_t size = node->size;

            bool wrote = false;
            {
                std::lock_guard<std::mutex> lk(parallel_alloc_mutex);
                wrote = (FS::Seek(job->part_fd, offset) == 0) &&
                        WriteAll(job->part_fd, node->data, size);
                if (wrote && offset + size > parallel_allocated)
                    parallel_allocated = offset + size;
            }

            if (!wrote)
            {
                ParallelJobError(job, "piece at %llu: write failed: %s",
                                 (unsigned long long)offset, strerror(errno));
                free(node->data);
                free(node);
                ParallelStop();
                break;
            }

            // Within a partition pieces arrive in stream order and the queue
            // is FIFO, so the landed count is always a contiguous prefix.
            job->landed[node->part] = offset + size - node->part * job->part_size;
            job->total_landed += size;

            ParallelReportProgress(job);

            if (job->state_fd >= 0)
            {
                // Rewrite the whole sidecar; a torn write would only cost a
                // resume, never data.
                memcpy(state.landed, job->landed, sizeof(state.landed));
                FS::Seek(job->state_fd, 0);
                WriteAll(job->state_fd, &state, (uint64_t)sizeof(state));
            }

            free(node->data);
            free(node);

            // The queue just shrank: workers blocked for room can publish.
            parallel_queue_mutex.lock();
            parallel_queue_cv.notify_all();
            parallel_queue_mutex.unlock();
        }

        // Drop anything still queued so no piece buffer leaks (abort/stop
        // paths; on a clean finish the queue is already empty).
        {
            std::unique_lock<std::mutex> lk(parallel_queue_mutex);
            ParallelPendingChunk *node = parallel_queue_head;
            while (node != nullptr)
            {
                ParallelPendingChunk *next = node->next;
                free(node->data);
                free(node);
                node = next;
            }
            parallel_queue_head = nullptr;
            parallel_queue_tail = nullptr;
            parallel_queue_count = 0;
        }
        return nullptr;
    }

    // Downloads total_size bytes into "<dest>.part" through the site's
    // parallel_download_threads partitioned range streams. The part file and
    // its ".state" sidecar survive failures and cancellations so the next run
    // resumes per partition. settings supplies the worker count and retries;
    // client is only used by the single-stream fallbacks. progress_fn is an
    // optional hook for callers that track progress themselves. The pipeline
    // is a single global instance, so when another parallel download is
    // already running this waits for it - the waiting activity reports a
    // pending message - instead of racing on the shared state.
    int DownloadFileParallel(RemoteSettings *settings, RemoteClient *client, const char *src, const char *dest,
                             uint64_t total_size, ParallelProgressFn progress_fn, void *progress_arg)
    {
        std::string dest_path = dest;
        std::string part = PartialPath(dest_path);
        std::string state_path = part + ".state";

        int num_threads = settings->parallel_download_threads;
        if (num_threads < 1)
            num_threads = 1;
        if (num_threads > MAX_PARALLEL_DOWNLOAD_THREADS)
            num_threads = MAX_PARALLEL_DOWNLOAD_THREADS;

        int retries = settings->transfer_retries;
        if (retries < 0)
            retries = 0;
        else if (retries > 20)
            retries = 20;

        const uint64_t part_size = (total_size + (uint64_t)num_threads - 1) / (uint64_t)num_threads;

        // The pipeline is a single global instance. A second concurrent
        // parallel download queues here - its activity reports "Pending" -
        // instead of racing on the shared state or degrading to a single
        // stream. Cancelled or shut down while queued: stop quietly.
        uint64_t pipeline_wait_id = activity_current_id;
        bool pending_shown = false;
        while (!parallel_job_mutex.try_lock())
        {
            if (Activities::ShutdownRequested() || Activities::IsCancelled(pipeline_wait_id))
                return 0;

            if (!pending_shown)
            {
                Activities::Message(pipeline_wait_id, lang_strings[STR_PENDING]);
                pending_shown = true;
            }
            usleep(250000);
        }
        std::lock_guard<std::mutex> pipeline_lock(parallel_job_mutex, std::adopt_lock);
        Activities::MessageCurrent("");

        parallel_error[0] = '\0';

        FS::MkDirs(dest_path, true);

        // Read the resume sidecar. It is only trusted when it matches the
        // current layout (magic, version, partition count, file size) and
        // the part file still holds every landed byte. A sidecar from a
        // different layout describes out-of-order data and is dropped with
        // the part file; a part file without any sidecar can only be the
        // contiguous prefix the single-stream resumable path leaves behind,
        // so it is remapped onto the current partitions instead.
        ParallelState st;
        memset(&st, 0, sizeof(st));
        bool resume = false;
        bool sidecar_present = false;
        uint64_t state_sum = 0;

        if (FS::FileExists(state_path))
        {
            sidecar_present = true;
            if (FS::GetSize(state_path) == (int64_t)sizeof(ParallelState))
            {
                int fd = FS::OpenRead(state_path);
                if (fd >= 0)
                {
                    if (FS::Read(fd, &st, (uint32_t)sizeof(ParallelState)) == (int)sizeof(ParallelState) &&
                        st.magic == PARALLEL_STATE_MAGIC &&
                        st.version == PARALLEL_STATE_VERSION &&
                        st.num_parts == (uint32_t)num_threads &&
                        st.total_size == total_size)
                    {
                        bool valid = true;
                        uint64_t max_end = 0;
                        for (int i = 0; i < num_threads; i++)
                        {
                            uint64_t pstart = (uint64_t)i * part_size;
                            uint64_t pend = MIN(pstart + part_size, total_size);
                            uint64_t psize = pend > pstart ? pend - pstart : 0;
                            if (st.landed[i] > psize)
                            {
                                valid = false;
                                break;
                            }
                            state_sum += st.landed[i];
                            if (pstart + st.landed[i] > max_end)
                                max_end = pstart + st.landed[i];
                        }

                        int64_t part_size_on_disk = FS::GetSize(part);
                        if (valid && state_sum == total_size && part_size_on_disk == (int64_t)total_size)
                        {
                            // Every piece landed before the previous run renamed
                            // it: finish the job.
                            FS::Close(fd);
                            int ret = FS::Move(part, dest_path) ? 1 : 0;
                            if (ret)
                                FS::Rm(state_path);
                            Activities::MessageCurrent("");
                            return ret;
                        }

                        resume = valid && state_sum < total_size && part_size_on_disk >= (int64_t)max_end;
                    }
                    FS::Close(fd);
                }
            }
        }

        if (!resume && !sidecar_present)
        {
            // The thread count changed since the last run (e.g. 1 -> 2). The
            // part file is a contiguous prefix from the resumable path: map
            // its landed bytes onto the new partitions, so the ones already
            // complete are skipped and only the trailing ones stream.
            int64_t on_disk = FS::GetSize(part);
            if (on_disk == (int64_t)total_size)
            {
                // A complete prefix that never got renamed: finish the job.
                int ret = FS::Move(part, dest_path) ? 1 : 0;
                Activities::MessageCurrent("");
                return ret;
            }

            if (on_disk > 0 && (uint64_t)on_disk < total_size)
            {
                st.magic = PARALLEL_STATE_MAGIC;
                st.version = PARALLEL_STATE_VERSION;
                st.num_parts = (uint32_t)num_threads;
                st.total_size = total_size;
                for (int i = 0; i < num_threads; i++)
                {
                    uint64_t pstart = (uint64_t)i * part_size;
                    uint64_t pend = MIN(pstart + part_size, total_size);
                    uint64_t psize = pend > pstart ? pend - pstart : 0;
                    int64_t landed_here = on_disk - (int64_t)pstart;
                    st.landed[i] = landed_here > 0 ? (uint64_t)MIN((int64_t)psize, landed_here) : 0;
                    state_sum += st.landed[i];
                }

                // From here on the sidecar must exist: without it a later run
                // could not tell this file apart from out-of-order data. If
                // it cannot be written, fall through to the fresh start,
                // which discards the part file too.
                int fd = FS::Create(state_path);
                if (fd >= 0)
                {
                    FS::Write(fd, &st, (uint32_t)sizeof(ParallelState));
                    FS::Close(fd);
                    resume = true;
                }
            }
            // No part file, or one larger than the file: the fresh start
            // below discards it and begins over.
        }

        int part_fd = -1;
        if (resume)
        {
            part_fd = FS::OpenUpdate(part);
            if (part_fd < 0)
            {
                // A leftover file that cannot even be opened is discarded and
                // the download starts over.
                FS::Rm(state_path);
                FS::Rm(part);
                resume = false;
            }
        }

        if (!resume)
        {
            FS::Rm(state_path);
            FS::Rm(part);
            memset(&st, 0, sizeof(st));

            part_fd = FS::Create(part);
            if (part_fd < 0)
            {
                // The filesystem would not hold a new file. Fall back to the
                // single-stream resumable download.
                return DownloadFileResumable(client, src, dest, total_size, retries);
            }

            // Write the zeroed state file.
            // The sidecar is required: a part file without one cannot be
            // told apart from out-of-order data by a later run, so without
            // it the parallel path is abandoned.
            st.magic = PARALLEL_STATE_MAGIC;
            st.version = PARALLEL_STATE_VERSION;
            st.num_parts = (uint32_t)num_threads;
            st.total_size = total_size;
            int fd = FS::Create(state_path);
            if (fd < 0)
            {
                FS::Close(part_fd);
                FS::Rm(part);
                return DownloadFileResumable(client, src, dest, total_size, retries);
            }
            FS::Write(fd, &st, (uint32_t)sizeof(ParallelState));
            FS::Close(fd);
        }

        int state_fd = FS::OpenUpdate(state_path);
        if (state_fd < 0)
        {
            // Same reason as above: never leave a part file whose layout
            // cannot be verified later.
            FS::Close(part_fd);
            FS::Rm(state_path);
            FS::Rm(part);
            return DownloadFileResumable(client, src, dest, total_size, retries);
        }

        uint64_t already = resume ? state_sum : 0;

        if (already > 0)
            SetResumeMessage(already);
        else
            Activities::MessageCurrent("");

        {
            int64_t on_disk = FS::GetSize(part);
            std::lock_guard<std::mutex> lk(parallel_alloc_mutex);
            parallel_allocated = on_disk > 0 ? (uint64_t)on_disk : 0;
        }

        parallel_abort = false;
        parallel_workers_remaining.store(num_threads);

        {
            std::lock_guard<std::mutex> lk(parallel_queue_mutex);
            parallel_queue_head = nullptr;
            parallel_queue_tail = nullptr;
            parallel_queue_count = 0;
            parallel_queue_cap = (uint64_t)num_threads * PARALLEL_DOWNLOAD_QUEUE_CHUNKS_PER_THREAD;
        }

        ParallelJob job;
        job.src = src;
        job.part_path = part;
        job.total_size = total_size;
        job.num_parts = (uint64_t)num_threads;
        job.part_size = part_size;
        job.total_landed = already;
        memcpy(job.landed, st.landed, sizeof(job.landed));
        job.error[0] = '\0';
        job.activity_id = activity_current_id;
        job.part_fd = part_fd;
        job.state_fd = state_fd;
        job.retries = retries;
        job.settings = settings;
        job.progress_fn = progress_fn;
        job.progress_arg = progress_arg;

        ParallelReportProgress(&job);

        // One writer lands pieces as they arrive, in any order; one worker
        // per partition streams its range and publishes the pieces.
        pthread_t writer_thread;
        bool writer_ok = (pthread_create(&writer_thread, NULL, ParallelWriterThread, &job) == 0);
        if (!writer_ok)
        {
            // Without the writer nothing can be landed. Fall back to the
            // single-stream resumable download. The part file must go too:
            // pieces land out of order, so it is not a valid prefix for the
            // single-stream resume path.
            FS::Close(part_fd);
            if (state_fd >= 0)
                FS::Close(state_fd);
            FS::Rm(state_path);
            FS::Rm(part);
            return DownloadFileResumable(client, src, dest, total_size, retries);
        }

        ParallelPartArg args[MAX_PARALLEL_DOWNLOAD_THREADS];
        pthread_t thread_ids[MAX_PARALLEL_DOWNLOAD_THREADS];
        int num_workers = 0;
        for (int i = 0; i < num_threads; i++)
        {
            args[i].job = &job;
            args[i].index = i;
            args[i].start = (uint64_t)i * part_size;
            args[i].end = MIN(args[i].start + part_size, total_size);
            args[i].resume_at = args[i].start + job.landed[i];

            // Claim the worker slot before the thread can run, so a worker
            // that fails to start is still accounted for.
            int res = pthread_create(&thread_ids[num_workers], NULL, ParallelPartThread, &args[i]);
            if (res != 0)
            {
                ParallelJobError(&job, "failed to start worker %d", i);
                parallel_workers_remaining.fetch_sub(1);
                std::lock_guard<std::mutex> lk(parallel_queue_mutex);
                parallel_queue_cv.notify_all();
                continue;
            }
            num_workers++;
        }

        // Workers stop once their partition is streamed or the job aborts;
        // the writer stops once every piece has landed, the job aborts, or no
        // worker is left to feed it.
        for (int i = 0; i < num_workers; i++)
            pthread_join(thread_ids[i], NULL);
        pthread_join(writer_thread, NULL);

        FS::Close(part_fd);
        if (state_fd >= 0)
            FS::Close(state_fd);

        bool all_done = (job.total_landed == total_size) && !ParallelStopped(&job);

        if (all_done)
        {
            int ret = FS::Move(part, dest_path) ? 1 : 0;
            if (ret)
                FS::Rm(state_path);
            Activities::MessageCurrent("");
            return ret;
        }

        // Keep the part file and state file so the next run can resume from
        // the first missing piece of each partition.
        if (job.error[0] != '\0')
            snprintf(parallel_error, sizeof(parallel_error), "%s", job.error);
        return 0;
    }

    // Downloads into "<dest>.part" and resumes from its current size when a
    // previous attempt was interrupted. The partial file is kept on failure.
    // The client is a parameter so the web server can pass its own pooled
    // connection; the native UI passes its browsing client. retries is the
    // source server's per-site transfer_retries setting.
    int DownloadFileResumable(RemoteClient *client, const char *src, const char *dest, uint64_t total_size, int retries)
    {
        std::string dest_path = dest;
        std::string part = PartialPath(dest_path);
        std::string state_path = part + ".state";

        // A .state sidecar means the part file came from the parallel
        // downloader: pieces land out of order and the file is pre-allocated,
        // so its size is not a resume offset. When the sidecar says every
        // partition landed, the file is really complete and only the final
        // rename is missing - finish it instead of downloading again.
        // Otherwise the pair cannot be trusted: discard both and start over.
        if (FS::FileExists(state_path))
        {
            bool complete = false;
            ParallelState st;
            memset(&st, 0, sizeof(st));
            if (FS::GetSize(state_path) == (int64_t)sizeof(ParallelState))
            {
                int fd = FS::OpenRead(state_path);
                if (fd >= 0)
                {
                    if (FS::Read(fd, &st, (uint32_t)sizeof(ParallelState)) == (int)sizeof(ParallelState) &&
                        st.magic == PARALLEL_STATE_MAGIC &&
                        st.version == PARALLEL_STATE_VERSION &&
                        st.total_size == total_size &&
                        st.num_parts >= 1 &&
                        st.num_parts <= MAX_PARALLEL_DOWNLOAD_THREADS)
                    {
                        bool valid = true;
                        uint64_t sum = 0;
                        uint64_t side_part_size = (total_size + st.num_parts - 1) / st.num_parts;
                        for (uint32_t i = 0; i < st.num_parts; i++)
                        {
                            uint64_t pstart = (uint64_t)i * side_part_size;
                            uint64_t pend = MIN(pstart + side_part_size, total_size);
                            uint64_t psize = pend > pstart ? pend - pstart : 0;
                            if (st.landed[i] > psize)
                            {
                                valid = false;
                                break;
                            }
                            sum += st.landed[i];
                        }
                        complete = valid && sum == total_size &&
                                   FS::GetSize(part) == (int64_t)total_size;
                    }
                    FS::Close(fd);
                }
            }

            if (complete)
            {
                int ret = FS::Move(part, dest_path) ? 1 : 0;
                if (ret)
                    FS::Rm(state_path);
                Activities::MessageCurrent("");
                return ret;
            }

            FS::Rm(state_path);
            FS::Rm(part);
        }

        if (retries < 0)
            retries = 0;
        else if (retries > 20)
            retries = 20;
        int attempts = retries + 1;

        int64_t existing_part = FS::GetSize(part);
        if (existing_part > 0 && (uint64_t)existing_part < total_size)
            SetResumeMessage((uint64_t)existing_part);
        else
            Activities::MessageCurrent("");

        for (int attempt = 0; attempt < attempts; attempt++)
        {
            if (Activities::Stopped())
                return 0;

            int64_t existing = FS::GetSize(part);
            uint64_t offset = existing > 0 ? (uint64_t)existing : 0;
            if (offset > total_size)
            {
                // The remote size changed or an earlier server ignored the
                // range request. Start over rather than keep bad data.
                FS::Rm(part);
                offset = 0;
            }

            if (offset == total_size)
            {
                int ret = FS::Move(part, dest_path) ? 1 : 0;
                Activities::MessageCurrent("");
                return ret;
            }

            FS::MkDirs(dest_path, true);
            client->Get(part, src, offset);
            int64_t after = FS::GetSize(part);
            if (after == (int64_t)total_size)
            {
                int ret = FS::Move(part, dest_path) ? 1 : 0;
                Activities::MessageCurrent("");
                return ret;
            }

            if (Activities::Stopped())
                return 0;

            if (attempt + 1 < attempts)
            {
                SetRetryMessage(attempt + 1, retries);
                SleepUnlessStopped(1000000);
            }
        }

        return 0;
    }

    // Uploads through "<dest>.part" and resumes from the remote temporary
    // file's current size when the client supports offset writes. The partial
    // remote file is kept on failure. retries is the target server's
    // per-site transfer_retries setting.
    int UploadFileResumable(RemoteClient *client, const char *src, const char *dest, uint64_t total_size, int retries)
    {
        std::string part = PartialPath(dest);
        if (retries < 0)
            retries = 0;
        else if (retries > 20)
            retries = 20;
        int attempts = retries + 1;
        Activities::MessageCurrent("");

        for (int attempt = 0; attempt < attempts; attempt++)
        {
            if (Activities::Stopped())
                return 0;

            uint64_t remote_size = 0;
            uint64_t offset = client->Size(part, &remote_size) ? remote_size : 0;
            if (offset > total_size)
            {
                client->Delete(part);
                offset = 0;
            }

            if (offset < total_size)
            {
                int ret = client->Put(src, part, offset);
                if (ret < 0)
                {
                    // The client rejected resuming (e.g. WebDAV PATCH is not
                    // supported). Do not retry the same unsupported operation.
                    Activities::MessageCurrent("");
                    return 0;
                }

                uint64_t after = 0;
                bool after_ok = client->Size(part, &after);
                if ((after_ok && after == total_size) || (ret && !after_ok))
                    offset = total_size;
            }

            if (offset == total_size)
            {
                if (client->Rename(part, dest))
                {
                    Activities::MessageCurrent("");
                    return 1;
                }
                // Some servers refuse to replace an existing destination.
                // Only remove it when the rename actually needs that.
                if (client->FileExists(dest))
                {
                    client->Delete(dest);
                    if (client->Rename(part, dest))
                    {
                        Activities::MessageCurrent("");
                        return 1;
                    }
                }
            }

            if (Activities::Stopped())
                return 0;

            if (attempt + 1 < attempts)
            {
                SetRetryMessage(attempt + 1, retries);
                SleepUnlessStopped(1000000);
            }
        }

        return 0;
    }

    void *DeleteSelectedLocalFilesThread(void *argp)
    {
        TransferJob *job = static_cast<TransferJob *>(argp);
        Activities::Guard activity(ACTIVITY_DELETE, STR_DELETING);
        std::vector<DirEntry> files = job->files;
        delete job;
        int failed = 0;
        int total = 0;


        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            sprintf(activity_message, "%s %s", lang_strings[STR_DELETING], it->path);
            Activities::Item(activity.id, it->path);
            total++;
            if (FS::RmRecursive(it->path) <= 0)
                failed++;
            Activities::CountCurrent(total, (uint32_t) files.size());
        }
        // A cancelled delete is not a failure.
        if (failed > 0 && !Activities::Stopped())
        {
            if (failed < total)
                activity.partial(status_message);
            else
                activity.fail(status_message);
        }

        selected_action = ACTION_REFRESH_LOCAL_FILES;
        return NULL;
    }

    void ClearSelection()
    {
        multi_selected_local_files.clear();
        multi_selected_remote_files.clear();
    }

    void DeleteSelectedLocalFiles()
    {
        TransferJob *job = new TransferJob();
        job->files = TakeSelection(multi_selected_local_files, selected_local_file);

        int thread_res = pthread_create(&bk_activity_thid, NULL, DeleteSelectedLocalFilesThread, job);
        if (thread_res != 0)
        {
            selected_action = ACTION_REFRESH_LOCAL_FILES;
        }
        else
            ClearSelection();
    }

    void *DeleteSelectedRemotesFilesThread(void *argp)
    {
        TransferJob *job = static_cast<TransferJob *>(argp);
        Activities::Guard activity(ACTIVITY_DELETE, STR_DELETING, ACTIVITY_NATIVE, ACTIVITY_REMOTE);
        std::vector<DirEntry> files = job->files;
        delete job;
        int failed = 0;
        int total = 0;


        // Own connection for the duration of this operation.
        RemoteClient *client = RemotePool::Acquire(*remote_settings);
        bool healthy = true;

        if (client != nullptr && client->Ping())
        {
            for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
            {
                Activities::Item(activity.id, it->path);
                if (it->isDir)
                {
                    total++;
                    if (!DeleteRemoteTree(client, it->path))
                    {
                        if (!Activities::Stopped())
                        {
                            failed++;
                            healthy = false;
                        }
                    }
                    Activities::CountCurrent(total, (uint32_t) files.size());
                }
                else
                {
                    sprintf(activity_message, "%s %s", lang_strings[STR_DELETING], it->path);
                    total++;
                    if (!client->Delete(it->path))
                    {
                        failed++;
                        healthy = false;
                        sprintf(status_message, "%s - %s", lang_strings[STR_FAILED], client->LastResponse());
                    }
                }
            }
            selected_action = ACTION_REFRESH_REMOTE_FILES;
        }
        else
        {
            sprintf(status_message, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
            healthy = false;
            Disconnect();
        }

        // A cancelled delete is not a failure.
        if (failed > 0 && !Activities::Stopped())
        {
            if (failed < total)
                activity.partial(status_message);
            else
                activity.fail(status_message);
        }

        RemotePool::Release(client, healthy);
        return NULL;
    }

    void DeleteSelectedRemotesFiles()
    {
        TransferJob *job = new TransferJob();
        job->files = TakeSelection(multi_selected_remote_files, selected_remote_file);

        int thread_res = pthread_create(&bk_activity_thid, NULL, DeleteSelectedRemotesFilesThread, job);
        if (thread_res != 0)
        {
        }
        else
            ClearSelection();
    }

    int UploadFile(const char *src, const char *dest, RemoteClient *client)
    {
        int ret;
        Activities::Item(activity_current_id, src);

        if (Activities::OverwriteType() == OVERWRITE_PROMPT && client->FileExists(dest))
        {
            PromptOverwrite(dest);
        }
        else if (Activities::OverwriteType() == OVERWRITE_NONE && client->FileExists(dest))
        {
            confirm_state = CONFIRM_NO;
        }
        else
        {
            confirm_state = CONFIRM_YES;
        }

        if (OverwriteAllowed())
        {
            prev_tick = Util::GetTick();

            ProgressWatch *watch = new ProgressWatch{client, activity_current_id, false};
            pthread_t watch_thid;
            bool watching = pthread_create(&watch_thid, NULL, ProgressWatchThread, watch) == 0;
            if (!watching)
                delete watch;

            int ret;
            int64_t local_size = FS::GetSize(src);
            if (local_size > (int64_t)resume_file_size &&
                client->SupportsResumeUpload(dest))
            {
                // Same resumable path as the web server: upload through a
                // remote .part file, retrying from where it stopped.
                ret = UploadFileResumable(client, src, dest, (uint64_t)local_size, remote_settings->transfer_retries);
            }
            else
                ret = client->Put(src, dest);

            if (watching)
            {
                watch->done = true;
                pthread_join(watch_thid, NULL);
            }
            return ret;
        }

        sceSystemServicePowerTick();
        return 1;
    }

    int Upload(const DirEntry &src, const char *dest, RemoteClient *client)
    {
        if (Activities::Stopped())
            return 1;

        int ret;
        if (src.isDir)
        {
            int err;
            std::vector<DirEntry> entries = FS::ListDir(src.path, &err);
            client->Mkdir(dest);
            for (int i = 0; i < entries.size(); i++)
            {
                if (Activities::Stopped())
                    return 1;

                int path_length = strlen(dest) + strlen(entries[i].name) + 2;
                char *new_path = (char *)malloc(path_length);
                snprintf(new_path, path_length, "%s%s%s", dest, FS::hasEndSlash(dest) ? "" : "/", entries[i].name);

                if (entries[i].isDir)
                {
                    if (strcmp(entries[i].name, "..") == 0)
                    {
                        free(new_path);
                        continue;
                    }

                    client->Mkdir(new_path);
                    ret = Upload(entries[i], new_path, client);
                    if (ret <= 0)
                    {
                        free(new_path);
                        return ret;
                    }
                }
                else
                {
                    snprintf(activity_message, 1024, "%s %s", lang_strings[STR_UPLOADING], entries[i].path);
                    prev_tick = Util::GetTick();
                    ret = UploadFile(entries[i].path, new_path, client);
                    if (ret <= 0)
                    {
                        sprintf(status_message, "%s %s", lang_strings[STR_FAIL_UPLOAD_MSG], entries[i].path);
                        free(new_path);
                        return ret;
                    }
                }
                free(new_path);
            }
        }
        else
        {
            int path_length = strlen(dest) + strlen(src.name) + 2;
            char *new_path = (char *)malloc(path_length);
            snprintf(new_path, path_length, "%s%s%s", dest, FS::hasEndSlash(dest) ? "" : "/", src.name);
            snprintf(activity_message, 1024, "%s %s", lang_strings[STR_UPLOADING], src.name);
            ret = UploadFile(src.path, new_path, client);
            if (ret <= 0)
            {
                free(new_path);
                sprintf(status_message, "%s %s", lang_strings[STR_FAIL_UPLOAD_MSG], src.name);
                return 0;
            }
            free(new_path);
        }
        return 1;
    }

    void *UploadFilesThread(void *argp)
    {
        TransferJob *job = static_cast<TransferJob *>(argp);
        Activities::Guard activity(ACTIVITY_UPLOAD, STR_UPLOADING, ACTIVITY_NATIVE, ACTIVITY_REMOTE);
        std::vector<DirEntry> files = job->files;
        std::string target = job->target;
        delete job;
        int failed = 0;
        int total = 0;


        RemoteClient *client = RemotePool::Acquire(*remote_settings);

        if (client != nullptr && client->Ping())
        {
            for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
            {
                Activities::Item(activity.id, it->path);
                if (it->isDir)
                {
                    char new_dir[512];
                    sprintf(new_dir, "%s%s%s", target.c_str(), FS::hasEndSlash(target.c_str()) ? "" : "/", it->name);
                    total++;
                    if (Upload(*it, new_dir, client) == 0)
                        failed++;
                }
                else
                {
                    total++;
                    if (Upload(*it, target.c_str(), client) == 0)
                        failed++;
                }
                Activities::CountCurrent(total, (uint32_t) files.size());
            }
        }
        else
        {
            sprintf(status_message, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
        }

        // A cancelled transfer aborts mid-file; that is not a failure.
        if (failed > 0 && !Activities::Stopped())
        {
            if (failed < total)
                activity.partial(status_message);
            else
                activity.fail(status_message);
        }

        RemotePool::Release(client, true);
        multi_selected_local_files.clear();
        selected_action = ACTION_REFRESH_REMOTE_FILES;
        return NULL;
    }

    void UploadFiles()
    {
        sprintf(status_message, "%s", "");
        TransferJob *job = new TransferJob();
        job->files = TakeSelection(multi_selected_local_files, selected_local_file);
        job->target = remote_directory;

        int thread_res = pthread_create(&bk_activity_thid, NULL, UploadFilesThread, job);
        if (thread_res != 0)
        {
            delete job;
            multi_selected_local_files.clear();
            selected_action = ACTION_REFRESH_REMOTE_FILES;
        }
        else
            ClearSelection();
    }

    int BackgroundDownload(const char* src, const char *dest, uint64_t file_size)
    {
        uint64_t id = Util::GetTick();
        json_object *params = json_object_new_object();
        JsonObjectRef params_ref(params);
        std::string _src = std::string(src);

        json_object_object_add(params, "type", json_object_new_int(remote_settings->type));
        json_object_object_add(params, "username", json_object_new_string(remote_settings->username));
        json_object_object_add(params, "dest_path", json_object_new_string(dest));
        json_object_object_add(params, "size", json_object_new_uint64(file_size));
        json_object_object_add(params, "id", json_object_new_uint64(id));

        if (remote_settings->type == CLIENT_TYPE_HTTP_SERVER && strcmp(remote_settings->http_server_type, HTTP_SERVER_GITHUB) == 0)
        {
            GithubClient *tmp_client = (GithubClient*) remoteclient;
            _src = tmp_client->GetRedirectUrl(src);
        }
        json_object_object_add(params, "src_path", json_object_new_string(_src.c_str()));

        if (remote_settings->type == CLIENT_TYPE_HTTP_SERVER && strcmp(remote_settings->http_server_type, HTTP_SERVER_GITHUB) == 0)
        {
            json_object_object_add(params, "url", json_object_new_string("https://release-assets.githubusercontent.com"));
        }
        else
        {
            json_object_object_add(params, "url", json_object_new_string(remote_settings->server));
        }

        json_object_object_add(params, "password", json_object_new_string(remote_settings->password));

        if (remote_settings->type == CLIENT_TYPE_HTTP_SERVER)
        {
            json_object_object_add(params, "http_server_type", json_object_new_string(remote_settings->http_server_type));
        }

        // Per-server transfer settings for the background download. The server
        // falls back to its own defaults when these are absent.
        json_object_object_add(params, "retries", json_object_new_int(remote_settings->transfer_retries));
        json_object_object_add(params, "num_of_threads", json_object_new_int(remote_settings->parallel_download_threads));

        const char *params_str = json_object_to_json_string(params);

		CHTTPClient::HttpResponse res;
		CHTTPClient::HeadersMap headers;
		CHTTPClient tmp_client([](const std::string& log){});
		tmp_client.InitSession(true, CHTTPClient::SettingsFlag::NO_FLAGS);
		tmp_client.SetCertificateFile(CACERT_FILE);
		headers["Content-Type"] = "application/json";

		std::string download_url = std::string("http://127.0.0.1:") + std::to_string(http_int_server_port) + "/download_url";
		if (tmp_client.Post(download_url, headers, params_str, res))
		{
			if (HTTP_SUCCESS(res.iCode))
			{
                Util::RichNotify(id, "%s queued for download", src);
                return 1;
	  		}
			else
			{
                Util::RichNotify(id, "Failed to queue %s for download in background", src);
				return 0;
			}
		}

        return 0;
    }

    int DownloadFile(const char *src, const char *dest, RemoteClient *client)
    {
        prev_tick = Util::GetTick();
        uint64_t file_size = 0;
        Activities::Item(activity_current_id, src);
        Activities::MessageCurrent("");
        parallel_error[0] = '\0';
        client->ResetTransferredBytes();

        if (!client->Size(src, &file_size))
        {
            client->Quit();
            sprintf(status_message, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
            return 0;
        }

        if (Activities::OverwriteType() == OVERWRITE_PROMPT && FS::FileExists(dest))
        {
            PromptOverwrite(dest);
        }
        else if (Activities::OverwriteType() == OVERWRITE_NONE && FS::FileExists(dest))
        {
            confirm_state = CONFIRM_NO;
        }
        else
        {
            confirm_state = CONFIRM_YES;
        }

        if (OverwriteAllowed())
        {
            prev_tick = Util::GetTick();

            if (enable_background_download && file_size > minimum_backgrond_file_size)
            {
                return BackgroundDownload(src, dest, file_size);
            }

            bool resumable = file_size > (uint64_t)resume_file_size && file_size > 0 &&
                             client->SupportsRange(src);
            bool use_parallel = resumable && remote_settings->parallel_download_threads > 1;

            ProgressWatch *watch = nullptr;
            pthread_t watch_thid = 0;
            bool watching = false;
            if (!use_parallel)
            {
                // Remote transfers block inside Get, so a watcher feeds the
                // activity's progress from the connection's own counters.
                // The parallel pipeline reports its own aggregate progress
                // from its worker connections instead; a watch on the
                // browsing client would fight it for the same counters.
                watch = new ProgressWatch{client, activity_current_id, false};
                watching = pthread_create(&watch_thid, NULL, ProgressWatchThread, watch) == 0;
                if (!watching)
                    delete watch;
            }

            int ret;
            if (use_parallel)
            {
                // Large range-honouring downloads split into the site's
                // parallel_download_threads partitions, each streamed over
                // its own pooled connection, with a .part.state sidecar so
                // an interrupted run resumes per partition.
                ret = DownloadFileParallel(remote_settings, client, src, dest, file_size, nullptr, nullptr);
            }
            else if (resumable)
            {
                // Same resumable path as the web server: download through a
                // local .part file, resuming from its size when the server
                // honours ranges.
                ret = DownloadFileResumable(client, src, dest, file_size, remote_settings->transfer_retries);
            }
            else
                ret = client->Get(dest, src);

            if (watching)
            {
                watch->done = true;
                pthread_join(watch_thid, NULL);
            }
            return ret;
        }

        sceSystemServicePowerTick();
        return 1;
    }

    int Download(const DirEntry &src, const char *dest, RemoteClient *client)
    {
        if (Activities::Stopped())
            return 1;

        int ret;
        if (src.isDir)
        {
            int err;
            std::vector<DirEntry> entries = client->ListDir(src.path);
            FS::MkDirs(dest);
            for (int i = 0; i < entries.size(); i++)
            {
                if (Activities::Stopped())
                    return 1;

                int path_length = strlen(dest) + strlen(entries[i].name) + 2;
                char *new_path = (char *)malloc(path_length);
                snprintf(new_path, path_length, "%s%s%s", dest, FS::hasEndSlash(dest) ? "" : "/", entries[i].name);

                if (entries[i].isDir)
                {
                    if (strcmp(entries[i].name, "..") == 0)
                    {
                        free(new_path);
                        continue;
                    }

                    FS::MkDirs(new_path);
                    ret = Download(entries[i], new_path, client);
                    if (ret <= 0)
                    {
                        free(new_path);
                        return ret;
                    }
                }
                else
                {
                    snprintf(activity_message, 1024, "%s %s", lang_strings[STR_DOWNLOADING], entries[i].path);
                    ret = DownloadFile(entries[i].path, new_path, client);
                    if (ret <= 0)
                    {
                        if (parallel_error[0] != '\0')
                            sprintf(status_message, "%s %s - %s", lang_strings[STR_FAIL_DOWNLOAD_MSG], entries[i].path, parallel_error);
                        else
                            sprintf(status_message, "%s %s", lang_strings[STR_FAIL_DOWNLOAD_MSG], entries[i].path);
                        free(new_path);
                        return ret;
                    }
                }
                free(new_path);
            }
        }
        else
        {
            int path_length = strlen(dest) + strlen(src.name) + 2;
            char *new_path = (char *)malloc(path_length);
            snprintf(new_path, path_length, "%s%s%s", dest, FS::hasEndSlash(dest) ? "" : "/", src.name);
            snprintf(activity_message, 1024, "%s %s", lang_strings[STR_DOWNLOADING], src.path);
            ret = DownloadFile(src.path, new_path, client);
            if (ret <= 0)
            {
                free(new_path);
                if (parallel_error[0] != '\0')
                    sprintf(status_message, "%s %s - %s", lang_strings[STR_FAIL_DOWNLOAD_MSG], src.path, parallel_error);
                else
                    sprintf(status_message, "%s %s", lang_strings[STR_FAIL_DOWNLOAD_MSG], src.path);
                return 0;
            }
            free(new_path);
        }
        return 1;
    }

    void *DownloadFilesThread(void *argp)
    {
        TransferJob *job = static_cast<TransferJob *>(argp);
        Activities::Guard activity(ACTIVITY_DOWNLOAD, STR_DOWNLOADING, ACTIVITY_NATIVE, ACTIVITY_REMOTE);
        std::vector<DirEntry> files = job->files;
        std::string target = job->target;
        delete job;
        int failed = 0;
        int total = 0;


        RemoteClient *client = RemotePool::Acquire(*remote_settings);

        if (client != nullptr)
        {
            for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
            {
                Activities::Item(activity.id, it->path);
                if (it->isDir)
                {
                    char new_dir[512];
                    sprintf(new_dir, "%s%s%s", target.c_str(), FS::hasEndSlash(target.c_str()) ? "" : "/", it->name);
                    total++;
                    if (Download(*it, new_dir, client) == 0)
                        failed++;
                }
                else
                {
                    total++;
                    if (Download(*it, target.c_str(), client) == 0)
                        failed++;
                }
                Activities::CountCurrent(total, (uint32_t) files.size());
            }
        }
        else
        {
            sprintf(status_message, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
        }

        // A cancelled transfer aborts mid-file; that is not a failure.
        if (failed > 0 && !Activities::Stopped())
        {
            if (failed < total)
                activity.partial(status_message);
            else
                activity.fail(status_message);
        }

        RemotePool::Release(client, true);

        multi_selected_remote_files.clear();
        selected_action = ACTION_REFRESH_LOCAL_FILES;
        return NULL;
    }

    void DownloadFiles()
    {
        sprintf(status_message, "%s", "");
        TransferJob *job = new TransferJob();
        job->files = TakeSelection(multi_selected_remote_files, selected_remote_file);
        job->target = local_directory;

        int thread_res = pthread_create(&bk_activity_thid, NULL, DownloadFilesThread, job);
        if (thread_res != 0)
        {
            delete job;
            multi_selected_remote_files.clear();
            selected_action = ACTION_REFRESH_LOCAL_FILES;
        }
        else
            ClearSelection();
    }

    void *InstallRemotePkgsThread(void *argp)
    {
        TransferJob *job = static_cast<TransferJob *>(argp);
        Activities::Guard activity(ACTIVITY_INSTALL, STR_INSTALLING, ACTIVITY_NATIVE, ACTIVITY_REMOTE);
        int failed = 0;
        int success = 0;
        int skipped = 0;

        std::vector<DirEntry> files = job->files;
        delete job;

        RemoteClient *client = RemotePool::Acquire(*remote_settings);

        if (client == nullptr)
        {
            sprintf(status_message, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
            RemotePool::Release(client, true);
            return NULL;
        }

        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            if (Activities::Stopped())
                break;
            sprintf(activity_message, "%s %s", lang_strings[STR_INSTALLING], it->name);
            Activities::Item(activity.id, it->name);

            if (!it->isDir)
            {
                std::string path = std::string(it->path);
                path = Util::ToLower(path);
                if (path.size() > 4 && path.substr(path.size() - 4) == ".pkg")
                {
                    pkg_header header;

                    if (!INSTALLER::ReadRemotePkgHeader(client, it->path, &header))
                        failed++;
                    else
                    {
                        if (BE32(header.pkg_magic) == PKG_CNT_MAGIC)
                        {
                            uint64_t file_size = 0;
                            client->Size(it->path, &file_size);
                            if (InstallRemotePkgFile(remote_settings, client, it->path, &header, file_size) == 0)
                                failed++;
                            else
                                success++;
                        }
                        else
                            skipped++;
                    }
                }
                else if (Util::EndsWith(path,".zip") || Util::EndsWith(path,".rar") || Util::EndsWith(path,".7z") ||
                        Util::EndsWith(path,".tar.xz") || Util::EndsWith(path,".tar.gz"))
                {
                    ArchiveEntry *entry = ZipUtil::GetPackageEntry(it->path, remoteclient);
                    if (entry != nullptr)
                    {
                        while (entry != nullptr)
                        {
                            snprintf(activity_message, 1023, "%s %s", lang_strings[STR_INSTALLING], entry->filename.c_str());

                            ArchivePkgInstallData *install_data = (ArchivePkgInstallData*) malloc(sizeof(ArchivePkgInstallData));
                            memset(install_data, 0, sizeof(ArchivePkgInstallData));

                            std::string install_pkg_path = std::string(temp_folder) + "/" + entry->filename;
                            FileStream *sp = CreateFileStream(install_pkg_path, INSTALL_ARCHIVE_PKG_SPLIT_SIZE/2);
                            
                            install_data->archive_entry = entry;
                            install_data->activity_id = activity.id;
                            install_data->split_file = sp;
                            install_data->stop_write_thread = false;

                            int res = pthread_create(&install_data->thread, NULL, ExtractArchivePkg, install_data);

                            int archive_result = INSTALLER::InstallArchivePkg(entry->filename, install_data);
                            if (archive_result != 0)
                                success++;
                            else
                                failed++;

                            // Cancelled while extracting: drop the temporary
                            // package the stream was filling.
                            if (Activities::Stopped())
                                FS::Rm(install_pkg_path.c_str());

                            ArchiveEntry *previos = entry;
                            entry = ZipUtil::GetNextPackageEntry(entry);
                            free(previos);
                        }
                    }
                    else
                        skipped++;
                }
                else
                    skipped++;
            }
            else
                skipped++;

            sprintf(status_message, "%s %s = %d, %s = %d, %s = %d", lang_strings[STR_INSTALL],
                    lang_strings[STR_INSTALL_SUCCESS], success, lang_strings[STR_INSTALL_FAILED], failed,
                    lang_strings[STR_INSTALL_SKIPPED], skipped);

            // A cancelled install (download phase) is not a failure.
            if (failed > 0 && !Activities::Stopped())
            {
                if (success > 0)
                    activity.partial(status_message);
                else
                    activity.fail(status_message);
            }
        }
    finish:
        RemotePool::Release(client, true);
        multi_selected_remote_files.clear();
        return NULL;
    }

    void InstallRemotePkgs()
    {
        sprintf(status_message, "%s", "");
        TransferJob *job = new TransferJob();
        job->files = TakeSelection(multi_selected_remote_files, selected_remote_file);

        int thread_res = pthread_create(&bk_activity_thid, NULL, InstallRemotePkgsThread, job);
        if (thread_res != 0)
        {
            multi_selected_remote_files.clear();
        }
        else
            ClearSelection();
    }

    void *ExtractArchivePkg(void *argp)
    {
        ssize_t len;
        char *buffer = (char*) malloc(ARCHIVE_TRANSFER_SIZE);

        ArchivePkgInstallData *install_data = (ArchivePkgInstallData*) argp;
        FileStream *sp = install_data->split_file;

        // Runs inside the install that owns it, so progress belongs there.
        const uint64_t activity_id = install_data->activity_id;
        uint64_t written = 0;
        uint64_t total = 0;
        if (install_data->archive_entry != nullptr)
        {
            Activities::Item(activity_id, install_data->archive_entry->filename);
            total = (uint64_t) archive_entry_size(install_data->archive_entry->entry);
        }

        /* loop over file contents and write to fd */
        sp->Open();
        while (!install_data->stop_write_thread)
        {
            len = archive_read_data(install_data->archive_entry->archive, buffer, ARCHIVE_TRANSFER_SIZE);

            if (len == 0)
                break;

            if (len < 0)
            {
                sprintf(status_message, "error archive_read_data('%s')", install_data->archive_entry->filename.c_str());
                break;
            }

            if (sp->Write(buffer, len) != len)
            {
                sprintf(status_message, "error write('%s')", install_data->archive_entry->filename.c_str());
                break;;
            }

            written += len;
            if (total > 0)
                Activities::Progress(activity_id, written, total);
        }

        sp->Close();
        free(buffer);
        return NULL;
    }

    void *DownloadSplitPkg(void *argp)
    {
        SplitPkgInstallData *install_data = (SplitPkgInstallData*) argp;
        FileStream *sp = install_data->split_file;

        Activities::Guard activity(ACTIVITY_INSTALL, STR_DOWNLOADING, ACTIVITY_NATIVE, ACTIVITY_REMOTE);
        // The installer is already reading this stream, so stopping it midway
        // would corrupt the install; the download cannot be cancelled here.
        Activities::SetCancellable(false);
        Activities::Item(activity.id, install_data->path);

        /* loop over file contents and write to fd */
        sp->Open();
        install_data->remote_client->Get(sp, install_data->path);
        sp->Close();
        return NULL;
    }

    void *InstallLocalPkgsThread(void *argp)
    {
        TransferJob *job = static_cast<TransferJob *>(argp);
        Activities::Guard activity(ACTIVITY_INSTALL, STR_INSTALLING);
        int failed = 0;
        int success = 0;
        int skipped = 0;
        int ret;

        std::vector<DirEntry> files = job->files;
        delete job;

        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            if (Activities::Stopped())
                break;
            sprintf(activity_message, "%s %s", lang_strings[STR_INSTALLING], it->name);
            Activities::Item(activity.id, it->name);

            if (!it->isDir)
            {
                std::string path = std::string(it->path);
                path = Util::ToLower(path);
                if (Util::EndsWith(path,".pkg"))
                {
                    pkg_header header;
                    if (!INSTALLER::ReadLocalPkgHeader(it->path, &header))
                        failed++;
                    else
                    {
                        if (BE32(header.pkg_magic) == PKG_CNT_MAGIC)
                        {
                            Activities::SetCancellable(false);
                            ret = INSTALLER::InstallLocalPkg(it->path, &header);
                            Activities::SetCancellable(true);
                            if (ret <= 0)
                            {
                                if (ret == -1)
                                {
                                    sprintf(activity_message, "%s - %s", it->name, lang_strings[STR_INSTALL_FROM_DATA_MSG]);
                                    usleep(3000000);
                                }
                                else if (ret == -2)
                                {
                                    sprintf(activity_message, "%s - %s", it->name, lang_strings[STR_ALREADY_INSTALLED_MSG]);
                                    usleep(3000000);
                                }
                                failed++;
                            }
                            else
                                success++;
                        }
                        else
                            skipped++;
                    }
                }
                else if (Util::EndsWith(path,".zip") || Util::EndsWith(path,".rar") || Util::EndsWith(path,".7z") ||
                         Util::EndsWith(path,".tar.xz") || Util::EndsWith(path,".tar.gz") || Util::EndsWith(path,".tar.bz2") )
                {
                    ArchiveEntry *entry = ZipUtil::GetPackageEntry(it->path);
                    if (entry != nullptr)
                    {
                        while (entry != nullptr)
                        {
                            ArchivePkgInstallData *install_data = (ArchivePkgInstallData*) malloc(sizeof(ArchivePkgInstallData));
                            memset(install_data, 0, sizeof(ArchivePkgInstallData));

                            std::string install_pkg_path = std::string(temp_folder) + "/" + entry->filename;
                            FileStream *sp = CreateFileStream(install_pkg_path, INSTALL_ARCHIVE_PKG_SPLIT_SIZE);
                            
                            install_data->archive_entry = entry;
                            install_data->activity_id = activity.id;
                            install_data->split_file = sp;
                            install_data->stop_write_thread = false;

                            int res = pthread_create(&install_data->thread, NULL, ExtractArchivePkg, install_data);

                            int archive_result = INSTALLER::InstallArchivePkg(entry->filename, install_data);
                            if (archive_result != 0)
                                success++;
                            else
                                failed++;

                            // Cancelled while extracting: drop the temporary
                            // package the stream was filling.
                            if (Activities::Stopped())
                                FS::Rm(install_pkg_path.c_str());

                            ArchiveEntry *previous = entry;
                            entry = ZipUtil::GetNextPackageEntry(entry);
                            free(previous);
                        }
                    }
                    else
                        skipped++;
                }
                else
                    skipped++;
            }
            else
                skipped++;

            sprintf(status_message, "%s %s = %d, %s = %d, %s = %d", lang_strings[STR_INSTALL],
                    lang_strings[STR_INSTALL_SUCCESS], success, lang_strings[STR_INSTALL_FAILED], failed,
                    lang_strings[STR_INSTALL_SKIPPED], skipped);

            // A cancelled install (download phase) is not a failure.
            if (failed > 0 && !Activities::Stopped())
            {
                if (success > 0)
                    activity.partial(status_message);
                else
                    activity.fail(status_message);
            }
        }
        multi_selected_local_files.clear();
        return NULL;
    }

    void InstallLocalPkgs()
    {
        sprintf(status_message, "%s", "");
        TransferJob *job = new TransferJob();
        job->files = TakeSelection(multi_selected_local_files, selected_local_file);

        int thread_res = pthread_create(&bk_activity_thid, NULL, InstallLocalPkgsThread, job);
        if (thread_res != 0)
        {
            multi_selected_local_files.clear();
        }
        else
            ClearSelection();
    }

    void *ExtractZipThread(void *argp)
    {
        ArchiveJob *job = static_cast<ArchiveJob *>(argp);
        Activities::Guard activity(ACTIVITY_EXTRACT, STR_EXTRACTING);
        std::string target = job->target;
        FS::MkDirs(target);
        std::vector<DirEntry> files = job->files;
        delete job;

        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            if (Activities::Stopped())
                break;

            Activities::Item(activity.id, it->name);
            if (!it->isDir)
            {
                int ret = ZipUtil::Extract(*it, target.c_str(), nullptr, nullptr, true);
                if (ret != ZipUtil::EXTRACT_RESULT_OK && !Activities::Stopped())
                {
                    sprintf(status_message, "%s %s", lang_strings[STR_FAILED_TO_EXTRACT], it->name);
                    usleep(100000);
                }
            }
            Activities::Item(activity.id, it->name);
        }
        multi_selected_local_files.clear();
        selected_action = ACTION_REFRESH_LOCAL_FILES;
        return NULL;
    }

    void ExtractLocalZips()
    {
        sprintf(status_message, "%s", "");
        ArchiveJob *job = new ArchiveJob();
        job->files = TakeSelection(multi_selected_local_files, selected_local_file);
        job->target = std::string(extract_zip_folder);

        int res = pthread_create(&bk_activity_thid, NULL, ExtractZipThread, job);
        if (res != 0)
        {
            delete job;
            multi_selected_local_files.clear();
        }
        else
            ClearSelection();
    }

    void *ExtractRemoteZipThread(void *argp)
    {
        ArchiveJob *job = static_cast<ArchiveJob *>(argp);
        Activities::Guard activity(ACTIVITY_EXTRACT, STR_EXTRACTING, ACTIVITY_NATIVE, ACTIVITY_REMOTE);
        FS::MkDirs(job->target);
        std::vector<DirEntry> files = job->files;
        std::string target = job->target;
        delete job;

        RemoteClient *client = RemotePool::Acquire(*remote_settings);

        if (client != nullptr)
        {
            for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
            {
                if (Activities::Stopped())
                    break;
                
                if (!it->isDir)
                {
                    Activities::Item(activity.id, it->name);
                    int ret = ZipUtil::Extract(*it, target.c_str(), client, nullptr, true);
                    Activities::Item(activity.id, it->name);
                    if (ret != ZipUtil::EXTRACT_RESULT_OK && !Activities::Stopped())
                    {
                        sprintf(status_message, "%s %s", lang_strings[STR_FAILED_TO_EXTRACT], it->name);
                        usleep(100000);
                    }
                }
            }
        }
        else
        {
            sprintf(status_message, "%s", lang_strings[STR_CONNECTION_CLOSE_ERR_MSG]);
        }

        RemotePool::Release(client, true);
        multi_selected_remote_files.clear();
        selected_action = ACTION_REFRESH_LOCAL_FILES;
        return NULL;
    }

    void ExtractRemoteZips()
    {
        sprintf(status_message, "%s", "");
        ArchiveJob *job = new ArchiveJob();
        job->files = TakeSelection(multi_selected_remote_files, selected_remote_file);
        job->target = std::string(extract_zip_folder);

        int res = pthread_create(&bk_activity_thid, NULL, ExtractRemoteZipThread, job);
        if (res != 0)
        {
            delete job;
            multi_selected_remote_files.clear();
        }
        else
            ClearSelection();
    }

    void *MakeZipThread(void *argp)
    {
        ArchiveJob *job = static_cast<ArchiveJob *>(argp);
        Activities::Guard activity(ACTIVITY_COMPRESS, STR_COMPRESSING);

        zipFile zf = zipOpen64(job->target.c_str(), APPEND_STATUS_CREATE);
        if (zf != NULL)
        {
            std::vector<DirEntry> files = job->files;

            for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
            {
                if (Activities::Stopped())
                    break;
                
                Activities::Item(activity.id, it->path);
                int res = ZipUtil::ZipAddPath(zf, it->path, strlen(it->directory) + 1, Z_DEFAULT_COMPRESSION);
                Activities::Item(activity.id, it->path);
                if (res <= 0 && !Activities::Stopped())
                {
                    sprintf(status_message, "%s", lang_strings[STR_ERROR_CREATE_ZIP]);
                    usleep(1000000);
                }
            }
            zipClose(zf, NULL);
        }
        else
        {
            sprintf(status_message, "%s", lang_strings[STR_ERROR_CREATE_ZIP]);
        }
        multi_selected_local_files.clear();
        selected_action = ACTION_REFRESH_LOCAL_FILES;
        return NULL;
    }

    void MakeLocalZip()
    {
        sprintf(status_message, "%s", "");
        ArchiveJob *job = new ArchiveJob();
        job->files = TakeSelection(multi_selected_local_files, selected_local_file);
        job->target = std::string(zip_file_path);

        int res = pthread_create(&bk_activity_thid, NULL, MakeZipThread, job);
        if (res != 0)
        {
            delete job;
            multi_selected_local_files.clear();
        }
        else
            ClearSelection();
    }

    void *InstallLocalUrlPkgThread(void *argp)
    {
        prev_tick = Util::GetTick();
        sprintf(status_message, "%s", "");
        pkg_header header;
        char filename[2000];
        sprintf(filename, "%s/%lu.pkg", temp_folder, prev_tick);

        std::string full_url = std::string(install_pkg_url.url);
        std::string referer;

        FileHost *filehost = FileHost::getFileHost(full_url, install_pkg_url.enable_alldebrid, install_pkg_url.enable_realdebrid);
        if (!filehost->IsValidUrl())
        {
            sprintf(status_message, "%s", lang_strings[STR_FAIL_TO_OBTAIN_GG_DL_MSG]);
            return NULL;
        }
        full_url = filehost->GetDownloadUrl();
        referer = filehost->GetReferer();
        delete(filehost);

        if (full_url.empty())
        {
            sprintf(status_message, "%s", lang_strings[STR_FAIL_TO_OBTAIN_GG_DL_MSG]);
            return NULL;
        }
        size_t scheme_pos = full_url.find_first_of("://");
        size_t path_pos = full_url.find_first_of("/", scheme_pos + 3);
        std::string host = full_url.substr(0, path_pos);
        std::string path = full_url.substr(path_pos);

        BaseClient tmp_client;
        tmp_client.SetReferer(referer);
        tmp_client.Connect(host.c_str(), install_pkg_url.username, install_pkg_url.password);

        sprintf(activity_message, "%s URL to %s", lang_strings[STR_DOWNLOADING], filename);
        int s = sizeof(pkg_header);
        memset(&header, 0, s);

        uint64_t url_file_size = 0;
        int ret = tmp_client.Size(path, &url_file_size);
        if (ret == 0)
        {
            sprintf(status_message, "%s", tmp_client.LastResponse());
            tmp_client.Quit();
            return NULL;
        }

        int is_performed = tmp_client.Get(filename, path);

        // Cancelled: drop the partial package and stop, whatever Get reported.
        if (Activities::Stopped())
        {
            tmp_client.Quit();
            FS::Rm(filename);
            return NULL;
        }

        if (is_performed == 0)
        {
            sprintf(status_message, "%s - %s", lang_strings[STR_FAILED], tmp_client.LastResponse());
            tmp_client.Quit();
            return NULL;
        }
        tmp_client.Quit();

        if (!INSTALLER::ReadLocalPkgHeader(filename, &header))
        {
            sprintf(status_message, "%s - %s", lang_strings[STR_FAILED], filename);
            return NULL;
        }

        if (BE32(header.pkg_magic) == PKG_CNT_MAGIC)
        {
            int ret;
            Activities::SetCancellable(false);
            ret = INSTALLER::InstallLocalPkg(filename, &header, true);
            Activities::SetCancellable(true);
            if (ret != 1)
            {
                if (ret == -1)
                {
                    sprintf(activity_message, "%s", lang_strings[STR_INSTALL_FROM_DATA_MSG]);
                    usleep(3000000);
                }
                else if (ret == -2)
                {
                    sprintf(activity_message, "%s", lang_strings[STR_ALREADY_INSTALLED_MSG]);
                    usleep(3000000);
                }
                else if (ret == -3)
                {
                    sprintf(activity_message, "%s", lang_strings[STR_FAIL_INSTALL_TMP_PKG_MSG]);
                    usleep(5000000);
                }
                if (ret != -3 && auto_delete_tmp_pkg)
                    FS::Rm(filename);
            }
        }

        return NULL;
    }

    void *InstallRpiUrlPkgThread(void *argp)
    {
        json_object *params = json_object_new_object();
        JsonObjectRef params_ref(params);
        json_object_object_add(params, "url", json_object_new_string(install_pkg_url.url));
        json_object_object_add(params, "use_alldebrid", json_object_new_boolean(install_pkg_url.enable_alldebrid));
        json_object_object_add(params, "use_realdebrid", json_object_new_boolean(install_pkg_url.enable_realdebrid));
        json_object_object_add(params, "use_disk_cache", json_object_new_boolean(install_pkg_url.enable_disk_cache));

        const char *params_str = json_object_to_json_string(params);

        char host[128];
        sprintf(host, "http://127.0.0.1:%d", http_server_port);

        CHTTPClient::HttpResponse res;
        CHTTPClient::HeadersMap headers;
        CHTTPClient tmp_client([](const std::string& log){});
        tmp_client.InitSession(true, CHTTPClient::SettingsFlag::NO_FLAGS);
        tmp_client.SetCertificateFile(CACERT_FILE);
        headers["Content-Type"] = "application/json";

        if (tmp_client.Post("/__local__/install_url", headers, params_str, res))
        {
            if (HTTP_SUCCESS(res.iCode))
            {
                json_object *jobj = json_tokener_parse(res.strBody.data());
                JsonObjectRef jobj_ref(jobj);
                if (jobj != nullptr)
                {
                    json_object *result = json_object_object_get(jobj, "result");
                    if (result != nullptr)
                    {
                        bool success = json_object_get_boolean(json_object_object_get(result, "success"));
                        if (!success)
                        {
                            std::string error_message = JsonGetString(result, "error");
                            snprintf(status_message, 1024, "%s", error_message.c_str());
                        }
                    }
                }
                else
                {
                }
            }
            else
            {
            }
        }

        return NULL;
    }

    void InstallUrlPkg()
    {
        int res;
        sprintf(status_message, "%s", "");

        if (!install_pkg_url.enable_rpi)
            res = pthread_create(&bk_activity_thid, NULL, InstallLocalUrlPkgThread, NULL);
        else
            res = pthread_create(&bk_activity_thid, NULL, InstallRpiUrlPkgThread, NULL);

        if (res != 0)
        {
        }
    }

    RemoteClient *CreateRemoteClient(RemoteSettings *settings)
    {
        if (strncmp(settings->server, "https://", 8) == 0 || strncmp(settings->server, "http://", 7) == 0)
        {
            if (strcmp(settings->http_server_type, HTTP_SERVER_APACHE) == 0)
                return new ApacheClient();
            if (strcmp(settings->http_server_type, HTTP_SERVER_MS_IIS) == 0)
                return new IISClient();
            if (strcmp(settings->http_server_type, HTTP_SERVER_NGINX) == 0)
                return new NginxClient();
            if (strcmp(settings->http_server_type, HTTP_SERVER_NPX_SERVE) == 0)
                return new NpxServeClient();
            if (strcmp(settings->http_server_type, HTTP_SERVER_RCLONE) == 0)
                return new RCloneClient();
            if (strcmp(settings->http_server_type, HTTP_SERVER_ARCHIVEORG) == 0)
                return new ArchiveOrgClient();
            if (strcmp(settings->http_server_type, HTTP_SERVER_MYRIENT) == 0)
                return new MyrientClient();
            if (strcmp(settings->http_server_type, HTTP_SERVER_GITHUB) == 0)
                return new GithubClient();
            return nullptr;
        }

        if (strncmp(settings->server, "webdavs://", 10) == 0 || strncmp(settings->server, "webdav://", 9) == 0)
            return new WebDAVClient();

        if (strncmp(settings->server, "smb://", 6) == 0)
            return new SmbClient();

        if (strncmp(settings->server, "ftp://", 6) == 0)
        {
            FtpClient *client = new FtpClient();
            client->SetConnmode(FtpClient::pasv);
            client->SetCallbackBytes(1);
            client->SetCallbackXferFunction(FtpCallback);
            client->SetCallbackArg(client);
            return client;
        }

        if (strncmp(settings->server, "sftp://", 7) == 0)
            return new SFTPClient();

        if (strncmp(settings->server, "nfs://", 6) == 0)
            return new NfsClient();

        return nullptr;
    }

    void Connect()
    {
        CONFIG::SaveConfig();

        remoteclient = CreateRemoteClient(remote_settings);
        if (remoteclient == nullptr)
        {
            sprintf(status_message, "%s", lang_strings[STR_PROTOCOL_NOT_SUPPORTED]);
            selected_action = ACTION_NONE;
            return;
        }

        if (remoteclient->Connect(remote_settings->server, remote_settings->username, remote_settings->password))
        {
            RefreshRemoteFiles(false);

            if (remoteclient->clientType() == CLIENT_TYPE_FTP)
            {
                int res = pthread_create(&ftp_keep_alive_thid, NULL, KeepAliveThread, NULL);
            }
        }
        else
        {
            sprintf(status_message, "%s - %s", lang_strings[STR_FAIL_TIMEOUT_MSG], remoteclient->LastResponse());
            if (remoteclient != nullptr)
            {
                remoteclient->Quit();
                delete remoteclient;
                remoteclient = nullptr;
            }
        }
        selected_action = ACTION_NONE;
    }

    void Disconnect()
    {
        // Pooled connections belong to the session being closed.
        RemotePool::Clear();

        if (remoteclient != nullptr)
        {
            if (remoteclient->IsConnected())
                remoteclient->Quit();
            multi_selected_remote_files.clear();
            remote_files.clear();
            sprintf(status_message, "%s", "");
            delete remoteclient;
            remoteclient = nullptr;
        }
    }

    void SelectAllLocalFiles()
    {
        for (int i = 0; i < local_files.size(); i++)
        {
            if (strcmp(local_files[i].name, "..") != 0)
                multi_selected_local_files.insert(local_files[i]);
        }
    }

    void SelectAllRemoteFiles()
    {
        for (int i = 0; i < remote_files.size(); i++)
        {
            if (strcmp(remote_files[i].name, "..") != 0)
                multi_selected_remote_files.insert(remote_files[i]);
        }
    }

    void *KeepAliveThread(void *argp)
    {
        long idle;
        while (remoteclient != nullptr && remoteclient->clientType() == CLIENT_TYPE_FTP && remoteclient->IsConnected())
        {
            FtpClient *client = (FtpClient *)remoteclient;
            idle = client->GetIdleTime();
            if (idle > 60000000)
            {
                if (!client->Ping())
                {
                    client->Quit();
                    sprintf(status_message, "%s", lang_strings[STR_REMOTE_TERM_CONN_MSG]);
                    return NULL;
                }
            }
            usleep(500000);
        }
        return NULL;
    }

    int CopyOrMoveLocalFile(const char *src, const char *dest, bool isCopy)
    {
        int ret;
        Activities::Item(activity_current_id, src);

        if (Activities::OverwriteType() == OVERWRITE_PROMPT && FS::FileExists(dest))
        {
            PromptOverwrite(dest);
        }
        else if (Activities::OverwriteType() == OVERWRITE_NONE && FS::FileExists(dest))
        {
            confirm_state = CONFIRM_NO;
        }
        else
        {
            confirm_state = CONFIRM_YES;
        }

        if (OverwriteAllowed())
        {
            prev_tick = Util::GetTick();
            if (isCopy)
                return FS::Copy(src, dest, Activities::Stopped);
            else
                return FS::Move(src, dest, Activities::Stopped);
        }

        return 1;
    }

    int CopyOrMove(const DirEntry &src, const char *dest, bool isCopy)
    {
        if (Activities::Stopped())
            return 1;

        int ret;
        if (src.isDir)
        {
            int err;
            if (!isCopy && !FS::FolderExists(dest))
            {
                errno = 0;
                int ret = rename(src.path, dest);
                if (ret != 0 && errno != EXDEV && errno != EEXIST)
                {
                    return 0;
                }
            }

            std::vector<DirEntry> entries = FS::ListDir(src.path, &err);
            FS::MkDirs(dest);
            for (int i = 0; i < entries.size(); i++)
            {
                if (Activities::Stopped())
                    return 1;

                int path_length = strlen(dest) + strlen(entries[i].name) + 2;
                char *new_path = (char *)malloc(path_length);
                snprintf(new_path, path_length, "%s%s%s", dest, FS::hasEndSlash(dest) ? "" : "/", entries[i].name);

                if (entries[i].isDir)
                {
                    if (strcmp(entries[i].name, "..") == 0)
                    {
                        free(new_path);
                        continue;
                    }

                    ret = CopyOrMove(entries[i], new_path, isCopy);
                    if (ret <= 0)
                    {
                        free(new_path);
                        return ret;
                    }
                }
                else
                {
                    snprintf(activity_message, 1024, "%s %s", isCopy ? lang_strings[STR_COPYING] : lang_strings[STR_MOVING], entries[i].path);
                    prev_tick = Util::GetTick();
                    ret = CopyOrMoveLocalFile(entries[i].path, new_path, isCopy);
                    if (ret <= 0)
                    {
                        sprintf(status_message, "%s %s", isCopy ? lang_strings[STR_FAIL_COPY_MSG] : lang_strings[STR_FAIL_MOVE_MSG], entries[i].path);
                        free(new_path);
                        return ret;
                    }
                }
                free(new_path);
            }

            if (!isCopy && FS::FolderExists(src.path))
            {
                FS::RmDir(src.path);
            }
        }
        else
        {
            int path_length = strlen(dest) + strlen(src.name) + 2;
            char *new_path = (char *)malloc(path_length);
            snprintf(new_path, path_length, "%s%s%s", dest, FS::hasEndSlash(dest) ? "" : "/", src.name);
            snprintf(activity_message, 1024, "%s %s", isCopy ? lang_strings[STR_COPYING] : lang_strings[STR_MOVING], src.name);
            ret = CopyOrMoveLocalFile(src.path, new_path, isCopy);
            if (ret <= 0)
            {
                free(new_path);
                sprintf(status_message, "%s %s", isCopy ? lang_strings[STR_FAIL_COPY_MSG] : lang_strings[STR_FAIL_MOVE_MSG], src.name);
                return 0;
            }
            free(new_path);
        }
        return 1;
    }

    void *MoveLocalFilesThread(void *argp)
    {
        Activities::Guard activity(ACTIVITY_MOVE, STR_MOVING);
        TransferJob *job = static_cast<TransferJob *>(argp);
        std::vector<DirEntry> files = job->files;
        std::string target = job->target;
        delete job;

        int failed = 0;
        int total = 0;
        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            if (Activities::Stopped())
                break;

            snprintf(activity_message, 1024, "%s %s", lang_strings[STR_MOVING], it->path);
            Activities::Item(activity.id, it->path);
            if (strcmp(it->directory, target.c_str()) == 0)
                continue;

            if (it->isDir)
            {
                if (strncmp(target.c_str(), it->path, strlen(it->path)) == 0)
                {
                    sprintf(status_message, "%s", lang_strings[STR_CANT_MOVE_TO_SUBDIR_MSG]);
                    continue;
                }
                char new_dir[512];
                sprintf(new_dir, "%s%s%s", target.c_str(), FS::hasEndSlash(target.c_str()) ? "" : "/", it->name);
                total++;
                if (CopyOrMove(*it, new_dir, false) == 0)
                    failed++;
            }
            else
            {
                total++;
                if (CopyOrMove(*it, target.c_str(), false) == 0)
                    failed++;
            }
            Activities::Item(activity.id, it->path);
            Activities::CountCurrent(total, (uint32_t) files.size());
        }
        // A cancelled copy aborts mid-file; that is not a failure.
        if (failed > 0 && !Activities::Stopped())
        {
            if (failed < total)
                activity.partial(status_message);
            else
                activity.fail(status_message);
        }

        local_paste_files.clear();
        selected_action = ACTION_REFRESH_LOCAL_FILES;
        return NULL;
    }

    void MoveLocalFiles()
    {
        sprintf(status_message, "%s", "");
        TransferJob *job = new TransferJob();
        job->files.assign(local_paste_files.begin(), local_paste_files.end());
        job->target = local_directory;

        int thread_res = pthread_create(&bk_activity_thid, NULL, MoveLocalFilesThread, job);
        if (thread_res != 0)
        {
            local_paste_files.clear();
        }
    }

    static bool LocalPathExists(const std::string &path)
    {
        return FS::FileExists(path.c_str()) || FS::IsFolder(path.c_str()) == 1;
    }

    // "name" -> "name (2)", "file.txt" -> "file (2).txt"
    std::string UniqueLocalName(const std::string &dir, const std::string &name)
    {
        std::string sep = FS::hasEndSlash(dir.c_str()) ? "" : "/";
        if (!LocalPathExists(dir + sep + name))
            return name;

        size_t dot = name.find_last_of('.');
        std::string base = (dot == std::string::npos || dot == 0) ? name : name.substr(0, dot);
        std::string ext = (dot == std::string::npos || dot == 0) ? "" : name.substr(dot);

        for (int index = 2; index < 10000; index++)
        {
            char candidate[512];
            snprintf(candidate, sizeof(candidate), "%s (%d)%s", base.c_str(), index, ext.c_str());
            if (!LocalPathExists(dir + sep + candidate))
                return std::string(candidate);
        }

        return name;
    }

    static std::string ParentPath(const std::string &path)
    {
        size_t slash = path.find_last_of('/');
        if (slash == std::string::npos)
            return path;
        return slash == 0 ? std::string("/") : path.substr(0, slash);
    }

    // Copying inside the same folder duplicates the entry, so the name has to
    // change; copying into another folder keeps it and lets the overwrite policy
    // decide on collisions.
    static bool SameFolder(const std::string &target, const std::string &source)
    {
        std::string to = target;
        while (to.size() > 1 && to[to.size() - 1] == '/')
            to.erase(to.size() - 1);

        return ParentPath(source) == to;
    }

    void *CopyLocalFilesThread(void *argp)
    {
        Activities::Guard activity(ACTIVITY_COPY, STR_COPYING);
        TransferJob *job = static_cast<TransferJob *>(argp);
        std::vector<DirEntry> files = job->files;
        std::string target = job->target;
        delete job;

        int failed = 0;
        int total = 0;
        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            if (Activities::Stopped())
                break;

            snprintf(activity_message, 1024, "%s %s", lang_strings[STR_COPYING], it->path);
            Activities::Item(activity.id, it->path);
            if (it->isDir)
            {
                if (strncmp(target.c_str(), it->path, strlen(it->path)) == 0)
                {
                    sprintf(status_message, "%s", lang_strings[STR_CANT_COPY_TO_SUBDIR_MSG]);
                    continue;
                }
                // Only a same-folder copy needs a new name; elsewhere the
                // overwrite policy handles collisions.
                std::string name = SameFolder(target, it->path)
                    ? UniqueLocalName(target.c_str(), it->name)
                    : it->name;
                char new_dir[512];
                sprintf(new_dir, "%s%s%s", target.c_str(), FS::hasEndSlash(target.c_str()) ? "" : "/", name.c_str());
                total++;
                if (CopyOrMove(*it, new_dir, true) == 0)
                    failed++;
            }
            else
            {
                std::string name = SameFolder(target, it->path)
                    ? UniqueLocalName(target.c_str(), it->name)
                    : it->name;
                std::string dest = std::string(target.c_str()) +
                    (FS::hasEndSlash(target.c_str()) ? "" : "/") + name;
                total++;
                if (CopyOrMoveLocalFile(it->path, dest.c_str(), true) == 0)
                    failed++;
            }
            Activities::Item(activity.id, it->path);
            Activities::CountCurrent(total, (uint32_t) files.size());
        }
        // A cancelled copy aborts mid-file; that is not a failure.
        if (failed > 0 && !Activities::Stopped())
        {
            if (failed < total)
                activity.partial(status_message);
            else
                activity.fail(status_message);
        }

        local_paste_files.clear();
        selected_action = ACTION_REFRESH_LOCAL_FILES;
        return NULL;
    }

    void CopyLocalFiles()
    {
        sprintf(status_message, "%s", "");
        TransferJob *job = new TransferJob();
        job->files.assign(local_paste_files.begin(), local_paste_files.end());
        job->target = local_directory;

        int thread_res = pthread_create(&bk_activity_thid, NULL, CopyLocalFilesThread, job);
        if (thread_res != 0)
        {
            local_paste_files.clear();
        }
    }

    int CopyOrMoveRemoteFile(const std::string &src, const std::string &dest, bool isCopy, RemoteClient *client)
    {
        int ret;
        if (Activities::OverwriteType() == OVERWRITE_PROMPT && client->FileExists(dest))
        {
            PromptOverwrite(dest.c_str());
        }
        else if (Activities::OverwriteType() == OVERWRITE_NONE && client->FileExists(dest))
        {
            confirm_state = CONFIRM_NO;
        }
        else
        {
            confirm_state = CONFIRM_YES;
        }

        if (OverwriteAllowed())
        {
            prev_tick = Util::GetTick();
            if (isCopy)
                return client->Copy(src, dest);
            else
                return client->Move(src, dest);
        }

        return 1;
    }

    void *MoveRemoteFilesThread(void *argp)
    {
        Activities::Guard activity(ACTIVITY_MOVE, STR_MOVING, ACTIVITY_NATIVE, ACTIVITY_REMOTE);
        TransferJob *job = static_cast<TransferJob *>(argp);
        std::vector<DirEntry> files = job->files;
        std::string target = job->target;
        delete job;
        int failed = 0;
        int total = 0;


        RemoteClient *client = RemotePool::Acquire(*remote_settings);

        if (client == nullptr)
        {
            RemotePool::Release(client, true);
            return NULL;
        }
        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            if (Activities::Stopped())
                break;

            if (strcmp(it->directory, target.c_str()) == 0)
                continue;

            char new_path[1024];
            sprintf(new_path, "%s%s%s", target.c_str(), FS::hasEndSlash(target.c_str()) ? "" : "/", it->name);
            if (it->isDir)
            {
                if (strncmp(target.c_str(), it->path, strlen(it->path)) == 0)
                {
                    sprintf(status_message, "%s", lang_strings[STR_CANT_MOVE_TO_SUBDIR_MSG]);
                    continue;
                }
            }

            snprintf(activity_message, 1024, "%s %s", lang_strings[STR_MOVING], it->path);
            Activities::Item(activity.id, it->path);
            total++;
            int res = CopyOrMoveRemoteFile(it->path, new_path, false, client);
            Activities::Item(activity.id, it->path);
            if (res == 0)
                failed++;
                sprintf(status_message, "%s - %s", it->name, lang_strings[STR_FAIL_COPY_MSG]);
        }
        RemotePool::Release(client, true);
        // A cancelled delete is not a failure.
        if (failed > 0 && !Activities::Stopped())
        {
            if (failed < total)
                activity.partial(status_message);
            else
                activity.fail(status_message);
        }

        remote_paste_files.clear();
        selected_action = ACTION_REFRESH_REMOTE_FILES;
        return NULL;
    }

    void MoveRemoteFiles()
    {
        sprintf(status_message, "%s", "");
        TransferJob *job = new TransferJob();
        job->files.assign(remote_paste_files.begin(), remote_paste_files.end());
        job->target = remote_directory;

        int thread_res = pthread_create(&bk_activity_thid, NULL, MoveRemoteFilesThread, job);
        if (thread_res != 0)
        {
            remote_paste_files.clear();
        }
    }

    int CopyRemotePath(const DirEntry &src, const char *dest, RemoteClient *client)
    {
        if (Activities::Stopped())
            return 1;

        int ret;
        if (src.isDir)
        {
            int err;
            std::vector<DirEntry> entries = client->ListDir(src.path);
            client->Mkdir(dest);
            for (int i = 0; i < entries.size(); i++)
            {
                if (Activities::Stopped())
                    return 1;

                int path_length = strlen(dest) + strlen(entries[i].name) + 2;
                char *new_path = (char *)malloc(path_length);
                snprintf(new_path, path_length, "%s%s%s", dest, FS::hasEndSlash(dest) ? "" : "/", entries[i].name);

                if (entries[i].isDir)
                {
                    if (strcmp(entries[i].name, "..") == 0)
                    {
                        free(new_path);
                        continue;
                    }

                    client->Mkdir(new_path);
                    ret = CopyRemotePath(entries[i], new_path, client);
                    if (ret <= 0)
                    {
                        free(new_path);
                        return ret;
                    }
                }
                else
                {
                    snprintf(activity_message, 1024, "%s %s", lang_strings[STR_COPYING], entries[i].path);
                    prev_tick = Util::GetTick();
                    ret = CopyOrMoveRemoteFile(entries[i].path, new_path, true, client);
                    if (ret <= 0)
                    {
                        sprintf(status_message, "%s %s", lang_strings[STR_FAIL_COPY_MSG], entries[i].path);
                        free(new_path);
                        return ret;
                    }
                }
                free(new_path);
            }
        }
        else
        {
            int path_length = strlen(dest) + strlen(src.name) + 2;
            char *new_path = (char *)malloc(path_length);
            snprintf(new_path, path_length, "%s%s%s", dest, FS::hasEndSlash(dest) ? "" : "/", src.name);
            snprintf(activity_message, 1024, "%s %s", lang_strings[STR_COPYING], src.name);
            ret = CopyOrMoveRemoteFile(src.path, new_path, true, client);
            if (ret <= 0)
            {
                free(new_path);
                sprintf(status_message, "%s %s", lang_strings[STR_FAIL_COPY_MSG], src.name);
                return 0;
            }
            free(new_path);
        }
        return 1;
    }

    void *CopyRemoteFilesThread(void *argp)
    {
        Activities::Guard activity(ACTIVITY_COPY, STR_COPYING, ACTIVITY_NATIVE, ACTIVITY_REMOTE);
        TransferJob *job = static_cast<TransferJob *>(argp);
        std::vector<DirEntry> files = job->files;
        std::string target = job->target;
        delete job;
        int failed = 0;
        int total = 0;


        RemoteClient *client = RemotePool::Acquire(*remote_settings);

        if (client == nullptr)
        {
            RemotePool::Release(client, true);
            return NULL;
        }
        for (std::vector<DirEntry>::iterator it = files.begin(); it != files.end(); ++it)
        {
            if (Activities::Stopped())
                break;

            snprintf(activity_message, 1024, "%s %s", lang_strings[STR_COPYING], it->path);
            Activities::Item(activity.id, it->path);
            if (strcmp(it->directory, target.c_str()) == 0)
                continue;

            char new_path[1024];
            sprintf(new_path, "%s%s%s", target.c_str(), FS::hasEndSlash(target.c_str()) ? "" : "/", it->name);
            if (it->isDir)
            {
                if (strncmp(target.c_str(), it->path, strlen(it->path)) == 0)
                {
                    sprintf(status_message, "%s", lang_strings[STR_CANT_COPY_TO_SUBDIR_MSG]);
                    continue;
                }
                total++;
                int res = CopyRemotePath(*it, new_path, client);
                if (res == 0)
                    failed++;
                    sprintf(status_message, "%s - %s", it->name, lang_strings[STR_FAIL_COPY_MSG]);
            }
            else
            {
                total++;
                int res = CopyRemotePath(*it, target.c_str(), client);
                if (res == 0)
                    failed++;
                    sprintf(status_message, "%s - %s", it->name, lang_strings[STR_FAIL_COPY_MSG]);
            }
            Activities::Item(activity.id, it->path);
        }
        RemotePool::Release(client, true);
        // A cancelled delete is not a failure.
        if (failed > 0 && !Activities::Stopped())
        {
            if (failed < total)
                activity.partial(status_message);
            else
                activity.fail(status_message);
        }

        remote_paste_files.clear();
        selected_action = ACTION_REFRESH_REMOTE_FILES;
        return NULL;
    }

    void CopyRemoteFiles()
    {
        sprintf(status_message, "%s", "");
        TransferJob *job = new TransferJob();
        job->files.assign(remote_paste_files.begin(), remote_paste_files.end());
        job->target = remote_directory;

        int thread_res = pthread_create(&bk_activity_thid, NULL, CopyRemoteFilesThread, job);
        if (thread_res != 0)
        {
            remote_paste_files.clear();
        }
    }

    int DownloadAndInstallPkg(const std::string &filename, pkg_header *header, RemoteClient *client)
    {
        char local_file[2000];
        uint64_t tick = Util::GetTick();
        sprintf(local_file, "%s/%lu.pkg", temp_folder, tick);

        sprintf(activity_message, "%s %s to %s", lang_strings[STR_DOWNLOADING], filename.c_str(), local_file);
        Activities::Item(activity_current_id, std::string(lang_strings[STR_DOWNLOADING]) + " " + filename);
        uint64_t install_size = 0;
        client->Size(filename, &install_size);
        prev_tick = Util::GetTick();

        // The download is the slow, measurable part: watch the connection so the
        // activity shows bytes instead of appearing stuck. The install phase that
        // follows has no byte counter, so progress is cleared afterwards.
        ProgressWatch *watch = new ProgressWatch{client, activity_current_id, false};
        pthread_t watch_thid;
        bool watching = pthread_create(&watch_thid, NULL, ProgressWatchThread, watch) == 0;
        if (!watching)
            delete watch;

        int ret = client->Get(local_file, filename);

        if (watching)
        {
            watch->done = true;
            pthread_join(watch_thid, NULL);
        }

        Activities::ProgressCurrent(0, 0);

        // A cancel leaves a truncated package behind whatever the client
        // reports, so check it before the failure return: some clients abort
        // with 0, others close cleanly and return 1.
        if (Activities::Stopped())
        {
            FS::Rm(local_file);
            return 0;
        }

        if (ret == 0)
            return 0;

        sprintf(activity_message, "%s %s", lang_strings[STR_INSTALLING], filename.c_str());

        Activities::Item(activity_current_id, std::string(lang_strings[STR_INSTALLING]) + " " + filename);

        // The install hands off to the system installer and cannot be stopped;
        // the download above still could be.
        Activities::SetCancellable(false);
        int result = INSTALLER::InstallLocalPkg(local_file, header, true);
        Activities::SetCancellable(true);
        return result;
    }

    bool DeleteRemoteTree(RemoteClient *client, const std::string &path, int depth)
    {
        if (Activities::Stopped())
            return false;

        // Guard against a symlinked loop.
        if (depth > 64)
            return false;

        // WebDAV and friends delete the whole collection in one request, so
        // walking it would only add round-trips.
        if (client->RecursiveDeleteIsAtomic())
            return client->Rmdir(path, true);

        std::vector<DirEntry> entries = client->ListDir(path);
        for (size_t i = 0; i < entries.size(); i++)
        {
            if (!entries[i].selectable)
                continue;

            if (strcmp(entries[i].name, ".") == 0 || strcmp(entries[i].name, "..") == 0)
                continue;

            if (Activities::Stopped())
                return false;

            if (entries[i].isDir)
            {
                if (!DeleteRemoteTree(client, entries[i].path, depth + 1))
                    return false;
            }
            else
            {
                snprintf(activity_message, 1024, "%s %s", lang_strings[STR_DELETING], entries[i].path);
                if (!client->Delete(entries[i].path))
                    return false;
            }
        }

        return client->Rmdir(path, false);
    }

    int InstallPkgByDownload(RemoteClient *client, const std::string &path, pkg_header *header)
    {
        return DownloadAndInstallPkg(path, header, client);
    }

    int InstallPkgByStreaming(RemoteClient *stream_client, const std::string &stream_path,
                              const std::string &cache_key, const pkg_header *known_header,
                              RemoteClient *range_client)
    {
        SplitPkgInstallData *install_data = (SplitPkgInstallData*) malloc(sizeof(SplitPkgInstallData));
        memset(install_data, 0, sizeof(SplitPkgInstallData));

        std::string install_pkg_path = std::string(temp_folder) + "/" + std::to_string(Util::GetTick()) + ".pkg";
        FileStream *sp = CreateFileStream(install_pkg_path, INSTALL_ARCHIVE_PKG_SPLIT_SIZE/2);

        install_data->split_file = sp;
        install_data->remote_client = stream_client;
        install_data->path = stream_path;
        stream_client->Size(stream_path, &install_data->size);
        install_data->stop_write_thread = false;
        install_data->delete_client = true;
        install_data->activity_id = activity_current_id;
        // Prefer the header the caller already resolved; otherwise ask the
        // source file directly.
        uint64_t cnt_offset = 0;
        install_data->header_valid = false;

        if (known_header != nullptr && BE32(known_header->pkg_magic) == PKG_CNT_MAGIC)
        {
            install_data->header = *known_header;
            install_data->header_valid = true;

            // One cheap read of the FIH header so the CNT range can still be
            // prefetched for the installer's out-of-order read.
            fih_header fih;
            memset(&fih, 0, sizeof(fih_header));
            if (stream_client->Head(stream_path, &fih, sizeof(fih_header)) && BE32(fih.magic) == PKG_FIH_MAGIC)
                cnt_offset = fih.embedded_cnt_offset;
        }
        else
        {
            install_data->header_valid = INSTALLER::ReadRemotePkgHeader(stream_client, stream_path,
                                                                        &install_data->header, &cnt_offset);
        }

        // The installer reads out of order before it starts streaming (the
        // CNT/SC region at the end). range_client answers those reads from the
        // source instead of buffering memory or waiting for the writer.
        install_data->range_client = range_client;

        pthread_create(&install_data->thread, NULL, DownloadSplitPkg, install_data);

        int ret = INSTALLER::InstallSplitPkg(cache_key, install_data, false);

        if (Activities::Stopped())
            FS::Rm(install_pkg_path.c_str());

        return ret;
    }

    int InstallPkgByProxy(const std::string &url, pkg_header *header, const std::string &title)
    {
        Activities::SetCancellable(false);
        int ret = INSTALLER::InstallRemotePkg(url, header, title);
        Activities::SetCancellable(true);
        return ret;
    }

    int InstallRemotePkgFile(RemoteSettings *settings, RemoteClient *client, const std::string &path,
                             pkg_header *header, uint64_t file_size)
    {
        // No RPI: pull the package down first, then install the local copy.
        if (!settings->enable_rpi)
            return InstallPkgByDownload(client, path, header);

        // Disk cache: stream it into the installer instead of buffering it all.
        if (settings->enable_disk_cache)
            return InstallPkgByStreaming(INSTALLER::GetRemoteClient(settings), path, path, header,
                                         INSTALLER::GetRemoteClient(settings));

        // RPI: let the installer fetch the package itself through the proxy.
        std::string url = INSTALLER::getRemoteUrl(settings, client, path, file_size, true);
        std::string title = INSTALLER::GetRemotePkgTitle(client, path, header);
        return InstallPkgByProxy(url, header, title);
    }

    void CreateLocalFile(char *filename)
    {
        std::string new_file = FS::GetPath(local_directory, filename);
        std::string temp_file = new_file;
        int i = 1;
        while (true)
        {
            if (!FS::FileExists(temp_file))
                break;
            temp_file = new_file + "." + std::to_string(i);
            i++;
        }
        int f = FS::Create(temp_file);
        FS::Close(f);
        RefreshLocalFiles(false);
        sprintf(local_file_to_select, "%s", temp_file.c_str());
    }

    void CreateRemoteFile(char *filename)
    {
        std::string new_file = FS::GetPath(remote_directory, filename);
        std::string temp_file = new_file;
        int i = 1;
        while (true)
        {
            if (!remoteclient->FileExists(temp_file))
                break;
            temp_file = new_file + "." + std::to_string(i);
            i++;
        }

        uint64_t tick = Util::GetTick();
        std::string local_tmp = std::string(DATA_PATH) + "/" + std::to_string(tick);
        int f = FS::Create(local_tmp);
        FS::Close(f);
        remoteclient->Put(local_tmp, temp_file);
        FS::Rm(local_tmp);
        RefreshRemoteFiles(false);
        sprintf(remote_file_to_select, "%s", temp_file.c_str());
    }

    void RestartServer()
    {
        StopServer();
        sleep(2);
        INSTALLER::StartEzRemoteServer();
        sleep(2);
    }

    void StopServer()
    {
        CHTTPClient::HttpResponse res;
        CHTTPClient::HeadersMap headers;
        CHTTPClient tmp_client([](const std::string& log){});
        tmp_client.InitSession(true, CHTTPClient::SettingsFlag::NO_FLAGS);
        tmp_client.SetCertificateFile(CACERT_FILE);
        tmp_client.SetTimeout(1);

        tmp_client.Get("http://127.0.0.1:" + std::to_string(http_int_server_port) + "/stop", headers, res);
    }

    int ClearDownloadHistory()
    {
        CHTTPClient::HttpResponse res;
        CHTTPClient::HeadersMap headers;
        CHTTPClient tmp_client([](const std::string& log){});
        tmp_client.InitSession(true, CHTTPClient::SettingsFlag::NO_FLAGS);
        tmp_client.SetCertificateFile(CACERT_FILE);
        tmp_client.SetTimeout(2);
        headers["Content-Type"] = "application/json";

        std::string url = std::string("http://127.0.0.1:") + std::to_string(http_int_server_port) + "/clear_download_history";
        if (tmp_client.Post(url, headers, "{}", res) && HTTP_SUCCESS(res.iCode))
        {
            bg_download_progress.clear();
            return 1;
        }

        return 0;
    }

    void GetBackgroundDownloadProgress()
    {
        CHTTPClient::HttpResponse res;
        CHTTPClient::HeadersMap headers;
        CHTTPClient tmp_client([](const std::string& log){});
        tmp_client.InitSession(true, CHTTPClient::SettingsFlag::NO_FLAGS);
        tmp_client.SetCertificateFile(CACERT_FILE);
        tmp_client.SetTimeout(1);

        if (tmp_client.Get("http://127.0.0.1:" + std::to_string(http_int_server_port) + "/get_download_state", headers, res))
        {
			if (HTTP_SUCCESS(res.iCode))
			{
                bg_download_progress.clear();
                
                json_object *jobj = json_tokener_parse(res.strBody.data());
                JsonObjectRef jobj_ref(jobj);
                if (jobj != nullptr && json_object_get_type(jobj) == json_type_array)
                {
                    struct array_list *progress_list = json_object_get_array(jobj);

                    for (size_t idx = 0; idx < progress_list->length; ++idx)
                    {
                        DownloadProgress progress;

                        json_object *progress_obj = (json_object *)array_list_get_idx(progress_list, idx);
                        progress.path = JsonGetString(progress_obj, "path");
                        progress.bytes_transfered = json_object_get_uint64(json_object_object_get(progress_obj, "bytes_transfered"));
                        progress.file_size = json_object_get_uint64(json_object_object_get(progress_obj, "file_size"));
                        int state = json_object_get_int(json_object_object_get(progress_obj, "state"));
                        if (state < 0 || state >= (int)(sizeof(state_strings) / sizeof(state_strings[0])))
                            state = 0;
                        progress.state = state_strings[state];
                        progress.timestamp = json_object_get_uint64(json_object_object_get(progress_obj, "timestamp"));

                        bg_download_progress.push_back(progress);
                    }
                }
            }
			else
			{
                snprintf(status_message, 1024, "Failed to get the download progress from ezRemote Server");
			}
        }
    }
}
