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

#include <archive_entry.h>
#include <archive.h>
#include <cjson/cJSON.h>
#include <ctype.h>
#include <curl/curl.h>
#include <enca.h>
#include "extractors.h"
#include <fcntl.h>
#include <iconv.h>
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
#include <libxml/parser.h>
#include <libxml/xpath.h>
#include <openssl/evp.h>
#include <poppler.h>
#include <regex.h>
#include <string.h>
#include <usefull_macros.h>

#ifdef USE_TMDB
#include <cjson/cJSON.h>
#include <curl/curl.h>
#endif

#include "extractors.h"

#define HASH_CHUNK (65536)

/**
 * @brief is_valid_utf8 - check filename for valid utf8
 * @param s   - filename
 * @param len - its length in bytes
 * @return true if OK
 */
static bool is_valid_utf8(const char *s, size_t len){
    const unsigned char *p = (const unsigned char*)s;
    size_t i = 0;
    while(i < len){
        if(p[i] < 0x80){ i++; continue; }
        size_t seq = 0;
        if((p[i] & 0xE0) == 0xC0) seq = 2;
        else if((p[i] & 0xF0) == 0xE0) seq = 3;
        else if((p[i] & 0xF8) == 0xF0) seq = 4;
        else return 0;
        if(i + seq > len) return 0;
        for(size_t k = 1; k < seq; ++k)
            if((p[i + k] & 0xC0) != 0x80) return false;
        i += seq;
    }
    return true;
}

/**
 * @brief dup_trimmed - make string's copy without leading and finishing spaces
 * @param s - string to copy
 * @return new string or NULL if it's empty
 */
static char *dup_trimmed(const char *s){
    if(!s) return NULL;
    char *start = sl_omitspaces(s);
    char *end = sl_omitspacesr(start);
    size_t len = (size_t)(end - start);
    if(!len) return NULL;
    char *res = MALLOC(char, len + 1);
    memcpy(res, start, len);
    res[len] = '\0';
    return res;
}

/**
 * @brief ensure_utf8 - convert russian string into UTF8
 * @param src - source string
 * @param len - it's length in bytes
 * @return converted string copy
 */
char *ensure_utf8(const char *src, size_t len){
    if(!src) return NULL;
    if(len == 0) len = strlen(src);
    if(len == 0) return NULL;

    if(is_valid_utf8(src, len)){
        char *out = MALLOC(char, len + 1);
        memcpy(out, src, len);
        out[len] = '\0';
        return out;
    }

    EncaAnalyser an = enca_analyser_alloc("ru");
    if(!an) return dup_trimmed(src);
    enca_set_threshold(an, 1.38);
    enca_set_multibyte(an, 1);
    enca_set_ambiguity(an, 1);

    /* Sample up to 16 KB for fast charset detection */
    size_t sample_len = (len > 16384) ? 16384 : len;
    EncaEncoding enc = enca_analyse_const(an, (const unsigned char*)src, sample_len);
    const char *cs_name = enca_charset_name(enc.charset, ENCA_NAME_STYLE_ICONV);
    if(!cs_name || enc.charset == ENCA_CS_UNKNOWN)
        cs_name = "KOI8-R"; /* Fallback for legacy Russian text files */

    iconv_t cd = iconv_open("UTF-8//IGNORE", cs_name);
    enca_analyser_free(an);
    if(cd == (iconv_t)-1) return dup_trimmed(src);

    size_t out_cap = len * 3 + 4;
    char *out = MALLOC(char, out_cap);
    char *in_ptr = (char*)src;
    size_t in_left = len;
    char *out_ptr = out;
    size_t out_left = out_cap - 1;

    iconv(cd, &in_ptr, &in_left, &out_ptr, &out_left);
    *out_ptr = '\0';
    iconv_close(cd);
    return out;
}

/**
 * @brief free_media_info - free `media_info_t` record
 * @param info - record to `free()`
 */
