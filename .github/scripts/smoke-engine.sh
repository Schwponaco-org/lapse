#!/bin/bash
# LAPSE - Language-Agnostic subtitle synchronization engine
# Copyright (C) 2026 Rasmus Stisen Jensen (rs-jensen)
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program. If not, see <https://www.gnu.org/licenses/>.
#
# Syncs a subtitle against a reference subtitle with a shift we picked
# ourselves, so we know exactly what the binary is supposed to come back with.
set -e

LAPSE=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
HERE=$(cd "$(dirname "$0")" && pwd)
SHIFT=4200
WORK=$(mktemp -d)
cd "$WORK"

SOLID=0
UNSURE=3

timestamp() {
    printf "%02d:%02d:%02d,%03d" $(($1 / 3600000)) $(($1 % 3600000 / 60000)) $(($1 % 60000 / 1000)) $(($1 % 1000))
}

run() {
    set +e
    output=$("$LAPSE" "$@" 2>&1)
    status=$?
    set -e
}

fail() {
    echo "FAIL: $1"
    [ -n "$output" ] && echo "$output"
    exit 1
}

for i in $(seq 0 39); do
    start=$((5000 + i * 7000))
    end=$((start + 3000))
    cue=$((i + 1))
    printf "%d\n%s --> %s\nline %d\n\n" "$cue" "$(timestamp $start)" "$(timestamp $end)" "$cue" >> reference.srt
    printf "%d\n%s --> %s\nline %d\n\n" "$cue" "$(timestamp $((start + SHIFT)))" "$(timestamp $((end + SHIFT)))" "$cue" >> late.srt
done
cp late.srt pristine.srt
cp late.srt sidecar.srt

cue=0
for i in $(seq 0 39); do
    start=$((5000 + i * 7000))
    end=$((start + 3000))
    by=$SHIFT
    [ $i -ge 20 ] && by=$((SHIFT + 2500))
    cue=$((cue + 1))
    printf "%d\n%s --> %s\nline %d\n\n" "$cue" "$(timestamp $((start + by)))" "$(timestamp $((end + by)))" "$i" >> recut.srt
    if [ $((i % 4)) = 1 ]; then
        cue=$((cue + 1))
        printf "%d\n%s --> %s\n- and another\n\n" "$cue" "$(timestamp $((start + by + 300)))" "$(timestamp $((end + by - 200)))" >> recut.srt
    fi
done

echo "== a subtitle that is ${SHIFT}ms late"
cp pristine.srt unsure.srt
run reference.srt unsure.srt
echo "$output"

if [ "$status" != "$UNSURE" ]; then
    fail "expected exit $UNSURE with only subtitles to go on, got $status"
fi
if ! echo "$output" | grep -q -- "offset=-${SHIFT}ms"; then
    fail "expected offset=-${SHIFT}ms"
fi
if [ ! -f unsure.lapse-unsure.srt ]; then
    fail "no sidecar was written"
fi
if [ "$(grep -m1 -- '-->' unsure.lapse-unsure.srt)" != "$(grep -m1 -- '-->' reference.srt)" ]; then
    fail "the sidecar does not line up with the reference"
fi
if ! cmp -s unsure.srt pristine.srt; then
    fail "the original was touched when the answer was only a guess"
fi
if [ -f unsure.srt.bak ]; then
    fail "a backup was written for a file that was never changed"
fi

echo "== TTML with single quotes and spaces around ="
{
    printf "<?xml version='1.0' encoding='utf-8'?>\n<tt xmlns='http://www.w3.org/ns/ttml'><body><div>\n"
    for i in $(seq 0 39); do
        start=$((5000 + i * 7000 + SHIFT))
        printf "<p begin = '%s' end = '%s'>line %d</p>\n" "$(timestamp $start | tr , .)" "$(timestamp $((start + 3000)) | tr , .)" "$i"
    done
    printf "</div></body></tt>\n"
} > quoted.ttml
run reference.srt quoted.ttml --force --no-backup
if [ "$status" != "$SOLID" ]; then
    fail "expected exit $SOLID for a TTML with single quotes, got $status"
