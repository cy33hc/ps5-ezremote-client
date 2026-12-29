#include <fstream>
#include <curl/curl.h>
#include <sys/time.h>
#include "clients/remote_client.h"
#include "clients/baseclient.h"
#include "config.h"
#include "fs.h"
#include "lang.h"
#include "split_file.h"
#include "util.h"
#include "windows.h"
#include "activity.h"
#include "common.h"

using httplib::DataSink;

struct BufferPtr {
    char *buffer;
};

// State of one GetRangeStream run, carried through the curl write callback.
struct RangeStreamState
{
    BaseClient *owner;
    RangeStreamCallback cb;
    void *ctx;
    uint64_t offset;
    uint64_t size;
    uint64_t received;
    bool headers_checked; // the range is verified on the first body byte only
    bool can_serve;
    CHTTPClient::HttpResponse *response; // headers land here before the body
};

BaseClient::BaseClient(){};

BaseClient::~BaseClient()
{
    if (client != nullptr)
        delete client;
};

int BaseClient::SocketOptCallback(void* ptr, int fd, uint32_t socktype)
{
    int size = 1048576;
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
    return 0;
}

int BaseClient::NothingCallback(void* ptr, double dTotalToDownload, double dNowDownloaded, double dTotalToUpload, double dNowUploaded)
{
    // Used where progress is not wanted, but a cancel should still stop the
    // transfer (split-file downloads). The owner is passed in so a cancel from
    // another thread (install teardown) can abort too.
    if (ptr != nullptr)
    {
        CHTTPClient::ProgressFnStruct *progress_data = (CHTTPClient::ProgressFnStruct*) ptr;
        BaseClient *owner = static_cast<BaseClient *>(progress_data->pOwner);
        if (owner != nullptr && owner->IsCancelled())
            return 1;
    }

    return Activities::Stopped() ? 1 : 0;
}

int BaseClient::DownloadProgressCallback(void* ptr, double dTotalToDownload, double dNowDownloaded, double dTotalToUpload, double dNowUploaded)
{
    CHTTPClient::ProgressFnStruct *progress_data = (CHTTPClient::ProgressFnStruct*) ptr;
    BaseClient *owner = static_cast<BaseClient *>(progress_data->pOwner);
    owner->SetTransferredBytes((uint64_t) dNowDownloaded);
    // A non-zero return aborts the transfer, which is how a cancel reaches the
    // HTTP layer.
    return (owner->IsCancelled() || Activities::Stopped()) ? 1 : 0;
}

int BaseClient::UploadProgressCallback(void* ptr, double dTotalToDownload, double dNowDownloaded, double dTotalToUpload, double dNowUploaded)
{
    CHTTPClient::ProgressFnStruct *progress_data = (CHTTPClient::ProgressFnStruct*) ptr;
    BaseClient *owner = static_cast<BaseClient *>(progress_data->pOwner);
    owner->SetTransferredBytes((uint64_t) dNowUploaded);
    return (owner->IsCancelled() || Activities::Stopped()) ? 1 : 0;
}

size_t BaseClient::WriteToSplitFileCallback(void *buff, size_t size, size_t nmemb, void *data)
{
    if ((size == 0) || (nmemb == 0) || ((size * nmemb) < 1) || (data == nullptr))
        return 0;

    FileStream *split_file = reinterpret_cast<FileStream *>(data);
    if (!split_file->IsClosed())
    {
        if (split_file->Write(reinterpret_cast<char *>(buff), size * nmemb) < 0)
            return 0;
    }
    else
    {
        return 0;
    }

    return size * nmemb;
}

size_t BaseClient::WriteDataSinkCallback(void *pCurlData, size_t usBlockCount, size_t usBlockSize, void *pUserData)
{
    const char* buff = reinterpret_cast<char *>(pCurlData);
    DataSink *out = reinterpret_cast<DataSink*>(pUserData);

    // Cancelling aborts the transfer here: a short write stops curl, which is
    // how "copy to local" is interrupted mid-file.
    if (Activities::Stopped())
        return 0;

    if (out->write(buff, usBlockCount*usBlockSize))
        return (usBlockCount * usBlockSize);
    return 0;
}

size_t BaseClient::WriteBufferCallback(void *pCurlData, size_t usBlockCount, size_t usBlockSize, void *pUserData)
{
    const char* input = reinterpret_cast<char *>(pCurlData);
    BufferPtr *out = reinterpret_cast<BufferPtr*>(pUserData);

    memcpy(out->buffer, input, usBlockCount*usBlockSize);
    out->buffer += (usBlockCount*usBlockSize);

    return usBlockCount*usBlockSize;
}