void free_media_info(media_info_t *info){
    if(!info) return;
    if(info->type == MEDIA_AUDIO){
        FREE(info->audio.artist); FREE(info->audio.album); FREE(info->audio.title);
    } else if(info->type == MEDIA_VIDEO){
        FREE(info->video.clean_title); FREE(info->video.orig_title); FREE(info->video.ru_title);
    } else if(info->type == MEDIA_BOOK){
        FREE(info->book.author); FREE(info->book.title); FREE(info->book.isbn);
    }
}


/**
 * @brief calc_partial_hash - calculate partial hash of file by seven points (or full size if less 455KB)
 * @param filepath - path to file
 * @param fsize    - its size
 * @param out_hex  - calculated hash
 * @return false if failed
 */
bool calc_partial_hash(const char *filepath, uint64_t fsize, char out_hex[65]){
    int fd = open(filepath, O_RDONLY);
    if(fd < 0){ WARN("open %s", filepath); return false; }
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    EVP_DigestInit_ex(ctx, EVP_sha256(), NULL);
    EVP_DigestUpdate(ctx, &fsize, sizeof(fsize));

    uint8_t buf[HASH_CHUNK];
    if(fsize <= HASH_CHUNK * 7){
        /* Small files (<= 445 KB): hash completely in one sequential pass */
        ssize_t r;
        while((r = read(fd, buf, HASH_CHUNK)) > 0)
            EVP_DigestUpdate(ctx, buf, (size_t)r);
    } else {
        /* Sample 7 points across the file (start, 5 interior points, end) aligned to 4K */
        uint64_t max_off = fsize - HASH_CHUNK;
        off_t offsets[7] = {
            0,
            (off_t)((max_off / 6) & ~4095ULL),
            (off_t)(((max_off * 2) / 6) & ~4095ULL),
            (off_t)(((max_off * 3) / 6) & ~4095ULL),
            (off_t)(((max_off * 4) / 6) & ~4095ULL),
            (off_t)(((max_off * 5) / 6) & ~4095ULL),
            (off_t)max_off
        };
        for(int i = 0; i < 7; ++i){
            ssize_t r = pread(fd, buf, HASH_CHUNK, offsets[i]);
            if(r > 0) EVP_DigestUpdate(ctx, buf, (size_t)r);
        }
    }
    close(fd);

    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int dlen = 0;
    EVP_DigestFinal_ex(ctx, digest, &dlen);
    EVP_MD_CTX_free(ctx);
    for(unsigned int i = 0; i < dlen; ++i) sprintf(out_hex + i * 2, "%02x", digest[i]);
    out_hex[dlen * 2] = '\0';
    return true;
}

/**
 * @brief get_tag_ci - extract audio (mp3, ogg, flac, ape) tags with libavformat
 * @param dict - `AVDictionary` record
 * @param key  - key to extract tag
 * @return - extracted tag value or NULL if not found
 */
static char *get_tag_ci(AVDictionary *dict, const char *key){
    AVDictionaryEntry *e = av_dict_get(dict, key, NULL, 0);
    if(!e || !e->value) return NULL;
    char *u8 = ensure_utf8(e->value, 0);
    char *trimmed = dup_trimmed(u8);
    FREE(u8);
    return trimmed;
}

/**
 * @brief open_media_headers - search for media tags
 * @param filepath - path to file
 * @param out_fmt  - `AVFormatContext` data
 * @return false if failed
 */
static bool open_media_headers(const char *filepath, AVFormatContext **out_fmt){
    AVFormatContext *fmt = avformat_alloc_context();
    if(!fmt) return false;
    fmt->probesize = 131072;             // 128 KB max header probe
    fmt->max_analyze_duration = 500000;  // 0.5 sec max stream analysis

    if(avformat_open_input(&fmt, filepath, NULL, NULL) < 0){
        avformat_free_context(fmt);
        return false;
    }
    // Skip deep frame decoding if container header already provides duration and streams
    if(fmt->nb_streams == 0 || fmt->duration <= 0){
        if(avformat_find_stream_info(fmt, NULL) < 0){
            avformat_close_input(&fmt);
            return false;
        }
    }
    *out_fmt = fmt;
    return true;
}