fi
if ! grep -q "<p begin = '00:00:05.000' end = '00:00:08.000'>line 0</p>" quoted.ttml; then
    fail "the TTML did not come back with its own quotes at the right time"
fi

echo "== --force overwrites the original and leaves a backup"
cp pristine.srt forced.srt
run reference.srt forced.srt --force
if [ "$status" != "$SOLID" ]; then
    fail "expected exit $SOLID with --force, got $status"
fi
if [ ! -f forced.srt.bak ]; then
    fail "no backup was written"
fi
if ! cmp -s forced.srt.bak pristine.srt; then
    fail "the backup is not the file we started with"
fi
if [ "$(grep -m1 -- '-->' forced.srt)" != "$(grep -m1 -- '-->' reference.srt)" ]; then
    fail "the corrected file does not line up with the reference"
fi

echo "== a VobSub .idx with a delay line"
{
    printf "# VobSub index file, v7 (do not modify this line!)\n#\t delay: [sign]hh:mm:ss:ms\n\nid: en, index: 0\ndelay: 00:00:01:000\n"
    for i in $(seq 0 39); do
        printf "timestamp: %s, filepos: %09x\n" "$(timestamp $((4000 + i * 7000 + SHIFT)) | tr , :)" $((i * 2048))
    done
} > delayed.idx
run reference.srt delayed.idx --force --no-backup
if [ "$status" != "$SOLID" ]; then
    fail "expected exit $SOLID for an .idx with a delay, got $status"
fi
if ! grep -q "^timestamp: 00:00:04:000, filepos: 000000000$" delayed.idx; then
    fail "the .idx did not keep its delay out of the timestamps it wrote"
fi

echo "== --strict refuses instead of writing beside the original"
cp pristine.srt strict.srt
run reference.srt strict.srt --strict
if [ "$status" != "$UNSURE" ]; then
    fail "expected exit $UNSURE with --strict, got $status"
fi
if [ -f strict.lapse-unsure.srt ] || [ -f strict.srt.bak ]; then
    fail "--strict wrote something anyway"
fi
if ! cmp -s strict.srt pristine.srt; then
    fail "--strict changed the original"
fi

echo "== two lines on screen at once do not cut the file in pieces"
run reference.srt recut.srt split --json --dry-run --strict
cues=$(echo "$output" | sed -n 's/.*"cues":\([0-9]*\).*/\1/p')
splits=$(echo "$output" | sed -n 's/.*"splits":\[\([0-9,]*\)\].*/\1/p')
if [ "$cues" != "50" ]; then
    fail "expected 50 cues in the report, got '$cues'"
fi
if [ "$splits" != "25" ]; then
    fail "expected one split at cue 25, got '$splits'"
fi
if ! echo "$output" | grep -q '"offsets":\[-4200,-6700\]'; then
    fail "expected the two parts to move by -4200 and -6700"
fi

echo "== writing a sidecar and leaving the original alone"
run reference.srt sidecar.srt --force --output fixed.srt --no-backup
if [ "$status" != "$SOLID" ]; then
    fail "expected exit $SOLID, got $status"
fi
if [ ! -f fixed.srt ] || [ -f sidecar.srt.bak ]; then
    fail "--output or --no-backup did not do what it says"
fi
if ! cmp -s sidecar.srt pristine.srt; then
    fail "the input was touched when it should not have been"
fi
if [ "$(grep -m1 -- '-->' fixed.srt)" != "$(grep -m1 -- '-->' reference.srt)" ]; then
    fail "--output did not line up with the reference"
fi

echo "== an unsure answer with --output goes beside that path"
cp pristine.srt aside.srt
run reference.srt aside.srt --output aside.synced.srt
if [ "$status" != "$UNSURE" ]; then
    fail "expected exit $UNSURE, got $status"
fi
if [ -f aside.synced.srt ] || [ ! -f aside.synced.lapse-unsure.srt ]; then
    fail "the guess was not put beside the --output path"
fi
if [ -f aside.srt.bak ] || ! cmp -s aside.srt pristine.srt; then
    fail "the input was backed up or touched for a guess"
fi

echo "== a format the engine does not read"
cp reference.srt unreadable.xyz
run reference.srt unreadable.xyz
if [ "$status" = "$SOLID" ]; then
    fail "an unreadable format should come back as an error"
