# Vendored zlib (1.3.1) for PFSC (compressed PFS) decompression inside .pkg packages.
# zlib is zlib-acknowledged licensed (https://zlib.net/zlib_license.html).

set(ZLIB_SRC
	adler32.c
	crc32.c
	inflate.c
	inftrees.c
	inffast.c
	uncompr.c
	zutil.c
)

add_library(zlib_static STATIC ${ZLIB_SRC})

target_include_directories(zlib_static PUBLIC
	${CMAKE_CURRENT_SOURCE_DIR}
)

target_compile_definitions(zlib_static PUBLIC
	ZLIB_WINAPI
	DYNAMIC_CRC_TABLE
	BUILDFIXED
)

set_target_properties(zlib_static PROPERTIES
	POSITION_INDEPENDENT_CODE ON
)
