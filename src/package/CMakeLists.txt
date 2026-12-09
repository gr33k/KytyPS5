# PKG / PFS package parser library
#
# Parses PS4/PS5 .pkg package containers and PFS filesystem images.
# Ported from KytyPlus (Coder787-source/KytyPlus, GPL-2.0) for use in this
# MIT-licensed fork. Does NOT distribute or include any Sony copyrighted
# material, decryption keys, or DRM circumvention tools. Only pre-decrypted
# (plaintext/debug) packages are supported.

file(GLOB pkg_parser_src CONFIGURE_DEPENDS
    *.cpp
    *.h
)

add_library(pkg_parser STATIC ${pkg_parser_src})

target_include_directories(pkg_parser PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/..
)

target_link_libraries(pkg_parser PRIVATE common zlib_static)

target_compile_definitions(pkg_parser PRIVATE KYTY_HAS_ZLIB=1)
