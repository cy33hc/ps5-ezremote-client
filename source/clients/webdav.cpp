#include <fstream>
#include <regex>
#include <sys/time.h>
#include <curl/curl.h>
#include "common.h"
#include "clients/remote_client.h"
#include "clients/webdav.h"
#include "pugixml/pugiext.hpp"
#include "activity.h"
#include "fs.h"
#include "lang.h"
#include "util.h"
#include "windows.h"

static const char *months[12] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};

std::string WebDAVClient::GetHttpUrl(std::string url)
{
    std::string http_url = std::regex_replace(url, std::regex("webdav://"), "http://");
    http_url = std::regex_replace(http_url, std::regex("webdavs://"), "https://");
    return http_url;
}

int WebDAVClient::Connect(const std::string &host, const std::string &user, const std::string &pass, bool send_ping)
{
    std::string url = GetHttpUrl(host);
    return BaseClient::Connect(url, user, pass, send_ping);
}

bool WebDAVClient::SupportsRange(const std::string &path)
{
    CHTTPClient::HttpResponse res;
    CHTTPClient::HeadersMap headers;
    std::string encoded_url = this->host_url + CHTTPClient::EncodeUrl(GetFullPath(path));

    if (client->Head(encoded_url, headers, res))
    {
        if (HTTP_SUCCESS(res.iCode))
        {
            std::string accept_ranges = res.mapHeadersLowercase["accept-ranges"];
            return accept_ranges.find("bytes") != std::string::npos;
        }
    }

    return false;
}

bool WebDAVClient::SupportsResumeUpload(const std::string &path)
{
    // OPTIONS on a not-yet-created file can return 404. Ask the base
    // collection instead so the check reflects server capabilities.
    CHTTPClient::HeadersMap headers;
    headers["Accept"] = "*/*";
    CHTTPClient::HttpResponse res;
    std::string options_path = this->base_path.empty() ? "/" : this->base_path;
    std::string encoded_url = this->host_url + CHTTPClient::EncodeUrl(options_path);

    if (client->CustomRequest("OPTIONS", encoded_url, headers, res))
    {
        if (!HTTP_SUCCESS(res.iCode))
            return false;

        std::string allow = res.mapHeadersLowercase["allow"];
        if (allow.find("PATCH") != std::string::npos)
            return true;

        std::string accept_patch = res.mapHeadersLowercase["accept-patch"];
        if (accept_patch.find("octet-stream") != std::string::npos ||
            accept_patch.find("patch") != std::string::npos)
            return true;
    }

    return false;
}

bool WebDAVClient::PropFind(const std::string &path, int depth, CHTTPClient::HttpResponse &res)
{
    CHTTPClient::HeadersMap headers;
    headers["Accept"] = "*/*";
    headers["Depth"] = Util::ToString(depth);
    std::string encoded_path = this->host_url + CHTTPClient::EncodeUrl(GetFullPath(path));

    return client->CustomRequest("PROPFIND", encoded_path, headers, res);
}

int WebDAVClient::Size(const std::string &path, int64_t *size)
{
    CHTTPClient::HttpResponse res;

    if (PropFind(path, 1, res))
    {
        pugi::xml_document document;
        document.load_buffer(res.strBody.data(), res.strBody.size());
        auto multistatus = document.select_node("*[local-name()='multistatus']").node();
        auto responses = multistatus.select_nodes("*[local-name()='response']");
        for (auto response : responses)
        {
            pugi::xml_node href = response.node().select_node("*[local-name()='href']").node();
            std::string resource_path = CHTTPClient::DecodeUrl(href.first_child().value(), false);

            auto target_path_without_sep = GetFullPath(path);
            if (!target_path_without_sep.empty() && target_path_without_sep.back() == '/')
                target_path_without_sep.resize(target_path_without_sep.length() - 1);
            auto resource_path_without_sep = resource_path.erase(resource_path.find_last_not_of('/') + 1);
            size_t pos = resource_path_without_sep.find(this->host_url);
            if (pos != std::string::npos)
                resource_path_without_sep.erase(pos, this->host_url.length());

            if (resource_path_without_sep != target_path_without_sep)
                continue;

            auto propstat = response.node().select_node("*[local-name()='propstat']").node();
            auto prop = propstat.select_node("*[local-name()='prop']").node();
            std::string content_length = prop.select_node("*[local-name()='getcontentlength']").node().first_child().value();

            *size = atoll(content_length.c_str());
            return 1;
        }
    }
    else
    {
        sprintf(this->response, "%s", res.errMessage.c_str());
    }

    return 0;
}

