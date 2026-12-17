#!/bin/sh
# tools/test_nup.sh: builds and runs tools/test_nup.c, then packs a made-up dump with the official NUP tool and checks
# what the reader (runtime/tools/nup.c) writes out. The dump is a stand-in, no game data: exefs/main is only an NSO
# header with the version's build ID (trbuild's VERSIONS) and main.npdm only the program ID; the RomFS files are
# random and repeated bytes (stored raw and as zstd, one bigger than the reader's 1 MiB chunks), with the 1.1.0
# update's files over the base's. NUP: the tool's command (default nup; from https://github.com/a55uka/nup,
# pip install ./tools/nup there). Needs python3 with that package and zstandard (the big-window case packs with
# them).
set -e
cd "$(dirname "$0")/.."
O=build/test_nup
NUP=${NUP:-nup}
rm -rf $O && mkdir -p $O
${CC:-clang} -O2 -Wall -o $O/test_nup tools/test_nup.c
TEST_NUP_DIR=$O $O/test_nup

D=$O/dump
python3 -I - "$D" <<'EOF'
import os, random, struct, sys
d = sys.argv[1]
random.seed(7)
def put(path, data):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    open(path, 'wb').write(data)
def exefs(root, build_id):
    put(root + '/exefs/main', b'NSO0' + bytes(0x3c) + bytes.fromhex(build_id) + bytes(24) + bytes(0x200))
    put(root + '/exefs/main.npdm', b'META' + bytes(0x7c) + b'ACI0' + bytes(0xc) + struct.pack('<Q', 0x01008CF01BAAC000) + bytes(0x30))
base, upd = d + '/base', d + '/updates/65536'
exefs(base, 'a581406bc9858651')
exefs(upd, '9f221e1afa65ba54')
put(base + '/exefs/subsdk0', b'only in the base ExeFS')
put(base + '/romfs/Shader/random.bin', random.randbytes(2_500_000))
put(base + '/romfs/Model/sub/big.dat', b'Echoes of Wisdom stand-in data ' * 100_000)
put(base + '/romfs/readme.txt', b'base readme\n')
put(base + '/romfs/empty.bin', b'')
put(upd + '/romfs/readme.txt', b'readme from the update\n')
put(upd + '/romfs/Model/new.txt', b'a file only the update has\n' * 50)
EOF
$NUP pack $D $O/game.nup -q
$O/test_nup info $O/game.nup | tee $O/info.txt
grep -q '^0 0 01008cf01baac000 a581406bc9858651 ' $O/info.txt && echo "ok   base package" || { echo "FAIL base package"; exit 1; }
grep -q '^1 1 01008cf01baac000 9f221e1afa65ba54 ' $O/info.txt && echo "ok   update package" || { echo "FAIL update package"; exit 1; }

# base, then the update over it as trbuild does (its ExeFS replaces the base's)
$O/test_nup extract $O/game.nup 0 $O/out
rm -rf $O/out/exefs
$O/test_nup extract $O/game.nup 1 $O/out
mkdir -p $O/want && cp -R $D/base/romfs $O/want/ && cp -R $D/updates/65536/romfs $D/updates/65536/exefs $O/want/
diff -r $O/want $O/out && echo "ok   base + update written out" || { echo "FAIL base + update written out"; exit 1; }

# the base game and its update packed separately (a base-only .nup and an update-only one, as trbuild reads a base
# .nup with an update .nup beside it or chosen with --update)
mkdir -p $O/split-base $O/split-update
cp -R $D/base $O/split-base/ && cp -R $D/updates $O/split-update/
$NUP pack $O/split-base $O/base.nup -q && $NUP pack $O/split-update $O/update.nup -q
$O/test_nup info $O/update.nup | tee $O/info-update.txt
grep -q '^0 1 01008cf01baac000 9f221e1afa65ba54 ' $O/info-update.txt && echo "ok   update-only package" || { echo "FAIL update-only package"; exit 1; }
$O/test_nup extract $O/base.nup 0 $O/out-split
rm -rf $O/out-split/exefs
$O/test_nup extract $O/update.nup 0 $O/out-split
diff -r $O/want $O/out-split && echo "ok   base .nup + update .nup written out" || { echo "FAIL base .nup + update .nup written out"; exit 1; }

# a packer with a bigger window than the official tool's (which stays within zstd's default 2^27): long-distance
# matching with a 2^28 window, so a 200 MB file is one frame that declares its own size as its window
mkdir -p $O/big/romfs $O/big/exefs && cp $D/base/exefs/* $O/big/exefs/
python3 -I - $O/big $O/big.nup <<'PY'
import os, sys, zstandard as Z
import nup.pack
src, out = sys.argv[1], sys.argv[2]
data = os.urandom(1 << 20) * 200
open(src + '/romfs/big.bin', 'wb').write(data)
params = Z.ZstdCompressionParameters.from_level(3, window_log=28, enable_ldm=True)
plain = Z.ZstdCompressor
Z.ZstdCompressor = lambda level=3: plain(compression_params=params)
nup.pack.pack(out, src)
window = Z.get_frame_parameters(plain(compression_params=params).compress(data)).window_size
print('frame window', window)
sys.exit(window <= 1 << 27)
PY
$O/test_nup extract $O/big.nup 0 $O/out-big
cmp $O/big/romfs/big.bin $O/out-big/romfs/big.bin && echo "ok   a frame with a window over 2^27" || { echo "FAIL a frame with a window over 2^27"; exit 1; }

# damage: a byte of the table of contents, and one in the middle of the file data (the meta blocks come last)
python3 -I -c "
import sys
b = bytearray(open(sys.argv[1], 'rb').read())
t = bytearray(b); t[0x90] ^= 1; open(sys.argv[2], 'wb').write(t)
x = bytearray(b); x[len(x) // 2] ^= 0x55; open(sys.argv[3], 'wb').write(x)
" $O/game.nup $O/toc.nup $O/data.nup
$O/test_nup info $O/toc.nup | grep -q 'SHA-256' && echo "ok   damaged table refused" || { echo "FAIL damaged table refused"; exit 1; }
if $O/test_nup extract $O/data.nup 0 $O/bad >$O/bad.txt && $O/test_nup extract $O/data.nup 1 $O/bad >>$O/bad.txt; then
    echo "FAIL damaged file refused"; exit 1
fi
cat $O/bad.txt && echo "ok   damaged file refused"
echo "test_nup.sh: all passed"
