// #include <orbis/UserService.h>
// #include <orbis/Net.h>
#include <string>
#include <cstring>
#include <map>
#include <vector>
#include <mutex>
#include <regex>
#include <stdlib.h>
#include <ps5/kernel.h>

#include "httpclient/HTTPClient.h"
#include "server/http_server.h"
#include "config.h"
#include "fs.h"
#include "lang.h"
#include "crypt.h"
#include "base64.h"

extern "C"
{
#include "inifile.h"
}

bool swap_xo;
RemoteSettings *remote_settings;
char local_directory[255];
char remote_directory[255];
char app_ver[6];
char last_site[32];
char web_last_site[32];
char web_password[256];
int web_session_timeout = 60;

// Serialises the ini writers: the HTTP worker threads and the native render
// thread both call CONFIG::Save*() and the ini layer is not re-entrant.
static std::mutex config_write_mutex;
char display_site[32];
std::vector<std::string> langs;
char language[128];
std::vector<std::string> sites;
std::vector<std::string> http_servers;
std::set<std::string> text_file_extensions;
std::set<std::string> image_file_extensions;
std::map<std::string, RemoteSettings> site_settings;
PackageUrlInfo install_pkg_url;
char favorite_urls[MAX_FAVORITE_URLS][512];
bool auto_delete_tmp_pkg;
int max_edit_file_size;
int resume_file_size;
int transfer_retries;
int parallel_download_threads;
bool show_hidden_files;
char alldebrid_api_key[64];
char realdebrid_api_key[64];
char temp_folder[256];
std::string ezremote_server_version;
bool enable_background_download;
bool show_activity_dialog = true;
bool headless_enabled = false;
uint64_t minimum_backgrond_file_size;

unsigned char cipher_key[32] = {'s', '5', 'v', '8', 'y', '/', 'B', '?', 'E', '(', 'H', '+', 'M', 'b', 'Q', 'e', 'T', 'h', 'W', 'm', 'Z', 'q', '4', 't', '7', 'w', '9', 'z', '$', 'C', '&', 'F'};
unsigned char cipher_iv[16] = {'Y', 'p', '3', 's', '6', 'v', '9', 'y', '$', 'B', '&', 'E', ')', 'H', '@', 'M'};

RemoteClient *remoteclient;

namespace CONFIG
{
    int Encrypt(const std::string &text, std::string &encrypt_text)
    {
        unsigned char tmp_encrypt_text[text.length() * 2];
        int encrypt_text_len;
        memset(tmp_encrypt_text, 0, sizeof(tmp_encrypt_text));
        int ret = openssl_encrypt((unsigned char *)text.c_str(), text.length(), cipher_key, cipher_iv, tmp_encrypt_text, &encrypt_text_len);
        if (ret == 0)
            return 0;
        return Base64::Encode(std::string((const char *)tmp_encrypt_text, encrypt_text_len), encrypt_text);
    }

    int Decrypt(const std::string &text, std::string &decrypt_text)
    {
        std::string tmp_decode_text;
        int ret = Base64::Decode(text, tmp_decode_text);
        if (ret == 0)
            return 0;

        unsigned char tmp_decrypt_text[tmp_decode_text.length() * 2];
        int decrypt_text_len;
        memset(tmp_decrypt_text, 0, sizeof(tmp_decrypt_text));
        ret = openssl_decrypt((unsigned char *)tmp_decode_text.c_str(), tmp_decode_text.length(), cipher_key, cipher_iv, tmp_decrypt_text, &decrypt_text_len);
        if (ret == 0)
            return 0;

        decrypt_text.clear();
        decrypt_text.append(std::string((const char *)tmp_decrypt_text, decrypt_text_len));

        return 1;
    }