int BaseClient::Connect(const std::string &url, const std::string &username, const std::string &password, bool send_ping)
{
    this->host_url = url;
    size_t scheme_pos = url.find("://");
    size_t root_pos = url.find("/", scheme_pos + 3);
    if (root_pos != std::string::npos)
    {
        this->host_url = url.substr(0, root_pos);
        this->base_path = url.substr(root_pos);
    }

    // Default the referer to the connected server's origin unless the caller
    // has already set one explicitly.
    if (this->referer.empty())
        this->referer = this->host_url;

    client = new CHTTPClient([](const std::string& log){});
    if (!username.empty())
    {
        client->SetBasicAuth(username, password);
    }
    client->InitSession(true, CHTTPClient::SettingsFlag::NO_FLAGS);
    client->SetCertificateFile(CACERT_FILE);
    client->SetSocketOptFnCallback(SocketOptCallback);
    client->SetBufferSize(1048576L);
    client->SetReferer(this->referer);

    if (!send_ping)
        this->connected = true;
    else if (Ping())
        this->connected = true;

    return 1;
}

int BaseClient::Mkdir(const std::string &path)
{
    sprintf(this->response, "%s", lang_strings[STR_UNSUPPORTED_OPERATION_MSG]);
    return 0;
}

int BaseClient::Rmdir(const std::string &path, bool recursive)
{
    sprintf(this->response, "%s", lang_strings[STR_UNSUPPORTED_OPERATION_MSG]);
    return 0;
}

int BaseClient::Size(const std::string &path, uint64_t *size)
{
    CHTTPClient::HeadersMap headers;
    CHTTPClient::HttpResponse res;

    std::string encoded_url = BuildUrl(path);
    client->SetProgressFnCallback(nullptr, NothingCallback);
    range_supported = false;
    if (client->Head(encoded_url, headers, res))
    {
        if (HTTP_SUCCESS(res.iCode))
        {
            std::string content_length = res.mapHeadersLowercase["content-length"];
            if (content_length.length() > 0)
                *size = atoll(content_length.c_str());

            std::string accept_ranges = res.mapHeadersLowercase["accept-ranges"];
            if (accept_ranges.find("bytes") != std::string::npos)
                range_supported = true;

            return 1;
        }
        else // Server doesn't support HEAD request. Try get range with 0 bytes and grab size from the response header 
             // example: Content-Range: bytes 0-10/4372785
        {
            CHTTPClient::HttpResponse range_res;
            CHTTPClient::HeadersMap range_headers;
            range_headers["Range"] = "bytes=0-1";

            if (client->Get(encoded_url, range_headers, range_res))
            {
                if (HTTP_SUCCESS(range_res.iCode))
                {
                    std::string content_range = range_res.mapHeaders["Content-Range"];
                    std::vector<std::string> range_parts = Util::Split(content_range, "/");
                    if (range_parts.size() == 2)
                    {
                        *size = atoll(range_parts[1].c_str());
                        // A Content-Range reply means the server honours
                        // Range requests, so downloads can resume.
                        range_supported = true;
                        return 1;
                    }
                }
            }
        }
    }
    else
    {
        sprintf(this->response, "%s", res.errMessage.c_str());
    }
    return 0;
}

bool BaseClient::SupportsRange(const std::string &path)
{
    // Filled in by Size(), which the resumable download path calls first.
    return range_supported;
}

// Aborts the transfer as soon as the first body byte arrives; the response
// headers are already captured by then, which is all the probe needs.
static size_t RangeProbeCallback(void *pCurlData, size_t usBlockCount, size_t usBlockSize, void *pUserData)
{
    (void) pCurlData;
    (void) usBlockCount;
    (void) usBlockSize;
    (void) pUserData;
    return 0;
}

bool BaseClient::RangeProbe(const std::string &path, uint64_t offset)
{
    CHTTPClient::HeadersMap headers;
    CHTTPClient::HttpResponse res;

    headers["Range"] = "bytes=" + std::to_string(offset) + "-" + std::to_string(offset);

    std::string encoded_url = BuildUrl(path);
    client->SetProgressFnCallback(nullptr, NothingCallback);
    // The callback aborts the body, so the call reports failure even when the
    // server answered correctly; the Content-Range header decides.
    client->Get(encoded_url, headers, res, (void *) &RangeProbeCallback, nullptr);

    std::string content_range = res.mapHeadersLowercase["content-range"];
    std::vector<std::string> range_parts = Util::Split(content_range, "/");
    if (range_parts.size() != 2)
        return false;

    // "bytes <start>-<end>/<total>" must start exactly at the resume offset.
    std::vector<std::string> spec = Util::Split(range_parts[0], " ");
    if (spec.size() != 2)
        return false;

    unsigned long long start = atoll(spec[1].c_str());
    return start == offset;
}

