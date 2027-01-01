#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <arpa/inet.h>
#include <json-c/json.h>
#include "json_object_ref.h"
#include "httpclient/HTTPClient.h"
#include "clients/webdav.h"
#include "clients/remote_client.h"
#include "clients/smbclient.h"
#include "clients/sftpclient.h"
#include "clients/ftpclient.h"
#include "clients/nfsclient.h"
#include "clients/webdav.h"
#include "clients/apache.h"
#include "clients/archiveorg.h"
#include "clients/iis.h"
#include "clients/github.h"
#include "clients/myrient.h"
#include "clients/nginx.h"
#include "clients/npxserve.h"
#include "clients/rclone.h"

#include "server/http_server.h"
#include "util.h"
#include "config.h"
#include "windows.h"
#include "lang.h"
#include "fs.h"
#include "sfo.h"
#include "sceAppInstUtil.h"
#include "sceUserService.h"
#include "sceSystemService.h"
#include "installer.h"
#include <condition_variable>
#include <mutex>

#include "activity.h"

struct BgProgressCheck
{
	ArchivePkgInstallData *archive_pkg_data;
	SplitPkgInstallData *split_pkg_data;
	content_id_t content_id;
	std::string hash;
	std::string url;
	std::string title;
};

static std::once_flag sceAppInst_once;
static bool sceAppInst_ok = false;

static std::mutex install_data_mutex;
static std::condition_variable install_data_cv;
static std::map<std::string, ArchivePkgInstallData *> archive_pkg_install_data_list;
static std::map<std::string, SplitPkgInstallData *> split_pkg_install_data_list;

namespace INSTALLER
{
    static int FtpCallback(int64_t xfered, void *arg)
    {
        return 1;
    }

	int Init(void)
	{
		std::call_once(sceAppInst_once, []()
		{
			sceAppInst_ok = sceAppInstUtilInitialize() == 0;
		});

		return sceAppInst_ok ? 0 : -1;
	}

	void Exit(void)
	{
	}

	bool ReadLocalPkgHeader(const std::string &path, pkg_header *header)
	{
		memset(header, 0, sizeof(pkg_header));

		uint32_t magic = 0;
		if (!FS::Head(path, &magic, sizeof(magic)))
			return false;

		if (BE32(magic) == PKG_CNT_MAGIC)
			return FS::Head(path, header, sizeof(pkg_header)) != 0;

		if (BE32(magic) != PKG_FIH_MAGIC)
			return false;

		fih_header fih;
		memset(&fih, 0, sizeof(fih_header));
		if (!FS::Head(path, &fih, sizeof(fih_header)) || fih.embedded_cnt_offset == 0)
			return false;

		return FS::Head(path, header, sizeof(pkg_header), fih.embedded_cnt_offset) != 0 &&
		       BE32(header->pkg_magic) == PKG_CNT_MAGIC;
	}

	bool ReadRemotePkgHeader(RemoteClient *client, const std::string &path, pkg_header *header, uint64_t *cnt_offset)
	{
		if (cnt_offset != nullptr)
			*cnt_offset = 0;

		memset(header, 0, sizeof(pkg_header));

		uint32_t magic = 0;
		if (client == nullptr || !client->Head(path, &magic, sizeof(magic)))
			return false;

		if (BE32(magic) == PKG_CNT_MAGIC)
			return client->Head(path, header, sizeof(pkg_header)) != 0;

		if (BE32(magic) != PKG_FIH_MAGIC)
			return false;

		fih_header fih;
		memset(&fih, 0, sizeof(fih_header));
		if (!client->Head(path, &fih, sizeof(fih_header)) || fih.embedded_cnt_offset == 0)
			return false;

		if (client->GetRange(path, header, sizeof(pkg_header), fih.embedded_cnt_offset) == 0 ||
		    BE32(header->pkg_magic) != PKG_CNT_MAGIC)
			return false;

		if (cnt_offset != nullptr)
			*cnt_offset = fih.embedded_cnt_offset;

		return true;
	}

	std::string GetRemotePkgTitle(RemoteClient *client, const std::string &path, pkg_header *header)
	{
		if (client == nullptr || header == nullptr || BE32(header->pkg_magic) != PKG_CNT_MAGIC)
			return "";

		size_t entry_count = BE32(header->pkg_entry_count);
		if (entry_count == 0 || entry_count > ((size_t)-1 / sizeof(pkg_table_entry)))
			return "";

		uint32_t entry_table_offset = BE32(header->pkg_table_offset);
		size_t entry_table_size = entry_count * sizeof(pkg_table_entry);
		void *entry_table_data = malloc(entry_table_size);
		if (entry_table_data == nullptr)
			return "";

		int ret = client->GetRange(path, entry_table_data, entry_table_size, entry_table_offset);
		if (ret == 0)
		{
			free(entry_table_data);
			return "";
		}

		pkg_table_entry *entries = (pkg_table_entry *)entry_table_data;
		void *param_sfo_data = nullptr;
		uint32_t param_sfo_offset = 0;
		uint32_t param_sfo_size = 0;
		for (size_t i = 0; i < entry_count; ++i)
		{
			if (BE32(entries[i].id) == PKG_ENTRY_ID_PARAM_SFO)
			{
				param_sfo_offset = BE32(entries[i].offset);
				param_sfo_size = BE32(entries[i].size);
				break;
			}
		}
		free(entry_table_data);

		// Default to the pkg's content ID so the title is never empty when
		// PARAM.SFO is missing or has no TITLE key; the SFO title overrides it.
		std::string title = std::string((char *)header->pkg_content_id);
		if (param_sfo_offset > 0 && param_sfo_size > 0)
		{
			param_sfo_data = malloc(param_sfo_size);
			if (param_sfo_data == nullptr)
				return title;
			int ret = client->GetRange(path, param_sfo_data, param_sfo_size, param_sfo_offset);
			if (ret)
			{
				const char *tmp_title = SFO::GetString((const char *)param_sfo_data, param_sfo_size, "TITLE");
				if (tmp_title != nullptr)
					title = std::string(tmp_title);
			}
			free(param_sfo_data);
		}

		return title;
	}
 
	std::string GetLocalPkgTitle(const std::string &path, pkg_header *header)
	{
		size_t entry_count = BE32(header->pkg_entry_count);
		uint32_t entry_table_offset = BE32(header->pkg_table_offset);
		uint64_t entry_table_size = entry_count * sizeof(pkg_table_entry);
		void *entry_table_data = malloc(entry_table_size);

		int fd = FS::OpenRead(path);
		if (fd < 0)
		{
			free(entry_table_data);
			return "";
		}
		FS::Seek(fd, entry_table_offset);
		FS::Read(fd, entry_table_data, entry_table_size);

		pkg_table_entry *entries = (pkg_table_entry *)entry_table_data;
		void *param_sfo_data = NULL;
		uint32_t param_sfo_offset = 0;
		uint32_t param_sfo_size = 0;
		void *icon0_png_data = NULL;
		uint32_t icon0_png_offset = 0;
		uint32_t icon0_png_size = 0;
		for (size_t i = 0; i < entry_count; ++i)
		{
			if (BE32(entries[i].id) == PKG_ENTRY_ID_PARAM_SFO)
			{
				param_sfo_offset = BE32(entries[i].offset);
				param_sfo_size = BE32(entries[i].size);
				break;
			}
		}
		free(entry_table_data);

		std::string title;
		if (param_sfo_offset > 0 && param_sfo_size > 0)
		{
			param_sfo_data = malloc(param_sfo_size);
			FS::Seek(fd, param_sfo_offset);
			FS::Read(fd, param_sfo_data, param_sfo_size);
			const char *tmp_title = SFO::GetString((const char *)param_sfo_data, param_sfo_size, "TITLE");
			if (tmp_title != nullptr)
				title = std::string(tmp_title);
			free(param_sfo_data);
		}
		FS::Close(fd);

		return title;
	}