fi

echo "== too few cues still answers in json"
head -8 pristine.srt > two.srt
run reference.srt two.srt --json
if [ "$status" != "2" ]; then
    fail "expected exit 2 for a file with two cues, got $status"
fi
if ! echo "$output" | grep -q '"reference":"none".*"written":false'; then
    fail "expected a json line saying nothing was written"
fi

echo "== --dry-run writes nothing and says so"
cp pristine.srt dry.srt
for how in "reference.srt dry.srt --force" "--shift 500 dry.srt"; do
    run $how --dry-run --json
    if ! echo "$output" | grep -q '"written":false'; then
        fail "$how --dry-run said it wrote the file"
    fi
done
if [ -f dry.srt.bak ] || ! cmp -s dry.srt pristine.srt; then
    fail "--dry-run touched the file"
fi

echo "== an existing backup is never overwritten"
echo "the original" > guarded.srt.bak
cp pristine.srt guarded.srt
run reference.srt guarded.srt --force
if [ "$status" != "$SOLID" ]; then
    fail "expected exit $SOLID, got $status"
fi
if [ "$(cat guarded.srt.bak)" != "the original" ]; then
    fail "the first backup was overwritten"
fi

echo "== an EBU STL that opens with a comment block"
stl_tc() {
    local f=$(($1 * 25 / 1000))
    printf "\\$(printf %03o $((f / 90000)))\\$(printf %03o $((f / 1500 % 60)))\\$(printf %03o $((f / 25 % 60)))\\$(printf %03o $((f % 25)))"
}
stl_block() {
    printf "\\000\\$(printf %03o $(($1 % 256)))\\$(printf %03o $(($1 / 256)))\\377\\000"
    stl_tc $2
    stl_tc $3
    printf "\\024\\002\\$(printf %03o $4)"
    printf "%-112s" "line $1" | LC_ALL=C tr ' ' '\217'
}
{
    printf "850STL25.01%-245s00000000%-760s" "" ""
    stl_block 0 0 0 1
    for i in $(seq 0 39); do
        stl_block $i $((5000 + i * 7000 + SHIFT)) $((8000 + i * 7000 + SHIFT)) 0
    done
} > noted.stl
run reference.srt noted.stl --force --no-backup
if [ "$status" != "$SOLID" ]; then
    fail "expected exit $SOLID for an STL with a comment first, got $status"
fi
if [ "$(od -An -tu1 -j $((1024 + 128 + 5)) -N4 noted.stl | xargs)" != "0 0 5 0" ]; then
    fail "the first line of the STL did not land at 00:00:05:00"
fi

echo "== a text STL the way DVD Studio Pro writes it"
spruce_tc() {
    printf "%02d:%02d:%02d:%02d" $(($1 / 3600000)) $(($1 % 3600000 / 60000)) $(($1 % 60000 / 1000)) $(($1 % 1000 / 40))
}
{
    printf '$FontName = Arial\n//made up for the test\n\n'
    for i in $(seq 0 39); do
        printf "%s , %s , line %d\n" "$(spruce_tc $((5000 + i * 7000 + SHIFT)))" "$(spruce_tc $((8000 + i * 7000 + SHIFT)))" $i
    done
} > studio.stl
run reference.srt studio.stl --force --no-backup
if [ "$status" != "$SOLID" ]; then
    fail "expected exit $SOLID for a text STL, got $status"
fi
if [ "$(grep -m1 , studio.stl)" != "00:00:05:00 , 00:00:08:00 , line 0" ]; then
    fail "the first line of the text STL did not land at 00:00:05:00"
fi

echo "== iTunes Timed Text keeps its times in frames"
{
    printf '<?xml version="1.0" encoding="UTF-8"?>\n<tt xmlns="http://www.w3.org/ns/ttml" xmlns:ttp="http://www.w3.org/ns/ttml#parameter" ttp:timeBase="smpte" ttp:frameRate="25">\n<body><div>\n'
    for i in $(seq 0 39); do
        printf '<p begin="%s" end="%s">line %d</p>\n' "$(spruce_tc $((5000 + i * 7000 + SHIFT)))" "$(spruce_tc $((8000 + i * 7000 + SHIFT)))" $i
    done
    printf '</div></body>\n</tt>\n'
} > apple.itt
run reference.srt apple.itt --force --no-backup
if [ "$status" != "$SOLID" ]; then
    fail "expected exit $SOLID for an .itt, got $status"
