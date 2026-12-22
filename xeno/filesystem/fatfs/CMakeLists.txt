add_library(xeno_filesystem_fatfs)

target_include_directories(xeno_filesystem_fatfs
    PUBLIC include
    PRIVATE fatfs-R0.16
)

target_sources(xeno_filesystem_fatfs
    PRIVATE
        fatfs.cc
        fatfs-R0.16/ff.c
        fatfs-R0.16/ffunicode.c
)

target_link_libraries(xeno_filesystem_fatfs PUBLIC xeno_headers)