	std::string StoreBgInstallHostData(RemoteSettings *settings, const std::string &path, uint64_t size)
	{
		std::string hash = Util::UrlHash(settings->server + path + settings->username + settings->password + std::to_string(settings->type));
		json_object *history_item_obj = json_object_new_object();
		JsonObjectRef history_item_ref(history_item_obj);
		json_object_object_add(history_item_obj, "hash", json_object_new_string(hash.c_str()));
		if (settings->type == CLIENT_TYPE_HTTP_SERVER && strcmp(settings->http_server_type, HTTP_SERVER_GITHUB) == 0)
		{
			json_object_object_add(history_item_obj, "url", json_object_new_string("https://release-assets.githubusercontent.com"));
		}
		else
		{
			json_object_object_add(history_item_obj, "url", json_object_new_string(settings->server));
		}
		json_object_object_add(history_item_obj, "path", json_object_new_string(path.c_str()));
		json_object_object_add(history_item_obj, "username", json_object_new_string(settings->username));
		json_object_object_add(history_item_obj, "password", json_object_new_string(settings->password));
		json_object_object_add(history_item_obj, "type", json_object_new_int(settings->type));
		json_object_object_add(history_item_obj, "file_size", json_object_new_uint64(size));

		if (settings->type == CLIENT_TYPE_HTTP_SERVER)
		{
			json_object_object_add(history_item_obj, "http_server_type", json_object_new_string(settings->http_server_type));
		}

		const char *params_str = json_object_to_json_string(history_item_obj);
		
		CHTTPClient::HttpResponse res;
		CHTTPClient::HeadersMap headers;
		CHTTPClient tmp_client([](const std::string& log){});
		tmp_client.InitSession(true, CHTTPClient::SettingsFlag::NO_FLAGS);
		tmp_client.SetCertificateFile(CACERT_FILE);
		headers["Content-Type"] = "application/json";

		std::string store_bg_install_data_url = std::string("http://127.0.0.1:") + std::to_string(http_int_server_port) + "/store_bg_install_data";
		if (tmp_client.Post(store_bg_install_data_url, headers, params_str, res))
		{
			if (HTTP_SUCCESS(res.iCode))
			{
	  		}
			else
			{
				return "";
			}
		}
		return hash;
	}

	std::string StoreFileHostBgData(const std::string &hash, const std::string &host,
	                                const std::string &path, uint64_t size, const std::string &referer)
	{
		json_object *history_item_obj = json_object_new_object();
		JsonObjectRef history_item_ref(history_item_obj);
		json_object_object_add(history_item_obj, "hash", json_object_new_string(hash.c_str()));
		json_object_object_add(history_item_obj, "url", json_object_new_string(host.c_str()));
		json_object_object_add(history_item_obj, "path", json_object_new_string(path.c_str()));
		json_object_object_add(history_item_obj, "username", json_object_new_string(""));
		json_object_object_add(history_item_obj, "password", json_object_new_string(""));
		json_object_object_add(history_item_obj, "type", json_object_new_int(CLIENT_TYPE_FILEHOST));
		json_object_object_add(history_item_obj, "file_size", json_object_new_uint64(size));
		json_object_object_add(history_item_obj, "referer", json_object_new_string(referer.c_str()));

		const char *params_str = json_object_to_json_string(history_item_obj);

		CHTTPClient::HttpResponse res;
		CHTTPClient::HeadersMap headers;
		CHTTPClient tmp_client([](const std::string &log) {});
		tmp_client.InitSession(true, CHTTPClient::SettingsFlag::NO_FLAGS);
		tmp_client.SetCertificateFile(CACERT_FILE);
		headers["Content-Type"] = "application/json";

		std::string store_bg_install_data_url = std::string("http://127.0.0.1:") + std::to_string(http_int_server_port) + "/store_bg_install_data";
		if (tmp_client.Post(store_bg_install_data_url, headers, params_str, res))
		{
			if (!HTTP_SUCCESS(res.iCode))
				return "";
		}

		return hash;
	}

	std::string getRemoteUrl(const std::string path, uint64_t size, bool encodeUrl)
	{
		return getRemoteUrl(remote_settings, remoteclient, path, size, encodeUrl);
	}

	std::string getRemoteUrl(RemoteSettings *settings, RemoteClient *client, const std::string path, uint64_t size, bool encodeUrl)
	{
		std::string _path = path;

		if ( strlen(settings->username) == 0 &&
		     strlen(settings->password) == 0 &&
			 ( settings->type == CLIENT_TYPE_WEBDAV ||
			   ( settings->type == CLIENT_TYPE_HTTP_SERVER &&
				 strcmp(settings->http_server_type, HTTP_SERVER_ARCHIVEORG) != 0 &&
			     strcmp(settings->http_server_type, HTTP_SERVER_GITHUB) != 0
			   )
			 )
		   )
		{
			std::string full_url = WebDAVClient::GetHttpUrl(settings->server + path);
			size_t scheme_pos = full_url.find("://");
			if (scheme_pos == std::string::npos)
				return "";
			size_t root_pos = full_url.find("/", scheme_pos + 3);
			std::string host = full_url.substr(0, root_pos);
			std::string path = full_url.substr(root_pos);

			if (encodeUrl)
			{
				_path = httplib::detail::encode_url(path);
			}

			return host + _path;
		}
		else
		{
			if (settings->type == CLIENT_TYPE_HTTP_SERVER && strcmp(settings->http_server_type, HTTP_SERVER_GITHUB) == 0)
			{
				GithubClient *tmp_client = (GithubClient*) client;
				_path = tmp_client->GetRedirectUrl(path);
			}

			std::string hash = StoreBgInstallHostData(settings, _path, size);
			// PlayGo fetches this one too, so keep it on IPv4.
			std::string full_url = std::string("http://127.0.0.1:") + std::to_string(http_int_server_port) + "/bg_install/" + hash;
			return full_url;
		}

		return "";
	}

	// Unblocks whatever the install is waiting on: the writer's stream, the
	// split file's readers, and a network read that is mid-request.
	static void CancelArchiveInstall(ArchivePkgInstallData *data)
	{
		if (data == nullptr)
			return;
		data->stop_write_thread = true;
		if (data->split_file != nullptr)
			data->split_file->Abort();
		if (data->archive_entry != nullptr && data->archive_entry->client_data != nullptr &&
		    data->archive_entry->client_data->client != nullptr)
			data->archive_entry->client_data->client->Cancel();
	}