fi
if ! grep -q '<p begin="00:00:05:00" end="00:00:08:00">line 0</p>' apple.itt; then
    fail "the first line of the .itt did not land at 00:00:05:00 in frames"
fi

echo "== --shift moves every line by hand"
cp pristine.srt byhand.srt
run --shift -$SHIFT byhand.srt --no-backup
if [ "$status" != "$SOLID" ]; then
    fail "expected exit $SOLID for --shift, got $status"
fi
if ! cmp -s byhand.srt reference.srt; then
    fail "--shift -$SHIFT did not put the file back on the reference"
fi

echo "== an empty XDG_CACHE_HOME counts as not set"
{
    printf 'RIFF\044\175\000\000WAVEfmt \020\000\000\000\001\000\001\000\200\076\000\000\000\175\000\000\002\000\020\000data\000\175\000\000'
    head -c 32000 /dev/zero
} > quiet.wav
mkdir -p home started
(cd started && env -u LAPSE_CACHE HOME="$WORK/home" XDG_CACHE_HOME= "$LAPSE" ../quiet.wav ../pristine.srt > /dev/null 2>&1) || true
if [ -n "$(ls -A started)" ]; then
    fail "the cache went into the folder lapse was started from"
fi

echo "== --shift with --ratio stretches every line as well"
for i in $(seq 0 39); do
    start=$((5000 + i * 7000))
    printf "%d\n%s --> %s\nline %d\n\n" $((i + 1)) "$(timestamp $((start * 4 / 5 + 1000)))" "$(timestamp $(((start + 3000) * 4 / 5 + 1000)))" $((i + 1))
done > squeezed.srt
run --shift -1250 --ratio 1.25 squeezed.srt --no-backup --json
if [ "$status" != "$SOLID" ]; then
    fail "expected exit $SOLID for --shift with --ratio, got $status"
fi
if ! echo "$output" | grep -q '"ratio":1.25'; then
    fail "the json line does not carry the ratio"
fi
if ! cmp -s squeezed.srt reference.srt; then
    fail "--ratio 1.25 did not stretch the file back onto the reference"
fi

echo "== --encoding still rewrites a file that needs no shift"
cp reference.srt recoded.srt
run --shift 0 recoded.srt --encoding utf8-bom --no-backup --json
printf '\357\273\277' > recoded.want
cat reference.srt >> recoded.want
if ! cmp -s recoded.srt recoded.want; then
    fail "--encoding utf8-bom was ignored because nothing had to move"
fi
if echo "$output" | grep -q '"unchanged":true'; then
    fail "a file that was written again in another encoding was reported as unchanged"
fi

echo "== --encoding under --min-shift rewrites the file but keeps its timing"
cp reference.srt nudged.srt
run --shift 30 nudged.srt --no-backup
cp nudged.srt nudged.was
run reference.srt nudged.srt --min-shift 80 --encoding utf8-bom --force --no-backup --json
printf '\357\273\277' > nudged.want
cat nudged.was >> nudged.want
if ! cmp -s nudged.srt nudged.want; then
    fail "a file under --min-shift was moved when it only had to be written in another encoding"
fi
if ! echo "$output" | grep -q '"offset_ms":0,' || echo "$output" | grep -q '"unchanged":true'; then
    fail "a file written again in another encoding at its old timing was reported wrong"
fi