std::vector<DirEntry> WebDAVClient::ListDir(const std::string &path)
{
    CHTTPClient::HttpResponse res;
    std::vector<DirEntry> out;
    DirEntry entry;
    Util::SetupPreviousFolder(path, &entry);
    out.push_back(entry);

    if (PropFind(path, 1, res))
    {
        pugi::xml_document document;
        document.load_buffer(res.strBody.data(), res.strBody.size());
        auto multistatus = document.select_node("*[local-name()='multistatus']").node();
        auto responses = multistatus.select_nodes("*[local-name()='response']");
        for (auto response : responses)
        {
            pugi::xml_node href = response.node().select_node("*[local-name()='href']").node();
            std::string resource_path = CHTTPClient::DecodeUrl(href.first_child().value(), false);

            auto target_path_without_sep = GetFullPath(path);
            if (!target_path_without_sep.empty() && target_path_without_sep.back() == '/')
                target_path_without_sep.resize(target_path_without_sep.length() - 1);
            auto resource_path_without_sep = resource_path.erase(resource_path.find_last_not_of('/') + 1);
            size_t pos = resource_path_without_sep.find(this->host_url);
            if (pos != std::string::npos)
                resource_path_without_sep.erase(pos, this->host_url.length());

            if (resource_path_without_sep == target_path_without_sep)
                continue;

            pos = resource_path_without_sep.find_last_of('/');
            auto name = resource_path_without_sep.substr(pos + 1);
            auto propstat = response.node().select_node("*[local-name()='propstat']").node();
            auto prop = propstat.select_node("*[local-name()='prop']").node();
            std::string creation_date = prop.select_node("*[local-name()='creationdate']").node().first_child().value();
            std::string content_length = prop.select_node("*[local-name()='getcontentlength']").node().first_child().value();
            std::string m_date = prop.select_node("*[local-name()='getlastmodified']").node().first_child().value();
            std::string resource_type = prop.select_node("*[local-name()='resourcetype']").node().first_child().name();

            DirEntry entry;
            memset(&entry, 0, sizeof(entry));
            entry.selectable = true;
            sprintf(entry.directory, "%s", path.c_str());
            sprintf(entry.name, "%s", name.c_str());

            if (path.length() == 1 and path[0] == '/')
            {
                sprintf(entry.path, "%s%s", path.c_str(), name.c_str());
            }
            else
            {
                sprintf(entry.path, "%s/%s", path.c_str(), name.c_str());
            }

            entry.isDir = resource_type.find("collection") != std::string::npos;
            entry.file_size = 0;
            if (!entry.isDir)
            {
                entry.file_size = atoll(content_length.c_str());
                DirEntry::SetDisplaySize(&entry);
            }
            else
            {
                sprintf(entry.display_size, "%s", lang_strings[STR_FOLDER]);
            }

            char modified_date[32];
            char *p_char = NULL;
            sprintf(modified_date, "%s", m_date.c_str());
            p_char = strchr(modified_date, ' ');
            if (p_char)
            {
                char month[5] = {0};
                int day = 0, year = 0, hours = 0, minutes = 0, seconds = 0;
                // Parse into ints: the DateTime fields are 8/16-bit, and %d
                // writes 4 bytes, which overwrote the neighbouring members.
                if (sscanf(p_char, "%d %4s %d %d:%d:%d", &day, month, &year, &hours, &minutes, &seconds) == 6)
                {
                    entry.modified.day = (uint8_t) day;
                    entry.modified.year = (uint16_t) year;
                    entry.modified.hours = (uint8_t) hours;
                    entry.modified.minutes = (uint8_t) minutes;
                    entry.modified.seconds = (uint8_t) seconds;
                }
                for (int k = 0; k < 12; k++)
                {
                    if (strcmp(month, months[k]) == 0)
                    {
                        entry.modified.month = k + 1;
                        break;
                    }
                }
            }
            out.push_back(entry);
        }
    }
    else
    {
        sprintf(this->response, "%s", res.errMessage.c_str());
        return out;
    }

    return out;
}

