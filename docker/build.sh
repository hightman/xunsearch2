#!/bin/sh
set -eu
prefix=/opt/xunsearch2
sources=$prefix/share/xunsearch2/sources
mkdir -p "$sources" /tmp/source
cd /tmp/source
fetch() {
    url=$1; file=$2; expected=$3
    curl --fail --location --retry 4 --connect-timeout 30 --output "$file" "$url"
    printf '%s  %s\n' "$expected" "$file" | sha256sum --check --strict -
    printf '%s  %s\n' "$expected" "$file" >> "$sources/SHA256SUMS"
    printf '%s\n' "$url" >> "$sources/URLS"
    cp "$file" "$sources/"
}
fetch "https://github.com/hightman/scws2/releases/download/v$SCWS2_VERSION/scws2-$SCWS2_VERSION.tar.gz" scws2.tar.gz "$SCWS2_SHA256"
tar -xzf scws2.tar.gz
(cd "scws2-$SCWS2_VERSION" && ./configure --prefix="$prefix" --disable-static && make -j"$BUILD_JOBS" && make install-strip)
cp "scws2-$SCWS2_VERSION/COPYING" "$sources/COPYING.scws2"
fetch "$SCWS2_DICT_URL" dictionary.tar.gz "$SCWS2_DICT_SHA256"
mkdir dictionary
tar -xzf dictionary.tar.gz -C dictionary --strip-components=1
(cd dictionary && make install PREFIX="$prefix")
fetch "https://github.com/hightman/xapian-scws2/releases/download/v$XAPIAN_VERSION/xapian-scws2-$XAPIAN_VERSION.tar.gz" xapian.tar.gz "$XAPIAN_SHA256"
tar -xzf xapian.tar.gz
(cd "xapian-scws2-$XAPIAN_VERSION" && ./configure --prefix="$prefix" --with-scws2="$prefix" --disable-static --disable-documentation && make -j"$BUILD_JOBS" && make install-strip)
cp "xapian-scws2-$XAPIAN_VERSION/COPYING" "$sources/COPYING.xapian-scws2"
if test "$XUNSEARCH2_VERSION" = latest; then
    XUNSEARCH2_VERSION=$(curl --fail --location --retry 4 --connect-timeout 30 \
        https://api.github.com/repos/hightman/xunsearch2/releases/latest | jq -er '.tag_name | ltrimstr("v")')
fi
printf '%s\n' "$XUNSEARCH2_VERSION" | grep -Eq '^(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)$'
test $(( ${XUNSEARCH2_VERSION##*.} % 2 )) -eq 0
base="https://github.com/hightman/xunsearch2/releases/download/v$XUNSEARCH2_VERSION"
file="xunsearch2-$XUNSEARCH2_VERSION.tar.gz"
if test -z "$XUNSEARCH2_SHA256"; then
    curl --fail --location --retry 4 --connect-timeout 30 --output release-checksums "$base/SHA256SUMS"
    XUNSEARCH2_SHA256=$(awk -v name="$file" '$2 == name { print $1 }' release-checksums)
fi
printf '%s\n' "$XUNSEARCH2_SHA256" | grep -Eq '^[0-9a-fA-F]{64}$'
fetch "$base/$file" "$file" "$XUNSEARCH2_SHA256"
tar -xzf "$file"
(cd "xunsearch2-$XUNSEARCH2_VERSION" && ./configure --prefix="$prefix" --with-xapian="$prefix" && make -j"$BUILD_JOBS" check && make install-strip)
{
    printf '%s\n' '# Persistent container configuration; existing files are never overwritten.'
    printf '%s\n' 'data = /data' 'host = 0.0.0.0' 'port = 8380' ''
    cat "$prefix/share/xunsearch2/xunsearch2.conf"
} > "$prefix/share/xunsearch2/container.conf"
printf 'xunsearch2=%s\nscws2=%s\nxapian-scws2=%s\ndictionary=%s\n' \
    "$XUNSEARCH2_VERSION" "$SCWS2_VERSION" "$XAPIAN_VERSION" "$SCWS2_DICT_URL" > "$prefix/share/xunsearch2/image-versions"
# Runtime retains tools, dictionaries, notices and corresponding source archives.
rm -rf "$prefix/include" "$prefix/lib/pkgconfig"
find "$prefix/lib" -type f \( -name '*.a' -o -name '*.la' \) -delete
rm -f "$prefix/bin/xapian-config"