echo "== an old codepage file is read in the codepage it was written in"
printf '1\015\01200:00:01,000 --> 00:00:02,000\015\012Nie wiem, co si\352 sta\263o.\015\012Mo\277esz mi powiedzie\346, gdzie jest \243ukasz?\015\012\015\012' > polish.srt
printf '1\015\01200:00:01,000 --> 00:00:02,000\015\012Nie wiem, co si\304\231 sta\305\202o.\015\012Mo\305\274esz mi powiedzie\304\207, gdzie jest \305\201ukasz?\015\012\015\012' > polish.want
printf '1\015\01200:00:01,000 --> 00:00:02,000\015\012\330ekl jsem ti, \236e to nep\371jde.\015\012Pro\350 jsi mi to ne\370ekla d\370\355v?\015\012\015\012' > czech.srt
printf '1\015\01200:00:01,000 --> 00:00:02,000\015\012\305\230ekl jsem ti, \305\276e to nep\305\257jde.\015\012Pro\304\215 jsi mi to ne\305\231ekla d\305\231\303\255v?\015\012\015\012' > czech.want
printf '1\015\01200:00:01,000 --> 00:00:02,000\015\012\337 \355\345 \347\355\340\376, \367\362\356 \361\353\363\367\350\353\356\361\374.\015\012\322\373 \354\345\355\377 \361\353\373\370\350\370\374?\015\012\015\012' > russian.srt
printf '1\015\01200:00:01,000 --> 00:00:02,000\015\012\320\257 \320\275\320\265 \320\267\320\275\320\260\321\216, \321\207\321\202\320\276 \321\201\320\273\321\203\321\207\320\270\320\273\320\276\321\201\321\214.\015\012\320\242\321\213 \320\274\320\265\320\275\321\217 \321\201\320\273\321\213\321\210\320\270\321\210\321\214?\015\012\015\012' > russian.want
printf '1\015\01200:00:01,000 --> 00:00:02,000\015\012Det koster 5 \200, sagde hun \223nej\224.\015\012Vi ses p\345 mandag.\015\012\015\012' > western.srt
printf '1\015\01200:00:01,000 --> 00:00:02,000\015\012Det koster 5 \342\202\254, sagde hun \342\200\234nej\342\200\235.\015\012Vi ses p\303\245 mandag.\015\012\015\012' > western.want
for name in polish czech russian western; do
    run --shift 0 $name.srt --encoding utf8 --no-backup
    if ! cmp -s $name.srt $name.want; then
        fail "the $name file came out with the wrong letters"
    fi
done
printf '1\015\01200:00:01,000 --> 00:00:02,000\015\012Det koster 5 \200, sagde hun \223nej\224.\015\012Vi ses p\345 mandag.\015\012\015\012' > western.srt
cp western.srt western.was
run --shift 0 western.srt --encoding latin1 --no-backup
if ! cmp -s western.srt western.was; then
    fail "--encoding latin1 changed a file that was Windows-1252 already"
fi

case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*) ;;
    *)
        echo "== a batch job with a double quote in its path"
        mkdir -p "batch dir"
        cp pristine.srt 'batch dir/say "hi".srt'
        set +e
        output=$(printf '%s\n' '--shift -4200 "batch dir/say \"hi\".srt" --no-backup' | "$LAPSE" --batch 2>&1)
        set -e
        if ! cmp -s 'batch dir/say "hi".srt' reference.srt; then
            fail "the batch job did not find the file with a quote in its name"
        fi
        ;;
esac

echo "== TTML that counts from where its body and div begin"
{
    printf '<?xml version="1.0" encoding="utf-8"?>\n<tt xmlns="http://www.w3.org/ns/ttml">\n<body begin="1s"><div begin="2s">\n'
    for i in $(seq 0 39); do
        start=$((5000 + i * 7000 + SHIFT - 3000))
        printf '<p begin="%s" end="%s">line %d</p>\n' "$(timestamp $start | tr , .)" "$(timestamp $((start + 3000)) | tr , .)" "$i"
    done
    printf '</div></body></tt>\n'
} > nested.ttml
run reference.srt nested.ttml --force --no-backup --json
if ! echo "$output" | grep -q -- '"offset_ms":-4200'; then
    fail "the begin of the div was not added to its cues"
fi
if ! grep -q '<p begin="00:00:02.000" end="00:00:05.000">line 0</p>' nested.ttml; then
    fail "the TTML was not written back relative to its div"
fi

