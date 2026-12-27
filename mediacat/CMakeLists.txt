cmake_minimum_required(VERSION 3.16)
project(mediacat C)

set(CMAKE_C_STANDARD 23)

option(TMDB "Enable online movie metadata lookup via TMDB API" OFF)
option(DEBUG "Compile in debug mode" OFF)

add_definitions(-D_XOPEN_SOURCE=1234 -D_DEFAULT_SOURCE -D_GNU_SOURCE)

if(DEBUG)
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -O0 -ggdb -Werror -Wall -Wextra")
    add_definitions(-DEBUG)
    set(CMAKE_BUILD_TYPE DEBUG)
    set(CMAKE_VERBOSE_MAKEFILE "ON")
else()
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -O3 -march=native -fdata-sections -ffunction-sections -flto=auto")
    SET(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,--gc-sections -flto=auto")
    set(CMAKE_BUILD_TYPE RELEASE)
endif()


find_package(PkgConfig REQUIRED)
pkg_check_modules(USEFULL REQUIRED usefull_macros)
pkg_check_modules(SQLITE REQUIRED sqlite3)
pkg_check_modules(ENCA REQUIRED enca)
pkg_check_modules(FFMPEG REQUIRED libavformat libavutil)
pkg_check_modules(OPENSSL REQUIRED libcrypto)
pkg_check_modules(ARCHIVE REQUIRED libarchive)
pkg_check_modules(LIBXML REQUIRED libxml-2.0)
pkg_check_modules(POPPLER REQUIRED poppler-glib)
pkg_check_modules(MAGIC REQUIRED libmagic)

if(TMDB)
    pkg_check_modules(CURL REQUIRED libcurl)
    pkg_check_modules(CJSON REQUIRED libcjson)
    add_definitions(-DUSE_TMDB)
endif()

add_executable(mediacat
    main.c
    db.c
    extractors.c
)

target_include_directories(mediacat PRIVATE
    ${USEFULL_INCLUDE_DIRS}
    ${SQLITE_INCLUDE_DIRS}
    ${ENCA_INCLUDE_DIRS}
    ${FFMPEG_INCLUDE_DIRS}
    ${OPENSSL_INCLUDE_DIRS}
    ${ARCHIVE_INCLUDE_DIRS}
    ${LIBXML_INCLUDE_DIRS}
    ${POPPLER_INCLUDE_DIRS}
    ${MAGIC_INCLUDE_DIRS}
)

target_link_libraries(mediacat
    ${USEFULL_LIBRARIES}
    ${SQLITE_LIBRARIES}
    ${ENCA_LIBRARIES}
    ${FFMPEG_LIBRARIES}
    ${OPENSSL_LIBRARIES}
    ${ARCHIVE_LIBRARIES}
    ${LIBXML_LIBRARIES}
    ${POPPLER_LIBRARIES}
    ${MAGIC_LIBRARIES}
    pthread
    m
)

if(TMDB)
    target_include_directories(mediacat PRIVATE ${CURL_INCLUDE_DIRS} ${CJSON_INCLUDE_DIRS})
    target_link_libraries(mediacat ${CURL_LIBRARIES} ${CJSON_LIBRARIES})
endif()