	static void CancelSplitInstall(SplitPkgInstallData *data)
	{
		if (data == nullptr)
			return;
		data->stop_write_thread = true;
		if (data->split_file != nullptr)
			data->split_file->Abort();
		if (data->remote_client != nullptr)
			data->remote_client->Cancel();
		// A /split_inst provider stuck in a source range read has to abort
		// too, or the drain waits for a stream that can never finish.
		if (data->range_client != nullptr)
			data->range_client->Cancel();
	}

	void *CleanArchivePkgDataThread(void *argp)
	{
		ArchivePkgInstallData *archive_pkg_data = (ArchivePkgInstallData*)argp;
		// A cancelled install must unblock the writer instead of draining it.
		if (archive_pkg_data->activity_id != 0 && Activities::IsCancelled(archive_pkg_data->activity_id))
			CancelArchiveInstall(archive_pkg_data);
		archive_pkg_data->stop_write_thread = true;
		if (!archive_pkg_data->split_file->IsClosed())
			archive_pkg_data->split_file->Close();
		pthread_join(archive_pkg_data->thread, NULL);
		delete (archive_pkg_data->split_file);
		free(archive_pkg_data);
		return nullptr;
	}

	void *CleanSplitPkgDataThread(void *argp)
	{
		SplitPkgInstallData *split_pkg_data = (SplitPkgInstallData*)argp;
		if (split_pkg_data->activity_id != 0 && Activities::IsCancelled(split_pkg_data->activity_id))
			CancelSplitInstall(split_pkg_data);
		split_pkg_data->stop_write_thread = true;
		if (!split_pkg_data->split_file->IsClosed())
			split_pkg_data->split_file->Close();
		pthread_join(split_pkg_data->thread, NULL);
		delete (split_pkg_data->split_file);
		if (split_pkg_data->delete_client && split_pkg_data->remote_client != nullptr)
		{
			split_pkg_data->remote_client->Quit();
			delete (split_pkg_data->remote_client);
		}
		if (split_pkg_data->range_client != nullptr)
		{
			split_pkg_data->range_client->Quit();
			delete (split_pkg_data->range_client);
		}
		free(split_pkg_data);
		return nullptr;
	}

	void *CheckBgInstallTaskThread(void *argp)
	{
		bool completed = false;
		BgProgressCheck *bg_check_data = (BgProgressCheck *)argp;
		int ret;

		PlayGoInfo playgo_info;
		SceAppInstallPkgInfo pkg_info;
		memset(&playgo_info, 0, sizeof(playgo_info));
		
		for (size_t i = 0; i < SCE_NUM_LANGUAGES; i++) {
			strncpy(playgo_info.languages[i], "", sizeof(language_t) - 1);
		}	

		for (size_t i = 0; i < SCE_NUM_IDS; i++) {
			strncpy(playgo_info.playgo_scenario_ids[i], "", sizeof(playgo_scenario_id_t) - 1);
			strncpy(*playgo_info.content_ids, "", sizeof(content_id_t) - 1);
		}	

		MetaInfo metainfo = (MetaInfo){
			.uri = bg_check_data->url.c_str(),
			.ex_uri = "",
			.playgo_scenario_id = "",
			.content_id = "",
			.content_name = bg_check_data->title.c_str(),
			.icon_url = ""
		};

		ret = InstallWithDirectPackageInstaller(bg_check_data->url, bg_check_data->title);
		if (ret != 0)
		{
			goto finish;
		}

		SceAppInstallStatusInstalled progress_info;
		memset(&progress_info, 0, sizeof(progress_info));
		while (strcmp(progress_info.status, "playable") != 0 && strcmp(progress_info.status, "none") != 0 )
		{
			ret = sceAppInstUtilGetInstallStatus(bg_check_data->content_id, &progress_info);
			if (ret || (progress_info.error_info.error_code != 0))
			goto finish;

			Activities::ProgressCurrent(progress_info.downloaded_size, progress_info.total_size);
			sceSystemServicePowerTick();
			usleep(500000);
		}

	finish:
		// Remove first: it drains active streams, and only then may the clean
		// thread free the blocks they were reading.
		if (bg_check_data->archive_pkg_data != nullptr)
		{
			RemoveArchivePkgInstallData(bg_check_data->hash);
			ret = pthread_create(&bk_clean_thid, NULL, CleanArchivePkgDataThread, bg_check_data->archive_pkg_data);
			free(bg_check_data);
		}
		else if (bg_check_data->split_pkg_data != nullptr)
		{
			RemoveSplitPkgInstallData(bg_check_data->hash);
			ret = pthread_create(&bk_clean_thid, NULL, CleanSplitPkgDataThread, bg_check_data->split_pkg_data);
			free(bg_check_data);
		}
		return nullptr;
	}

	bool canInstallRemotePkg(const std::string &url)
	{
		return true;
	}

	int InstallRemotePkg(const std::string &url, pkg_header *header, std::string title)
	{
		if (url.empty())
			return 0;

		std::string cid = std::string((char *)header->pkg_content_id);
		cid = cid.substr(cid.find_first_of("-") + 1, 9);
		std::string display_title = title.length() > 0 ? title : cid;

		int ret;	

		PlayGoInfo playgo_info;
		SceAppInstallPkgInfo pkg_info;
		memset(&playgo_info, 0, sizeof(playgo_info));
		
		for (size_t i = 0; i < SCE_NUM_LANGUAGES; i++) {
			strncpy(playgo_info.languages[i], "", sizeof(language_t) - 1);
		}	

		for (size_t i = 0; i < SCE_NUM_IDS; i++) {
			strncpy(playgo_info.playgo_scenario_ids[i], "", sizeof(playgo_scenario_id_t) - 1);
			strncpy(*playgo_info.content_ids, "", sizeof(content_id_t) - 1);
		}	

		MetaInfo metainfo = (MetaInfo){
			.uri = url.c_str(),
			.ex_uri = "",
			.playgo_scenario_id = "",
			.content_id = "",
			.content_name = display_title.c_str(),
			.icon_url = ""
		};

		ret = InstallWithDirectPackageInstaller(url, display_title);
		if (ret != 0)
		{
			return 0;
		}

		return 1;
	}

	int InstallLocalPkg(const std::string &path)
	{
		pkg_header header;

		// A PS5 package keeps its CNT header behind an FIH header, so this
		// resolves whichever layout the file uses.
		if (!ReadLocalPkgHeader(path, &header))
			return 0;

		return InstallLocalPkg(path, &header, false);
	}

