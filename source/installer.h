#pragma once

#include "clients/remote_client.h"
#include "zip_util.h"
#include "file_stream.h"
#include "pthread.h"
#include "config.h"

#define SWAP16(x)                                         \
    ((uint16_t)((((uint16_t)(x)&UINT16_C(0x00FF)) << 8) | \
                (((uint16_t)(x)&UINT16_C(0xFF00)) >> 8)))

#define SWAP32(x)                                              \
    ((uint32_t)((((uint32_t)(x)&UINT32_C(0x000000FF)) << 24) | \
                (((uint32_t)(x)&UINT32_C(0x0000FF00)) << 8) |  \
                (((uint32_t)(x)&UINT32_C(0x00FF0000)) >> 8) |  \
                (((uint32_t)(x)&UINT32_C(0xFF000000)) >> 24)))

#define SWAP64(x)                                                                \
    ((uint64_t)((uint64_t)(((uint64_t)(x)&UINT64_C(0x00000000000000FF)) << 56) | \
                (uint64_t)(((uint64_t)(x)&UINT64_C(0x000000000000FF00)) << 40) | \
                (uint64_t)(((uint64_t)(x)&UINT64_C(0x0000000000FF0000)) << 24) | \
                (uint64_t)(((uint64_t)(x)&UINT64_C(0x00000000FF000000)) << 8) |  \
                (uint64_t)(((uint64_t)(x)&UINT64_C(0x000000FF00000000)) >> 8) |  \
                (uint64_t)(((uint64_t)(x)&UINT64_C(0x0000FF0000000000)) >> 24) | \
                (uint64_t)(((uint64_t)(x)&UINT64_C(0x00FF000000000000)) >> 40) | \
                (uint64_t)(((uint64_t)(x)&UINT64_C(0xFF00000000000000)) >> 56)))

#define LE16(x) (x)
#define LE32(x) (x)
#define LE64(x) (x)

#define BE16(x) SWAP16(x)
#define BE32(x) SWAP32(x)
#define BE64(x) SWAP64(x)

#define PKG_CNT_MAGIC 0x7F434E54
#define PKG_FIH_MAGIC 0x7F464948

#define PKG_CONTENT_FLAGS_FIRST_PATCH 0x00100000
#define PKG_CONTENT_FLAGS_PATCHGO 0x00200000
#define PKG_CONTENT_FLAGS_REMASTER 0x00400000
#define PKG_CONTENT_FLAGS_PS_CLOUD 0x00800000
#define PKG_CONTENT_FLAGS_GD_AC 0x02000000
#define PKG_CONTENT_FLAGS_NON_GAME 0x04000000
#define PKG_CONTENT_FLAGS_0x8000000 0x08000000 /* has data? */
#define PKG_CONTENT_FLAGS_SUBSEQUENT_PATCH 0x40000000
#define PKG_CONTENT_FLAGS_DELTA_PATCH 0x41000000
#define PKG_CONTENT_FLAGS_CUMULATIVE_PATCH 0x60000000

#define PKG_ENTRY_ID_PARAM_SFO   0x1000
#define PKG_ENTRY_ID_ICON0_PNG   0x1200
#define PKG_ENTRY_ID_PARAM_JSON  0x2000

#define INSTALL_ARCHIVE_PKG_SPLIT_SIZE 10485760

#define INSTALL_ARCHIVE_PKG_WRITE_THROTTLE_DISTANCE (64 * 1024 * 1024)

