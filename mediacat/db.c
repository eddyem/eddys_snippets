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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <usefull_macros.h>
#include <wchar.h>
#include <wctype.h>

#include "db.h"

static const char *SCHEMA_SQL =
    "PRAGMA journal_mode = WAL;"
    "PRAGMA synchronous = NORMAL;"
    "CREATE TABLE IF NOT EXISTS files ("
    "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
    "  host TEXT NOT NULL,"
    "  disk_label TEXT NOT NULL,"
    "  rel_path TEXT NOT NULL,"
    "  filename TEXT NOT NULL,"
    "  inner_path TEXT DEFAULT '',"
    "  media_type INTEGER NOT NULL,"
    "  size INTEGER NOT NULL,"
    "  mtime INTEGER NOT NULL,"
    "  partial_hash TEXT,"
    "  title TEXT,"
    "  orig_title TEXT,"
    "  artist_author TEXT,"
    "  album TEXT,"
    "  year INTEGER DEFAULT 0,"
    "  duration_sec INTEGER DEFAULT 0,"
    "  tmdb_id INTEGER DEFAULT 0,"
    "  isbn TEXT,"
    "  scan_token INTEGER DEFAULT 0,"
    "  UNIQUE(host, disk_label, rel_path, inner_path)"
    ");"
    "CREATE INDEX IF NOT EXISTS idx_hash ON files(size, partial_hash);"
    "CREATE INDEX IF NOT EXISTS idx_tmdb ON files(tmdb_id) WHERE tmdb_id > 0;"
    "CREATE INDEX IF NOT EXISTS idx_dur ON files(media_type, duration_sec) WHERE media_type = 2;"
    "CREATE INDEX IF NOT EXISTS idx_audio ON files(media_type, artist_author, title) WHERE media_type = 1;"
    "CREATE INDEX IF NOT EXISTS idx_title ON files(title);"
    "CREATE INDEX IF NOT EXISTS idx_orig_title ON files(orig_title);";

static const char *TOUCH_SQL =
    "UPDATE files SET scan_token = ?1 "
    "WHERE host = ?2 AND disk_label = ?3 AND rel_path = ?4 AND size = ?5 AND mtime = ?6;";


static const char *INSERT_SQL =
    "INSERT OR REPLACE INTO files ("
    "  host, disk_label, rel_path, filename, inner_path, media_type,"
    "  size, mtime, partial_hash, title, orig_title, artist_author,"
    "  album, year, duration_sec, tmdb_id, isbn, scan_token"
    ") VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);";


/**
 * @brief utf8_nocase_collation - callback for UTF8 SQL nocase string compare
 * @param udp  - not used
 * @param len1 - length of str1
 * @param str1 - first string
 * @param len2 - length of str2
 * @param str2 - second string
 * @return -1/0/1 depending of string's comparing
 */
static int utf8_nocase_collation(void _U_ *udp, int len1, const void *str1, int len2, const void *str2){
    const char *s1 = (const char*)str1;
    const char *s2 = (const char*)str2;
    mbstate_t st1 = {0}, st2 = {0};
    size_t i1 = 0, i2 = 0;

    while(i1 < (size_t)len1 && i2 < (size_t)len2){
        wchar_t wc1 = 0, wc2 = 0;
        size_t r1 = mbrtowc(&wc1, s1 + i1, (size_t)len1 - i1, &st1);
        size_t r2 = mbrtowc(&wc2, s2 + i2, (size_t)len2 - i2, &st2);
        if(r1 == (size_t)-1 || r1 == (size_t)-2){ wc1 = (unsigned char)s1[i1]; r1 = 1; memset(&st1, 0, sizeof(st1)); }
        if(r2 == (size_t)-1 || r2 == (size_t)-2){ wc2 = (unsigned char)s2[i2]; r2 = 1; memset(&st2, 0, sizeof(st2)); }
        if(r1 == 0) break;
        if(r2 == 0) break;

        wint_t lc1 = towlower((wint_t)wc1);
        wint_t lc2 = towlower((wint_t)wc2);
        if(lc1 != lc2) return (lc1 < lc2) ? -1 : 1;

        i1 += r1;
        i2 += r2;
    }
    if(i1 < (size_t)len1) return 1;
    if(i2 < (size_t)len2) return -1;
    return 0;
}

/**
 * @brief print_escaped_path - escape spaces, shell metacharacters, and control/invalid bytes for safe Linux paths
 * @param fp - file pointer
 * @param s  - output file to print escaped file name
 */
static void print_escaped_path(FILE *fp, const char *s){
    if(!fp || !s) return;
    static const char *shell_specials = " \t\"'\\$`!*?(){}<>|;&~#";
    for(const unsigned char *p = (const unsigned char*)s; *p; ++p){
        unsigned char c = *p;
        if(c == '\n'){
            fputs("\\n", fp);
        } else if(c == '\r'){
            fputs("\\r", fp);
        } else if(c < 0x20 || c == 0x7f){
            fprintf(fp, "\\x%02x", c);
        } else if(strchr(shell_specials, (char)c) != NULL){
            fputc('\\', fp);
            fputc((char)c, fp);
        } else {
            fputc((char)c, fp);
        }
    }
}

/**
 * @brief export_dup_entry - export duplicated entry into file
 * @param fp         - file pointer
 * @param is_first   - ==true for first (saved) entry
 * @param host       - host name
 * @param disk       - storage label
 * @param rel_path   - relative path
 * @param inner_path - inner path (for archives)
 * @param extra_info - additional text (printed as comment)
 */