size_t WebDAVClient::PatchReadCallback(void *buffer, size_t size, size_t nmemb, void *userdata)
{
    PatchReadState *state = (PatchReadState *)userdata;

    // A cancellation aborts the PATCH; the remote .part file keeps what
    // arrived so the next attempt can resume it.
    if (Activities::Stopped())
        return CURL_READFUNC_ABORT;

    size_t to_read = size * nmemb;
    int bytes_read = FS::Read(state->fd, buffer, (uint32_t)to_read);
    if (bytes_read <= 0)
        return 0;

    state->owner->AddTransferredBytes((uint64_t)bytes_read);
    Activities::ProgressCurrent(state->owner->TransferredBytes(), state->owner->TotalBytes());
    return (size_t)bytes_read;
}

int WebDAVClient::PatchUpload(const std::string &inputfile, const std::string &path, uint64_t offset)
{
    int64_t total_size = FS::GetSize(inputfile);
    if (total_size < 0 || offset > (uint64_t)total_size)
    {
        snprintf(this->response, sizeof(this->response), "%s", lang_strings[STR_FAIL_UPLOAD_MSG]);
        return 0;
    }

    int in = FS::OpenRead(inputfile);
    if (in < 0)
    {
        snprintf(this->response, sizeof(this->response), "%s", lang_strings[STR_FAIL_UPLOAD_MSG]);
        return 0;
    }

    SetTotalBytes((uint64_t)total_size);
    ResetTransferredBytes();
    // Progress starts at the resume point so the bar shows overall progress.
    SetTransferredBytes(offset);
    if (offset > 0)
        FS::Seek(in, offset);

    CURL *curl = const_cast<CURL *>(client->GetCurlPointer());
    if (curl == nullptr)
    {
        FS::Close(in);
        snprintf(this->response, sizeof(this->response), "%s", lang_strings[STR_FAIL_UPLOAD_MSG]);
        return 0;
    }

    char content_range[160];
    snprintf(content_range, sizeof(content_range), "bytes %llu-%llu/%llu",
             (unsigned long long)offset,
             (unsigned long long)(total_size - 1),
             (unsigned long long)total_size);

    struct curl_slist *headers = nullptr;
    headers = curl_slist_append(headers, content_range);
    headers = curl_slist_append(headers, "Content-Type: application/octet-stream");

    PatchReadState state;
    state.fd = in;
    state.owner = this;

    // CHTTPClient has no PATCH method, so drive the shared curl handle
    // directly. Clear the method flags a previous request may have left, then
    // stream the file tail as the request body.
    curl_easy_setopt(curl, CURLOPT_UPLOAD, 0L);
    curl_easy_setopt(curl, CURLOPT_HTTPGET, 0L);
    curl_easy_setopt(curl, CURLOPT_POST, 0L);
    curl_easy_setopt(curl, CURLOPT_NOBODY, 0L);
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PATCH");
    std::string encoded_url = this->host_url + CHTTPClient::EncodeUrl(GetFullPath(path));
    curl_easy_setopt(curl, CURLOPT_URL, encoded_url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_READFUNCTION, PatchReadCallback);
    curl_easy_setopt(curl, CURLOPT_READDATA, &state);
    curl_easy_setopt(curl, CURLOPT_INFILESIZE_LARGE, (curl_off_t)((uint64_t)total_size - offset));
    // The PATCH reply carries no body; drop any write target a previous
    // request left on the handle so it cannot write through a stale callback.
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, nullptr);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, nullptr);
    // Progress is reported by PatchReadCallback instead of the curl progress
    // function, which would count only the tail of the file.
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 1L);

    CURLcode res = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);

    curl_slist_free_all(headers);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, nullptr);
    FS::Close(in);

    if (res == CURLE_OK && HTTP_SUCCESS(status))
    {
        SetTransferredBytes((uint64_t)total_size);
        Activities::ProgressCurrent(TransferredBytes(), TotalBytes());
        return 1;
    }
    if (status == 400 || status == 405 || status == 409 ||
        status == 415 || status == 501)
    {
        // Server does not implement partial PATCH uploads.
        snprintf(this->response, sizeof(this->response), "%d - %s", (int)status, lang_strings[STR_UNSUPPORTED_OPERATION_MSG]);
        return -1;
    }
    if (res != CURLE_OK)
        snprintf(this->response, sizeof(this->response), "%s", curl_easy_strerror(res));
    else
        snprintf(this->response, sizeof(this->response), "%d - %s", (int)status, lang_strings[STR_FAIL_UPLOAD_MSG]);
    return 0;
}

