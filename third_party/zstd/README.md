Zstandard's single-file decoder, `zstddeclib.c`, from [zstd](https://github.com/facebook/zstd) v1.5.7
(commit f8745da6ff1ad1e7bab384bd1f9d742439278e99), made with its own script and not edited:

    cd build/single_file_libs && ./combine.sh -r ../../lib -x legacy/zstd_legacy.h -o zstddeclib.c zstddeclib-in.c

Only `trbuild.exe` uses it (`runtime/tools/nup.c`: the zstd-compressed files of a `.nup` package). BSD license, in
`LICENSE` (zstd is dual-licensed BSD / GPLv2; Trirod uses it under the BSD license).