static void export_dup_entry(FILE *fp, bool is_first, const char *host, const char *disk,
                             const char *rel_path, const char *inner_path, const char *extra_info){
    if(!fp) return;
    if(is_first){
        fprintf(fp, "# KEEP (%s): %s:%s/", extra_info ? extra_info : "primary", host, disk);
        print_escaped_path(fp, rel_path);
        if(inner_path && *inner_path){
            fputs(" -> ", fp);
            print_escaped_path(fp, inner_path);
        }
        fputc('\n', fp);
    } else {
        if(inner_path && *inner_path){
            /* Archive member cannot be deleted directly as a standalone file */
            fprintf(fp, "# ARCHIVE_DUP (%s): %s:%s/", extra_info ? extra_info : "dup", host, disk);
            print_escaped_path(fp, rel_path);
            fputs(" -> ", fp);
            print_escaped_path(fp, inner_path);
            fputc('\n', fp);
        } else {
            fprintf(fp, "%s:%s/", host, disk);
            print_escaped_path(fp, rel_path);
            if(extra_info && *extra_info) fprintf(fp, "  # %s", extra_info);
            fputc('\n', fp);
        }
    }
}

/**
 * @brief db_open - open database
 * @param db_path - path
 * @return DB struct
 */
db_ctx_t *db_open(const char *db_path){
    db_ctx_t *db = MALLOC(db_ctx_t, 1);
    if(sqlite3_open(db_path, &db->conn) != SQLITE_OK)
        ERRX("sqlite3_open(%s): %s", db_path, sqlite3_errmsg(db->conn));

    sqlite3_create_collation(db->conn, "UTF8_NOCASE", SQLITE_UTF8, NULL, utf8_nocase_collation);

    char *err = NULL;
    if(sqlite3_exec(db->conn, SCHEMA_SQL, NULL, NULL, &err) != SQLITE_OK){
        WARNX("SQLite schema error: %s", err);
        sqlite3_free(err);
        sqlite3_close(db->conn);
        FREE(db);
        return NULL;
    }
    if(sqlite3_prepare_v2(db->conn, INSERT_SQL, -1, &db->stmt_insert, NULL) != SQLITE_OK)
        ERRX("sqlite3_prepare_v2: %s", sqlite3_errmsg(db->conn));

    if(sqlite3_prepare_v2(db->conn, TOUCH_SQL, -1, &db->stmt_touch, NULL) != SQLITE_OK)
        ERRX("sqlite3_prepare_v2(touch): %s", sqlite3_errmsg(db->conn));

    sqlite3_exec(db->conn, "BEGIN TRANSACTION;", NULL, NULL, NULL);
    return db;
}

/**
 * @brief db_close - close database
 * @param db - DB struct
 */
void db_close(db_ctx_t *db){
    if(!db) return;
    if(db->conn){
        sqlite3_exec(db->conn, "COMMIT;", NULL, NULL, NULL);
        if(db->stmt_insert) sqlite3_finalize(db->stmt_insert);
        if(db->stmt_touch) sqlite3_finalize(db->stmt_touch);
        sqlite3_close(db->conn);
    }
    FREE(db);
}

/**
 * @brief db_begin_scan - start DB scan
 * @param db - DB struct
 */
void db_begin_scan(db_ctx_t *db){
    db->scan_token = (int64_t)time(NULL);
    if(db->scan_token <= 0) db->scan_token = 1;
}

/**
 * @brief db_prune_scan - delete duplicated
 * @param db         - DB struct
 * @param host       - host
 * @param disk_label - storage label
 * @return amount of deleted records
 */
int db_prune_scan(db_ctx_t *db, const char *host, const char *disk_label){
    if(!db->scan_token) return 0;
    sqlite3_exec(db->conn, "COMMIT; BEGIN TRANSACTION;", NULL, NULL, NULL);
    db->pending_tx = 0;

    const char *sql = "DELETE FROM files WHERE host = ?1 AND disk_label = ?2 AND scan_token != ?3;";
    sqlite3_stmt *st = NULL;
    if(sqlite3_prepare_v2(db->conn, sql, -1, &st, NULL) != SQLITE_OK) return 0;
    sqlite3_bind_text(st, 1, host, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, disk_label, -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)db->scan_token);

    int deleted = 0;
    if(sqlite3_step(st) == SQLITE_DONE)
        deleted = sqlite3_changes(db->conn);
    sqlite3_finalize(st);
    return deleted;
}

static void bind_str_or_null(sqlite3_stmt *st, int idx, const char *val){
    if(val && *val) sqlite3_bind_text(st, idx, val, -1, SQLITE_TRANSIENT);
    else sqlite3_bind_null(st, idx);
}

/**
 * @brief db_insert_media - insert media into database
 * @param db         - DB struct
 * @param host       - host
 * @param disk_label - storage label
 * @param rel_path   - relative path
 * @param filename   - file name
 * @param inner_path - inner (for archives) file name
 * @param size       - file size
 * @param mtime      - modification time
 * @param info       - media information
 * @return false if failed
 */