echo "== TTML with its root tag on a line of its own and no extension we know"
{
    printf '<?xml version="1.0" encoding="utf-8"?>\n<tt\n  xmlns="http://www.w3.org/ns/ttml">\n<body><div>\n'
    for i in $(seq 0 39); do
        start=$((5000 + i * 7000 + SHIFT))
        printf '<p begin="%s" end="%s">line %d</p>\n' "$(timestamp $start | tr , .)" "$(timestamp $((start + 3000)) | tr , .)" "$i"
    done
    printf '</div></body></tt>\n'
} > rootless.xml
run --shift -$SHIFT rootless.xml --no-backup
if [ "$status" != "$SOLID" ] || ! grep -q '<p begin="00:00:05.000" end="00:00:08.000">line 0</p>' rootless.xml; then
    fail "a TTML file named .xml with <tt on its own line was not read"
fi

echo "== a bracket that never closes is not a sound effect"
for i in $(seq 0 39); do
    start=$((5000 + i * 7000 + SHIFT))
    text="line $i"
    [ $((i % 3)) = 0 ] && text="(whispering
so nobody hears"
    [ $((i % 3)) = 1 ] && text="[door
slams]"
    printf "%d\n%s --> %s\n%s\n\n" $((i + 1)) "$(timestamp $start)" "$(timestamp $((start + 3000)))" "$text"
done > brackets.srt
run reference.srt brackets.srt --json --dry-run
if ! echo "$output" | grep -q '"ignored_cues":13,'; then
    fail "expected the 13 [door slams] cues to be ignored and the open brackets kept"
fi

echo "== SAMI sound effects are left out like in every other format"
{
    printf '<SAMI><BODY>\n'
    for i in $(seq 0 39); do
        start=$((5000 + i * 7000 + SHIFT))
        printf '<SYNC Start=%d><P Class=ENCC>line %d<br>more\n<SYNC Start=%d><P Class=ENCC>&nbsp;\n' $start $i $((start + 3000))
        if [ $((i % 4)) = 0 ]; then
            printf '<SYNC Start=%d><P Class=ENCC>[Music]&nbsp;\n<SYNC Start=%d><P Class=ENCC>&nbsp;\n' $((start + 3500)) $((start + 5000))
        fi
    done
    printf '</BODY></SAMI>\n'
} > effects.smi
run reference.srt effects.smi --json --dry-run
if ! echo "$output" | grep -q '"ignored_cues":10,'; then
    fail "expected the 10 [Music] cues in the SAMI file to be ignored"
fi

echo "== a cue out of order does not tear the file apart in split mode"
for i in $(seq 0 59); do
    start=$((5000 + i * 6000 + i * i * 37 % 2500))
    end=$((start + 1500 + i * 53 % 1500))
    if [ $((i % 10)) = 5 ]; then
        start=$((last - 500))
        end=$((start + 2000))
    fi
    last=$start
    printf "%d\n%s --> %s\nline %d\n\n" $((i + 1)) "$(timestamp $start)" "$(timestamp $end)" $i >> unordered-ref.srt
    printf "%d\n%s --> %s\nline %d\n\n" $((i + 1)) "$(timestamp $((start + SHIFT)))" "$(timestamp $((end + SHIFT)))" $i >> unordered.srt
done
run unordered-ref.srt unordered.srt split --json --dry-run
if ! echo "$output" | grep -q '"offsets":\[-4200\]'; then
    fail "expected one part moved by -4200"
fi

echo "== a subtitle reached through a link is written where the link points"
mkdir -p real
cp pristine.srt real/linked.srt
# Windows without developer mode copies instead of linking, nothing to test there
if ln -s real/linked.srt linked.srt 2> /dev/null && [ -L linked.srt ]; then
    run --shift -$SHIFT linked.srt --no-backup
    if [ ! -L linked.srt ]; then
        fail "the link was replaced by a file of its own"
    fi
    if ! cmp -s real/linked.srt reference.srt; then
        fail "the file behind the link was not moved"
    fi
fi

echo "== a subtitle written over keeps its permissions"
cp pristine.srt private.srt
chmod 600 private.srt
# chmod does not take on Windows, nothing to test there
if [ "$(ls -l private.srt | cut -c1-10)" = "-rw-------" ]; then
    run --shift -$SHIFT private.srt --no-backup
    if [ "$(ls -l private.srt | cut -c1-10)" != "-rw-------" ]; then
        fail "the subtitle came back as $(ls -l private.srt | cut -c1-10) instead of -rw-------"
    fi