	int InstallLocalPkg(const std::string &path, pkg_header *header, bool remove_after_install)
	{
		int ret;

		if (strncmp(path.c_str(), "/data/", 6) != 0 &&
			strncmp(path.c_str(), "/user/data/", 11) != 0 &&
			strncmp(path.c_str(), "/mnt/usb", 8) != 0)
			return -1;

		std::string filename = path.substr(path.find_last_of("/") + 1);
		char filepath[1024];
		snprintf(filepath, 1023, "%s", path.c_str());
		if (strncmp(path.c_str(), "/data/", 6) == 0)
			snprintf(filepath, 1023, "/user%s", path.c_str());

		PlayGoInfo playgo_info;
		SceAppInstallPkgInfo pkg_info;
		memset(&playgo_info, 0, sizeof(playgo_info));
		
		for (size_t i = 0; i < SCE_NUM_LANGUAGES; i++) {
			strncpy(playgo_info.languages[i], "", sizeof(language_t) - 1);
		}

		for (size_t i = 0; i < SCE_NUM_IDS; i++) {
			strncpy(playgo_info.playgo_scenario_ids[i], "", sizeof(playgo_scenario_id_t) - 1);
			strncpy(*playgo_info.content_ids, "", sizeof(content_id_t) - 1);
		}

		std::string title;
		if (BE32(header->pkg_magic) == PKG_CNT_MAGIC)
		{
			title = GetLocalPkgTitle(filepath, header);
		}

		if (title.empty())
		{
			title = filename;
		}
		MetaInfo metainfo = (MetaInfo){
			.uri = filepath,
			.ex_uri = "",
			.playgo_scenario_id = "",
			.content_id = "",
			.content_name = title.c_str(),
			.icon_url = ""
		};

		ret = InstallWithDirectPackageInstaller(filepath, title);
		if (ret != 0)
		{
			goto err;
		}

		if (!remove_after_install)
		{
			return 1;
		} 

		sprintf(activity_message, "%s", lang_strings[STR_WAIT_FOR_INSTALL_MSG]);
		prev_tick = Util::GetTick();

		SceAppInstallStatusInstalled progress_info;
		memset(&progress_info, 0, sizeof(progress_info));
		while (strcmp(progress_info.status, "playable") != 0 && strcmp(progress_info.status, "none") != 0 )
		{
			ret = sceAppInstUtilGetInstallStatus((const char *)header->pkg_content_id, &progress_info);
			if (ret || (progress_info.error_info.error_code != 0))
				return -3;

			Activities::ProgressCurrent(progress_info.downloaded_size, progress_info.total_size);
			sceSystemServicePowerTick();
		}

		if (remove_after_install)
			FS::Rm(path);
		return 1;

	err:
		if (remove_after_install)
			FS::Rm(path);
		return 0;
	}

	bool ExtractLocalPkg(const std::string &path, const std::string sfo_path, const std::string param_json_path, const std::string icon_path)
	{
		pkg_header cnt_hdr;
		fih_header fih_hdr;
		uint64_t pkg_entry_base = 0;

		FS::Head(path, &cnt_hdr, sizeof(pkg_header));

		if (BE32(cnt_hdr.pkg_magic) != PKG_CNT_MAGIC)
		{
			FS::Head(path, &fih_hdr, sizeof(fih_header));
			if (BE32(fih_hdr.magic) != PKG_FIH_MAGIC)
				return false;

			FS::Head(path, &cnt_hdr, sizeof(pkg_header), fih_hdr.embedded_cnt_offset);
			pkg_entry_base = fih_hdr.embedded_cnt_offset;
		}

		uint32_t entry_count = BE32(cnt_hdr.pkg_entry_count);
		uint64_t entry_table_offset = pkg_entry_base +BE32(cnt_hdr.pkg_table_offset);
		uint32_t entry_table_size = entry_count * sizeof(pkg_table_entry);
		void *entry_table_data = malloc(entry_table_size);

		int fd = FS::OpenRead(path);
		FS::Seek(fd, entry_table_offset);
		FS::Read(fd, entry_table_data, entry_table_size);

		pkg_table_entry *entries = (pkg_table_entry *)entry_table_data;
		void *param_sfo_data = NULL;
		uint64_t param_sfo_offset = 0;
		uint32_t param_sfo_size = 0;
		void *icon0_png_data = NULL;
		uint64_t icon0_png_offset = 0;
		uint32_t icon0_png_size = 0;
		uint64_t param_json_offset = 0;
		uint32_t param_json_size = 0;
		void *param_json_data = NULL;
		short items = 0;
		for (size_t i = 0; i < entry_count; ++i)
		{
			switch (BE32(entries[i].id))
			{
			case PKG_ENTRY_ID_PARAM_SFO:
				param_sfo_offset = pkg_entry_base +BE32(entries[i].offset);
				param_sfo_size = BE32(entries[i].size);
				items++;
				break;
			case PKG_ENTRY_ID_ICON0_PNG:
				icon0_png_offset = pkg_entry_base + BE32(entries[i].offset);
				icon0_png_size = BE32(entries[i].size);
				items++;
				break;
			case PKG_ENTRY_ID_PARAM_JSON:
				param_json_offset = pkg_entry_base + BE32(entries[i].offset);
				param_json_size = BE32(entries[i].size);
				items++;
				break;
			default:
				continue;
			}

			if (items == 2)
				break;
		}
		free(entry_table_data);

		FS::Rm(sfo_path);
		FS::Rm(param_json_path);
		if (param_sfo_offset > 0 && param_sfo_size > 0)
		{
			param_sfo_data = malloc(param_sfo_size);
			int out = FS::Create(sfo_path);
			FS::Seek(fd, param_sfo_offset);
			FS::Read(fd, param_sfo_data, param_sfo_size);
			FS::Write(out, param_sfo_data, param_sfo_size);
			FS::Close(out);
			free(param_sfo_data);
		}

		if (icon0_png_offset > 0 && icon0_png_size > 0)
		{
			icon0_png_data = malloc(icon0_png_size);
			int out = FS::Create(icon_path);
			FS::Seek(fd, icon0_png_offset);
			FS::Read(fd, icon0_png_data, icon0_png_size);
			FS::Write(out, icon0_png_data, icon0_png_size);
			FS::Close(out);
			free(icon0_png_data);
		}

		if (param_json_offset > 0 && param_json_size > 0)
		{
			param_json_data = malloc(param_json_size);
			int out = FS::Create(param_json_path);
			FS::Seek(fd, param_json_offset);
			FS::Read(fd, param_json_data, param_json_size);
			FS::Write(out, param_json_data, param_json_size);
			FS::Close(out);
			free(param_json_data);
		}

		FS::Close(fd);
		return true;
	}