    void SetClientType(RemoteSettings *setting)
    {
        if (strncmp(setting->server, "smb://", 6) == 0)
        {
            setting->type = CLIENT_TYPE_SMB;
        }
        else if (strncmp(setting->server, "ftp://", 6) == 0)
        {
            setting->type = CLIENT_TYPE_FTP;
        }
        else if (strncmp(setting->server, "sftp://", 7) == 0)
        {
            setting->type = CLIENT_TYPE_SFTP;
        }
        else if (strncmp(setting->server, "webdav://", 9) == 0 || strncmp(setting->server, "webdavs://", 10) == 0)
        {
            setting->type = CLIENT_TYPE_WEBDAV;
        }
        else if (strncmp(setting->server, "http://", 7) == 0 || strncmp(setting->server, "https://", 8) == 0)
        {
            setting->type = CLIENT_TYPE_HTTP_SERVER;
        }
        else if (strncmp(setting->server, "nfs://", 6) == 0)
        {
            setting->type = CLIENT_TYPE_NFS;
        }
        else
        {
            setting->type = CLINET_TYPE_UNKNOWN;
        }
    }

    void LoadConfig()
    {
        // LoadCipherKeys();

        if (!FS::FolderExists(DATA_PATH))
        {
            FS::MkDirs(DATA_PATH);
        }

        memset(&install_pkg_url, 0, sizeof(install_pkg_url));
        install_pkg_url.enable_rpi = true;

        sites = {"Site 1", "Site 2", "Site 3", "Site 4", "Site 5", "Site 6", "Site 7", "Site 8", "Site 9", "Site 10",
                 "Site 11", "Site 12", "Site 13", "Site 14", "Site 15", "Site 16", "Site 17", "Site 18", "Site 19", "Site 20"};

        langs = { "Arabic", "Catalan", "Croatian", "Dutch", "English", "Euskera", "French", "Galego", "German", "Greek", 
                  "Hungarian", "Indonesian", "Italiano", "Japanese", "Korean", "Norwegian", "Polish", "Portuguese_BR", "Russian", 
                  "Romanian", "Ryukyuan", "Spanish", "Turkish", "Simplified Chinese", "Traditional Chinese", "Thai", "Ukrainian", "Vietnamese"};

        http_servers = {HTTP_SERVER_APACHE, HTTP_SERVER_MS_IIS, HTTP_SERVER_NGINX, HTTP_SERVER_NPX_SERVE, HTTP_SERVER_RCLONE, HTTP_SERVER_ARCHIVEORG, HTTP_SERVER_MYRIENT, HTTP_SERVER_GITHUB};
        text_file_extensions = { ".txt", ".ini", ".log", ".json", ".xml", ".html", ".xhtml", ".conf", ".config" };
        image_file_extensions = { ".bmp", ".jpg", ".jpeg", ".png", ".webp" };

        OpenIniFile(CONFIG_INI_FILE);

        int version = ReadInt(CONFIG_GLOBAL, CONFIG_VERSION, 0);
        bool conversion_needed = false;
        if (version < CONFIG_VERSION_NUM)
        {
            conversion_needed = true;
        }
        WriteInt(CONFIG_GLOBAL, CONFIG_VERSION, CONFIG_VERSION_NUM);

        // Load global config
        sprintf(language, "%s", ReadString(CONFIG_GLOBAL, CONFIG_LANGUAGE, "English"));
        WriteString(CONFIG_GLOBAL, CONFIG_LANGUAGE, language);

        sprintf(local_directory, "%s", ReadString(CONFIG_GLOBAL, CONFIG_LOCAL_DIRECTORY, "/"));
        WriteString(CONFIG_GLOBAL, CONFIG_LOCAL_DIRECTORY, local_directory);

        auto_delete_tmp_pkg = ReadBool(CONFIG_GLOBAL, CONFIG_AUTO_DELETE_TMP_PKG, true);
        WriteBool(CONFIG_GLOBAL, CONFIG_AUTO_DELETE_TMP_PKG, auto_delete_tmp_pkg);

        max_edit_file_size = ReadInt(CONFIG_GLOBAL, CONFIG_MAX_EDIT_FILE_SIZE, MAX_EDIT_FILE_SIZE);
        WriteInt(CONFIG_GLOBAL, CONFIG_MAX_EDIT_FILE_SIZE, max_edit_file_size);

        resume_file_size = ReadInt(CONFIG_GLOBAL, CONFIG_RESUME_FILE_SIZE, DEFAULT_RESUME_FILE_SIZE);
        if (resume_file_size < 0)
            resume_file_size = DEFAULT_RESUME_FILE_SIZE;
        WriteInt(CONFIG_GLOBAL, CONFIG_RESUME_FILE_SIZE, resume_file_size);

        transfer_retries = ReadInt(CONFIG_GLOBAL, CONFIG_TRANSFER_RETRIES, DEFAULT_TRANSFER_RETRIES);
        if (transfer_retries < 0)
            transfer_retries = DEFAULT_TRANSFER_RETRIES;
        else if (transfer_retries > 20)
            transfer_retries = 20;
        WriteInt(CONFIG_GLOBAL, CONFIG_TRANSFER_RETRIES, transfer_retries);

        parallel_download_threads = ReadInt(CONFIG_GLOBAL, CONFIG_PARALLEL_DOWNLOAD_THREADS, DEFAULT_PARALLEL_DOWNLOAD_THREADS);
        if (parallel_download_threads < 1)
            parallel_download_threads = DEFAULT_PARALLEL_DOWNLOAD_THREADS;
        else if (parallel_download_threads > MAX_PARALLEL_DOWNLOAD_THREADS)
            parallel_download_threads = MAX_PARALLEL_DOWNLOAD_THREADS;
        WriteInt(CONFIG_GLOBAL, CONFIG_PARALLEL_DOWNLOAD_THREADS, parallel_download_threads);

        show_hidden_files = ReadBool(CONFIG_GLOBAL, CONFIG_SHOW_HIDDEN_FILES, false);
        WriteBool(CONFIG_GLOBAL, CONFIG_SHOW_HIDDEN_FILES, show_hidden_files);

        sprintf(temp_folder, "%s", ReadString(CONFIG_GLOBAL, CONFIG_TMP_FOLDER_PATH, TMP_FOLDER_PATH));
        WriteString(CONFIG_GLOBAL, CONFIG_TMP_FOLDER_PATH, temp_folder);

        enable_background_download = ReadBool(CONFIG_GLOBAL, CONFIG_ENABLE_BG_DOWNLOAD, true);
        WriteBool(CONFIG_GLOBAL, CONFIG_ENABLE_BG_DOWNLOAD, enable_background_download);

        show_activity_dialog = ReadBool(CONFIG_GLOBAL, CONFIG_SHOW_ACTIVITY_DIALOG, true);
        WriteBool(CONFIG_GLOBAL, CONFIG_SHOW_ACTIVITY_DIALOG, show_activity_dialog);

        headless_enabled = ReadBool(CONFIG_GLOBAL, CONFIG_HEADLESS_MODE, false);
        WriteBool(CONFIG_GLOBAL, CONFIG_HEADLESS_MODE, headless_enabled);
        if(kernel_get_fw_version() >= 0x14000000)
        {
            headless_enabled = true;
        }

        minimum_backgrond_file_size = ReadLong(CONFIG_GLOBAL, CONFIG_BG_DOWNLOAD_SIZE, 1024*1024*1024);
        WriteLong(CONFIG_GLOBAL, CONFIG_BG_DOWNLOAD_SIZE, minimum_backgrond_file_size);

        if (!FS::FolderExists(temp_folder))
        {
            FS::MkDirs(temp_folder);
        }

        // alldebrid api key
        char tmp_api_key[512];
        sprintf(tmp_api_key, "%s", ReadString(CONFIG_GLOBAL, CONFIG_ALLDEBRID_API_KEY, ""));
        std::string encrypted_api_key;
        if (strlen(tmp_api_key) > 0)
        {
            std::string decrypted_api_key;
            int ret = Decrypt(tmp_api_key, decrypted_api_key);
            if (ret == 0)
                sprintf(alldebrid_api_key, "%s", tmp_api_key);
            else
                sprintf(alldebrid_api_key, "%s", decrypted_api_key.c_str());
            Encrypt(alldebrid_api_key, encrypted_api_key);
        }
        WriteString(CONFIG_GLOBAL, CONFIG_ALLDEBRID_API_KEY, encrypted_api_key.c_str());

        // realdebrid api key
        sprintf(tmp_api_key, "%s", ReadString(CONFIG_GLOBAL, CONFIG_REALDEBRID_API_KEY, ""));
        encrypted_api_key = "";
        if (strlen(tmp_api_key) > 0)
        {
            std::string decrypted_api_key;
            int ret = Decrypt(tmp_api_key, decrypted_api_key);
            if (ret == 0)
                sprintf(realdebrid_api_key, "%s", tmp_api_key);
            else
                sprintf(realdebrid_api_key, "%s", decrypted_api_key.c_str());
            Encrypt(realdebrid_api_key, encrypted_api_key);
        }
        WriteString(CONFIG_GLOBAL, CONFIG_REALDEBRID_API_KEY, encrypted_api_key.c_str());

        // Http Server Info
        http_server_port = ReadInt(CONFIG_HTTP_SERVER, CONFIG_HTTP_SERVER_PORT, 9090);
        WriteInt(CONFIG_HTTP_SERVER, CONFIG_HTTP_SERVER_PORT, http_server_port);

        sprintf(compressed_file_path, "%s", ReadString(CONFIG_HTTP_SERVER, CONFIG_HTTP_SERVER_COMPRESSED_FILE_PATH, CONFIG_DEFAULT_COMPRESSED_FILE_PATH));
        WriteString(CONFIG_HTTP_SERVER, CONFIG_HTTP_SERVER_COMPRESSED_FILE_PATH, compressed_file_path);

        for (int i = 0; i < sites.size(); i++)
        {
            RemoteSettings setting;
            memset(&setting, 0, sizeof(RemoteSettings));
            sprintf(setting.site_name, "%s", sites[i].c_str());

            sprintf(setting.server, "%s", ReadString(sites[i].c_str(), CONFIG_REMOTE_SERVER_URL, ""));
            if (conversion_needed && strlen(setting.server) > 0)
            {
                std::string tmp = std::string(setting.server);
                tmp = std::regex_replace(tmp, std::regex("http://"), "webdav://");
                tmp = std::regex_replace(tmp, std::regex("https://"), "webdavs://");
                sprintf(setting.server, "%s", tmp.c_str());
            }
            WriteString(sites[i].c_str(), CONFIG_REMOTE_SERVER_URL, setting.server);

            sprintf(setting.username, "%s", ReadString(sites[i].c_str(), CONFIG_REMOTE_SERVER_USER, ""));
            WriteString(sites[i].c_str(), CONFIG_REMOTE_SERVER_USER, setting.username);

            char tmp_password[128];
            sprintf(tmp_password, "%s", ReadString(sites[i].c_str(), CONFIG_REMOTE_SERVER_PASSWORD, ""));
            std::string encrypted_password;
            if (strlen(tmp_password) > 0)
            {
                std::string decrypted_password;
                int ret = Decrypt(tmp_password, decrypted_password);
                if (ret == 0)
                    sprintf(setting.password, "%s", tmp_password);
                else
                    sprintf(setting.password, "%s", decrypted_password.c_str());
                Encrypt(setting.password, encrypted_password);
            }
            WriteString(sites[i].c_str(), CONFIG_REMOTE_SERVER_PASSWORD, encrypted_password.c_str());

            setting.enable_rpi = ReadBool(sites[i].c_str(), CONFIG_ENABLE_RPI, true);
            WriteBool(sites[i].c_str(), CONFIG_ENABLE_RPI, setting.enable_rpi);

            setting.enable_disk_cache = ReadBool(sites[i].c_str(), CONFIG_REMOTE_ENABLE_DISK_CACHE, false);
            WriteBool(sites[i].c_str(), CONFIG_REMOTE_ENABLE_DISK_CACHE, setting.enable_disk_cache);

            sprintf(setting.http_server_type, "%s", ReadString(sites[i].c_str(), CONFIG_REMOTE_HTTP_SERVER_TYPE, HTTP_SERVER_APACHE));
            WriteString(sites[i].c_str(), CONFIG_REMOTE_HTTP_SERVER_TYPE, setting.http_server_type);

            sprintf(setting.default_directory, "%s", ReadString(sites[i].c_str(), CONFIG_REMOTE_DEFAULT_DIRECTORY, "/"));
            WriteString(sites[i].c_str(), CONFIG_REMOTE_DEFAULT_DIRECTORY, setting.default_directory);

            // Per-server transfer tuning. A missing key seeds from the global
            // default, so existing configs keep the behaviour they had before
            // the setting moved into the site section.
            setting.transfer_retries = ReadInt(sites[i].c_str(), CONFIG_REMOTE_TRANSFER_RETRIES, transfer_retries);
            if (setting.transfer_retries < 0)
                setting.transfer_retries = 0;
            else if (setting.transfer_retries > 20)
                setting.transfer_retries = 20;
            WriteInt(sites[i].c_str(), CONFIG_REMOTE_TRANSFER_RETRIES, setting.transfer_retries);

            setting.parallel_download_threads = ReadInt(sites[i].c_str(), CONFIG_REMOTE_PARALLEL_DOWNLOAD_THREADS, parallel_download_threads);
            if (setting.parallel_download_threads < 1)
                setting.parallel_download_threads = 1;
            else if (setting.parallel_download_threads > MAX_PARALLEL_DOWNLOAD_THREADS)
                setting.parallel_download_threads = MAX_PARALLEL_DOWNLOAD_THREADS;
            WriteInt(sites[i].c_str(), CONFIG_REMOTE_PARALLEL_DOWNLOAD_THREADS, setting.parallel_download_threads);

            SetClientType(&setting);
            site_settings.insert(std::make_pair(sites[i], setting));
        }

        sprintf(last_site, "%s", ReadString(CONFIG_GLOBAL, CONFIG_LAST_SITE, sites[0].c_str()));
        WriteString(CONFIG_GLOBAL, CONFIG_LAST_SITE, last_site);

        remote_settings = &site_settings[std::string(last_site)];
        sprintf(remote_directory, "%s", remote_settings->default_directory);

        // The web UI selects a site independently of the native UI's last_site.
        char stored_web_password[512];
        sprintf(stored_web_password, "%s", ReadString(CONFIG_GLOBAL, CONFIG_WEB_PASSWORD, ""));
        web_password[0] = '\0';
        if (strlen(stored_web_password) > 0)
        {
            std::string decrypted_password;
            if (Decrypt(stored_web_password, decrypted_password) == 0)
                sprintf(web_password, "%s", stored_web_password);
            else
                sprintf(web_password, "%s", decrypted_password.c_str());
        }

        web_session_timeout = ReadInt(CONFIG_GLOBAL, CONFIG_WEB_SESSION_TIMEOUT, 60);
        if (web_session_timeout < 1)
            web_session_timeout = 60;

        sprintf(web_last_site, "%s", ReadString(CONFIG_GLOBAL, CONFIG_WEB_LAST_SITE, last_site));
        if (site_settings.find(std::string(web_last_site)) == site_settings.end())
            sprintf(web_last_site, "%s", last_site);
        WriteString(CONFIG_GLOBAL, CONFIG_WEB_LAST_SITE, web_last_site);

        for (int i = 0; i < MAX_FAVORITE_URLS; i++)
        {
            const char *index = std::to_string(i).c_str();
            sprintf(favorite_urls[i], "%s", ReadString(CONFIG_FAVORITE_URLS, index, ""));
            WriteString(CONFIG_FAVORITE_URLS, index, favorite_urls[i]);
        }
        WriteIniFile(CONFIG_INI_FILE);
        CloseIniFile();
    }