typedef struct
{
    uint32_t pkg_magic;                 // 0x000 - 0x7F434E54
    uint32_t pkg_type;                  // 0x004
    uint32_t pkg_0x008;                 // 0x008 - unknown field
    uint32_t pkg_file_count;            // 0x00C
    uint32_t pkg_entry_count;           // 0x010
    uint16_t pkg_sc_entry_count;        // 0x014
    uint16_t pkg_entry_count_2;         // 0x016 - same as pkg_entry_count
    uint32_t pkg_table_offset;          // 0x018 - file table offset
    uint32_t pkg_entry_data_size;       // 0x01C
    uint64_t pkg_body_offset;           // 0x020 - offset of PKG entries
    uint64_t pkg_body_size;             // 0x028 - length of all PKG entries
    uint64_t pkg_content_offset;        // 0x030
    uint64_t pkg_content_size;          // 0x038
    unsigned char pkg_content_id[0x24]; // 0x040 - packages' content ID as a 36-byte string
    unsigned char pkg_padding[0xC];     // 0x064 - padding
    uint32_t pkg_drm_type;              // 0x070 - DRM type
    uint32_t pkg_content_type;          // 0x074 - Content type
    uint32_t pkg_content_flags;         // 0x078 - Content flags
    uint32_t pkg_promote_size;          // 0x07C
    uint32_t pkg_version_date;          // 0x080
    uint32_t pkg_version_hash;          // 0x084
    uint32_t pkg_0x088;                 // 0x088
    uint32_t pkg_0x08C;                 // 0x08C
    uint32_t pkg_0x090;                 // 0x090
    uint32_t pkg_0x094;                 // 0x094
    uint32_t pkg_iro_tag;               // 0x098
    uint32_t pkg_drm_type_version;      // 0x09C

    unsigned char digest_entries1[0x20];     // 0x100 - sha256 digest for main entry 1
    unsigned char digest_entries2[0x20];     // 0x120 - sha256 digest for main entry 2
    unsigned char digest_table_digest[0x20]; // 0x140 - sha256 digest for digest table
    unsigned char digest_body_digest[0x20];  // 0x160 - sha256 digest for main table

    uint32_t pfs_image_count;              // 0x404 - count of PFS images
    uint64_t pfs_image_flags;              // 0x408 - PFS flags
    uint64_t pfs_image_offset;             // 0x410 - offset to start of external PFS image
    uint64_t pfs_image_size;               // 0x418 - size of external PFS image
    uint64_t mount_image_offset;           // 0x420
    uint64_t mount_image_size;             // 0x428
    uint64_t pkg_size;                     // 0x430
    uint32_t pfs_signed_size;              // 0x438
    uint32_t pfs_cache_size;               // 0x43C
    unsigned char pfs_image_digest[0x20];  // 0x440
    unsigned char pfs_signed_digest[0x20]; // 0x460
    uint64_t pfs_split_size_nth_0;         // 0x480
    uint64_t pfs_split_size_nth_1;         // 0x488
    unsigned char pkg_digest[0x20];        // 0xFE0
} pkg_header;

typedef struct
{
    uint32_t id;              // File ID, useful for files without a filename entry
    uint32_t filename_offset; // Offset into the filenames table (ID 0x200) where this file's name is located
    uint32_t flags1;          // Flags including encrypted flag, etc
    uint32_t flags2;          // Flags including encryption key index, etc
    uint32_t offset;          // Offset into PKG to find the file
    uint32_t size;            // Size of the file
    uint64_t padding;         // blank padding
} pkg_table_entry;

typedef struct 
{
    uint32_t magic;                 /* 0x00: Magic bytes (0x7F 'F' 'I' 'H') */
    uint8_t  reserved_04;           /* 0x04: Reserved */
    uint8_t  signed_byte;           /* 0x05: Signed byte (0x80=official, 0x00=debug) */
    uint16_t format_version;        /* 0x06: Format version (LE) */
    uint8_t  reserved_08[8];        /* 0x08: Reserved */
    uint64_t pfs_image_offset;      /* 0x10: PFS image offset (LE) */
    uint64_t pfs_image_size;        /* 0x18: PFS image size (LE) */
    uint8_t  reserved_20[48];       /* 0x20: Reserved */
    uint64_t data_region_block_count; /* 0x50: Data region block count (LE) */
    uint64_t embedded_cnt_offset;   /* 0x58: Embedded CNT offset (LE) */
    /* Additional fields follow */
} fih_header;

enum pkg_content_type
{
    PKG_CONTENT_TYPE_GD = 0x1A, /* pkg_ps4_app, pkg_ps4_patch, pkg_ps4_remaster */
    PKG_CONTENT_TYPE_AC = 0x1B, /* pkg_ps4_ac_data, pkg_ps4_sf_theme, pkg_ps4_theme */
    PKG_CONTENT_TYPE_AL = 0x1C, /* pkg_ps4_ac_nodata */
    PKG_CONTENT_TYPE_DP = 0x1E, /* pkg_ps4_delta_patch */
};

struct ArchivePkgInstallData
{
    FileStream *split_file;
    ArchiveEntry *archive_entry;
    pthread_t thread;
    bool stop_write_thread;
    uint64_t activity_id; // progress is reported to the calling install
    int http_users;       // /archive_inst streams reading the blocks right now
    bool closing;         // no new readers; the blocks are about to go away
};

