/*
 * This file is part of the mediacat project.
 * Copyright 2026 Edward V. Emelianov <edward.emelianoff@gmail.com>.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <curl/curl.h>
#include <fts.h>
#include <libxml/parser.h>
#include <magic.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <usefull_macros.h>

#ifdef USE_TMDB
#include <curl/curl.h>
#endif

#include "extractors.h"
#include "db.h"

/* Command-line options */
static int scan_all_archives = 0;
static int show_dups = 0;

static char *list_filter = NULL;
static char *db_path = "mediacat.db";
static char *scan_dir = NULL;
static char *disk_label = NULL;
static char *host_name = NULL;
static char *search_query = NULL;
static char **merge_dbs = NULL;
static char *export_file = NULL;

#ifdef USE_TMDB
static char *tmdb_api_key = NULL;
static char *proxy_url = NULL;
#endif

static magic_t magic_cookie = NULL;

static sl_option_t opts[] = {
    {"all",     NO_ARGS,  NULL, 'a', arg_none,   APTR(&scan_all_archives), "scan all archives (not only book/книг paths)"},
    {"db",      NEED_ARG, NULL, 'd', arg_string, APTR(&db_path),           "path to master SQLite database (default: mediacat.db)"},
    {"export",  NEED_ARG, NULL, 'e', arg_string, APTR(&export_file),       "export escaped duplicate file paths to text file"},
    {"scan",    NEED_ARG, NULL, 's', arg_string, APTR(&scan_dir),          "directory path to scan"},
    {"label",   NEED_ARG, NULL, 'l', arg_string, APTR(&disk_label),        "disk label / volume name"},
    {"list",    OPT_ARG,  NULL, 'L', arg_string, APTR(&list_filter),       "list database contents (optional: audio, video, books)"},
    {"host",    NEED_ARG, NULL, 'H', arg_string, APTR(&host_name),         "machine hostname (default: current hostname)"},
#ifdef USE_TMDB
    {"tmdb",    NEED_ARG, NULL, 'k', arg_string, APTR(&tmdb_api_key),      "TMDB API v3 key for online movie matching"},
    {"proxy",   NEED_ARG, NULL, 'p', arg_string, APTR(&proxy_url),         "proxy URL for TMDB (e.g. socks5h://127.0.0.1:1080)"},
#endif
    {"merge",   MULT_PAR, NULL, 'm', arg_string, APTR(&merge_dbs),         "merge external .db file into master database (repeatable)"},
    {"find",    NEED_ARG, NULL, 'f', arg_string, APTR(&search_query),      "search media by title, author or filename"},
    {"dups",    NO_ARGS,  NULL, 'D', arg_none,   APTR(&show_dups),         "find exact and offline/online movie duplicates"},
    end_option
};

/**
 * @brief has_ext_in - check file's suffix exists in list
 * @param ext  - suffix
 * @param list - list
 * @return
 */
static bool has_ext_in(const char *ext, const char **list){
    if(!ext) return false;
    for(int i = 0; list[i]; ++i){
        if(strcasecmp(ext, list[i]) == 0) return true;
    }
    return false;
}

// return `true` if path includes `book` text
static bool path_looks_like_books(const char *path){
    return (strcasestr(path, "book") || strcasestr(path, "книг") || strcasestr(path, "����"));
}

// archived record
typedef struct {
    db_ctx_t *db;           // database
    const char *host;       // hostname
    const char *label;      // storage label
    const char *rel_path;   // relative path
    const char *filename;   // name of file
    uint64_t size;          // size of file
    int64_t mtime;          // modification time
    const char *hash;       // partial hash
    int count;              // total amount of records extracted(for archives)
} arch_cb_ctx_t;

/**
 * @brief on_archive_book_cb - callback for extracting books from archive
 * @param inner_name - utf8 path name
 * @param meta - book's metadata
 * @param udata - `arch_cb_ctx_t` record
 */
static void on_archive_book_cb(const char *inner_name, const book_meta_t *meta, void *udata){
    arch_cb_ctx_t *c = (arch_cb_ctx_t*)udata;
    media_info_t info = {0};
    info.type = MEDIA_BOOK;
    strncpy(info.partial_hash, c->hash, 64);
    info.book = *meta;
    if(db_insert_media(c->db, c->host, c->label, c->rel_path, c->filename,
                        inner_name, c->size, c->mtime, &info))
        ++c->count;
}

