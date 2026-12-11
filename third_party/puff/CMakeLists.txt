# puff 2.3 (zlib 1.3.1 contrib/puff, zlib licence): a small reference inflater, unmodified. The
# add-on package reader (src/ombra/zip_reader.cpp) uses it in the `ombra.exe addon-fetch` child.
enable_language(C)
add_library(puff STATIC puff.c)
target_include_directories(puff PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