fi

# a file size limit stands in for a disk that fills up, Windows has neither
case "$(uname -s)" in
    MINGW*|MSYS*|CYGWIN*) ;;
    *)
        echo "== a disk that fills up leaves the original whole"
        cp pristine.srt full.srt
        set +e
        output=$( (trap '' XFSZ; ulimit -f 1; "$LAPSE" --shift 1000 full.srt --no-backup) 2>&1 )
        status=$?
        set -e
        if [ "$status" = "$SOLID" ]; then
            fail "a write that ran out of room still came back as done"
        fi
        if ! cmp -s full.srt pristine.srt; then
            fail "the original was cut short by a write that ran out of room"
        fi
        ;;
esac

echo "== sound effects in a reference subtitle do not count either"
{
    cat reference.srt
    for i in $(seq 0 39); do
        start=$((9000 + i * 7000))
        printf "%d\n%s --> %s\n[door slams]\n\n" $((i + 41)) "$(timestamp $start)" "$(timestamp $((start + 1000)))"
    done
} > noisy.srt
run noisy.srt pristine.srt --dry-run
if ! echo "$output" | grep -q "against 40 stretches"; then
    fail "the [door slams] in the reference were lined up against"
fi

echo "== a batch job that works without saying anything is not an error"
cp pristine.srt undone.srt.bak
cp reference.srt undone.srt
output=$(printf '%s\n' '--undo undone.srt' '--undo undone.srt' | "$LAPSE" --batch 2> /dev/null | tr -d '\r')
if [ "$output" != '{"error":false}
{"error":true}' ]; then
    fail "expected an --undo that worked and then one with no backup left"
fi

# videos need ffmpeg to build and something to speak, not every box has both
line="The quick brown fox jumps over the lazy dog near the river bank."
if command -v ffmpeg > /dev/null && command -v espeak-ng > /dev/null; then
    espeak-ng -w said.wav -s 150 "$line"
elif command -v ffmpeg > /dev/null && command -v say > /dev/null; then
    say -o said.aiff "$line"
    ffmpeg -v error -y -i said.aiff said.wav
fi
if [ -f said.wav ]; then
    export LAPSE_CACHE="$WORK/cache"
    mkdir spoken
    ffmpeg -v error -y -i said.wav -ar 16000 -ac 1 spoken/line.wav
    python3 "$HERE/make-fixtures.py" spoken > /dev/null

    # unrelated.srt inside the video stands in for a track that is not the dialogue
    movie() {
        ffmpeg -v error -y -f lavfi -i color=c=black:s=160x120:r=5 -i spoken/audio.wav -i spoken/unrelated.srt \
            -map 0:v -map 1:a -map 2:s -c:v mpeg4 -c:a pcm_s16le -c:s srt -t 150 "$1"
    }

    echo "== a track inside that does not settle it sends us to the audio"
    movie doubtful.mkv
    run doubtful.mkv spoken/shifted.srt --json --dry-run
    if [ "$status" != "$SOLID" ] || ! echo "$output" | grep -q '"reference":"vad"'; then
        fail "expected a solid answer from the audio"
    fi
    run doubtful.mkv spoken/shifted.srt --json --dry-run --sub-track 0
    if ! echo "$output" | grep -q '"reference":"embedded"'; then
        fail "--sub-track was not respected"
    fi

    echo "== with no audio to go to the track inside is still the answer"
    ffmpeg -v error -y -i doubtful.mkv -map 0:v -map 0:s -c copy mute.mkv
    run mute.mkv spoken/shifted.srt --json --dry-run
    if [ "$status" != "$UNSURE" ] || ! echo "$output" | grep -q '"reference":"embedded"'; then
        fail "expected the answer from the subtitle track"
    fi

    echo "== a signs and songs track is not a reference"
    ffmpeg -v error -y -i mute.mkv -map 0 -c copy -metadata:s:s:0 title="Signs & Songs" signs.mkv
    run signs.mkv spoken/shifted.srt --dry-run
    if echo "$output" | grep -q "Using embedded subtitle track"; then
        fail "the signs track was used"
    fi

    ffmpeg -v error -y -i mute.mkv -i reference.srt -map 0 -map 1 -c copy -metadata:s:s:0 title="Signs & Songs" \
        -disposition:s:0 default -disposition:s:1 0 both.mkv
    "$LAPSE" both.mkv --no-backup > /dev/null 2>&1 || true
    if ! grep -q "^line 1$" both.lapse.srt; then
        fail "expected the dialogue to be taken out, not the signs"
    fi

    echo "== sound effects in a track inside the video do not count either"
    {
        cat reference.srt
        sed 's/^line .*/[door slams]/' reference.srt
        cat spoken/unrelated.srt
    } > padded.srt
    ffmpeg -v error -y -i mute.mkv -i padded.srt -map 0:v -map 1:s -c:v copy -c:s srt padded.mkv
    cues=$(grep -c -- '-->' padded.srt)
    run padded.mkv spoken/shifted.srt --dry-run
    if ! echo "$output" | grep -q "with $((cues - 40)) cues"; then
        fail "expected the 40 [door slams] to be left out of the track inside"
    fi

    echo "== the commentary is not what gets listened to"
    ffmpeg -v error -y -f lavfi -i color=c=black:s=160x120:r=5 -f lavfi -i anullsrc=r=16000:cl=mono -i spoken/audio.wav \
        -map 0:v -map 1:a -map 2:a -c:v mpeg4 -c:a pcm_s16le -t 150 \
        -disposition:a:0 default+comment -disposition:a:1 0 commented.mkv
    run commented.mkv spoken/shifted.srt --json --dry-run
    if [ "$status" != "$SOLID" ]; then
        fail "expected the second audio track to be used"
    fi
    unset LAPSE_CACHE
fi

# not every box this runs on has python
if command -v python3 > /dev/null; then
echo "== made for television: played too fast and cut for adverts"
python3 - << 'EOF'
import random
r = random.Random(1)


def ts(ms):
    ms = round(ms)
    return "%02d:%02d:%02d,%03d" % (ms // 3600000, ms // 60000 % 60, ms // 1000 % 60, ms % 1000)


def write(name, cues):
    with open(name, "w") as out:
        for i, (a, b) in enumerate(cues):
            out.write("%d\n%s --> %s\nline %d\n\n" % (i + 1, ts(a), ts(b), i))


talk, t = [], 20000
while t < 6000000:
    long = r.uniform(900, 4500)
    talk.append((t, t + long))
    t += long + r.expovariate(1 / 2500) + 150
# what a detector makes of it: late, short, with holes and with noises that are nobody talking
heard = [(a + r.gauss(80, 200), b - r.uniform(0, 700)) for a, b in talk if r.random() > .2]
t = 0
while t < talk[-1][1]:
    t += r.expovariate(1 / 14000)
    heard.append((t, t + r.uniform(300, 2500)))
write("tv_ref.srt", sorted(c for c in heard if c[1] - c[0] > 250))
write("tv_want.srt", talk)
adverts = [(1200000 * (i + 1), 120000 + 25000 * i) for i in range(4)]
late = [sum(long for at, long in adverts if a >= at) for a, _ in talk]
write("tv.srt", [((a + by) * 23.976 / 25, (b + by) * 23.976 / 25) for (a, b), by in zip(talk, late)])
EOF
run tv_ref.srt tv.srt --no-backup --json
# a line right at an advert can go either way, the rest cannot
off=$(python3 -c '
import re
got, want = ([((int(h) * 60 + int(m)) * 60 + int(s)) * 1000 + int(ms) for h, m, s, ms in
              re.findall(r"(\d+):(\d\d):(\d\d),(\d\d\d) -->", open(name).read())] for name in ("tv.srt", "tv_want.srt"))
print(sum(abs(a - b) > 400 for a, b in zip(got, want)))' | tr -d '\r')
if ! echo "$output" | grep -q '"parts":5,' || [ "$off" -gt 20 ]; then
    fail "expected the four adverts and the right rate, $off lines are off"
fi
fi

cd /
rm -rf "$WORK"
echo "engine looks good"