int WebDAVClient::Put(const std::string &inputfile, const std::string &path, uint64_t offset)
{
    // A non-zero offset means the caller is resuming a remote .part file.
    if (offset > 0)
        return PatchUpload(inputfile, path, offset);

    size_t bytes_remaining = FS::GetSize(inputfile);
    SetTotalBytes((uint64_t) bytes_remaining);
    ResetTransferredBytes();
    prev_tick = Util::GetTick();

    client->SetProgressFnCallback(this, UploadProgressCallback);
    std::string encode_url = this->host_url + CHTTPClient::EncodeUrl(GetFullPath(path));
    long status;

    if (client->UploadFile(inputfile, encode_url, status))
    {
        if (HTTP_SUCCESS(status))
        {
            return 1;
        }
    }

    return 0;
}

int WebDAVClient::Mkdir(const std::string &path)
{
    CHTTPClient::HeadersMap headers;
    CHTTPClient::HttpResponse res;

    headers["Accept"] =  "*/*";
    headers["Connection"] = "Keep-Alive";
    std::string encode_url = this->host_url + CHTTPClient::EncodeUrl(GetFullPath(path));

    if (client->CustomRequest("MKCOL", encode_url, headers, res))
    {
        if (HTTP_SUCCESS(res.iCode))
            return 1;
    }

    return 0;
}

int WebDAVClient::Rmdir(const std::string &path, bool recursive)
{
    return Delete(path);
}

int WebDAVClient::Rename(const std::string &src, const std::string &dst)
{
    return Move(src, dst);
}

int WebDAVClient::Delete(const std::string &path)
{
    CHTTPClient::HeadersMap headers;
    CHTTPClient::HttpResponse res;

    headers["Accept"] =  "*/*";
    headers["Connection"] = "Keep-Alive";
    std::string encode_url = this->host_url + CHTTPClient::EncodeUrl(GetFullPath(path));

    if (client->CustomRequest("DELETE", encode_url, headers, res))
    {
        if (HTTP_SUCCESS(res.iCode))
            return 1;
    }
    
    return 0;

}

int WebDAVClient::Copy(const std::string &from, const std::string &to)
{
    CHTTPClient::HeadersMap headers;
    CHTTPClient::HttpResponse res;

    headers["Accept"] =  "*/*";
    headers["Destination"] = GetFullPath(to);
    std::string encode_url = this->host_url + CHTTPClient::EncodeUrl(GetFullPath(from));

    if (client->CustomRequest("COPY", encode_url, headers, res))
    {
        if (HTTP_SUCCESS(res.iCode))
            return 1;
    }

    return 0;
}

int WebDAVClient::Move(const std::string &from, const std::string &to)
{
    CHTTPClient::HeadersMap headers;
    CHTTPClient::HttpResponse res;

    headers["Accept"] =  "*/*";
    headers["Destination"] = GetFullPath(to);
    std::string encode_url = this->host_url + CHTTPClient::EncodeUrl(GetFullPath(from));

    if (client->CustomRequest("MOVE", encode_url, headers, res))
    {
        if (HTTP_SUCCESS(res.iCode))
            return 1;
    }

    return 0;
}

ClientType WebDAVClient::clientType()
{
    return CLIENT_TYPE_WEBDAV;
}

uint32_t WebDAVClient::SupportedActions()
{
    return REMOTE_ACTION_ALL ^ REMOTE_ACTION_RAW_READ;
}
