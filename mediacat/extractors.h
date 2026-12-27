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
#include <stddef.h>

typedef enum {
    MEDIA_UNKNOWN = 0,
    MEDIA_AUDIO,
    MEDIA_VIDEO,
    MEDIA_BOOK
} media_type_t;

typedef struct {
    char *artist;
    char *album;
    char *title;
    int year;
    int duration_sec;
} audio_meta_t;

typedef struct {
    char *clean_title;
    char *orig_title;
    char *ru_title;
    int year;
    int duration_sec;
    int tmdb_id;
} video_meta_t;

typedef struct {
    char *author;
    char *title;
    char *isbn;
    int year;
} book_meta_t;

typedef struct {
    media_type_t type;
    char partial_hash[65]; // SHA256 hex
    union {
        audio_meta_t audio;
        video_meta_t video;
        book_meta_t  book;
    };
} media_info_t;

void free_media_info(media_info_t *info);
bool calc_partial_hash(const char *filepath, uint64_t filesize, char out_hex[65]);
bool extract_audio_meta(const char *filepath, audio_meta_t *out);
bool extract_book_from_file(const char *filepath, const char *ext, book_meta_t *out);
bool extract_books_from_archive(const char *archpath,
                                void (*on_book)(const char *inner_name,
                                                const book_meta_t *meta,
                                                void *udata),
                                void *udata);

#ifdef USE_TMDB
bool extract_video_meta(const char *filepath, const char *filename,
                       const char *tmdb_key, const char *proxy, video_meta_t *out);
#else
bool extract_video_meta(const char *filepath, const char *filename, video_meta_t *out);
#endif