/**
 * @brief extract_audio_meta - extract audio metadata from file
 * @param filepath - path to file
 * @param out - extracted data
 * @return false if failed
 */
bool extract_audio_meta(const char *filepath, audio_meta_t *out){
    memset(out, 0, sizeof(*out));
    AVFormatContext *fmt = NULL;
    if(!open_media_headers(filepath, &fmt)) return false;
    if(fmt->duration > 0)
        out->duration_sec = (int)(fmt->duration / AV_TIME_BASE);

    AVDictionary *m = fmt->metadata;
    for(unsigned i = 0; !m && i < fmt->nb_streams; ++i) m = fmt->streams[i]->metadata;
    if(m){
        out->artist = get_tag_ci(m, "artist");
        if(!out->artist) out->artist = get_tag_ci(m, "album_artist");
        out->album  = get_tag_ci(m, "album");
        out->title  = get_tag_ci(m, "title");
        char *date  = get_tag_ci(m, "date");
        if(!date) date = get_tag_ci(m, "year");
        if(date){
            char ybuf[5] = {0};
            strncpy(ybuf, date, 4);
            sl_str2i(&out->year, ybuf);
            FREE(date);
        }
    }
    avformat_close_input(&fmt);
    return true;
}

#ifdef USE_TMDB
// search in TMDB (RU + EN)
typedef struct { char *data; size_t len; } mem_chunk_t;

static size_t curl_cb(void *ptr, size_t size, size_t nmemb, void *userdata){
    size_t add = size * nmemb;
    mem_chunk_t *mem = (mem_chunk_t*)userdata;
    mem->data = realloc(mem->data, mem->len + add + 1);
    memcpy(mem->data + mem->len, ptr, add);
    mem->len += add;
    mem->data[mem->len] = '\0';
    return add;
}

static void query_tmdb(const char *api_key, const char *proxy, video_meta_t *v){
    if(!api_key || !v->clean_title) return;
    CURL *curl = curl_easy_init();
    if(!curl) return;
    char *esc = curl_easy_escape(curl, v->clean_title, 0);
    char url[1024];
    if(v->year > 1900)
        snprintf(url, sizeof(url), "https://themoviedb.org/%s/%s/%d", api_key, esc, v->year);
    else
        snprintf(url, sizeof(url), "https://themoviedb.org/%s/%s", api_key, esc);
    curl_free(esc);

    mem_chunk_t chunk = {0};
    curl_easy_setopt(curl, CURLOPT_URL, url);
    if(proxy && *proxy) curl_easy_setopt(curl, CURLOPT_PROXY, proxy);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &chunk);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
    if(curl_easy_perform(curl) == CURLE_OK && chunk.data){
        cJSON *root = cJSON_Parse(chunk.data);
        cJSON *res = cJSON_GetObjectItem(root, "results");
        cJSON *first = cJSON_GetArrayItem(res, 0);
        if(first){
            cJSON *id = cJSON_GetObjectItem(first, "id");
            cJSON *ot = cJSON_GetObjectItem(first, "original_title");
            cJSON *rt = cJSON_GetObjectItem(first, "title");
            cJSON *rd = cJSON_GetObjectItem(first, "release_date");
            if(cJSON_IsNumber(id)) v->tmdb_id = id->valueint;
            if(cJSON_IsString(ot)) v->orig_title = dup_trimmed(ot->valuestring);
            if(cJSON_IsString(rt)) v->ru_title = dup_trimmed(rt->valuestring);
            if(!v->year && cJSON_IsString(rd) && strlen(rd->valuestring) >= 4){
                char y[5] = {0}; memcpy(y, rd->valuestring, 4); sl_str2i(&v->year, y);
            }
        }
        cJSON_Delete(root);
    }
    FREE(chunk.data);
    curl_easy_cleanup(curl);
}
#endif