	bool ExtractRemotePkg(RemoteClient *client, const std::string &path, const std::string sfo_path, const std::string param_json_path, const std::string icon_path)
	{
		pkg_header cnt_hdr;
		fih_header fih_hdr;
		uint64_t pkg_entry_base = 0;

		if (!client->Head(path, &cnt_hdr, sizeof(pkg_header)))
			return false;

		if (BE32(cnt_hdr.pkg_magic) != PKG_CNT_MAGIC)
		{
			client->Head(path, &fih_hdr, sizeof(fih_header));
			if (BE32(fih_hdr.magic) != PKG_FIH_MAGIC)
				return false;

			client->GetRange(path, &cnt_hdr, sizeof(pkg_header), fih_hdr.embedded_cnt_offset);
			pkg_entry_base = fih_hdr.embedded_cnt_offset;
		}

		uint32_t entry_count = BE32(cnt_hdr.pkg_entry_count);
		uint64_t entry_table_offset = pkg_entry_base + BE32(cnt_hdr.pkg_table_offset);
		uint32_t entry_table_size = entry_count * sizeof(pkg_table_entry);
		void *entry_table_data = malloc(entry_table_size);

		if (!client->GetRange(path, entry_table_data, entry_table_size, entry_table_offset))
		{
			free(entry_table_data);
			return false;
		}

		pkg_table_entry *entries = (pkg_table_entry *)entry_table_data;
		void *param_sfo_data = NULL;
		uint64_t param_sfo_offset = 0;
		uint32_t param_sfo_size = 0;
		void *icon0_png_data = NULL;
		uint64_t icon0_png_offset = 0;
		uint32_t icon0_png_size = 0;
		uint64_t param_json_offset = 0;
		uint32_t param_json_size = 0;
		void *param_json_data = NULL;
		short items = 0;
		for (uint32_t i = 0; i < entry_count; ++i)
		{
			switch (BE32(entries[i].id))
			{
			case PKG_ENTRY_ID_PARAM_SFO:
				param_sfo_offset = pkg_entry_base + BE32(entries[i].offset);
				param_sfo_size = BE32(entries[i].size);
				items++;
				break;
			case PKG_ENTRY_ID_ICON0_PNG:
				icon0_png_offset = pkg_entry_base + BE32(entries[i].offset);
				icon0_png_size = BE32(entries[i].size);
				items++;
				break;
			case PKG_ENTRY_ID_PARAM_JSON:
				param_json_offset = pkg_entry_base + BE32(entries[i].offset);
				param_json_size = BE32(entries[i].size);
				items++;
				break;
			default:
				continue;
			}

			if (items == 2)
				break;
		}
		free(entry_table_data);

		FS::Rm(sfo_path);
		FS::Rm(param_json_path);
		if (param_sfo_offset > 0 && param_sfo_size > 0)
		{
			param_sfo_data = malloc(param_sfo_size);
			int out = FS::Create(sfo_path);
			if (!client->GetRange(path, param_sfo_data, param_sfo_size, param_sfo_offset))
			{
				FS::Close(out);
				free(param_sfo_data);
				return false;
			}
			FS::Write(out, param_sfo_data, param_sfo_size);
			FS::Close(out);
			free(param_sfo_data);
		}

		if (icon0_png_offset > 0 && icon0_png_size > 0)
		{
			icon0_png_data = malloc(icon0_png_size);
			int out = FS::Create(icon_path);
			if (!client->GetRange(path, icon0_png_data, icon0_png_size, icon0_png_offset))
			{
				FS::Close(out);
				free(icon0_png_data);
				return false;
			}
			FS::Write(out, icon0_png_data, icon0_png_size);
			FS::Close(out);
			free(icon0_png_data);
		}

		if (param_json_offset > 0 && param_json_size > 0)
		{
			param_json_data = malloc(param_json_size);
			int out = FS::Create(param_json_path);
			if (!client->GetRange(path, param_json_data, param_json_size, param_json_offset))
			{
				FS::Close(out);
				free(param_json_data);
				return false;
			}
			FS::Write(out, param_json_data, param_json_size);
			FS::Close(out);
			free(param_json_data);
		}

		return true;
	}

	ArchivePkgInstallData *GetArchivePkgInstallData(const std::string &hash)
	{
		std::lock_guard<std::mutex> lock(install_data_mutex);
		auto it = archive_pkg_install_data_list.find(hash);
		return it != archive_pkg_install_data_list.end() ? it->second : nullptr;
	}

	bool ExtractRemotePkg(const std::string &path, const std::string sfo_path, const std::string param_json_path, const std::string icon_path)
	{
		return ExtractRemotePkg(remoteclient, path, sfo_path, param_json_path, icon_path);
	}

	ArchivePkgInstallData *AcquireArchivePkgInstallData(const std::string &hash)
	{
		std::lock_guard<std::mutex> lock(install_data_mutex);
		auto it = archive_pkg_install_data_list.find(hash);
		if (it == archive_pkg_install_data_list.end() || it->second->closing)
			return nullptr;
		it->second->http_users++;
		return it->second;
	}

	void ReleaseArchivePkgInstallData(ArchivePkgInstallData *pkg_data)
	{
		if (pkg_data == nullptr)
			return;
		std::lock_guard<std::mutex> lock(install_data_mutex);
		if (pkg_data->http_users > 0)
			pkg_data->http_users--;
		if (pkg_data->closing && pkg_data->http_users == 0)
			install_data_cv.notify_all();
	}

	void AddArchivePkgInstallData(const std::string &hash, ArchivePkgInstallData *pkg_data)
	{
		std::lock_guard<std::mutex> lock(install_data_mutex);
		pkg_data->http_users = 0;
		pkg_data->closing = false;
		std::pair<std::string, ArchivePkgInstallData *> pair = std::make_pair(hash, pkg_data);
		archive_pkg_install_data_list.erase(hash);
		archive_pkg_install_data_list.insert(pair);
	}

	void RemoveArchivePkgInstallData(const std::string &hash)
	{
		std::unique_lock<std::mutex> lock(install_data_mutex);
		auto it = archive_pkg_install_data_list.find(hash);
		if (it == archive_pkg_install_data_list.end())
			return;

		// Stop new readers, then wait for the ones already streaming so the
		// blocks are not freed underneath them.
		ArchivePkgInstallData *pkg_data = it->second;
		pkg_data->closing = true;
		archive_pkg_install_data_list.erase(it);
		install_data_cv.wait(lock, [pkg_data]() { return pkg_data->http_users == 0; });
	}