struct SplitPkgInstallData
{
    FileStream *split_file;
    RemoteClient *remote_client;
    std::string path;
    uint64_t size;
    pthread_t thread;
    bool stop_write_thread;
    bool delete_client;
    uint64_t activity_id; // background threads cannot read the caller's TLS
    // CNT header fetched from the remote file before streaming started. Real
    // PS5 packages keep it at the end of the file, so waiting for the stream to
    // reach it would leave the install without a content id for a long time.
    pkg_header header;
    bool header_valid;
    // Ranges prefetched from the source file so the installer's out-of-order
    // reads (CNT header, package tail) never wait for the writer.
    // Second connection to the same source, used to answer the installer's
    // out-of-order reads (the CNT/SC region at the end) without buffering it
    // in memory and without disturbing the streaming writer.
    RemoteClient *range_client;
    int http_users;       // /split_inst streams reading the blocks right now
    bool closing;         // no new readers; the blocks are about to go away
};

static pthread_t bk_install_thid;
static pthread_t bk_clean_thid;

namespace INSTALLER
{
    int Init(void);
    void Exit(void);

    bool canInstallRemotePkg(const std::string &url);
    std::string getRemoteUrl(const std::string path, uint64_t size, bool encodeUrl = false);
    // Same, for a specific site instead of the active one; the web UI can
    // install for a site that is not the console's current selection.
    std::string getRemoteUrl(RemoteSettings *settings, RemoteClient *client, const std::string path, uint64_t size, bool encodeUrl = false);
    int InstallRemotePkg(const std::string &path, pkg_header *header, std::string title);
    int InstallLocalPkg(const std::string &path, pkg_header *header, bool remove_after_install = false);
    int InstallLocalPkg(const std::string &path);
    bool ExtractLocalPkg(const std::string &path, const std::string sfo_path, const std::string param_json_path, const std::string icon_path);
    bool ExtractRemotePkg(RemoteClient *client, const std::string &path, const std::string sfo_path, const std::string param_json_path, const std::string icon_path);
    bool ExtractRemotePkg(const std::string &path, const std::string sfo_path, const std::string param_json_path, const std::string icon_path);
    std::string GetRemotePkgTitle(RemoteClient *client, const std::string &path, pkg_header *header);

    // A PS5 package starts with an FIH header; the CNT header that carries the
    // content id lives at fih.embedded_cnt_offset, not at offset 0. These
    // resolve whichever layout a package file uses.
    bool ReadLocalPkgHeader(const std::string &path, pkg_header *header);
    // cnt_offset, when given, receives the offset the CNT header was read from.
    bool ReadRemotePkgHeader(RemoteClient *client, const std::string &path, pkg_header *header,
                             uint64_t *cnt_offset = nullptr);
    std::string GetLocalPkgTitle(const std::string &path, pkg_header *header);
    ArchivePkgInstallData *GetArchivePkgInstallData(const std::string &hash);
    // Take a reference for the lifetime of an HTTP stream so cleanup cannot
    // delete the blocks while they are being read.
    ArchivePkgInstallData *AcquireArchivePkgInstallData(const std::string &hash);
    void ReleaseArchivePkgInstallData(ArchivePkgInstallData *pkg_data);
    void AddArchivePkgInstallData(const std::string &hash, ArchivePkgInstallData *pkg_data);
    void RemoveArchivePkgInstallData(const std::string &hash);
    bool InstallArchivePkg(const std::string &path, ArchivePkgInstallData* pkg_data, bool bg = false);
    SplitPkgInstallData *GetSplitPkgInstallData(const std::string &hash);
    SplitPkgInstallData *AcquireSplitPkgInstallData(const std::string &hash);
    void ReleaseSplitPkgInstallData(SplitPkgInstallData *pkg_data);
    void AddSplitPkgInstallData(const std::string &hash, SplitPkgInstallData *pkg_data);
    void RemoveSplitPkgInstallData(const std::string &hash);
    bool InstallSplitPkg(const std::string &path, SplitPkgInstallData* pkg_data, bool bg = false);

    // Unblocks an install that is waiting on its stream; the worker then
    // unwinds through its normal cancel path.
    void CancelInstalls();
    void CancelInstall(uint64_t activity_id);
    bool IsDirectPackageInstallerEnabled();
    int StartDirectPackageInstaller();
    int InstallWithDirectPackageInstaller(const std::string &url, const std::string &content_name = "", const std::string &icon_url = "");
    std::string EzRemoteServerVersion();
    int StartEzRemoteServer();
    std::string StoreBgInstallHostData(RemoteSettings *remote_settings, const std::string &path, uint64_t size);
    // Same for a file host resolved from a URL: no site profile exists, so the
    // fields are passed explicitly. Returns the /bg_install hash, "" on failure.
    std::string StoreFileHostBgData(const std::string &hash, const std::string &host,
                                    const std::string &path, uint64_t size, const std::string &referer);
    RemoteClient *GetRemoteClient(int site_idx);
    RemoteClient *GetRemoteClient(RemoteSettings *settings);
}