bool db_insert_media(db_ctx_t *db, const char *host, const char *disk_label,
                    const char *rel_path, const char *filename, const char *inner_path,
                    uint64_t size, int64_t mtime, const media_info_t *info){
    sqlite3_stmt *st = db->stmt_insert;
    sqlite3_reset(st);
    sqlite3_clear_bindings(st);

    sqlite3_bind_text(st, 1, host, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, disk_label, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, rel_path, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 4, filename, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 5, inner_path ? inner_path : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st,  6, (int)info->type);
    sqlite3_bind_int64(st, 7, (sqlite3_int64)size);
    sqlite3_bind_int64(st, 8, (sqlite3_int64)mtime);
    bind_str_or_null(st, 9, info->partial_hash);

    if(info->type == MEDIA_AUDIO){
        bind_str_or_null(st, 10, info->audio.title);
        sqlite3_bind_null(st, 11);
        bind_str_or_null(st, 12, info->audio.artist);
        bind_str_or_null(st, 13, info->audio.album);
        sqlite3_bind_int(st, 14, info->audio.year);
        sqlite3_bind_int(st, 15, info->audio.duration_sec);
        sqlite3_bind_int(st, 16, 0);
        sqlite3_bind_null(st, 17);
    } else if(info->type == MEDIA_VIDEO){
        const char *t = info->video.ru_title ? info->video.ru_title : info->video.clean_title;
        bind_str_or_null(st, 10, t);
        bind_str_or_null(st, 11, info->video.orig_title);
        sqlite3_bind_null(st, 12);
        sqlite3_bind_null(st, 13);
        sqlite3_bind_int(st, 14, info->video.year);
        sqlite3_bind_int(st, 15, info->video.duration_sec);
        sqlite3_bind_int(st, 16, info->video.tmdb_id);
        sqlite3_bind_null(st, 17);
    } else if(info->type == MEDIA_BOOK){
        bind_str_or_null(st, 10, info->book.title);
        sqlite3_bind_null(st, 11);
        bind_str_or_null(st, 12, info->book.author);
        sqlite3_bind_null(st, 13);
        sqlite3_bind_int(st, 14, info->book.year);
        sqlite3_bind_int(st, 15, 0);
        sqlite3_bind_int(st, 16, 0);
        bind_str_or_null(st, 17, info->book.isbn);
    }
    sqlite3_bind_int64(st, 18, (sqlite3_int64)db->scan_token);

    int rc = sqlite3_step(st);
    if(rc != SQLITE_DONE){
        WARNX("SQLite insert failed for %s: %s", rel_path, sqlite3_errmsg(db->conn));
        return false;
    }
    if(++db->pending_tx >= 500){
        sqlite3_exec(db->conn, "COMMIT; BEGIN TRANSACTION;", NULL, NULL, NULL);
        db->pending_tx = 0;
    }
    return true;
}

/**
 * @brief db_merge - merge databases
 * @param db          - DB struct
 * @param src_db_path - target DB path
 * @return false if failed
 */
bool db_merge(db_ctx_t *db, const char *src_db_path){
    sqlite3_exec(db->conn, "COMMIT;", NULL, NULL, NULL);
    db->pending_tx = 0;

    sqlite3_stmt *st = NULL;
    if(sqlite3_prepare_v2(db->conn, "ATTACH DATABASE ?1 AS ext;", -1, &st, NULL) != SQLITE_OK){
        WARNX("Failed to prepare ATTACH: %s", sqlite3_errmsg(db->conn));
        sqlite3_exec(db->conn, "BEGIN TRANSACTION;", NULL, NULL, NULL);
        return false;
    }
    sqlite3_bind_text(st, 1, src_db_path, -1, SQLITE_STATIC);
    int rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if(rc != SQLITE_DONE){
        WARNX("ATTACH DATABASE '%s' failed: %s", src_db_path, sqlite3_errmsg(db->conn));
        sqlite3_exec(db->conn, "BEGIN TRANSACTION;", NULL, NULL, NULL);
        return false;
    }

    char *err = NULL;
    const char *merge_sql =
        "BEGIN TRANSACTION;"
        "DELETE FROM main.files WHERE EXISTS ("
        "  SELECT 1 FROM ext.files e WHERE e.host = main.files.host AND e.disk_label = main.files.disk_label"
        ");"
        "INSERT INTO main.files ("
        "  host, disk_label, rel_path, filename, inner_path, media_type,"
        "  size, mtime, partial_hash, title, orig_title, artist_author,"
        "  album, year, duration_sec, tmdb_id, isbn, scan_token"
        ") SELECT "
        "  host, disk_label, rel_path, filename, inner_path, media_type,"
        "  size, mtime, partial_hash, title, orig_title, artist_author,"
        "  album, year, duration_sec, tmdb_id, isbn, scan_token "
        "FROM ext.files;"
        "COMMIT;";

    if(sqlite3_exec(db->conn, merge_sql, NULL, NULL, &err) != SQLITE_OK){
        WARNX("Merge failed: %s", err);
        sqlite3_free(err);
        sqlite3_exec(db->conn, "ROLLBACK;", NULL, NULL, NULL);
        sqlite3_exec(db->conn, "DETACH DATABASE ext;", NULL, NULL, NULL);
        sqlite3_exec(db->conn, "BEGIN TRANSACTION;", NULL, NULL, NULL);
        return FALSE;
    }
    int merged_rows = sqlite3_changes(db->conn);
    sqlite3_exec(db->conn, "DETACH DATABASE ext;", NULL, NULL, NULL);
    sqlite3_exec(db->conn, "BEGIN TRANSACTION;", NULL, NULL, NULL);
    green("Merging with %s is over. Moved %d records\n", src_db_path, merged_rows);
    return true;
}

/**
 * @brief db_search - search entry in DB
 * @param db    - DB struct
 * @param query - text to search
 */