// Write callback of GetRangeStream. The response headers are captured by curl
// before the first body byte arrives, so the range can be verified here: a
// 206 answer must start exactly at the requested offset, and a non-zero
// offset cannot be served from an answer that ignores the Range header.
// Each block is clipped to the requested range and forwarded to the caller's
// callback; returning fewer bytes than offered aborts the transfer, which is
// also how backpressure and cancellation reach curl.
size_t BaseClient::RangeStreamWriteCallback(void *pCurlData, size_t usBlockCount, size_t usBlockSize, void *pUserData)
{
    RangeStreamState *state = (RangeStreamState *)pUserData;
    const char *src = (const char *)pCurlData;
    uint64_t block = (uint64_t)usBlockCount * usBlockSize;

    if (!state->headers_checked)
    {
        state->headers_checked = true;

        std::string content_range = state->response->mapHeadersLowercase["content-range"];
        unsigned long long start = 0, end = 0;
        bool has_range = (sscanf(content_range.c_str(), "bytes %llu-%llu", &start, &end) == 2);
        if (has_range && start != state->offset)
            state->can_serve = false;
        else if (!has_range && state->offset != 0)
            state->can_serve = false;
    }

    if (!state->can_serve || Activities::Stopped() || state->owner->IsCancelled())
        return 0;

    // Clip to the requested range: a server that overruns it must not push
    // bytes past the end into the callback.
    uint64_t take = MIN(block, state->size - state->received);
    if (take == 0)
        return 0;

    if (state->cb(state->ctx, src, take) != (int)take)
        return 0; // the consumer aborted the transfer

    state->received += take;
    state->owner->AddTransferredBytes(take);
    return (size_t)take;
}

int BaseClient::GetRangeStream(const std::string &path, void *ctx, uint64_t offset, uint64_t size, RangeStreamCallback cb)
{
    if (size == 0)
        return 1;

    RangeStreamState state;
    state.owner = this;
    state.cb = cb;
    state.ctx = ctx;
    state.offset = offset;
    state.size = size;
    state.received = 0;
    state.headers_checked = false;
    state.can_serve = true;

    char range_header[64];
    snprintf(range_header, sizeof(range_header), "bytes=%llu-%llu",
             (unsigned long long)offset, (unsigned long long)(offset + size - 1));
    CHTTPClient::HeadersMap headers;
    headers["Range"] = range_header;

    CHTTPClient::HttpResponse res;
    state.response = &res;

    /* One streaming request for the whole range: each received block is
     * forwarded to the callback as it arrives, so a large range is never
     * buffered in memory. Blocking inside the callback throttles the
     * connection instead (backpressure). */
    std::string encoded_url = BuildUrl(path);
    client->Get(encoded_url, headers, res, (void *)RangeStreamWriteCallback, &state);

    if (state.received == size)
        return 1;

    if (res.iCode > 0)
        sprintf(this->response, "%d - %s", res.iCode, lang_strings[STR_FAIL_DOWNLOAD_MSG]);
    else if (res.errMessage.length() > 0)
        sprintf(this->response, "%s", res.errMessage.c_str());
    else
        sprintf(this->response, "%s", lang_strings[STR_FAIL_DOWNLOAD_MSG]);
    return 0;
}

int BaseClient::Get(const std::string &outputfile, const std::string &path, uint64_t offset)
{
    long status;
    cancelled_.store(false, std::memory_order_relaxed);
    ResetTransferredBytes();
    prev_tick = Util::GetTick();
    CHTTPClient::HeadersMap headers;

    uint64_t transfer_total = 0;
    if (!Size(path, &transfer_total))
    {
        sprintf(this->response, "%s", lang_strings[STR_FAIL_DOWNLOAD_MSG]);
        return 0;
    }
    SetTotalBytes(transfer_total);

    // Resuming appends to the existing .part file and asks for the tail with
    // a Range request.
    if (offset > 0)
    {
        if (RangeProbe(path, offset))
        {
            SetTransferredBytes(offset);
        }
        else
        {
            // The server ignored the range or the file changed; start over
            // rather than append a duplicated prefix to the .part file.
            FS::Rm(outputfile);
            offset = 0;
        }
    }

    client->SetProgressFnCallback(this, DownloadProgressCallback);
    std::string encoded_url = BuildUrl(path);
    if (client->DownloadFile(outputfile, encoded_url, status, offset))
    {
        return 1;
    }
    else
    {
        sprintf(this->response, "%ld - %s", status, lang_strings[STR_FAIL_DOWNLOAD_MSG]);
    }
    return 0;
}