    void SaveConfig()
    {
        std::lock_guard<std::mutex> lock(config_write_mutex);
        OpenIniFile(CONFIG_INI_FILE);

        std::string encrypted_text;
        if (strlen(remote_settings->password) > 0)
            Encrypt(remote_settings->password, encrypted_text);
        else
            encrypted_text = std::string(remote_settings->password);
        WriteString(last_site, CONFIG_REMOTE_SERVER_URL, remote_settings->server);
        WriteString(last_site, CONFIG_REMOTE_SERVER_USER, remote_settings->username);
        WriteString(last_site, CONFIG_REMOTE_SERVER_PASSWORD, encrypted_text.c_str());
        WriteBool(last_site, CONFIG_ENABLE_RPI, remote_settings->enable_rpi);
        WriteBool(last_site, CONFIG_REMOTE_ENABLE_DISK_CACHE, remote_settings->enable_disk_cache);
        WriteString(last_site, CONFIG_REMOTE_HTTP_SERVER_TYPE, remote_settings->http_server_type);
        WriteString(last_site, CONFIG_REMOTE_DEFAULT_DIRECTORY, remote_settings->default_directory);
        WriteInt(last_site, CONFIG_REMOTE_TRANSFER_RETRIES, remote_settings->transfer_retries);
        WriteInt(last_site, CONFIG_REMOTE_PARALLEL_DOWNLOAD_THREADS, remote_settings->parallel_download_threads);
        WriteString(CONFIG_GLOBAL, CONFIG_LAST_SITE, last_site);
        
        WriteIniFile(CONFIG_INI_FILE);
        CloseIniFile();
    }