	bool InstallArchivePkg(const std::string &path, ArchivePkgInstallData *pkg_data, bool bg)
	{
		int ret = 0;
		if (pkg_data->activity_id == 0)
			pkg_data->activity_id = activity_current_id;

		pkg_header header;
		pkg_data->split_file->Read((char *)&header, sizeof(pkg_header), 0);

		std::string hash = Util::UrlHash(path);
		std::string cid;
		std::string display_title;
		std::string full_url;

		// An archive entry can only be read from the start, so a package whose
		// CNT header sits at the end (the FIH layout used by PS5 packages)
		// cannot be installed from inside an archive. Refuse it instead of
		// installing with a content id taken from the wrong bytes.
		if (BE32(header.pkg_magic) != PKG_CNT_MAGIC)
		{
			// Stop the extractor and unblock its archive read before teardown.
			CancelArchiveInstall(pkg_data);
			ret = 0;
			goto finish;
		}

		cid = std::string((char *)header.pkg_content_id);
		cid = cid.substr(cid.find_first_of("-") + 1, 9);
		display_title = cid;
		// PlayGo resolves "localhost" to IPv6 first, which we do not listen on.
		full_url = std::string("http://127.0.0.1:") + std::to_string(http_server_port) + "/archive_inst/" + hash;
		AddArchivePkgInstallData(hash, pkg_data);

		if (!bg)
		{
			PlayGoInfo playgo_info;
			SceAppInstallPkgInfo pkg_info;
			memset(&playgo_info, 0, sizeof(playgo_info));
			
			for (size_t i = 0; i < SCE_NUM_LANGUAGES; i++) {
				strncpy(playgo_info.languages[i], "", sizeof(language_t) - 1);
			}

			for (size_t i = 0; i < SCE_NUM_IDS; i++) {
				strncpy(playgo_info.playgo_scenario_ids[i], "", sizeof(playgo_scenario_id_t) - 1);
				strncpy(*playgo_info.content_ids, "", sizeof(content_id_t) - 1);
			}

			MetaInfo metainfo = (MetaInfo){
				.uri = full_url.c_str(),
				.ex_uri = "",
				.playgo_scenario_id = "",
				.content_id = "",
				.content_name = display_title.c_str(),
				.icon_url = ""
			};

			ret = InstallWithDirectPackageInstaller(full_url, display_title);
			if (ret)
			{
				ret = 0;
				goto finish;
			}

			prev_tick = Util::GetTick();

			SceAppInstallStatusInstalled progress_info;
			memset(&progress_info, 0, sizeof(progress_info));
			while (strcmp(progress_info.status, "playable") != 0 && strcmp(progress_info.status, "none") != 0 )
			{
				// Cancelling aborts the stream below, which the installer sees
				// as a truncated package; stop polling for it here.
				if (Activities::Stopped() || pkg_data->stop_write_thread)
				{
					ret = 0;
					goto finish;
				}

				ret = sceAppInstUtilGetInstallStatus((const char *)header.pkg_content_id, &progress_info);
				if (ret || (progress_info.error_info.error_code != 0))
				{
					// Still go through finish so the blocks, the writer and the
					// activity are released.
					ret = 0;
					goto finish;
				}
	
			Activities::ProgressCurrent(progress_info.downloaded_size, progress_info.total_size);
				sceSystemServicePowerTick();
				usleep(500000);
			}
		}
		else
		{
			BgProgressCheck *bg_check_data = (BgProgressCheck *)malloc(sizeof(BgProgressCheck));
			memset(bg_check_data, 0, sizeof(BgProgressCheck));
			bg_check_data->archive_pkg_data = pkg_data;
			bg_check_data->split_pkg_data = nullptr;
			bg_check_data->url = full_url;
			bg_check_data->title = display_title;
			snprintf(bg_check_data->content_id, sizeof(bg_check_data->content_id), "%s", (char *)header.pkg_content_id);
			bg_check_data->hash = hash;
			ret = pthread_create(&bk_install_thid, NULL, CheckBgInstallTaskThread, bg_check_data);
			return 1;
		}
		ret = 1;
	finish:
		// Unblock first: while cancelled, the installer may still be reading,
		// and draining cannot finish until it is told to stop.
		if (Activities::Stopped() || pkg_data->stop_write_thread)
			CancelArchiveInstall(pkg_data);
		else
			pkg_data->stop_write_thread = true;

		// The cleanup thread's status is not the install result: keep the value
		// set by the install path above (1 = installed, 0 = failed).
		RemoveArchivePkgInstallData(hash);

		// The writer must be gone before the file is closed under it.
		pthread_join(pkg_data->thread, NULL);
		if (!pkg_data->split_file->IsClosed())
			pkg_data->split_file->Close();
		delete (pkg_data->split_file);
		free(pkg_data);
		return ret;
	}

	void CancelInstalls()
	{
		std::lock_guard<std::mutex> lock(install_data_mutex);
		for (auto it = archive_pkg_install_data_list.begin(); it != archive_pkg_install_data_list.end(); ++it)
			CancelArchiveInstall(it->second);
		for (auto it = split_pkg_install_data_list.begin(); it != split_pkg_install_data_list.end(); ++it)
			CancelSplitInstall(it->second);
	}

	void CancelInstall(uint64_t activity_id)
	{
		if (activity_id == 0)
			return;

		std::lock_guard<std::mutex> lock(install_data_mutex);
		for (auto it = archive_pkg_install_data_list.begin(); it != archive_pkg_install_data_list.end(); ++it)
		{
			if (it->second != nullptr && it->second->activity_id == activity_id)
				CancelArchiveInstall(it->second);
		}
		for (auto it = split_pkg_install_data_list.begin(); it != split_pkg_install_data_list.end(); ++it)
		{
			if (it->second != nullptr && it->second->activity_id == activity_id)
				CancelSplitInstall(it->second);
		}
	}

	SplitPkgInstallData *GetSplitPkgInstallData(const std::string &hash)
	{
		std::lock_guard<std::mutex> lock(install_data_mutex);
		auto it = split_pkg_install_data_list.find(hash);
		return it != split_pkg_install_data_list.end() ? it->second : nullptr;
	}

	SplitPkgInstallData *AcquireSplitPkgInstallData(const std::string &hash)
	{
		std::lock_guard<std::mutex> lock(install_data_mutex);
		auto it = split_pkg_install_data_list.find(hash);
		if (it == split_pkg_install_data_list.end() || it->second->closing)
			return nullptr;
		it->second->http_users++;
		return it->second;
	}

	void ReleaseSplitPkgInstallData(SplitPkgInstallData *pkg_data)
	{
		if (pkg_data == nullptr)
			return;
		std::lock_guard<std::mutex> lock(install_data_mutex);
		if (pkg_data->http_users > 0)
			pkg_data->http_users--;
		if (pkg_data->closing && pkg_data->http_users == 0)
			install_data_cv.notify_all();
	}

	void AddSplitPkgInstallData(const std::string &hash, SplitPkgInstallData *pkg_data)
	{
		std::lock_guard<std::mutex> lock(install_data_mutex);
		pkg_data->http_users = 0;
		pkg_data->closing = false;
		std::pair<std::string, SplitPkgInstallData *> pair = std::make_pair(hash, pkg_data);
		split_pkg_install_data_list.erase(hash);
		split_pkg_install_data_list.insert(pair);
	}

	void RemoveSplitPkgInstallData(const std::string &hash)
	{
		std::unique_lock<std::mutex> lock(install_data_mutex);
		auto it = split_pkg_install_data_list.find(hash);
		if (it == split_pkg_install_data_list.end())
			return;

		// Drain active /split_inst streams before the writer's blocks go away.
		SplitPkgInstallData *pkg_data = it->second;
		pkg_data->closing = true;
		split_pkg_install_data_list.erase(it);
		install_data_cv.wait(lock, [pkg_data]() { return pkg_data->http_users == 0; });
	}

