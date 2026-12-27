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

#pragma once

#include <stdint.h>
#include <sqlite3.h>

#include "extractors.h"

typedef struct {
    sqlite3 *conn;
    sqlite3_stmt *stmt_insert;
    sqlite3_stmt *stmt_touch;
    int pending_tx;
    int64_t scan_token;
} db_ctx_t;

db_ctx_t *db_open(const char *db_path);
void db_close(db_ctx_t *db);

void db_list(db_ctx_t *db, const char *type_filter);

bool db_touch_if_unchanged(db_ctx_t *db, const char *host, const char *disk_label,
                          const char *rel_path, uint64_t size, int64_t mtime);

void db_begin_scan(db_ctx_t *db);
int db_prune_scan(db_ctx_t *db, const char *host, const char *disk_label);

bool db_insert_media(db_ctx_t *db, const char *host, const char *disk_label,
                    const char *rel_path, const char *filename, const char *inner_path,
                    uint64_t size, int64_t mtime, const media_info_t *info);

bool db_merge(db_ctx_t *db, const char *src_db_path);
void db_search(db_ctx_t *db, const char *query);
void db_find_duplicates(db_ctx_t *db, const char *export_path);