    // Persists one server profile. SaveConfig() only writes the currently
    // selected site, which is not enough when the web UI edits any of them.
    void SaveSiteConfig(const std::string &site)
    {
        std::lock_guard<std::mutex> lock(config_write_mutex);

        std::map<std::string, RemoteSettings>::iterator it = site_settings.find(site);
        if (it == site_settings.end())
        {
            return;
        }

        RemoteSettings *setting = &it->second;
        OpenIniFile(CONFIG_INI_FILE);

        std::string encrypted_text;
        if (strlen(setting->password) > 0)
            Encrypt(setting->password, encrypted_text);
        else
            encrypted_text = std::string(setting->password);

        WriteString(site.c_str(), CONFIG_REMOTE_SERVER_URL, setting->server);
        WriteString(site.c_str(), CONFIG_REMOTE_SERVER_USER, setting->username);
        WriteString(site.c_str(), CONFIG_REMOTE_SERVER_PASSWORD, encrypted_text.c_str());
        WriteBool(site.c_str(), CONFIG_ENABLE_RPI, setting->enable_rpi);
        WriteBool(site.c_str(), CONFIG_REMOTE_ENABLE_DISK_CACHE, setting->enable_disk_cache);
        WriteString(site.c_str(), CONFIG_REMOTE_HTTP_SERVER_TYPE, setting->http_server_type);
        WriteString(site.c_str(), CONFIG_REMOTE_DEFAULT_DIRECTORY, setting->default_directory);
        WriteInt(site.c_str(), CONFIG_REMOTE_TRANSFER_RETRIES, setting->transfer_retries);
        WriteInt(site.c_str(), CONFIG_REMOTE_PARALLEL_DOWNLOAD_THREADS, setting->parallel_download_threads);

        WriteIniFile(CONFIG_INI_FILE);
        CloseIniFile();
    }