	bool InstallSplitPkg(const std::string &path, SplitPkgInstallData *pkg_data, bool bg)
	{
		int ret = 0;
		if (pkg_data->activity_id == 0)
			pkg_data->activity_id = activity_current_id;

		// The caller resolved the CNT header from the source file; falling back
		// to the stream would only work for small packages.
		pkg_header header;
		if (pkg_data->header_valid)
			header = pkg_data->header;
		else
			pkg_data->split_file->Read((char *)&header, sizeof(pkg_header), 0);

		std::string cid = std::string((char *)header.pkg_content_id);
		cid = cid.substr(cid.find_first_of("-") + 1, 9);
		std::string display_title = cid;

		std::string hash = Util::UrlHash(path);
		// PlayGo resolves "localhost" to IPv6 first, which we do not listen on.
		std::string full_url = std::string("http://127.0.0.1:") + std::to_string(http_server_port) + "/split_inst/" + hash;
		AddSplitPkgInstallData(hash, pkg_data);

		if (!bg)
		{
			PlayGoInfo playgo_info;
			SceAppInstallPkgInfo pkg_info;
			memset(&playgo_info, 0, sizeof(playgo_info));
			
			for (size_t i = 0; i < SCE_NUM_LANGUAGES; i++) {
				strncpy(playgo_info.languages[i], "", sizeof(language_t) - 1);
			}

			for (size_t i = 0; i < SCE_NUM_IDS; i++) {
				strncpy(playgo_info.playgo_scenario_ids[i], "", sizeof(playgo_scenario_id_t) - 1);
				strncpy(*playgo_info.content_ids, "", sizeof(content_id_t) - 1);
			}

			MetaInfo metainfo = (MetaInfo){
				.uri = full_url.c_str(),
				.ex_uri = "",
				.playgo_scenario_id = "",
				.content_id = "",
				.content_name = display_title.c_str(),
				.icon_url = ""
			};

			ret = InstallWithDirectPackageInstaller(full_url, display_title);
			if (ret)
			{
				ret = 0;
				goto finish;
			}

			prev_tick = Util::GetTick();

			SceAppInstallStatusInstalled progress_info;
			memset(&progress_info, 0, sizeof(progress_info));
			while (strcmp(progress_info.status, "playable") != 0 && strcmp(progress_info.status, "none") != 0 )
			{
				// Cancelling aborts the stream below, which the installer sees
				// as a truncated package; stop polling for it here.
				if (Activities::Stopped() || pkg_data->stop_write_thread)
				{
					ret = 0;
					goto finish;
				}

				ret = sceAppInstUtilGetInstallStatus((const char *)header.pkg_content_id, &progress_info);
				if (ret || (progress_info.error_info.error_code != 0))
				{
					// Still go through finish so the blocks, the writer and the
					// activity are released.
					ret = 0;
					goto finish;
				}
	
			Activities::ProgressCurrent(progress_info.downloaded_size, progress_info.total_size);
				sceSystemServicePowerTick();
				usleep(500000);
			}
		}
		else
		{
			BgProgressCheck *bg_check_data = (BgProgressCheck *)malloc(sizeof(BgProgressCheck));
			memset(bg_check_data, 0, sizeof(BgProgressCheck));
			bg_check_data->split_pkg_data = pkg_data;
			bg_check_data->archive_pkg_data = nullptr;
			bg_check_data->url = full_url;
			bg_check_data->title = display_title;
			snprintf(bg_check_data->content_id, sizeof(bg_check_data->content_id), "%s", (char *)header.pkg_content_id);
			bg_check_data->hash = hash;
			ret = pthread_create(&bk_install_thid, NULL, CheckBgInstallTaskThread, bg_check_data);
			return 1;
		}
		ret = 1;
	finish:
		CancelSplitInstall(pkg_data);
		pthread_join(pkg_data->thread, NULL);

		// Drain active /split_inst streams before closing or deleting the
		// blocks they are reading.
		RemoveSplitPkgInstallData(hash);
		if (!pkg_data->split_file->IsClosed())
			pkg_data->split_file->Close();
		delete (pkg_data->split_file);
		if (pkg_data->delete_client && pkg_data->remote_client != nullptr)
		{
			pkg_data->remote_client->Quit();
			delete (pkg_data->remote_client);
		}
		if (pkg_data->range_client != nullptr)
		{
			pkg_data->range_client->Quit();
			delete (pkg_data->range_client);
		}
		free(pkg_data);
		return ret;
	}
	
	bool IsDirectPackageInstallerEnabled()
	{
		char buffer[256];
		in_addr_t in_addr;
		in_addr_t server_addr;
		int sockfd;
		ssize_t i;
		ssize_t ret;
		struct hostent *hostent;
		struct sockaddr_in sockaddr_in;
		unsigned short server_port = 9040;
	
		sockfd = socket(AF_INET, SOCK_STREAM, 0);
		if (sockfd == -1)
		{
			return false;
		}
	
		/* Prepare sockaddr_in. */
		hostent = gethostbyname("127.0.0.1");
		if (hostent == NULL)
		{
			printf("error: gethostbyname(\"%s\")\n", "127.0.0.1");
			close(sockfd);
			return false;
		}
	
		in_addr = inet_addr(inet_ntoa(*(struct in_addr *)*(hostent->h_addr_list)));
		if (in_addr == (in_addr_t)-1)
		{
			printf("error: inet_addr(\"%s\")\n", *(hostent->h_addr_list));
			close(sockfd);
			return false;
		}
	
		sockaddr_in.sin_addr.s_addr = in_addr;
		sockaddr_in.sin_family = AF_INET;
		sockaddr_in.sin_port = htons(server_port);
		/* Do the actual connection. */
		if (connect(sockfd, (struct sockaddr *)&sockaddr_in, sizeof(sockaddr_in)) == -1)
		{
			printf("Couldn't connect to ELF loader\n");
			close(sockfd);
			return false;
		}

		close(sockfd);
		return true;
	}

	int StartDirectPackageInstaller()
	{
		char buffer[8192];
		in_addr_t in_addr;
		in_addr_t server_addr;
		int filefd;
		int sockfd;
		ssize_t i;
		ssize_t read_return;
		struct hostent *hostent;
		struct sockaddr_in sockaddr_in;
		unsigned short server_port = 9021;
	
		if (IsDirectPackageInstallerEnabled())
			return 0;

		filefd = open(DPI_ELF_PATH, O_RDONLY);
		if (filefd == -1)
		{
			return -1;
		}
	
		sockfd = socket(AF_INET, SOCK_STREAM, 0);
		if (sockfd == -1)
		{
			close(filefd);
			return -1;
		}
	
		/* Prepare sockaddr_in. */
		hostent = gethostbyname("127.0.0.1");
		if (hostent == NULL)
		{
			close(filefd);
			close(sockfd);
			return -1;
		}
	
		in_addr = inet_addr(inet_ntoa(*(struct in_addr *)*(hostent->h_addr_list)));
		if (in_addr == (in_addr_t)-1)
		{
			close(filefd);
			close(sockfd);
			return -1;
		}
	
		sockaddr_in.sin_addr.s_addr = in_addr;
		sockaddr_in.sin_family = AF_INET;
		sockaddr_in.sin_port = htons(server_port);
		/* Do the actual connection. */
		if (connect(sockfd, (struct sockaddr *)&sockaddr_in, sizeof(sockaddr_in)) == -1)
		{
			close(filefd);
			close(sockfd);
			return -1;
		}
	
		while (1)
		{
			read_return = read(filefd, buffer, 8192);
			if (read_return == 0)
				break;
			if (read_return == -1)
			{
				close(filefd);
				close(sockfd);
				return -1;
			}
			if (write(sockfd, buffer, read_return) == -1)
			{
				close(filefd);
				close(sockfd);
				return -1;
			}
		}
	
		close(filefd);
		close(sockfd);
	
		return 0;
	}