int BaseClient::Get(FileStream *split_file, const std::string &path, uint64_t offset)
{
    long status;
    CHTTPClient::HeadersMap headers;

    cancelled_.store(false, std::memory_order_relaxed);
    prev_tick = Util::GetTick();
    std::string encoded_url = BuildUrl(path);
    // Pass the owner so NothingCallback can see a Cancel() from another thread.
    client->SetProgressFnCallback(this, NothingCallback);
    if (client->DownloadFile((void*)split_file, encoded_url, (void*)WriteToSplitFileCallback, status))
    {
        return 1;
    }
    else
    {
        sprintf(this->response, "%ld - %s", status, lang_strings[STR_FAIL_DOWNLOAD_MSG]);
    }
    return 0;
}

int BaseClient::GetRange(const std::string &path, DataSink &sink, uint64_t size, uint64_t offset)
{
    CHTTPClient::HttpResponse res;
    CHTTPClient::HeadersMap headers;

    char range_header[128];
    sprintf(range_header, "bytes=%lu-%lu", offset, offset + size - 1);
    headers["Range"] = range_header;

    std::string encoded_url = BuildUrl(path);
    if (client->Get(encoded_url, headers, res, (void*) &WriteDataSinkCallback, (void*)&sink))
    {
        if (HTTP_SUCCESS(res.iCode))
            return 1;
        else
            return 0;
    }
    else
    {
        sprintf(this->response, "%s", res.errMessage.c_str());
    }
    return 0;
}

int BaseClient::GetRange(const std::string &path, void *buffer, uint64_t size, uint64_t offset)
{
    CHTTPClient::HttpResponse res;
    CHTTPClient::HeadersMap headers;

    char range_header[128];
    sprintf(range_header, "bytes=%lu-%lu", offset, offset + size - 1);
    headers["Range"] = range_header;

    BufferPtr buff = {(char*)buffer};

    std::string encoded_url = BuildUrl(path);
    cancelled_.store(false, std::memory_order_relaxed);
    client->SetProgressFnCallback(this, NothingCallback);
    if (client->Get(encoded_url, headers, res, (void*) &WriteBufferCallback, (void*) &buff))
    {
        return 1;
    }
    else
    {
        sprintf(this->response, "%s", res.errMessage.c_str());
    }
    return 0;
}

int BaseClient::Put(const std::string &inputfile, const std::string &path, uint64_t offset)
{
    sprintf(this->response, "%s", lang_strings[STR_UNSUPPORTED_OPERATION_MSG]);
    return 0;
}

int BaseClient::Rename(const std::string &src, const std::string &dst)
{
    sprintf(this->response, "%s", lang_strings[STR_UNSUPPORTED_OPERATION_MSG]);
    return 0;
}

int BaseClient::Delete(const std::string &path)
{
    sprintf(this->response, "%s", lang_strings[STR_UNSUPPORTED_OPERATION_MSG]);
    return 0;
}

int BaseClient::Copy(const std::string &from, const std::string &to)
{
    sprintf(this->response, "%s", lang_strings[STR_UNSUPPORTED_OPERATION_MSG]);
    return 0;
}

int BaseClient::Move(const std::string &from, const std::string &to)
{
    sprintf(this->response, "%s", lang_strings[STR_UNSUPPORTED_OPERATION_MSG]);
    return 0;
}

int BaseClient::Head(const std::string &path, void *buffer, uint64_t size)
{
    CHTTPClient::HttpResponse res;
    CHTTPClient::HeadersMap headers;

    char range_header[128];
    sprintf(range_header, "bytes=%lu-%lu", 0L, size - 1);
    headers["Range"] = range_header;

    std::string encoded_url = BuildUrl(path);
    cancelled_.store(false, std::memory_order_relaxed);
    client->SetProgressFnCallback(this, NothingCallback);
    if (client->Get(encoded_url, headers, res))
    {
        uint64_t len = MIN(size, res.strBody.size());
        memcpy(buffer, res.strBody.data(), len);
        return 1;
    }
    else
    {
        sprintf(this->response, "%s", res.errMessage.c_str());
    }
    return 0;
}

