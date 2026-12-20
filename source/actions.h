#ifndef EZ_ACTIONS_H
#define EZ_ACTIONS_H

#include <pthread.h>
#include "common.h"
#include "installer.h"

#define CONFIRM_NONE -1
#define CONFIRM_WAIT 0
#define CONFIRM_YES 1
#define CONFIRM_NO 2
#define CONFIRM_ALL 3
#define CONFIRM_CANCEL 4

enum ACTIONS
{
    ACTION_NONE = 0,
    ACTION_UPLOAD,
    ACTION_DOWNLOAD,
    ACTION_DELETE_LOCAL,
    ACTION_DELETE_REMOTE,
    ACTION_RENAME_LOCAL,
    ACTION_RENAME_REMOTE,
    ACTION_NEW_LOCAL_FOLDER,
    ACTION_NEW_REMOTE_FOLDER,
    ACTION_CHANGE_LOCAL_DIRECTORY,
    ACTION_CHANGE_REMOTE_DIRECTORY,
    ACTION_APPLY_LOCAL_FILTER,
    ACTION_APPLY_REMOTE_FILTER,
    ACTION_REFRESH_LOCAL_FILES,
    ACTION_REFRESH_REMOTE_FILES,
    ACTION_SHOW_LOCAL_PROPERTIES,
    ACTION_SHOW_REMOTE_PROPERTIES,
    ACTION_LOCAL_SELECT_ALL,
    ACTION_REMOTE_SELECT_ALL,
    ACTION_LOCAL_CLEAR_ALL,
    ACTION_REMOTE_CLEAR_ALL,
    ACTION_CONNECT,
    ACTION_DISCONNECT,
    ACTION_DISCONNECT_AND_EXIT,
    ACTION_INSTALL_REMOTE_PKG,
    ACTION_INSTALL_LOCAL_PKG,
    ACTION_INSTALL_URL_PKG,
    ACTION_EXTRACT_LOCAL_ZIP,
    ACTION_CREATE_LOCAL_ZIP,
    ACTION_LOCAL_CUT,
    ACTION_LOCAL_COPY,
    ACTION_LOCAL_PASTE,
    ACTION_LOCAL_EDIT,
    ACTION_REMOTE_CUT,
    ACTION_REMOTE_COPY,
    ACTION_REMOTE_PASTE,
    ACTION_REMOTE_EDIT,
    ACTION_NEW_LOCAL_FILE,
    ACTION_NEW_REMOTE_FILE,
    ACTION_SET_DEFAULT_LOCAL_FOLDER,
    ACTION_SET_DEFAULT_REMOTE_FOLDER,
    ACTION_VIEW_LOCAL_IMAGE,
    ACTION_VIEW_REMOTE_IMAGE,
    ACTION_VIEW_LOCAL_PKG,
    ACTION_VIEW_REMOTE_PKG,
    ACTION_EXTRACT_REMOTE_ZIP,
};

enum OverWriteType
{
    OVERWRITE_NONE = 0,
    OVERWRITE_PROMPT,
    OVERWRITE_ALL
};

static pthread_t bk_activity_thid;
static pthread_t ftp_keep_alive_thid;

namespace Actions
{
    // Progress hook of the parallel downloader: called with the aggregate
    // number of bytes landed so far, so a caller that tracks progress itself
    // (the web server's copy jobs) can replace the activity update.
    typedef void (*ParallelProgressFn)(void *arg, uint64_t landed);

    // Creates the client that matches a site's URL scheme, without connecting.
    RemoteClient *CreateRemoteClient(RemoteSettings *settings);