	int InstallWithDirectPackageInstaller(const std::string &url, const std::string &content_name, const std::string &icon_url)
	{
		char buffer[256];
		in_addr_t in_addr;
		in_addr_t server_addr;
		int sockfd;
		ssize_t i;
		ssize_t ret;
		struct hostent *hostent;
		struct sockaddr_in sockaddr_in;
		unsigned short server_port = 9040;
	
		sockfd = socket(AF_INET, SOCK_STREAM, 0);
		if (sockfd == -1)
		{
			return -1;
		}
	
		/* Prepare sockaddr_in. */
		int yes = 1;
		setsockopt(sockfd, IPPROTO_TCP, TCP_NODELAY, (char *) &yes, sizeof(int));

		hostent = gethostbyname("127.0.0.1");
		if (hostent == NULL)
		{
			close(sockfd);
			return -1;
		}
	
		in_addr = inet_addr(inet_ntoa(*(struct in_addr *)*(hostent->h_addr_list)));
		if (in_addr == (in_addr_t)-1)
		{
			close(sockfd);
			return -1;
		}
	
		sockaddr_in.sin_addr.s_addr = in_addr;
		sockaddr_in.sin_family = AF_INET;
		sockaddr_in.sin_port = htons(server_port);
		/* Do the actual connection. */
		if (connect(sockfd, (struct sockaddr *)&sockaddr_in, sizeof(sockaddr_in)) == -1)
		{
			close(sockfd);
			return -1;
		}
	
		// DPI expects 3 lines: url, content_name, icon_url.
		// Strip CR/LF from content_name so a title containing them
		// can't inject extra lines into the protocol.
		std::string safe_name;
		safe_name.reserve(content_name.length());
		for (char c : content_name)
		{
			if (c != '\r' && c != '\n')
				safe_name += c;
		}
		std::string message = url + "\r\n" + safe_name + "\r\n" + icon_url + "\r\n";
		ret = send(sockfd, message.c_str(), message.length(), MSG_DONTWAIT);
		if (ret < 0)
		{
			goto cleanup;
		}

		memset(buffer, 0, sizeof buffer);
		ret = read(sockfd, buffer, 256);
		if (ret <= 0)
		{
			goto cleanup;
		}

		ret = atoi(buffer);

	cleanup:
		shutdown(sockfd, SHUT_RDWR);
		close(sockfd);
	
		return ret;
	}

	std::string EzRemoteServerVersion()
	{
		CHTTPClient::HttpResponse res;
        CHTTPClient::HeadersMap headers;
        CHTTPClient tmp_client([](const std::string& log){});
        tmp_client.InitSession(true, CHTTPClient::SettingsFlag::NO_FLAGS);
        tmp_client.SetCertificateFile(CACERT_FILE);
		tmp_client.SetTimeout(1);

		std::string version_url = std::string("http://127.0.0.1:") + std::to_string(http_int_server_port) + "/version";
        if (tmp_client.Get(version_url, headers, res))
        {
			if (HTTP_SUCCESS(res.iCode))
            {
				std::string version = std::string(res.strBody.data(), res.strBody.size());
				return version;
			}
		}

		return "";
	}

	int StartEzRemoteServer()
	{
		char buffer[8192];
		in_addr_t in_addr;
		in_addr_t server_addr;
		int filefd;
		int sockfd;
		ssize_t i;
		ssize_t read_return;
		struct hostent *hostent;
		struct sockaddr_in sockaddr_in;
		unsigned short server_port = 9021;
	
		if (!EzRemoteServerVersion().empty())
			return 0;

		filefd = open(SERVER_ELF_PATH, O_RDONLY);
		if (filefd == -1)
		{
			return -1;
		}
	
		sockfd = socket(AF_INET, SOCK_STREAM, 0);
		if (sockfd == -1)
		{
			return -1;
		}
	
		/* Prepare sockaddr_in. */
		hostent = gethostbyname("127.0.0.1");
		if (hostent == NULL)
		{
			return -1;
		}
	
		in_addr = inet_addr(inet_ntoa(*(struct in_addr *)*(hostent->h_addr_list)));
		if (in_addr == (in_addr_t)-1)
		{
			return -1;
		}
	
		sockaddr_in.sin_addr.s_addr = in_addr;
		sockaddr_in.sin_family = AF_INET;
		sockaddr_in.sin_port = htons(server_port);
		/* Do the actual connection. */
		if (connect(sockfd, (struct sockaddr *)&sockaddr_in, sizeof(sockaddr_in)) == -1)
		{
			return -1;
		}
	
		while (1)
		{
			read_return = read(filefd, buffer, 8192);
			if (read_return == 0)
				break;
			if (read_return == -1)
			{
				return -1;
			}
			if (write(sockfd, buffer, read_return) == -1)
			{
				return -1;
			}
		}
	
		close(filefd);
		close(sockfd);

		return 0;
	}

    RemoteClient *GetRemoteClient(int site_idx)
    {
        RemoteClient *tmp_client = nullptr;
        RemoteSettings *tmp_settings = &site_settings[sites[site_idx]];

		return GetRemoteClient(tmp_settings);
    }

	RemoteClient *GetRemoteClient(RemoteSettings *settings)
	{
		RemoteClient *tmp_client = nullptr;;

        if (settings->type == CLIENT_TYPE_HTTP_SERVER)
        {
            if (strcmp(remote_settings->http_server_type, HTTP_SERVER_APACHE) == 0)
                tmp_client = new ApacheClient();
            else if (strcmp(remote_settings->http_server_type, HTTP_SERVER_MS_IIS) == 0)
                tmp_client = new IISClient();
            else if (strcmp(remote_settings->http_server_type, HTTP_SERVER_NGINX) == 0)
                tmp_client = new NginxClient();
            else if (strcmp(remote_settings->http_server_type, HTTP_SERVER_NPX_SERVE) == 0)
                tmp_client = new NpxServeClient();
            else if (strcmp(remote_settings->http_server_type, HTTP_SERVER_RCLONE) == 0)
                tmp_client = new RCloneClient();
            else if (strcmp(remote_settings->http_server_type, HTTP_SERVER_ARCHIVEORG) == 0)
                tmp_client = new ArchiveOrgClient();
            else if (strcmp(remote_settings->http_server_type, HTTP_SERVER_GITHUB) == 0)
                tmp_client = new GithubClient();
            else if (strcmp(remote_settings->http_server_type, HTTP_SERVER_MYRIENT) == 0)
                tmp_client = new MyrientClient();
        }
        else if (settings->type == CLIENT_TYPE_WEBDAV)
        {
            tmp_client = new WebDAVClient();
        }
        else if (settings->type == CLIENT_TYPE_SMB)
        {
            tmp_client = new SmbClient();
        }
        else if (settings->type == CLIENT_TYPE_SFTP)
        {
            tmp_client = new SFTPClient();
        }
        else if (settings->type == CLIENT_TYPE_FTP)
        {
            tmp_client = new FtpClient();
            FtpClient *ftp_client = (FtpClient*) tmp_client;
            ftp_client->SetCallbackXferFunction(FtpCallback);
        }
        else if (settings->type == CLIENT_TYPE_NFS)
        {
            tmp_client = new NfsClient();
        }

        tmp_client->Connect(settings->server, settings->username, settings->password, false);

        return tmp_client;
	}
}