/**
 * @brief clean_movie_filename - try to extract cinema title and year from file name
 * @param fname      - file name
 * @param clean_name - cleaned name (allocated here)
 * @param year       - cinema year
 */
static void clean_movie_filename(const char *fname, char **clean_name, int *year){
    char *buf = strdup(fname);
    char *dot = strrchr(buf, '.');
    if(dot) *dot = '\0';
    for(char *p = buf; *p; ++p) if(*p == '.' || *p == '_') *p = ' ';

    regex_t re;
    regmatch_t pm[2];
    if(regcomp(&re, "[[( ]*((19|20)[0-9]{2})[]) ]*", REG_EXTENDED) == 0){
        if(regexec(&re, buf, 2, pm, 0) == 0){
            char ystr[5] = {0};
            memcpy(ystr, buf + pm[1].rm_so, 4);
            sl_str2i(year, ystr);
            buf[pm[0].rm_so] = '\0';
        }
        regfree(&re);
    }
    *clean_name = dup_trimmed(buf);
    FREE(buf);
}

/**
 * @brief extract_video_meta - extract video metadata (from file or TMDB)
 * @param filepath - path to file
 * @param filename - file name
 * @param tmdb_key - TMDB API key
 * @param proxy    - TMDB proxy
 * @param out      - extracted metadata
 * @return false if failed
 */