void db_search(db_ctx_t *db, const char *query){
    const char *sql =
        "SELECT host, disk_label, rel_path, inner_path, title, orig_title, artist_author, year, duration_sec, tmdb_id "
        "FROM files WHERE filename LIKE ?1 OR title LIKE ?1 OR orig_title LIKE ?1 OR artist_author LIKE ?1 "
        "ORDER BY tmdb_id DESC, title ASC LIMIT 100;";
    sqlite3_stmt *st = NULL;
    if(sqlite3_prepare_v2(db->conn, sql, -1, &st, NULL) != SQLITE_OK) return;
    char pat[512];
    snprintf(pat, sizeof(pat), "%%%s%%", query);
    sqlite3_bind_text(st, 1, pat, -1, SQLITE_STATIC);
    int count = 0;
    while(sqlite3_step(st) == SQLITE_ROW){
        ++count;
        const char *host = (const char*)sqlite3_column_text(st, 0);
        const char *disk = (const char*)sqlite3_column_text(st, 1);
        const char *path = (const char*)sqlite3_column_text(st, 2);
        const char *inner = (const char*)sqlite3_column_text(st, 3);
        const char *title = (const char*)sqlite3_column_text(st, 4);
        const char *orig = (const char*)sqlite3_column_text(st, 5);
        const char *auth = (const char*)sqlite3_column_text(st, 6);
        int year = sqlite3_column_int(st, 7);
        int dur = sqlite3_column_int(st, 8);
        int tmdb = sqlite3_column_int(st, 9);
        green("[%s:%s] ", host, disk);
        printf("%s%s%s\n", path, (inner && *inner) ? " -> " : "", inner ? inner : "");
        printf(" Title: %s | Orig: %s | Author/Artist: %s | Year: %d | Dur: %ds | TMDB: %d\n",
               title ? title : "-", orig ? orig : "-", auth ? auth : "-", year, dur, tmdb);
    }
    if(!count) WARNX("Nothing found by request: '%s'", query);
    sqlite3_finalize(st);
}

/**
 * @brief db_list - list database
 * @param db          - DB struct
 * @param type_filter - media type to list
 */
void db_list(db_ctx_t *db, const char *type_filter){
    int mtype = 0; // 0 = all, 1 = audio, 2 = video, 3 = book
    if(type_filter && *type_filter){
        if(strcasecmp(type_filter, "audio") == 0 || strcasecmp(type_filter, "music") == 0){
            mtype = MEDIA_AUDIO;
        } else if(strcasecmp(type_filter, "video") == 0 || strcasecmp(type_filter, "movies") == 0){
            mtype = MEDIA_VIDEO;
        } else if(strcasecmp(type_filter, "book") == 0 || strcasecmp(type_filter, "books") == 0){
            mtype = MEDIA_BOOK;
        } else if(strcasecmp(type_filter, "all") != 0){
            WARNX("Unknown media type '%s' (expected: audio, video, books, all)", type_filter);
            return;
        }
    }

    const char *sql =
        "SELECT host, disk_label, rel_path, inner_path, media_type, size, "
        "       title, orig_title, artist_author, album, year, duration_sec, tmdb_id, isbn "
        "FROM files "
        "WHERE (?1 = 0 OR media_type = ?1) "
        "ORDER BY host ASC, disk_label ASC, rel_path ASC, inner_path ASC;";

    sqlite3_stmt *st = NULL;
    if(sqlite3_prepare_v2(db->conn, sql, -1, &st, NULL) != SQLITE_OK) return;
    sqlite3_bind_int(st, 1, mtype);

    uint64_t count = 0;
    while(sqlite3_step(st) == SQLITE_ROW){
        ++count;
        const char *host  = (const char*)sqlite3_column_text(st, 0);
        const char *disk  = (const char*)sqlite3_column_text(st, 1);
        const char *path  = (const char*)sqlite3_column_text(st, 2);
        const char *inner = (const char*)sqlite3_column_text(st, 3);
        int type          = sqlite3_column_int(st, 4);
        sqlite3_int64 sz  = sqlite3_column_int64(st, 5);
        const char *title = (const char*)sqlite3_column_text(st, 6);
        const char *orig  = (const char*)sqlite3_column_text(st, 7);
        const char *auth  = (const char*)sqlite3_column_text(st, 8);
        const char *album = (const char*)sqlite3_column_text(st, 9);
        int year          = sqlite3_column_int(st, 10);
        int dur           = sqlite3_column_int(st, 11);
        int tmdb          = sqlite3_column_int(st, 12);
        const char *isbn  = (const char*)sqlite3_column_text(st, 13);

        const char *tag = (type == MEDIA_AUDIO) ? "AUDIO" : (type == MEDIA_VIDEO) ? "VIDEO" : "BOOK";
        green("[%s] %s:%s/", tag, host, disk);
        printf("%s%s%s (%.2f MB)\n", path, (inner && *inner) ? " -> " : "",
               inner ? inner : "", sz / (1024.0 * 1024.0));

        if(type == MEDIA_AUDIO){
            printf("    %s - %s | Album: %s | Year: %d | Dur: %d:%02d\n",
                   auth ? auth : "Unknown Artist", title ? title : "-",
                   album ? album : "-", year, dur / 60, dur % 60);
        } else if(type == MEDIA_VIDEO){
            printf("    Title: %s | Orig: %s | Year: %d | Dur: %d:%02d | TMDB: %d\n",
                   title ? title : "-", orig ? orig : "-", year, dur / 60, dur % 60, tmdb);
        } else if(type == MEDIA_BOOK){
            printf("    Title: %s | Author: %s | Year: %d | ISBN: %s\n",
                   title ? title : "-", auth ? auth : "-", year, isbn ? isbn : "-");
        }
    }
    sqlite3_finalize(st);
    green("\nAmount of records shown: %lu\n", (unsigned long)count);
}

/**
 * @brief db_find_duplicates - find duplicated in DB
 * @param db          - DB struct
 * @param export_path - file to save output
 */
