#!/bin/sh
# Compresses test data with gzip, xz and (when the python module is there) zstd and checks that the kernel's
# decoders give it back unchanged, also when the source hands out only a few bytes at a time.
set -e
bin=$1; work=$2
mkdir -p "$work"; cd "$work"
python3 - <<'PY'
import os, random
random.seed(5)
words = [w for w in open(os.path.join(os.environ.get('SRC', '.'), 'README.md'), errors='ignore').read().split()] or ['x']
text = (' '.join(random.choice(words) for _ in range(300000))).encode()
open('text.bin', 'wb').write(text)
open('rand.bin', 'wb').write(os.urandom(200000))
open('zero.bin', 'wb').write(b'\0' * 3000000)
open('mix.bin', 'wb').write(text[:100000] + os.urandom(50000) + b'abc' * 100000 + text[100000:200000])
open('one.bin', 'wb').write(b'x')
open('empty.bin', 'wb').write(b'')
PY
have_zstd=$(python3 -c 'import zstandard' 2>/dev/null && echo 1 || echo 0)
n=0; bad=0
for f in text rand zero mix one empty; do
  gzip -9 -c $f.bin > $f.gz; xz -6 -c $f.bin > $f.xz; xz -1 -T2 --block-size=100000 -c $f.bin > $f.mt.xz
  if [ $have_zstd = 1 ]; then
    python3 -c "
import zstandard as z
d = open('$f.bin','rb').read()
for lvl in (1, 19): open('$f.%d.zst' % lvl, 'wb').write(z.ZstdCompressor(level=lvl).compress(d))"
  fi
  for c in $f.gz $f.xz $f.mt.xz $f.1.zst $f.19.zst; do
    [ -f $c ] || continue
    for step in 1073741824 5; do
      n=$((n + 1))
      if ! STEP=$step "$bin" $c out.tmp 1000 2>/dev/null || ! cmp -s out.tmp $f.bin; then bad=$((bad + 1)); echo "FAIL $c (read size $step)"; fi
    done
  done
done
echo "$((n - bad)) of $n decompression checks passed"
[ $bad = 0 ]