#ifdef USE_TMDB
bool extract_video_meta(const char *filepath, const char *filename,
                       const char *tmdb_key, const char *proxy, video_meta_t *out){
#else
bool extract_video_meta(const char *filepath, const char *filename, video_meta_t *out){
#endif
    memset(out, 0, sizeof(*out));
    AVFormatContext *fmt = NULL;
    if(!open_media_headers(filepath, &fmt)) return FALSE;

    int has_video_stream = 0;
    for(unsigned i = 0; i < fmt->nb_streams; ++i){
        if(fmt->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO){
            has_video_stream = 1;
            break;
        }
    }
    if(!has_video_stream){
        avformat_close_input(&fmt);
        return FALSE;
    }

    if(fmt->duration > 0)
        out->duration_sec = (int)(fmt->duration / AV_TIME_BASE);
    char *container_title = get_tag_ci(fmt->metadata, "title");
    avformat_close_input(&fmt);

    if(container_title && strlen(container_title) > 2) out->clean_title = container_title;
    else FREE(container_title);

    if(!out->clean_title){
        clean_movie_filename(filename, &out->clean_title, &out->year);
    } else {
        char *tmp = NULL;
        clean_movie_filename(filename, &tmp, &out->year);
        FREE(tmp);
    }
#ifdef USE_TMDB
    query_tmdb(tmdb_key, proxy, out);
#endif
    return TRUE;
}

/**
 * @brief xpath_first - get XML data for expression
 * @param ctx  - XML context
 * @param expr - expression
 * @return data or NULL if failed
 */
static char *xpath_first(xmlXPathContextPtr ctx, const char *expr){
    xmlXPathObjectPtr obj = xmlXPathEvalExpression((const xmlChar*)expr, ctx);
    if(!obj || !obj->nodesetval || obj->nodesetval->nodeNr == 0){
        if(obj) xmlXPathFreeObject(obj);
        return NULL;
    }
    xmlChar *txt = xmlNodeGetContent(obj->nodesetval->nodeTab[0]);
    char *res = dup_trimmed((const char*)txt);
    xmlFree(txt);
    xmlXPathFreeObject(obj);
    return res;
}

/**
 * @brief parse_txt_mem - parse mmap'ped TXT file for title/author
 * @param buf - mmap buffer
 * @param len - its length
 * @param b   - book metadata
 */
static void parse_txt_mem(const char *buf, size_t len, book_meta_t *b){
    size_t probe = (len > 4096) ? 4096 : len;
    char *u8 = ensure_utf8(buf, probe);
    if(!u8) return;

    // Extract first 2 non-empty lines as candidate author/title
    char *saveptr = NULL;
    char *line = strtok_r(u8, "\r\n", &saveptr);
    int idx = 0;
    while(line && idx < 2){
        char *tr = dup_trimmed(line);
        if(tr && strlen(tr) > 2 && strlen(tr) < 200){
            if(idx == 0) b->title = tr;
            else b->author = tr;
            ++idx;
        } else {
            FREE(tr);
        }
        line = strtok_r(NULL, "\r\n", &saveptr);
    }
    FREE(u8);
}

/**
 * @brief parse_fb2_mem - parse mmap'ped FB2 file
 * @param buf - mmap buffer
 * @param len - its length
 * @param b   - metadata
 */
static void parse_fb2_mem(const char *buf, size_t len, book_meta_t *b){
    char *u8 = ensure_utf8(buf, len);
    const char *xml_buf = u8 ? u8 : buf;
    size_t xml_len = u8 ? strlen(u8) : len;

    xmlDocPtr doc = xmlReadMemory(xml_buf, (int)xml_len, "book.fb2", u8 ? "UTF-8" : NULL,
                                  XML_PARSE_RECOVER | XML_PARSE_NOERROR | XML_PARSE_NOWARNING);
    if(doc){
        xmlXPathContextPtr ctx = xmlXPathNewContext(doc);
        b->title  = xpath_first(ctx, "//*[local-name()='title-info']/*[local-name()='book-title']");
        b->isbn   = xpath_first(ctx, "//*[local-name()='publish-info']/*[local-name()='isbn']");
        char *fn  = xpath_first(ctx, "//*[local-name()='title-info']/*[local-name()='author'][1]/*[local-name()='first-name']");
        char *ln  = xpath_first(ctx, "//*[local-name()='title-info']/*[local-name()='author'][1]/*[local-name()='last-name']");
        if(fn || ln){
            size_t sz = (fn ? strlen(fn) : 0) + (ln ? strlen(ln) : 0) + 2;
            b->author = MALLOC(char, sz);
            snprintf(b->author, sz, "%s%s%s", fn ? fn : "", (fn && ln) ? " " : "", ln ? ln : "");
        }
        FREE(fn); FREE(ln);
        xmlXPathFreeContext(ctx);
        xmlFreeDoc(doc);
    }
    FREE(u8);
}

/**
 * @brief parse_pdf_mem - parse mmap'ped PDF file
 * @param buf - mmap buffer
 * @param len - its length
 * @param b   - metadata
 */
static void parse_pdf_mem(const char *buf, size_t len, book_meta_t *b){
    GBytes *gbytes = g_bytes_new_static(buf, len);
    if(!gbytes) return;
    GError *err = NULL;
    PopplerDocument *doc = poppler_document_new_from_bytes(gbytes, NULL, &err);
    g_bytes_unref(gbytes);
    if(!doc){
        if(err) g_error_free(err);
        return;
    }
    gchar *ptitle  = poppler_document_get_title(doc);
    gchar *pauthor = poppler_document_get_author(doc);
    time_t creation = poppler_document_get_creation_date(doc);

    if(ptitle){
        b->title = dup_trimmed(ptitle);
        g_free(ptitle);
    }
    if(pauthor){
        b->author = dup_trimmed(pauthor);
        g_free(pauthor);
    }
    if(creation > 0){
        time_t t = (time_t)creation;
        struct tm tm_res;
        if(gmtime_r(&t, &tm_res))
            b->year = tm_res.tm_year + 1900;
    }

    // Fallback: extract first lines of page 0 if PDF Info dictionary is empty
    if(!b->title && poppler_document_get_n_pages(doc) > 0){
        PopplerPage *page = poppler_document_get_page(doc, 0);
        if(page){
            gchar *txt = poppler_page_get_text(page);
            if(txt){
                char *saveptr = NULL;
                char *line = strtok_r(txt, "\r\n", &saveptr);
                int idx = 0;
                while(line && idx < 2){
                    char *tr = dup_trimmed(line);
                    if(tr && strlen(tr) > 2 && strlen(tr) < 200){
                        if(idx == 0) b->title = tr;
                        else if(!b->author) b->author = tr;
                        else FREE(tr);
                        ++idx;
                    } else {
                        FREE(tr);
                    }
                    line = strtok_r(NULL, "\r\n", &saveptr);
                }
                g_free(txt);
            }
            g_object_unref(page);
        }
    }

    g_object_unref(doc);
}

/**
 * @brief parse_book_buffer - parse mmap'ped book
 * @param buf - mmap buffer
 * @param len - its length
 * @param ext - file suffix
 * @param b   - metadata
 */
static void parse_book_buffer(const char *buf, size_t len, const char *ext, book_meta_t *b){
    if(strcasecmp(ext, "txt") == 0){
        parse_txt_mem(buf, len, b);
        return;
    }
    if(strcasecmp(ext, "fb2") == 0){
        parse_fb2_mem(buf, len, b);
        return;
    }
    if(strcasecmp(ext, "pdf") == 0){
        parse_pdf_mem(buf, len, b);
        return;
    }
    if(strcasecmp(ext, "epub") == 0 || strcasecmp(ext, "odt") == 0){
        struct archive *a = archive_read_new();
        archive_read_support_format_zip(a);
        if(archive_read_open_memory(a, buf, len) == ARCHIVE_OK){
            struct archive_entry *entry;
            while(archive_read_next_header(a, &entry) == ARCHIVE_OK){
                const char *p = archive_entry_pathname(entry);
                int is_opf = (strcasecmp(ext, "epub") == 0 && strstr(p, ".opf"));
                int is_odt = (strcasecmp(ext, "odt") == 0 && strcmp(p, "meta.xml") == 0);
                if(is_opf || is_odt){
                    size_t esz = (size_t)archive_entry_size(entry);
                    if(esz > 0 && esz < 4 * 1024 * 1024){
                        char *xbuf = MALLOC(char, esz + 1);
                        archive_read_data(a, xbuf, esz);
                        xmlDocPtr doc = xmlReadMemory(xbuf, (int)esz, p, NULL,
                                                      XML_PARSE_RECOVER | XML_PARSE_NOERROR | XML_PARSE_NOWARNING);
                        if(doc){
                            xmlXPathContextPtr ctx = xmlXPathNewContext(doc);
                            b->title  = xpath_first(ctx, "//*[local-name()='title']");
                            b->author = xpath_first(ctx, "//*[local-name()='creator']");
                            if(is_opf) b->isbn = xpath_first(ctx, "//*[local-name()='identifier']");
                            xmlXPathFreeContext(ctx);
                            xmlFreeDoc(doc);
                        }
                        FREE(xbuf);
                    }
                    break;
                }
            }
        }
        archive_read_free(a);
    }
}

/**
 * @brief extract_book_from_file - mmap book file and extract data
 * @param filepath - path to file
 * @param ext      - its suffix
 * @param out      - metadata
 * @return false if metadata not found
 */
bool extract_book_from_file(const char *filepath, const char *ext, book_meta_t *out){
    memset(out, 0, sizeof(*out));
    sl_mmapbuf_t *mb = sl_mmap((char*)filepath);
    if(!mb) return false;
    parse_book_buffer(mb->data, mb->len, ext, out);
    sl_munmap(mb);
    return (out->title || out->author || out->isbn) ? true : false;
}

/**
 * @brief extract_books_from_archive - extract book metadata from archive
 * @param archpath - path to archive
 * @param on_book  - callback when book found
 * @param udata    - book's metadata
 * @return false if failed
 */
bool extract_books_from_archive(const char *archpath, void (*on_book)(const char*, const book_meta_t*, void*), void *udata){
    struct archive *a = archive_read_new();
    archive_read_support_filter_all(a);
    archive_read_support_format_all(a);

    const char *adot = strrchr(archpath, '.');
    if(adot && (strcasecmp(adot, ".gz") == 0 || strcasecmp(adot, ".bz2") == 0 || strcasecmp(adot, ".xz") == 0)){
        archive_read_support_format_raw(a);
    }

    if(archive_read_open_filename(a, archpath, 65536) != ARCHIVE_OK){
        WARNX("Archive open failed (%s): %s", archpath, archive_error_string(a));
        archive_read_free(a);
        return FALSE;
    }

    struct archive_entry *entry;
    int found = 0;
    int rc;
    while((rc = archive_read_next_header(a, &entry)) == ARCHIVE_OK){
        // Skip directories
        if(archive_entry_filetype(entry) == AE_IFDIR){
            archive_read_data_skip(a);
            continue;
        }

        const char *raw_name = archive_entry_pathname_utf8(entry);
        if(!raw_name) raw_name = archive_entry_pathname(entry);
        if(!raw_name){
            archive_read_data_skip(a);
            continue;
        }

        char *name_u8 = ensure_utf8(raw_name, 0);
        const char *name = name_u8 ? name_u8 : raw_name;

        const char *dot = strrchr(name, '.');
        const char *ext = dot ? (dot + 1) : NULL;

        // Handle raw gzip stream like book.fb2.gz where entry name is "data"
        char guessed_ext[16] = {0};
        if(!ext || strcmp(name, "data") == 0){
            if(adot && strcasecmp(adot, ".gz") == 0 && adot > archpath){
                const char *prev = adot - 1;
                while(prev > archpath && *prev != '.' && *prev != '/') --prev;
                if(*prev == '.' && (size_t)(adot - prev - 1) < sizeof(guessed_ext)){
                    memcpy(guessed_ext, prev + 1, (size_t)(adot - prev - 1));
                    ext = guessed_ext;
                }
            }
        }

        if(ext && (strcasecmp(ext, "fb2") == 0 || strcasecmp(ext, "epub") == 0 ||
                    strcasecmp(ext, "odt") == 0 || strcasecmp(ext, "pdf") == 0 ||
                    strcasecmp(ext, "doc") == 0 || strcasecmp(ext, "djvu") == 0 ||
                    strcasecmp(ext, "txt") == 0)){
            la_int64_t sz = archive_entry_size(entry);
            book_meta_t bm = {0};
            if(sz > 0 && sz < 128 * 1024 * 1024 &&
                strcasecmp(ext, "doc") != 0 && strcasecmp(ext, "djvu") != 0){
                char *buf = MALLOC(char, (size_t)sz);
                la_ssize_t r = archive_read_data(a, buf, (size_t)sz);
                if(r == sz)
                    parse_book_buffer(buf, (size_t)sz, ext, &bm);
                else if(r < 0)
                    WARNX("Archive read error in %s (%s): %s", archpath, name, archive_error_string(a));
                FREE(buf);
            }
            if(!bm.title) bm.title = dup_trimmed(name);
            if(on_book) on_book(name, &bm, udata);
            FREE(bm.author); FREE(bm.title); FREE(bm.isbn);
            ++found;
        }

        // Always advance stream to the end of current entry (critical for RAR/tar)
        archive_read_data_skip(a);
        FREE(name_u8);
    }

    if(rc != ARCHIVE_EOF){
        WARNX("Archive iteration stopped early (%s): %s", archpath, archive_error_string(a));
    }

    archive_read_free(a);
    return found > 0;
}