void db_find_duplicates(db_ctx_t *db, const char *export_path){
    FILE *efp = NULL;
    if(export_path){
        efp = fopen(export_path, "w");
        if(!efp) WARN("Cannot open export file %s", export_path);
        else fprintf(efp, "# mediacat duplicates export (shell-escaped paths)\n\n");
    }
    sqlite3_stmt *st = NULL;

    /* 1. Byte-identical copies (size + partial hash) */
    const char* sql_exact =
        "SELECT size, partial_hash, COUNT(*) as cnt FROM files "
        "WHERE partial_hash IS NOT NULL AND inner_path = '' "
        "GROUP BY size, partial_hash HAVING cnt > 1;";

    green("=== EXACT FILE COPIES (by size and hash) ===\n");
    if(efp) fprintf(efp, "### EXACT FILE COPIES ###\n");

    if(sqlite3_prepare_v2(db->conn, sql_exact, -1, &st, NULL) == SQLITE_OK){
        while(sqlite3_step(st) == SQLITE_ROW){
            sqlite3_int64 sz = sqlite3_column_int64(st, 0);
            const char* h = (const char*)sqlite3_column_text(st, 1);
            int cnt = sqlite3_column_int(st, 2);
            printf("\n[Exact copy x%d | %.2f MB | hash: %.12s...]\n", cnt, sz / (1024.0 * 1024.0), h);
            if(efp) fprintf(efp, "\n# Exact copy (%.2f MB, hash %.12s)\n", sz / (1024.0 * 1024.0), h);
            sqlite3_stmt *st2 = NULL;
            sqlite3_prepare_v2(db->conn,
                               "SELECT host, disk_label, rel_path FROM files WHERE size=? AND partial_hash=? AND inner_path='';",
                               -1, &st2, NULL);
            sqlite3_bind_int64(st2, 1, sz);
            sqlite3_bind_text(st2, 2, h, -1, SQLITE_STATIC);
            int idx = 0;
            while(sqlite3_step(st2) == SQLITE_ROW){
                const char* host = (const char*)sqlite3_column_text(st2, 0);
                const char* disk = (const char*)sqlite3_column_text(st2, 1);
                const char* rel = (const char*)sqlite3_column_text(st2, 2);
                printf(" -> %s:%s/%s\n", host, disk, rel);
                export_dup_entry(efp, idx == 0, host, disk, rel, "", "exact");
                ++idx;
            }
            sqlite3_finalize(st2);
        }
        sqlite3_finalize(st);
    }  else WARNX("SQL error: %s", sqlite3_errmsg(db->conn));

#ifdef USE_TMDB
    /* 2. Online-matched movies (same TMDB ID, any duration/language) */
    const char *sql_tmdb =
        "SELECT tmdb_id, MAX(title), MAX(orig_title), "
        "       COUNT(DISTINCT size || ':' || COALESCE(partial_hash, CAST(id AS TEXT))) AS cnt "
        "FROM files "
        "WHERE tmdb_id > 0 GROUP BY tmdb_id HAVING cnt > 1;";

    green("\n=== SAME TRACKS BY TMDB ID (different versions / languages / rips) ===\n");
    if(efp) fprintf(efp, "\n### SAME MOVIES BY TMDB ID ###\n");

    if(sqlite3_prepare_v2(db->conn, sql_tmdb, -1, &st, NULL) == SQLITE_OK){
        while(sqlite3_step(st) == SQLITE_ROW){
            int tid = sqlite3_column_int(st, 0);
            const char* t = (const char*)sqlite3_column_text(st, 1);
            const char* ot = (const char*)sqlite3_column_text(st, 2);
            int cnt = sqlite3_column_int(st, 3);
            printf("\n[TMDB #%d: %s / %s (x%d)]\n", tid, t ? t : "-", ot ? ot : "-", cnt);
            if(efp) fprintf(efp, "\n# TMDB #%d: %s / %s\n", tid, t ? t : "-", ot ? ot : "-");

            sqlite3_stmt *st2 = NULL;
            sqlite3_prepare_v2(db->conn,
                               "SELECT host, disk_label, rel_path, duration_sec, size FROM files "
                               "WHERE tmdb_id=? GROUP BY size, COALESCE(partial_hash, CAST(id AS TEXT)) ORDER BY size DESC;",
                               -1, &st2, NULL);
            sqlite3_bind_int(st2, 1, tid);
            int idx = 0;
            while(sqlite3_step(st2) == SQLITE_ROW){
                const char* host = (const char*)sqlite3_column_text(st2, 0);
                const char* disk = (const char*)sqlite3_column_text(st2, 1);
                const char* rel = (const char*)sqlite3_column_text(st2, 2);
                int dur = sqlite3_column_int(st2, 3);
                double mb = sqlite3_column_int64(st2, 4) / (1024.0 * 1024.0);
                char meta_note[64];
                snprintf(meta_note, sizeof(meta_note), "%d:%02d, %.1f MB", dur / 60, dur % 60, mb);
                printf(" -> [%s] %s:%s/%s\n", meta_note, host, disk, rel);
                export_dup_entry(efp, idx == 0, host, disk, rel, "", meta_note);
                ++idx;
            }
            sqlite3_finalize(st2);
        }
        sqlite3_finalize(st);
    } else WARNX("SQL error: %s", sqlite3_errmsg(db->conn));
#endif

    /* 3. Audio duplicates: same artist + title (case-insensitive) and duration (+-3s) */
    const char *sql_audio_dups =
        "SELECT TRIM(a.artist_author) COLLATE UTF8_NOCASE AS lart, "
        " TRIM(a.title) COLLATE UTF8_NOCASE AS ltit, "
        " a.host, a.disk_label, a.rel_path, a.duration_sec, a.size, a.album, "
        " b.host, b.disk_label, b.rel_path, b.duration_sec, b.size, b.album "
        " FROM files a JOIN files b ON a.id < b.id "
        " WHERE a.media_type = 1 AND b.media_type = 1 "
        " AND a.artist_author IS NOT NULL AND TRIM(a.artist_author) != '' "
        " AND a.title IS NOT NULL AND TRIM(a.title) != '' "
        " AND TRIM(a.artist_author) = TRIM(b.artist_author) COLLATE UTF8_NOCASE "
        " AND TRIM(a.title) = TRIM(b.title) COLLATE UTF8_NOCASE "
        " AND (a.duration_sec = 0 OR b.duration_sec = 0 OR ABS(a.duration_sec - b.duration_sec) <= 3) "
        " AND NOT (a.size = b.size AND a.partial_hash = b.partial_hash) "
        " ORDER BY lart ASC, ltit ASC LIMIT 500;";

    green("\n=== SAME TRACKS BY TAGS (author / title) AND DURATION (+-3s) ===\n");
    if(efp) fprintf(efp, "\n### AUDIO TRACKS WITH SAME METADATA & DURATION ###\n");

    if(sqlite3_prepare_v2(db->conn, sql_audio_dups, -1, &st, NULL) == SQLITE_OK){
        while(sqlite3_step(st) == SQLITE_ROW){
            const char* art = (const char*)sqlite3_column_text(st, 0);
            const char* tit = (const char*)sqlite3_column_text(st, 1);
            const char* ha = (const char*)sqlite3_column_text(st, 2);
            const char* da = (const char*)sqlite3_column_text(st, 3);
            const char* pa = (const char*)sqlite3_column_text(st, 4);
            int dura = sqlite3_column_int(st, 5);
            double mba = sqlite3_column_int64(st, 6) / (1024.0 * 1024.0);
            const char* alba = (const char*)sqlite3_column_text(st, 7);
            const char* hb = (const char*)sqlite3_column_text(st, 8);
            const char* db_l = (const char*)sqlite3_column_text(st, 9);
            const char* pb = (const char*)sqlite3_column_text(st, 10);
            int durb = sqlite3_column_int(st, 11);
            double mbb = sqlite3_column_int64(st, 12) / (1024.0 * 1024.0);
            const char* albb = (const char*)sqlite3_column_text(st, 13);
            printf("\n[Track: %s — %s]\n", art, tit);
            printf(" A: [%d:%02d | %.2f MB | album: %s] %s:%s/%s\n",
                   dura / 60, dura % 60, mba, alba ? alba : "-", ha, da, pa);
            printf(" B: [%d:%02d | %.2f MB | album: %s] %s:%s/%s\n",
                   durb / 60, durb % 60, mbb, albb ? albb : "-", hb, db_l, pb);
            if(efp){
                char na[64], nb[64];
                snprintf(na, sizeof(na), "%d:%02d, %.2f MB", dura / 60, dura % 60, mba);
                snprintf(nb, sizeof(nb), "%d:%02d, %.2f MB", durb / 60, durb % 60, mbb);
                fprintf(efp, "\n# Audio: %s - %s\n", art, tit);
                if(mba >= mbb){
                    export_dup_entry(efp, true, ha, da, pa, "", na);
                    export_dup_entry(efp, false, hb, db_l, pb, "", nb);
                } else {
                    export_dup_entry(efp, true, hb, db_l, pb, "", nb);
                    export_dup_entry(efp, false, ha, da, pa, "", na);
                }
            }
        }
        sqlite3_finalize(st);
    }  else WARNX("SQL error: %s", sqlite3_errmsg(db->conn));

    /* 4. Offline movie matching by duration (+-5%) and year */
    const char *sql_offline_vid =
        "SELECT a.host, a.disk_label, a.rel_path, a.duration_sec, a.size, a.year, a.title,"
        " b.host, b.disk_label, b.rel_path, b.duration_sec, b.size, b.year, b.title "
        " FROM files a JOIN files b ON a.id < b.id "
        " WHERE a.media_type = 2 AND b.media_type = 2 "
        " AND a.duration_sec > 1200 AND b.duration_sec > 1200 "
        " AND NOT (a.tmdb_id > 0 AND a.tmdb_id = b.tmdb_id) "
        " AND NOT (a.size = b.size AND a.partial_hash = b.partial_hash) "
        " AND ABS(a.duration_sec - b.duration_sec) <= (a.duration_sec * 0.05) "
        " AND (a.year = 0 OR b.year = 0 OR a.year = b.year) "
        " ORDER BY ABS(a.duration_sec - b.duration_sec) ASC LIMIT 200;";

    green("\n=== OFFLINE MOVIES BY DURATION (+-5%%) & YEAR ===\n");
    if(efp) fprintf(efp, "\n### OFFLINE MOVIES BY DURATION (+-5%%) & YEAR ###\n");

    if(sqlite3_prepare_v2(db->conn, sql_offline_vid, -1, &st, NULL) == SQLITE_OK){
        while(sqlite3_step(st) == SQLITE_ROW){
            const char* ha = (const char*)sqlite3_column_text(st, 0);
            const char* da = (const char*)sqlite3_column_text(st, 1);
            const char* pa = (const char*)sqlite3_column_text(st, 2);
            int dur_a = sqlite3_column_int(st, 3);
            double mb_a = sqlite3_column_int64(st, 4) / (1024.0 * 1024.0);
            int yr_a = sqlite3_column_int(st, 5);
            const char* t_a = (const char*)sqlite3_column_text(st, 6);
            const char* hb = (const char*)sqlite3_column_text(st, 7);
            const char* db_l = (const char*)sqlite3_column_text(st, 8);
            const char* pb = (const char*)sqlite3_column_text(st, 9);
            int dur_b = sqlite3_column_int(st, 10);
            double mb_b = sqlite3_column_int64(st, 11) / (1024.0 * 1024.0);
            int yr_b = sqlite3_column_int(st, 12);
            const char* t_b = (const char*)sqlite3_column_text(st, 13);
            double diff_pct = 100.0 * abs(dur_a - dur_b) / (double)dur_a;
            printf("\n[Duration difference: %.2f%% | Year: %d / %d]\n", diff_pct, yr_a, yr_b);
            printf(" A: [%d:%02d | %.1f MB | %s] %s:%s/%s\n",
                   dur_a / 60, dur_a % 60, mb_a, t_a ? t_a : "-", ha, da, pa);
            printf(" B: [%d:%02d | %.1f MB | %s] %s:%s/%s\n",
                   dur_b / 60, dur_b % 60, mb_b, t_b ? t_b : "-", hb, db_l, pb);
            if(efp){
                char na[64], nb[64];
                snprintf(na, sizeof(na), "%d:%02d, %.1f MB", dur_a / 60, dur_a % 60, mb_a);
                snprintf(nb, sizeof(nb), "%d:%02d, %.1f MB", dur_b / 60, dur_b % 60, mb_b);
                fprintf(efp, "\n# Offline movie candidate (diff %.2f%%): %s / %s\n",
                        diff_pct, t_a ? t_a : "-", t_b ? t_b : "-");
                if(mb_a >= mb_b){
                    export_dup_entry(efp, true, ha, da, pa, "", na);
                    export_dup_entry(efp, false, hb, db_l, pb, "", nb);
                } else {
                    export_dup_entry(efp, true, hb, db_l, pb, "", nb);
                    export_dup_entry(efp, false, ha, da, pa, "", na);
                }
            }
        }
        sqlite3_finalize(st);
    } else WARNX("SQL error: %s", sqlite3_errmsg(db->conn));

    /* 5. Duplicate books (including inside archives) by ISBN or normalized (title + author) */
    const char* sql_books =
        "SELECT REPLACE(REPLACE(TRIM(isbn), '-', ''), ' ', '') AS norm_isbn, "
        "       TRIM(COALESCE(title, '')) COLLATE UTF8_NOCASE AS ltitle, "
        "       MAX(title), MAX(artist_author), "
        "       COUNT(DISTINCT CASE WHEN inner_path = '' "
        "             THEN size || ':' || COALESCE(partial_hash, CAST(id AS TEXT)) "
        "             ELSE CAST(id AS TEXT) END) AS cnt "
        "FROM files "
        "WHERE media_type = 3 AND isbn IS NOT NULL AND TRIM(isbn) != '' "
        "GROUP BY norm_isbn, ltitle HAVING cnt > 1;";

    green("\n=== SAME BOOKS (INCLUDING ARCHIVES) ===\n");
    if(efp) fprintf(efp, "\n### SAME BOOKS (INCLUDING ARCHIVES) ###\n");

    if(sqlite3_prepare_v2(db->conn, sql_books, -1, &st, NULL) == SQLITE_OK){
        while(sqlite3_step(st) == SQLITE_ROW){
            const char *nisbn  = (const char*)sqlite3_column_text(st, 0);
            const char *ltitle = (const char*)sqlite3_column_text(st, 1);
            const char *title  = (const char*)sqlite3_column_text(st, 2);
            const char *auth   = (const char*)sqlite3_column_text(st, 3);
            int cnt = sqlite3_column_int(st, 4);
            printf("\n[Book by ISBN %s: %s — %s (x%d)]\n",
                   nisbn, title ? title : "-", auth ? auth : "-", cnt);
            if(efp) fprintf(efp, "\n# Book ISBN %s: %s - %s\n",
                        nisbn, title ? title : "-", auth ? auth : "-");
            sqlite3_stmt *st2 = NULL;
            sqlite3_prepare_v2(db->conn,
                               "SELECT host, disk_label, rel_path, inner_path, size FROM files "
                               "WHERE media_type = 3 "
                               "  AND REPLACE(REPLACE(TRIM(isbn), '-', ''), ' ', '') = ?1 "
                               "  AND TRIM(COALESCE(title, '')) = ?2 COLLATE UTF8_NOCASE "
                               "GROUP BY CASE WHEN inner_path = '' "
                               "              THEN size || ':' || COALESCE(partial_hash, CAST(id AS TEXT)) "
                               "              ELSE CAST(id AS TEXT) END;",
                               -1, &st2, NULL);
            sqlite3_bind_text(st2, 1, nisbn, -1, SQLITE_STATIC);
            sqlite3_bind_text(st2, 2, ltitle, -1, SQLITE_STATIC);
            int idx = 0;
            while(sqlite3_step(st2) == SQLITE_ROW){
                const char* host = (const char*)sqlite3_column_text(st2, 0);
                const char* disk = (const char*)sqlite3_column_text(st2, 1);
                const char* rel = (const char*)sqlite3_column_text(st2, 2);
                const char* inner = (const char*)sqlite3_column_text(st2, 3);
                double kb = sqlite3_column_int64(st2, 4) / 1024.0;
                char note[32];
                snprintf(note, sizeof(note), "%.1f KB", kb);
                printf(" -> [%s] %s:%s/%s%s%s\n", note, host, disk, rel,
                       (inner && *inner) ? " -> " : "", inner ? inner : "");
                export_dup_entry(efp, idx == 0, host, disk, rel, inner, note);
                ++idx;
            }
            sqlite3_finalize(st2);
        }
        sqlite3_finalize(st);
    }  else WARNX("SQL error: %s", sqlite3_errmsg(db->conn));

    const char *sql_books_ta =
        "SELECT TRIM(f.title) COLLATE UTF8_NOCASE AS ltitle, "
        "       TRIM(COALESCE(f.artist_author, '')) COLLATE UTF8_NOCASE AS lauth, "
        "       MAX(f.title), MAX(f.artist_author), "
        "       COUNT(DISTINCT CASE WHEN f.inner_path = '' "
        "             THEN f.size || ':' || COALESCE(f.partial_hash, CAST(f.id AS TEXT)) "
        "             ELSE CAST(f.id AS TEXT) END) AS cnt "
        "FROM files f "
        "WHERE f.media_type = 3 AND f.title IS NOT NULL AND TRIM(f.title) != '' "
        "  AND NOT EXISTS ("
        "    SELECT 1 FROM files f2 "
        "    WHERE f2.id != f.id AND f2.media_type = 3 "
        "      AND f.isbn IS NOT NULL AND TRIM(f.isbn) != '' "
        "      AND REPLACE(REPLACE(TRIM(f2.isbn), '-', ''), ' ', '') = "
        "          REPLACE(REPLACE(TRIM(f.isbn), '-', ''), ' ', '') "
        "      AND TRIM(COALESCE(f2.title, '')) = TRIM(f.title) COLLATE UTF8_NOCASE"
        "  ) "
        "GROUP BY ltitle, lauth HAVING cnt > 1 LIMIT 200;";

    if(sqlite3_prepare_v2(db->conn, sql_books_ta, -1, &st, NULL) == SQLITE_OK){
        while(sqlite3_step(st) == SQLITE_ROW){
            const char* lt = (const char*)sqlite3_column_text(st, 0);
            const char* la = (const char*)sqlite3_column_text(st, 1);
            const char* title = (const char*)sqlite3_column_text(st, 2);
            const char* auth = (const char*)sqlite3_column_text(st, 3);
            int cnt = sqlite3_column_int(st, 4);
            printf("\n[Book by title/author: %s — %s (x%d)]\n",
                   title ? title : "-", (auth && *auth) ? auth : "(unknown author)", cnt);
            if(efp) fprintf(efp, "\n# Book Title/Author: %s - %s\n",
                        title ? title : "-", (auth && *auth) ? auth : "unknown");
            sqlite3_stmt *st2 = NULL;
            sqlite3_prepare_v2(db->conn,
                               "SELECT host, disk_label, rel_path, inner_path, size FROM files "
                               "WHERE media_type = 3 AND TRIM(title) = ?1 COLLATE UTF8_NOCASE "
                               "  AND TRIM(COALESCE(artist_author, '')) = ?2 COLLATE UTF8_NOCASE "
                               "GROUP BY CASE WHEN inner_path = '' "
                               "              THEN size || ':' || COALESCE(partial_hash, CAST(id AS TEXT)) "
                               "              ELSE CAST(id AS TEXT) END;",
                               -1, &st2, NULL);
            sqlite3_bind_text(st2, 1, lt, -1, SQLITE_STATIC);
            sqlite3_bind_text(st2, 2, la, -1, SQLITE_STATIC);
            int idx = 0;
            while(sqlite3_step(st2) == SQLITE_ROW){
                const char* host = (const char*)sqlite3_column_text(st2, 0);
                const char* disk = (const char*)sqlite3_column_text(st2, 1);
                const char* rel = (const char*)sqlite3_column_text(st2, 2);
                const char* inner = (const char*)sqlite3_column_text(st2, 3);
                double kb = sqlite3_column_int64(st2, 4) / 1024.0;
                char note[32];
                snprintf(note, sizeof(note), "%.1f KB", kb);
                printf(" -> [%s] %s:%s/%s%s%s\n", note, host, disk, rel,
                       (inner && *inner) ? " -> " : "", inner ? inner : "");
                export_dup_entry(efp, idx == 0, host, disk, rel, inner, note);
                ++idx;
            }
            sqlite3_finalize(st2);
        }
        sqlite3_finalize(st);
    } else WARNX("SQL error: %s", sqlite3_errmsg(db->conn));
    if(efp){
        fclose(efp);
        green("\nFull list saved in '%s'\n", export_path);
    }
}

bool db_touch_if_unchanged(db_ctx_t *db, const char *host, const char *disk_label,
                          const char *rel_path, uint64_t size, int64_t mtime){
    sqlite3_stmt *st = db->stmt_touch;
    sqlite3_reset(st);
    sqlite3_clear_bindings(st);

    sqlite3_bind_int64(st, 1, (sqlite3_int64)db->scan_token);
    sqlite3_bind_text(st, 2, host, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 3, disk_label, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 4, rel_path, -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)size);
    sqlite3_bind_int64(st, 6, (sqlite3_int64)mtime);

    if(sqlite3_step(st) != SQLITE_DONE) return false;
    int changed = sqlite3_changes(db->conn);
    if(changed > 0){
        if(++db->pending_tx >= 500){
            sqlite3_exec(db->conn, "COMMIT; BEGIN TRANSACTION;", NULL, NULL, NULL);
            db->pending_tx = 0;
        }
        return true;
    }
    return false;
}