    void RefreshLocalFiles(bool apply_filter);
    void RefreshRemoteFiles(bool apply_filter);
    void HandleChangeLocalDirectory(const DirEntry entry);
    void HandleChangeRemoteDirectory(const DirEntry entry);
    void HandleRefreshLocalFiles();
    void HandleRefreshRemoteFiles();
    void CreateNewLocalFolder(char *new_folder);
    void CreateNewRemoteFolder(char *new_folder);
    void RenameLocalFolder(const char *old_path, const char *new_path);
    void RenameRemoteFolder(const char *old_path, const char *new_path);
    void *DeleteSelectedLocalFilesThread(void *argp);
    void DeleteSelectedLocalFiles();
    void *DeleteSelectedRemotesFilesThread(void *argp);
    void DeleteSelectedRemotesFiles();
    void *UploadFilesThread(void *argp);
    void UploadFiles();
    void *DownloadFilesThread(void *argp);
    void DownloadFiles();
    void Connect();
    void Disconnect();
    void SelectAllLocalFiles();
    void SelectAllRemoteFiles();
    void *InstallRemotePkgsThread(void *argp);
    void InstallRemotePkgs();
    void *InstallLocalPkgsThread(void *argp);
    // Once a selection has been handed to an activity the panes are free
    // again: the work holds its own copy of the list.
    void ClearSelection();
    void InstallLocalPkgs();
    void *InstallLocalUrlPkgThread(void *argp);
    void *InstallRpiUrlPkgThread(void *argp);
    void InstallUrlPkg();
    void *KeepAliveThread(void *argp);
    void *ExtractZipThread(void *argp);
    void ExtractLocalZips();
    void *ExtractRemoteZipThread(void *argp);
    void ExtractRemoteZips();
    void *MakeZipThread(void *argp);
    void MakeLocalZip();
    void *MoveLocalFilesThread(void *argp);
    void MoveLocalFiles();
    void *CopyLocalFilesThread(void *argp);
    void CopyLocalFiles();
    // "name" -> "name (2)", for copies that land in the folder they came from.
    std::string UniqueLocalName(const std::string &dir, const std::string &name);
    void *MoveRemoteFilesThread(void *argp);
    void MoveRemoteFiles();
    void *CopyRemoteFilesThread(void *argp);
    void CopyRemoteFiles();
    // Resumable single-file transfers, shared by the native UI and the web
    // server's copy jobs. Downloads land in "<dest>.part" and resume from its
    // current size; uploads resume onto a remote "<dest>.part" when the client
    // accepts offset writes. The client is passed in so web jobs can use their
    // own pooled connection instead of the browsing client. retries is the
    // source/target server's per-site transfer_retries setting.
    int DownloadFileResumable(RemoteClient *client, const char *src, const char *dest, uint64_t total_size, int retries);
    // Downloads total_size bytes into "<dest>.part" through the site's
    // parallel_download_threads partitioned range streams. The part file and
    // its ".state" sidecar survive failures and cancellations so the next run
    // resumes per partition. settings supplies the worker count and retries;
    // client is only used by the single-stream fallbacks. progress_fn is an
    // optional hook for callers that track progress themselves.
    int DownloadFileParallel(RemoteSettings *settings, RemoteClient *client, const char *src, const char *dest,
                             uint64_t total_size, ParallelProgressFn progress_fn, void *progress_arg);
    int UploadFileResumable(RemoteClient *client, const char *src, const char *dest, uint64_t total_size, int retries);
    int DownloadAndInstallPkg(const std::string &filename, pkg_header *header, RemoteClient *client);
    // Installs one remote .pkg the way the console does: download to a temp
    // file, stream it while installing (disk cache), or hand the URL to the
    // installer, depending on the site's RPI / disk-cache settings.
    // The three ways a remote package can reach the installer. Shared by the
    // site-based install and the install-from-URL one, so both behave alike.
    int InstallPkgByDownload(RemoteClient *client, const std::string &path, pkg_header *header);
    // Takes ownership of stream_client; cache_key is what InstallSplitPkg hashes.
    // known_header is the CNT header the caller already read from that client,
    // so the stream does not have to be searched for it.
    // range_client (optional, takes ownership) serves the installer's
    // out-of-order reads; without it those reads wait for the writer.
    int InstallPkgByStreaming(RemoteClient *stream_client, const std::string &stream_path,
                              const std::string &cache_key, const pkg_header *known_header = nullptr,
                              RemoteClient *range_client = nullptr);
    int InstallPkgByProxy(const std::string &url, pkg_header *header, const std::string &title);

    // Removes a remote folder tree entry by entry, so a deep delete can be
    // cancelled between files instead of inside one opaque Rmdir call.
    bool DeleteRemoteTree(RemoteClient *client, const std::string &path, int depth = 0);

    int InstallRemotePkgFile(RemoteSettings *settings, RemoteClient *client, const std::string &path,
                             pkg_header *header, uint64_t file_size);
    void CreateLocalFile(char *filename);
    void CreateRemoteFile(char *filename);
    void *ExtractArchivePkg(void *argp);
    void *DownloadSplitPkg(void *argp);
    void RestartServer();
    void StopServer();
    void GetBackgroundDownloadProgress();
    int ClearDownloadHistory();
}

#endif
