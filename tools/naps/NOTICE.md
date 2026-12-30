# naps_extract

This independent command-line program is distributed under GPL-3.0-or-later.
It is a modified C++ translation of [awake-devel/pkg-to-anyps5](https://github.com/awake-devel/pkg-to-anyps5),
including its Rice tables. The upstream project credits
[PS5PCEM](https://github.com/iStark/PS5PCEM) and
[LibProsperoPKG](https://github.com/SvenGDK/LibProsperoPKG) for the NAPS,
inner-image and Kraken implementations. The standalone C++ port in KytyPS5
0.4.0 reads plaintext FIH packages, writes `pfs_files`, reports progress and
does not run a relinker. No warranty is provided.

Build from the included `extract.cpp` with `clang++ -std=c++20 -O2 extract.cpp -o naps_extract`.
Run `naps_extract INPUT.pkg NEW_OUTPUT_DIRECTORY` with a trusted, legally obtained
plaintext package. Exit codes: 0 success, 2 unsupported layout or usage, 3 incomplete
or invalid input. Keep the output directory separate from existing game data.

The Windows distribution includes the source in `licenses/naps-source` and the
license in `licenses/GPL-3.0.txt`. KytyPS5 itself remains GPL-2.0-only.