    void SaveGlobalConfig()
    {
        std::lock_guard<std::mutex> lock(config_write_mutex);
        OpenIniFile(CONFIG_INI_FILE);

        std::string encrypted_api_key;
        if (strlen(alldebrid_api_key) > 0)
            Encrypt(alldebrid_api_key, encrypted_api_key);
        else
            encrypted_api_key = std::string(alldebrid_api_key);
        WriteString(CONFIG_GLOBAL, CONFIG_ALLDEBRID_API_KEY, encrypted_api_key.c_str());

        if (strlen(realdebrid_api_key) > 0)
            Encrypt(realdebrid_api_key, encrypted_api_key);
        else
            encrypted_api_key = std::string(realdebrid_api_key);
        WriteString(CONFIG_GLOBAL, CONFIG_REALDEBRID_API_KEY, encrypted_api_key.c_str());

        WriteInt(CONFIG_GLOBAL, CONFIG_WEB_SESSION_TIMEOUT, web_session_timeout);

        std::string encrypted_web_password;
        if (strlen(web_password) > 0)
            Encrypt(web_password, encrypted_web_password);
        else
            encrypted_web_password = std::string(web_password);
        WriteString(CONFIG_GLOBAL, CONFIG_WEB_PASSWORD, encrypted_web_password.c_str());

        WriteString(CONFIG_GLOBAL, CONFIG_TMP_FOLDER_PATH, temp_folder);
        WriteBool(CONFIG_GLOBAL, CONFIG_AUTO_DELETE_TMP_PKG, auto_delete_tmp_pkg);
        WriteBool(CONFIG_GLOBAL, CONFIG_SHOW_HIDDEN_FILES, show_hidden_files);
        WriteString(CONFIG_GLOBAL, CONFIG_LANGUAGE, language);
        WriteInt(CONFIG_HTTP_SERVER, CONFIG_HTTP_SERVER_PORT, http_server_port);
        WriteString(CONFIG_HTTP_SERVER, CONFIG_HTTP_SERVER_COMPRESSED_FILE_PATH, compressed_file_path);
        WriteBool(CONFIG_GLOBAL, CONFIG_ENABLE_BG_DOWNLOAD, enable_background_download);
        WriteLong(CONFIG_GLOBAL, CONFIG_BG_DOWNLOAD_SIZE, minimum_backgrond_file_size);
        WriteInt(CONFIG_GLOBAL, CONFIG_RESUME_FILE_SIZE, resume_file_size);
        WriteInt(CONFIG_GLOBAL, CONFIG_TRANSFER_RETRIES, transfer_retries);
        WriteInt(CONFIG_GLOBAL, CONFIG_PARALLEL_DOWNLOAD_THREADS, parallel_download_threads);
        WriteBool(CONFIG_GLOBAL, CONFIG_SHOW_ACTIVITY_DIALOG, show_activity_dialog);
        WriteBool(CONFIG_GLOBAL, CONFIG_HEADLESS_MODE, headless_enabled);

        WriteIniFile(CONFIG_INI_FILE);

        // A language change needs the strings and, sometimes, the glyphs
        // rebuilt; the UI applies it at the end of a frame. Both front ends
        // save through here, so the switch behaves the same in each.
        Lang::SyncRequest();
        CloseIniFile();

        if (!FS::FolderExists(temp_folder))
        {
            FS::MkDirs(temp_folder);
        }

        if (!FS::FolderExists(compressed_file_path))
        {
            FS::MkDirs(compressed_file_path);
        }

        CHTTPClient tmp_client([](const std::string& log){});
        tmp_client.InitSession(true, CHTTPClient::SettingsFlag::NO_FLAGS);
        tmp_client.SetTimeout(1);
        CHTTPClient::HeadersMap headers;
        CHTTPClient::HttpResponse res;
        std::string url = "http://127.0.0.1:6701/change_ezremote_client_port";

        tmp_client.Post(url, headers, std::to_string(http_server_port), res);
    }

    void SaveLocalDirecotry(const std::string &path)
    {
        std::lock_guard<std::mutex> lock(config_write_mutex);
        OpenIniFile(CONFIG_INI_FILE);
        WriteString(CONFIG_GLOBAL, CONFIG_LOCAL_DIRECTORY, path.c_str());
        WriteIniFile(CONFIG_INI_FILE);
        CloseIniFile();
    }

    void SaveWebSite(const std::string &site)
    {
        std::lock_guard<std::mutex> lock(config_write_mutex);

        OpenIniFile(CONFIG_INI_FILE);
        WriteString(CONFIG_GLOBAL, CONFIG_WEB_LAST_SITE, site.c_str());
        WriteIniFile(CONFIG_INI_FILE);
        CloseIniFile();
    }

    void SaveFavoriteUrl(int index, char *url)
    {
        std::lock_guard<std::mutex> lock(config_write_mutex);
        OpenIniFile(CONFIG_INI_FILE);
        const char *idx = std::to_string(index).c_str();
        WriteString(CONFIG_FAVORITE_URLS, idx, url);
        WriteIniFile(CONFIG_INI_FILE);
        CloseIniFile();
    }
}