// check mime type by prefix
static bool mime_starts_with(const char *mime, const char *prefix){
    return (mime && strncmp(mime, prefix, strlen(prefix)) == 0);
}

/**
 * @brief run_scan - scan storage
 * @param db       - database file
 * @param root_dir - directory to scan
 * @param host     - hostname
 * @param label    - storage label
 */
static void run_scan(db_ctx_t *db, const char *root_dir, const char *host, const char *label){
    static const char *audio_exts[] = {"mp3", "ogg", "flac", "ape", "m4a", "opus", NULL};
    static const char *video_exts[] = {"mkv", "mp4", "avi", "mov", "wmv", "ts", "m4v", NULL};
    static const char *book_exts[]  = {"fb2", "epub", "pdf", "odt", "doc", "djvu", "txt", NULL};
    static const char *arch_exts[]  = {"zip", "7z", "gz", "tar", "tgz", "rar", NULL};

    char *paths[2] = {(char*)root_dir, NULL};
    FTS *ftsp = fts_open(paths, FTS_PHYSICAL | FTS_NOCHDIR, NULL);
    if(!ftsp) ERR("fts_open(%s)", root_dir);

    db_begin_scan(db);

    size_t root_len = strlen(root_dir);
    while(root_len > 1 && root_dir[root_len - 1] == '/') --root_len;

    FTSENT *ent;
    uint64_t total_indexed = 0;

    while((ent = fts_read(ftsp)) != NULL){
        if(ent->fts_info != FTS_F) continue;
        const char *fullpath = ent->fts_path;
        const char *fname = ent->fts_name;
        const char *dot = strrchr(fname, '.');
        if(!dot) continue;
        const char *ext = dot + 1;

        const char *rel = fullpath + root_len;
        while(*rel == '/') ++rel;

        uint64_t fsize = (uint64_t)ent->fts_statp->st_size;
        int64_t mtime = (int64_t)ent->fts_statp->st_mtime;

        // Skip reading/hashing/parsing if file size and mtime haven't changed
        if(db_touch_if_unchanged(db, host, label, rel, fsize, mtime)){
            ++total_indexed;
            if(total_indexed % 250 == 0){
                printf("\rTotal indexed: %lu...", (unsigned long)total_indexed);
                fflush(stdout);
            }
            continue;
        }

        int is_aud  = has_ext_in(ext, audio_exts);
        int is_vid  = !is_aud && has_ext_in(ext, video_exts);
        int is_book = !is_aud && !is_vid && has_ext_in(ext, book_exts);
        int is_arc  = !is_aud && !is_vid && !is_book && has_ext_in(ext, arch_exts);

        if(!is_aud && !is_vid && !is_book && !is_arc) continue;
        if(is_arc && !scan_all_archives && !path_looks_like_books(fullpath)) continue;

        const char *mime = NULL;
        if(!is_vid || strcasecmp(ext, "ts") == 0){
            mime = magic_file(magic_cookie, fullpath);
            if(!mime || strcmp(mime, "inode/x-empty") == 0) continue;
            // Allow text/plain only for .txt books
            if(mime_starts_with(mime, "text/") && !is_book){
                continue;
            }
        }

        if(is_aud &&
                (mime_starts_with(mime, "audio/") || strcmp(mime, "application/ogg") == 0 ||
                strcmp(mime, "application/octet-stream") == 0)){
            media_info_t info = { .type = MEDIA_AUDIO };
            if(extract_audio_meta(fullpath, &info.audio)){
                calc_partial_hash(fullpath, fsize, info.partial_hash);
                if(db_insert_media(db, host, label, rel, fname, "", fsize, mtime, &info))
                    ++total_indexed;
            }
            free_media_info(&info);
        } else if(is_vid || (mime &&
                   (mime_starts_with(mime, "video/") || strcmp(mime, "application/octet-stream") == 0 ||
                    strcmp(mime, "application/x-matroska") == 0 || strcmp(mime, "video/MP2T") == 0))){
            media_info_t info = { .type = MEDIA_VIDEO };
            if(
#ifdef USE_TMDB
                extract_video_meta(fullpath, fname, tmdb_api_key, proxy_url, &info.video)
#else
                extract_video_meta(fullpath, fname, &info.video)
#endif
                ){
                calc_partial_hash(fullpath, fsize, info.partial_hash);
                if(db_insert_media(db, host, label, rel, fname, "", fsize, mtime, &info))
                    ++total_indexed;
            }
            free_media_info(&info);
        } else if(is_book && !mime_starts_with(mime, "video/") && !mime_starts_with(mime, "audio/")){
            media_info_t info = { .type = MEDIA_BOOK };
            calc_partial_hash(fullpath, fsize, info.partial_hash);
            extract_book_from_file(fullpath, ext, &info.book);
            if(!info.book.title) info.book.title = strdup(fname);
            if(db_insert_media(db, host, label, rel, fname, "", fsize, mtime, &info))
                ++total_indexed;
            free_media_info(&info);
        } else if(is_arc &&
             (mime_starts_with(mime, "application/zip") || mime_starts_with(mime, "application/x-7z") ||
              mime_starts_with(mime, "application/gzip") || mime_starts_with(mime, "application/x-gzip") ||
              mime_starts_with(mime, "application/x-tar") || mime_starts_with(mime, "application/x-rar") ||
              mime_starts_with(mime, "application/vnd.rar") || strcmp(mime, "application/octet-stream") == 0)){
            char hash[65] = {0};
            calc_partial_hash(fullpath, fsize, hash);
            arch_cb_ctx_t ctx = {
                .db = db, .host = host, .label = label, .rel_path = rel,
                .filename = fname, .size = fsize, .mtime = mtime, .hash = hash
            };
            if(extract_books_from_archive(fullpath, on_archive_book_cb, &ctx))
                total_indexed += (uint64_t)ctx.count;
        }

        if(total_indexed && (total_indexed % 250 == 0)){
            printf("\rTotal indexed: %lu...", (unsigned long)total_indexed);
            fflush(stdout);
        }
    }
    fts_close(ftsp);

    int deleted = db_prune_scan(db, host, label);
    green("\nReady! Added/refreshed: %lu | Deleted old records: %d\n",
          (unsigned long)total_indexed, deleted);
}

