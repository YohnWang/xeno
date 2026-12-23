add_library(xeno_filesystem_littlefs)

target_include_directories(xeno_filesystem_littlefs
    PUBLIC
        include
        littlefs-2.11.3
)

target_sources(xeno_filesystem_littlefs
    PRIVATE
        littlefs.cc
        littlefs-2.11.3/lfs.c
        littlefs-2.11.3/lfs_util.c
)

target_link_libraries(xeno_filesystem_littlefs PUBLIC xeno_headers)