bool BaseClient::FileExists(const std::string &path)
{
    uint64_t file_size;
    return Size(path, &file_size);
}

std::vector<DirEntry> BaseClient::ListDir(const std::string &path)
{
    std::vector<DirEntry> out;
    DirEntry entry;
    Util::SetupPreviousFolder(path, &entry);
    out.push_back(entry);

    return out;
}

std::string BaseClient::GetPath(std::string ppath1, std::string ppath2)
{
    std::string path1 = ppath1;
    std::string path2 = ppath2;
    path1 = Util::Trim(Util::Trim(path1, " "), "/");
    path2 = Util::Trim(Util::Trim(path2, " "), "/");
    path1 = this->base_path + ((this->base_path.length() > 0) ? "/" : "") + path1 + "/" + path2;
    if (path1[0] != '/')
        path1 = "/" + path1;
    return path1;
}

std::string BaseClient::GetFullPath(std::string ppath1)
{
    std::string path1 = ppath1;
    path1 = Util::Trim(Util::Trim(path1, " "), "/");
    path1 = this->base_path + "/" + path1;
    Util::ReplaceAll(path1, "//", "/");
    return path1;
}

bool BaseClient::IsConnected()
{
    return this->connected;
}

bool BaseClient::Ping()
{
    CHTTPClient::HttpResponse res;
    CHTTPClient::HeadersMap headers;

    std::string encoded_url = BuildUrl("/");
    if (client->Head(encoded_url, headers, res))
    {
        return true;
    }
    else
    {
        sprintf(this->response, "%s", res.errMessage.c_str());
    }
    return false;
}

const char *BaseClient::LastResponse()
{
    return this->response;
}

int BaseClient::Quit()
{
    if (client != nullptr)
    {
        client->CleanupSession();
        delete client;
        client = nullptr;
    }
    return 1;
}

void BaseClient::Cancel()
{
    // This HTTP client build cannot stop a handle from another thread, so the
    // progress callback checks the flag and aborts the transfer instead.
    cancelled_.store(true, std::memory_order_relaxed);
}

ClientType BaseClient::clientType()
{
    return CLIENT_TYPE_HTTP_SERVER;
}

uint32_t BaseClient::SupportedActions()
{
    return REMOTE_ACTION_DOWNLOAD | REMOTE_ACTION_INSTALL | REMOTE_ACTION_EXTRACT;
}

std::string BaseClient::Escape(const std::string &url)
{
    CURL *curl = curl_easy_init();
    if (curl)
    {
        char *output = curl_easy_escape(curl, url.c_str(), url.length());
        if (output)
        {
            std::string encoded_url = std::string(output);
            curl_free(output);
            curl_easy_cleanup(curl);
            return encoded_url;
        }
        curl_easy_cleanup(curl);
    }
    return "";
}

std::string BaseClient::UnEscape(const std::string &url)
{
    CURL *curl = curl_easy_init();
    if (curl)
    {
        int decode_len;
        char *output = curl_easy_unescape(curl, url.c_str(), url.length(), &decode_len);
        if (output)
        {
            std::string decoded_url = std::string(output, decode_len);
            curl_free(output);
            curl_easy_cleanup(curl);
            return decoded_url;
        }
        curl_easy_cleanup(curl);
    }
    return "";
}

void *BaseClient::Open(const std::string &path, int flags)
{
    sprintf(this->response, "%s", lang_strings[STR_UNSUPPORTED_OPERATION_MSG]);
    return nullptr;
}

void BaseClient::Close(void *fp)
{
    sprintf(this->response, "%s", lang_strings[STR_UNSUPPORTED_OPERATION_MSG]);
}

int BaseClient::GetRange(void *fp, DataSink &sink, uint64_t size, uint64_t offset)
{
    sprintf(this->response, "%s", lang_strings[STR_UNSUPPORTED_OPERATION_MSG]);
    return -1;
}

int BaseClient::GetRange(void *fp, void *buffer, uint64_t size, uint64_t offset)
{
    sprintf(this->response, "%s", lang_strings[STR_UNSUPPORTED_OPERATION_MSG]);
    return -1;
}

std::string BaseClient::BuildUrl(const std::string &path)
{
    std::string full_path = GetFullPath(path);
    if (!this->encode_path)
        return this->host_url + full_path;
    return this->host_url + CHTTPClient::EncodeUrl(full_path);
}

void BaseClient::SetClientPathEncoding(bool enabled)
{
    this->encode_path = enabled;
}