int main(int argc, char **argv){
    sl_init();
    sl_parseargs(&argc, &argv, opts);

    if(!scan_dir && !merge_dbs && !search_query && !show_dups && !export_file && !list_filter){
        sl_showhelp(-1, opts);
        return 1;
    }
#ifdef USE_TMDB
    curl_global_init(CURL_GLOBAL_DEFAULT);
#endif
    xmlInitParser();

    db_ctx_t *db = db_open(db_path);
    if(!db) ERRX("Can't open database %s", db_path);

    if(scan_dir){
        char hbuf[256] = "unknown";

        magic_cookie = magic_open(MAGIC_MIME_TYPE | MAGIC_SYMLINK);
        if(!magic_cookie || magic_load(magic_cookie, NULL) != 0)
            ERRX("Failed to initialize libmagic");

        if(!host_name){
            gethostname(hbuf, sizeof(hbuf) - 1);
            host_name = hbuf;
        }
        if(!disk_label) ERRX("Point disk label when scanning (-l / --label)");
        green("Scanning %s (host: %s, label: %s)...\n", scan_dir, host_name, disk_label);
        run_scan(db, scan_dir, host_name, disk_label);

        magic_close(magic_cookie);
        magic_cookie = NULL;
    }

    if(merge_dbs){
        for(int i = 0; merge_dbs[i]; ++i){
            db_merge(db, merge_dbs[i]);
            FREE(merge_dbs[i]);
        }
        FREE(merge_dbs);
    }

    if(search_query) db_search(db, search_query);
    if(show_dups || export_file) db_find_duplicates(db, export_file);

    if(list_filter){
        printf("f: %s\n", list_filter);
        if(0 == strcmp(list_filter, "1")){ // no arguments or user adds space after '--list' or '-L'
            FREE(list_filter);
            list_filter = strdup(argc ? argv[0] : "all");
        }
        db_list(db, list_filter);
        FREE(list_filter);
    }

    db_close(db);
    xmlCleanupParser();
#ifdef USE_TMDB
    curl_global_cleanup();
#endif
    return 0;
}
