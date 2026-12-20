#ifndef BASESERVER_H
#define BASESERVER_H

#include <string>
#include <vector>
#include <map>
#include "httpclient/HTTPClient.h"
#include "clients/remote_client.h"
#include "common.h"

class BaseClient : public RemoteClient
{
public:
    BaseClient();
    ~BaseClient();
    int Connect(const std::string &url, const std::string &username, const std::string &password, bool send_ping=false);
    int Mkdir(const std::string &path);
    int Rmdir(const std::string &path, bool recursive);
    int Size(const std::string &path, uint64_t *size);
    int Get(const std::string &outputfile, const std::string &path, uint64_t offset=0);
    int Get(FileStream *split_file, const std::string &path, uint64_t offset=0);
    int GetRange(const std::string &path, void *buffer, uint64_t size, uint64_t offset);
    int GetRange(const std::string &path, DataSink &sink, uint64_t size, uint64_t offset);
    int GetRange(void *fp, void *buffer, uint64_t size, uint64_t offset);
    int GetRange(void *fp, DataSink &sink, uint64_t size, uint64_t offset);
    // Streams [offset, offset+size) through cb as it arrives, instead of
    // buffering the range; the parallel downloader runs one of these per
    // partition. Returns 1 when the whole range was delivered.
    int GetRangeStream(const std::string &path, void *ctx, uint64_t offset, uint64_t size, RangeStreamCallback cb);
    int Put(const std::string &inputfile, const std::string &path, uint64_t offset=0);
    int Rename(const std::string &src, const std::string &dst);
    int Delete(const std::string &path);
    int Copy(const std::string &from, const std::string &to);
    int Move(const std::string &from, const std::string &to);
    int Head(const std::string &path, void *buffer, uint64_t len);
    bool FileExists(const std::string &path);
    std::vector<DirEntry> ListDir(const std::string &path);
    std::string GetPath(std::string path1, std::string path2);
    std::string GetFullPath(std::string path1);
    void *Open(const std::string &path, int flags);
    void Close(void *fp);
    bool IsConnected();
    bool Ping();
    const char *LastResponse();
    int Quit();
    // Aborts the transfer running on this connection; the progress callback
    // returns non-zero, which makes libcurl unwind.
    void Cancel();
    bool IsCancelled() const { return cancelled_.load(std::memory_order_relaxed); }
    ClientType clientType();
    uint32_t SupportedActions();
    void SetClientPathEncoding(bool enabled);
    bool SupportsRange(const std::string &path);
    static std::string Escape(const std::string &url);
    static std::string UnEscape(const std::string &url);
    static int DownloadProgressCallback(void* ptr, double dTotalToDownload, double dNowDownloaded, double dTotalToUpload, double dNowUploaded);
    static int UploadProgressCallback(void* ptr, double dTotalToDownload, double dNowDownloaded, double dTotalToUpload, double dNowUploaded);
    static size_t WriteToSplitFileCallback(void *buff, size_t size, size_t nmemb, void *data);
    static int NothingCallback(void* ptr, double dTotalToDownload, double dNowDownloaded, double dTotalToUpload, double dNowUploaded);
    static int SocketOptCallback(void* ptr, int fd, uint32_t socktype);
    static size_t WriteDataSinkCallback(void *pCurlData, size_t usBlockCount, size_t usBlockSize, void *pUserData);
    static size_t WriteBufferCallback(void *pCurlData, size_t usBlockCount, size_t usBlockSize, void *pUserData);

protected:
    std::string BuildUrl(const std::string &path);

    CHTTPClient *client = nullptr;
    std::atomic<bool> cancelled_{false};
    std::string base_path;
    std::string host_url;
    char response[512];
    bool connected = false;
    bool encode_path = true;
    // Set by Size() from the server's Accept-Ranges / Content-Range reply.
    bool range_supported = false;

private:
    // Sends a one-byte Range request and checks the Content-Range reply, so a
    // server that ignores Range cannot corrupt a resumed .part file.
    bool RangeProbe(const std::string &path, uint64_t offset);
    // Write callback of GetRangeStream: verifies the range once (the response
    // headers arrive before the first body byte), then clips the stream to the
    // requested range and forwards it. A short return aborts the transfer.
    static size_t RangeStreamWriteCallback(void *pCurlData, size_t usBlockCount, size_t usBlockSize, void *pUserData);
};

#endif
