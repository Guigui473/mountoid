#!/usr/bin/env bash
# Mountoid — SPDX-License-Identifier: GPL-3.0-or-later
#
# End-to-end tests: mounts the mock backend (a local folder that follows
# MTP rules) through FUSE and exercises the file system like Finder would.
# Linux only (needs /dev/fuse and fusermount3).
set -u

BIN=$(realpath "${1:-./build/mountoid-fs}")
WORK=$(mktemp -d /tmp/mountoid-test.XXXXXX)
PASS=0
FAIL=0
PID=

say()  { printf '\033[1m%s\033[0m\n' "$*"; }
ok()   { PASS=$((PASS + 1)); printf '  \033[32mok\033[0m   %s\n' "$*"; }
ko()   { FAIL=$((FAIL + 1)); printf '  \033[31mFAIL\033[0m %s\n' "$*"; }
check() { local d=$1; shift; if "$@"; then ok "$d"; else ko "$d"; fi; }

cleanup() {
    if [ -n "$PID" ] && kill -0 "$PID" 2>/dev/null; then
        fusermount3 -u "$MNT" 2>/dev/null
        sleep 0.5
        kill "$PID" 2>/dev/null
    fi
    rm -rf "$WORK"
}
trap cleanup EXIT

PHONE=$WORK/phone
STORE="$PHONE/Internal shared storage"
MNT=$WORK/mnt
STG=$WORK/staging
UNS=$WORK/unsent
EVENTS=$WORK/events.log
mkdir -p "$STORE/DCIM/Camera" "$STORE/Download" "$STORE/Music/Album" "$MNT"
head -c 3000000 /dev/urandom > "$STORE/DCIM/Camera/IMG_0001.jpg"
head -c 52428811 /dev/urandom > "$STORE/DCIM/Camera/VID_0001.mp4"
printf 'hello phone\n' > "$STORE/Download/doc.txt"
printf 'old content that is long\n' > "$STORE/Download/replace-me.txt"
# Accented name as Android stores it (NFC: U+00E9).
printf 'accent\n' > "$STORE/Download/$(printf 'relev\xc3\xa9s.pdf')"
for i in $(seq 1 2000); do : > "$STORE/Music/Album/track-$i.mp3"; done

start() {
    : > "$EVENTS"
    "$BIN" mount --mock "$PHONE" --mountpoint "$MNT" --staging "$STG" \
        --unsent "$UNS" --ttl 1 "$@" > "$EVENTS" 2> "$WORK/stderr.log" &
    PID=$!
    for _ in $(seq 1 100); do
        grep -q '"event":"mounted"' "$EVENTS" && return 0
        sleep 0.1
    done
    echo "mount failed:"; cat "$EVENTS" "$WORK/stderr.log"
    exit 1
}

stop() {
    fusermount3 -u "$MNT"
    local rc=0
    wait "$PID" || rc=$?
    PID=
    return $rc
}

# Wait until no upload is pending (based on helper events).
settle() {
    for _ in $(seq 1 300); do
        local started done failed
        started=$(grep -c '"event":"upload_start"' "$EVENTS")
        done=$(grep -c '"event":"upload_done"' "$EVENTS")
        failed=$(grep -c '"event":"upload_failed"' "$EVENTS")
        if [ "$started" -eq $((done + failed)) ]; then
            sleep 0.3
            started2=$(grep -c '"event":"upload_start"' "$EVENTS")
            [ "$started2" -eq "$started" ] && return 0
        fi
        sleep 0.1
    done
    return 1
}

no_tmp_left() { ! find "$PHONE" -name '.mountoid-*' | grep -q .; }

say "1. Montage et lecture"
start
check "racine visible" test -d "$MNT/DCIM/Camera"
check "fichier virtuel .metadata_never_index" test -f "$MNT/.metadata_never_index"
check "lecture photo identique" cmp -s "$STORE/DCIM/Camera/IMG_0001.jpg" "$MNT/DCIM/Camera/IMG_0001.jpg"
check "lecture vidéo 50 Mo identique" cmp -s "$STORE/DCIM/Camera/VID_0001.mp4" "$MNT/DCIM/Camera/VID_0001.mp4"
check "lecture partielle (seek au milieu)" bash -c \
    "cmp -s <(dd if='$STORE/DCIM/Camera/VID_0001.mp4' bs=1 skip=33333333 count=70000 2>/dev/null) \
            <(dd if='$MNT/DCIM/Camera/VID_0001.mp4' bs=1 skip=33333333 count=70000 2>/dev/null)"
check "lecture de la fin (tail)" bash -c "[ \"\$(tail -c 1000 '$STORE/DCIM/Camera/VID_0001.mp4' | md5sum)\" = \"\$(tail -c 1000 '$MNT/DCIM/Camera/VID_0001.mp4' | md5sum)\" ]"
check "taille exacte (stat)" test "$(stat -c %s "$MNT/DCIM/Camera/VID_0001.mp4")" = 52428811
T0=$(date +%s.%N)
N=$(ls "$MNT/Music/Album" | wc -l)
T1=$(date +%s.%N)
check "dossier de 2000 fichiers listé ($N, $(echo "$T1 - $T0" | bc) s)" test "$N" = 2000
check "stat d'un fichier du gros dossier" test -f "$MNT/Music/Album/track-1999.mp3"
check "df fonctionne" bash -c "df '$MNT' | grep -q mountoid"
check "inodes : listage = stat, uniques, stables (copie Finder)" python3 -c "
import os, sys
d = '$MNT/DCIM/Camera'
seen = set()
for e in os.scandir(d):
    st = os.stat(e.path)
    assert e.inode() == st.st_ino, (e.name, e.inode(), st.st_ino)
    assert st.st_ino not in seen and st.st_ino not in (0, 0xffffffff), e.name
    seen.add(st.st_ino)
    assert os.stat(e.path).st_ino == st.st_ino
assert os.stat('$MNT/DCIM').st_ino != os.stat('$MNT/Download').st_ino
"
cp -r "$MNT/DCIM" "$WORK/dcim-copy"
check "copie d'un dossier entier depuis le téléphone" diff -rq "$STORE/DCIM" "$WORK/dcim-copy"

say "1b. Noms accentués (le Finder les envoie décomposés, NFD)"
NFC_NAME=$(printf 'relev\xc3\xa9s.pdf')
NFD_NAME=$(printf 'releve\xcc\x81s.pdf')
check "nom accentué ouvert en NFD (Finder)" grep -q accent "$MNT/Download/$NFD_NAME"
check "nom accentué ouvert en NFC" grep -q accent "$MNT/Download/$NFC_NAME"
check "une seule entrée dans le listage" test "$(ls "$MNT/Download" | grep -c '^relev')" = 1
printf 'neuf\n' > "$MNT/Download/$(printf 'cafe\xcc\x81.txt')"
mkdir "$MNT/Download/$(printf 'e\xcc\x81te\xcc\x81')"
settle
check "fichier créé en NFD, envoyé en NFC" test -f "$STORE/Download/$(printf 'caf\xc3\xa9.txt')"
check "dossier créé en NFD, envoyé en NFC" test -d "$STORE/Download/$(printf '\xc3\xa9t\xc3\xa9')"
check "fichier créé relu en NFD" grep -q neuf "$MNT/Download/$(printf 'cafe\xcc\x81.txt')"
mv "$MNT/Download/$NFD_NAME" "$MNT/Download/$NFC_NAME" 2>/dev/null
check "renommage NFD -> NFC sans effet" test -f "$STORE/Download/$NFC_NAME"
cp -r "$MNT/Download" "$WORK/dl-copy"
check "copie d'un dossier aux noms accentués" diff -rq "$STORE/Download" "$WORK/dl-copy"

say "2. Écriture"
head -c 7000000 /dev/urandom > "$WORK/new.bin"
cp "$WORK/new.bin" "$MNT/Download/new.bin"
check "relecture immédiate (avant envoi)" cmp -s "$WORK/new.bin" "$MNT/Download/new.bin"
settle
check "fichier envoyé au téléphone" cmp -s "$WORK/new.bin" "$STORE/Download/new.bin"

printf 'brand new\n' > "$MNT/Download/replace-me.txt"
settle
check "écrasement d'un fichier existant" bash -c "[ \"\$(cat '$STORE/Download/replace-me.txt')\" = 'brand new' ]"
check "aucun fichier temporaire restant" no_tmp_left

printf 'more\n' >> "$MNT/Download/doc.txt"
settle
check "ajout en fin de fichier" bash -c "[ \"\$(cat '$STORE/Download/doc.txt')\" = \"\$(printf 'hello phone\nmore')\" ]"

truncate -s 3 "$MNT/Download/doc.txt"
settle
check "truncate" bash -c "[ \"\$(cat '$STORE/Download/doc.txt')\" = 'hel' ]"

: > "$MNT/Download/empty.txt"
settle
check "fichier vide" test -f "$STORE/Download/empty.txt" -a ! -s "$STORE/Download/empty.txt"

mkdir -p "$WORK/many"
for i in $(seq 1 30); do head -c $((RANDOM * 10)) /dev/urandom > "$WORK/many/f$i.dat"; done
cp -r "$WORK/many" "$MNT/Download/"
settle
check "copie d'un dossier de 30 fichiers" diff -rq "$WORK/many" "$STORE/Download/many"

say "3. Dossiers, renommage, suppression"
mkdir "$MNT/Nouveau dossier"
check "mkdir" test -d "$STORE/Nouveau dossier"
mv "$MNT/Download/new.bin" "$MNT/Download/renamed.bin"
check "renommer un fichier" test -f "$STORE/Download/renamed.bin" -a ! -e "$STORE/Download/new.bin"
mv "$MNT/Download/renamed.bin" "$MNT/Nouveau dossier/"
check "déplacer un fichier" cmp -s "$WORK/new.bin" "$STORE/Nouveau dossier/renamed.bin"
mv "$MNT/Nouveau dossier" "$MNT/Dossier renommé"
check "renommer un dossier" test -f "$STORE/Dossier renommé/renamed.bin"
check "contenu après renommage" cmp -s "$WORK/new.bin" "$MNT/Dossier renommé/renamed.bin"
rm "$MNT/Dossier renommé/renamed.bin"
check "supprimer un fichier" test ! -e "$STORE/Dossier renommé/renamed.bin"
touch "$MNT/Dossier renommé/.DS_Store"
rmdir "$MNT/Dossier renommé"
check "rmdir (avec .DS_Store fantôme)" test ! -e "$STORE/Dossier renommé"
rm -r "$MNT/Download/many"
check "rm -r" test ! -e "$STORE/Download/many"
mkdir "$MNT/x" && echo a > "$MNT/x/a" && settle
check "rmdir non vide refusé" bash -c "! rmdir '$MNT/x' 2>/dev/null"
rm -r "$MNT/x"

say "4. Enregistrement « sûr » (fichier temporaire puis renommage)"
printf 'v2\n' > "$MNT/Download/.doc.txt.sb-1234"
mv "$MNT/Download/.doc.txt.sb-1234" "$MNT/Download/doc.txt"
settle
check "remplacement par renommage" bash -c "[ \"\$(cat '$STORE/Download/doc.txt')\" = 'v2' ]"
check "temporaire absent du téléphone" test ! -e "$STORE/Download/.doc.txt.sb-1234"
check "aucun fichier temporaire restant" no_tmp_left

say "5. Résidus macOS"
printf 'finder' > "$MNT/Download/.DS_Store"
printf 'adouble' > "$MNT/Download/._doc.txt"
settle
check ".DS_Store lisible sur le volume" grep -q finder "$MNT/Download/.DS_Store"
check ".DS_Store jamais envoyé" test ! -e "$STORE/Download/.DS_Store"
check "._* jamais envoyé" test ! -e "$STORE/Download/._doc.txt"
check "mkdir .Trashes refusé" bash -c "! mkdir '$MNT/.Trashes' 2>/dev/null"
check "attributs étendus en mémoire" python3 -c "
import os
p='$MNT/Download/doc.txt'
os.setxattr(p,'user.test',b'value')
assert os.getxattr(p,'user.test')==b'value'
assert 'user.test' in os.listxattr(p)
os.removexattr(p,'user.test')
"

say "6. Modifications faites sur le téléphone"
printf 'from phone\n' > "$STORE/Download/phone-made.txt"
sleep 1.3
check "nouveau fichier visible (readdir)" bash -c "ls '$MNT/Download' | grep -q phone-made.txt"
check "contenu correct" grep -q 'from phone' "$MNT/Download/phone-made.txt"
rm "$STORE/Download/phone-made.txt"
sleep 1.3
check "fichier supprimé côté téléphone disparaît" bash -c "! ls '$MNT/Download' | grep -q phone-made.txt"
printf 'direct\n' > "$STORE/Download/direct-stat.txt"
sleep 1.3
check "stat direct d'un nouveau fichier" test -f "$MNT/Download/direct-stat.txt"

say "7. Écritures concurrentes"
for i in $(seq 1 8); do head -c 2000000 /dev/urandom > "$WORK/p$i"; done
CPS=()
for i in $(seq 1 8); do cp "$WORK/p$i" "$MNT/Download/p$i" & CPS+=($!); done
wait "${CPS[@]}"
settle
okc=1; for i in $(seq 1 8); do cmp -s "$WORK/p$i" "$STORE/Download/p$i" || okc=0; done
check "8 copies en parallèle" test $okc = 1

say "2b. Mac -> téléphone : la copie suit l'envoi réel"
stop
MOCK_MBPS=20 start
head -c 20000000 /dev/urandom > "$WORK/live.bin"
t0=$(date +%s.%N)
cp "$WORK/live.bin" "$MNT/Download/live.bin"
t1=$(date +%s.%N)
check "fichier sur le téléphone dès la fin de cp" cmp -s "$WORK/live.bin" "$STORE/Download/live.bin"
check "cp dure le temps de l'envoi (20 Mo à 20 Mo/s)" python3 -c "import sys; sys.exit(0 if $t1-$t0 > 0.8 else 1)"
check "envoyé pendant l'écriture" grep -q 'while it was being copied' "$WORK/stderr.log"
check "progression émise" grep -q '"event":"upload_progress","name":"live.bin"' "$EVENTS"
python3 - "$WORK/live.bin" "$MNT/Download/finder.bin" <<'PY'
import sys
d = open(sys.argv[1], 'rb').read()
open(sys.argv[2], 'wb').close()            # the Finder creates the file and closes it,
f = open(sys.argv[2], 'r+b', buffering=0)  # then reopens it to write the data
for i in range(0, len(d), 1 << 20):
    f.write(d[i:i + (1 << 20)])
f.close()
PY
check "copie façon Finder (créé vide puis rouvert) : envoyé pendant la copie" grep -q 'sent "finder.bin" while it was being copied' "$WORK/stderr.log"
check "copie façon Finder : contenu complet" cmp -s "$WORK/live.bin" "$STORE/Download/finder.bin"
check "copie façon Finder : pas de reste" no_tmp_left
head -c 9000000 /dev/urandom > "$WORK/over.bin"
python3 - "$WORK/over.bin" "$MNT/Download/finder.bin" <<'PY'
import sys
d = open(sys.argv[1], 'rb').read()
f = open(sys.argv[2], 'wb', buffering=0)   # existing file, emptied (O_TRUNC)
for i in range(0, len(d), 1 << 20):
    f.write(d[i:i + (1 << 20)])
f.close()
PY
check "remplacement d'un fichier existant : envoyé pendant l'écriture" bash -c "[ \$(grep -c 'sent \"finder.bin\" while it was being copied' '$WORK/stderr.log') = 2 ]"
check "remplacement : nouveau contenu, un seul fichier" cmp -s "$WORK/over.bin" "$STORE/Download/finder.bin"
check "remplacement : pas de reste" no_tmp_left
python3 - "$MNT/Download/rewrite.bin" "$WORK/rewrite.bin" <<'PY'
import os, sys
d = bytearray(os.urandom(10_500_000))
f = open(sys.argv[1], 'wb', buffering=0)
for i in range(0, len(d), 1 << 20):
    f.write(d[i:i + (1 << 20)])
new = os.urandom(4096)                     # bytes already on the phone, written again
f.seek(1_000_000); f.write(new); d[1_000_000:1_004_096] = new
tail = len(d) - 3000                       # last page written again
f.seek(tail); f.write(d[tail:])
f.close()
open(sys.argv[2], 'wb').write(d)
PY
check "réécriture après envoi : contenu final sur le téléphone" cmp -s "$WORK/rewrite.bin" "$STORE/Download/rewrite.bin"
check "réécriture après envoi : envoyé pendant la copie" grep -q 'sent "rewrite.bin" while it was being copied (10.5 MB, 0.0 MB written twice)' "$WORK/stderr.log"
python3 - "$MNT/Download/threads.bin" "$WORK/threads.bin" <<'PY'
import os, sys, threading
d = os.urandom(24 << 20)
fd = os.open(sys.argv[1], os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o644)
def w(k):
    for i in range(k, 24, 2):
        os.pwrite(fd, d[i << 20:(i + 1) << 20], i << 20)
t = [threading.Thread(target=w, args=(k,)) for k in (0, 1)]
[x.start() for x in t]; [x.join() for x in t]
os.close(fd)
open(sys.argv[2], 'wb').write(d)
PY
check "deux écritures en parallèle : contenu complet" cmp -s "$WORK/threads.bin" "$STORE/Download/threads.bin"
check "deux écritures en parallèle : envoyé pendant la copie" grep -q 'sent "threads.bin" while it was being copied' "$WORK/stderr.log"
check "réécritures : pas de reste" no_tmp_left
rm -f "$MNT/Download/rewrite.bin" "$MNT/Download/threads.bin"
rm -f "$MNT/Download/finder.bin"
python3 - "$MNT/Download/listed.bin" "$MNT/Download" <<'PY'
import os, sys
f = open(sys.argv[1], 'wb', buffering=0)
f.write(os.urandom(9000000))
import time; time.sleep(1.3)
seen = [n for n in os.listdir(sys.argv[2]) if n.startswith('.mountoid-')]
f.write(b'end'); f.close()
sys.exit(1 if seen else 0)
PY
check "nom temporaire jamais visible dans le dossier" test $? = 0
check "fichier listé pendant l'envoi : complet" bash -c "[ \$(stat -c %s '$STORE/Download/listed.bin') = 9000003 ]"
check "aucun fichier temporaire restant (envoi direct)" no_tmp_left
head -c 3000000 /dev/urandom > "$WORK/small.bin"
cp "$WORK/small.bin" "$MNT/Download/small.bin"
check "petit fichier sur le téléphone dès la fin de cp" cmp -s "$WORK/small.bin" "$STORE/Download/small.bin"
python3 - "$WORK/live.bin" "$MNT/Download/shuffled.bin" <<'PY'
import sys
d = open(sys.argv[1], 'rb').read()
f = open(sys.argv[2], 'wb', buffering=0)
f.write(d[:6000000]); f.seek(12000000); f.write(d[12000000:]); f.seek(6000000); f.write(d[6000000:12000000])
f.close()
PY
check "écriture dans le désordre : contenu complet" cmp -s "$WORK/live.bin" "$STORE/Download/shuffled.bin"
check "écriture dans le désordre : envoyé pendant la copie" grep -q 'sent "shuffled.bin" while it was being copied' "$WORK/stderr.log"
check "écriture dans le désordre : pas de reste" no_tmp_left
python3 - "$MNT/Download/renamed-live.bin" "$MNT/Download/renamed-final.bin" <<'PY'
import os, sys
f = open(sys.argv[1], 'wb', buffering=0)
f.write(os.urandom(9000000)); os.rename(sys.argv[1], sys.argv[2]); f.write(b'end'); f.close()
PY
check "renommé pendant l'écriture" bash -c "[ \$(stat -c %s '$STORE/Download/renamed-final.bin') = 9000003 ] && [ ! -e '$STORE/Download/renamed-live.bin' ]"
check "renommé : pas de reste" no_tmp_left
python3 - "$MNT/Download/gone-live.bin" <<'PY'
import os, sys
f = open(sys.argv[1], 'wb', buffering=0)
f.write(os.urandom(9000000)); os.unlink(sys.argv[1]); f.write(b'x'); f.close()
PY
settle
check "supprimé pendant l'écriture : rien sur le téléphone" bash -c "[ ! -e '$STORE/Download/gone-live.bin' ]"
check "supprimé : pas de reste" no_tmp_left
rm -f "$MNT/Download/listed.bin" "$MNT/Download/live.bin" "$MNT/Download/small.bin" "$MNT/Download/shuffled.bin" "$MNT/Download/renamed-final.bin"
stop
MOCK_NO_EDIT=1 start
cp "$WORK/live.bin" "$MNT/Download/noedit.bin"
check "sans édition partielle : fichier envoyé à la fermeture" cmp -s "$WORK/live.bin" "$STORE/Download/noedit.bin"
rm -f "$MNT/Download/noedit.bin"
stop
MOCK_NO_EDIT=1 MOCK_MBPS=2 MOUNTOID_UPLOAD_WAIT=1 start
head -c 8000000 /dev/urandom > "$WORK/slow.bin"
t0=$(date +%s.%N)
cp "$WORK/slow.bin" "$MNT/Download/slow.bin"
t1=$(date +%s.%N)
check "envoi long à la fermeture : la fermeture ne bloque pas au-delà du délai" python3 -c "import sys; sys.exit(0 if $t1-$t0 < 3 else 1)"
check "envoi long : poursuivi en arrière-plan" grep -q '"slow.bin" still being sent after 1 s' "$WORK/stderr.log"
settle
check "envoi long : fichier complet sur le téléphone" cmp -s "$WORK/slow.bin" "$STORE/Download/slow.bin"
rm -f "$MNT/Download/slow.bin"
stop

say "8. Éjection avec envois en attente"
head -c 30000000 /dev/urandom > "$WORK/big.bin"
MOUNTOID_ASYNC_UPLOAD=1 start
cp "$WORK/big.bin" "$MNT/Download/big.bin"
stop
check "le démontage attend la fin des envois" cmp -s "$WORK/big.bin" "$STORE/Download/big.bin"
check "événement exit émis" grep -q '"event":"exit"' "$EVENTS"
check "dossier de staging nettoyé" test ! -e "$STG"

say "9. Appareil sans lecture partielle ni déplacement"
MOCK_NO_PARTIAL=1 MOCK_NO_MOVE=1 start
check "lecture complète (copie locale)" cmp -s "$STORE/DCIM/Camera/VID_0001.mp4" "$MNT/DCIM/Camera/VID_0001.mp4"
mkdir -p "$MNT/A"; echo hi > "$MNT/A/f.txt"; settle
mv "$MNT/A/f.txt" "$MNT/f-moved.txt" 2>/dev/null
settle
check "déplacement via copie+suppression (EXDEV)" bash -c "[ \"\$(cat '$STORE/f-moved.txt')\" = hi ] && [ ! -e '$STORE/A/f.txt' ]"
rm -r "$MNT/A" "$MNT/f-moved.txt"
stop

say "10. Débranchement pendant un envoi"
MOCK_MBPS=2 MOCK_GONE_FILE="$WORK/unplugged" start
head -c 4000000 /dev/urandom > "$WORK/lost.bin"
cp "$WORK/lost.bin" "$MNT/Download/lost.bin" 2>/dev/null & CP=$!
for _ in $(seq 1 100); do grep -q '"event":"upload_start"' "$EVENTS" && break; sleep 0.05; done
touch "$WORK/unplugged"
cprc=0; wait "$CP" || cprc=$?
check "la copie signale l'échec au Finder" test "$cprc" != 0
rc=0; wait "$PID" || rc=$?
PID=
fusermount3 -u "$MNT" 2>/dev/null
check "le helper s'arrête (code 3)" test "$rc" = 3
check "événement device_gone" grep -q '"event":"device_gone"' "$EVENTS"
check "pas de copie dans Unsent (l'original reste sur le Mac)" bash -c "! ls '$UNS' 2>/dev/null | grep -q lost.bin"
check "échec signalé au Finder et à l'app" grep -q '"event":"upload_failed","name":"lost.bin".*"reason":"unplugged","reported":1' "$EVENTS"
check "rien sur le téléphone" test ! -e "$STORE/Download/lost.bin"
rm -f "$WORK/unplugged"

say "10b. Débranchement pendant un envoi direct (gros fichier)"
MOCK_MBPS=8 MOCK_GONE_FILE="$WORK/unplugged" start
head -c 20000000 /dev/urandom > "$WORK/lost2.bin"
cp "$WORK/lost2.bin" "$MNT/Download/lost2.bin" 2>/dev/null & CP=$!
for _ in $(seq 1 200); do grep -q '"event":"upload_progress","name":"lost2.bin"' "$EVENTS" && break; sleep 0.05; done
touch "$WORK/unplugged"
cprc=0; wait "$CP" || cprc=$?
check "la copie signale l'échec au Finder" test "$cprc" != 0
rc=0; wait "$PID" || rc=$?
PID=
fusermount3 -u "$MNT" 2>/dev/null
check "le helper s'arrête (code 3)" test "$rc" = 3
check "pas de copie dans Unsent" bash -c "! ls '$UNS' 2>/dev/null | grep -q lost2.bin"
check "morceau resté sur le téléphone (câble arraché)" bash -c "find '$PHONE' -name '.mountoid-*lost2.bin' | grep -q ."
rm -f "$WORK/unplugged"
start
ls "$MNT/Download" > /dev/null
check "morceau supprimé au montage suivant" no_tmp_left
check "toujours rien sous le vrai nom" test ! -e "$STORE/Download/lost2.bin"
stop

say "10c. Téléphone plein"
MOCK_MAX_FILE=6000000 start
head -c 12000000 /dev/urandom > "$WORK/full.bin"
out=$(cp "$WORK/full.bin" "$MNT/Download/full.bin" 2>&1); cprc=$?
check "envoi direct : le Finder reçoit « plus d'espace »" bash -c "[ $cprc != 0 ] && echo '$out' | grep -qi 'space'"
check "envoi direct : rien sur le téléphone" bash -c "[ ! -e '$STORE/Download/full.bin' ]"
check "envoi direct : pas de reste" no_tmp_left
check "envoi direct : fichier absent du Finder" test ! -e "$MNT/Download/full.bin"
stop
MOCK_MAX_FILE=6000000 MOCK_NO_EDIT=1 start
out=$(cp "$WORK/full.bin" "$MNT/Download/full2.bin" 2>&1); cprc=$?
check "envoi à la fermeture : le Finder reçoit « plus d'espace »" bash -c "[ $cprc != 0 ] && echo '$out' | grep -qi 'space'"
check "envoi à la fermeture : rien sur le téléphone" bash -c "[ ! -e '$STORE/Download/full2.bin' ]"
check "envoi à la fermeture : fichier absent du Finder" test ! -e "$MNT/Download/full2.bin"
check "pas de copie dans Unsent" bash -c "! ls '$UNS' 2>/dev/null | grep -q full"
stop

say "11. Plusieurs stockages (mémoire interne + carte SD)"
mkdir -p "$PHONE/SD card/DCIM"
echo sd > "$PHONE/SD card/DCIM/sd.txt"
start
check "un dossier par stockage" bash -c "ls '$MNT' | grep -q 'Internal shared storage' && ls '$MNT' | grep -q 'SD card'"
check "lecture sur la carte SD" grep -q sd "$MNT/SD card/DCIM/sd.txt"
check "pas de fichier à la racine virtuelle" bash -c "! touch '$MNT/nope' 2>/dev/null"
echo x > "$MNT/SD card/DCIM/new.txt"; settle
check "écriture sur la carte SD" grep -q x "$PHONE/SD card/DCIM/new.txt"
mv "$MNT/SD card/DCIM/new.txt" "$MNT/Internal shared storage/Download/" 2>/dev/null; settle
check "déplacement entre stockages" bash -c "grep -q x '$STORE/Download/new.txt' && [ ! -e '$PHONE/SD card/DCIM/new.txt' ]"
stop
rm -rf "$PHONE/SD card"

say "13. Lecture anticipée (gros fichier, lien lent)"
head -c 48000000 /dev/urandom > "$STORE/DCIM/big.mp4"
MOCK_MBPS=200 start
check "lecture séquentielle intacte" cmp -s "$STORE/DCIM/big.mp4" "$MNT/DCIM/big.mp4"
check "lectures en désordre intactes" python3 - "$STORE/DCIM/big.mp4" "$MNT/DCIM/big.mp4" <<'PY'
import random, sys
a = open(sys.argv[1], 'rb').read()
f = open(sys.argv[2], 'rb')
random.seed(3)
for _ in range(200):
    off = random.randrange(0, len(a))
    n = random.choice([1, 4096, 131072, 1048576, 3000000])
    f.seek(off)
    if f.read(n) != a[off:off + n]:
        sys.exit(1)
# sequential with a slow reader, then a jump back
f.seek(0)
got = bytearray()
while True:
    b = f.read(1048576)
    if not b:
        break
    got += b
f.seek(1234567)
ok = bytes(got) == a and f.read(10) == a[1234567:1234577]
sys.exit(0 if ok else 1)
PY
check "deux lecteurs du même fichier en parallèle" bash -c "cmp -s '$STORE/DCIM/big.mp4' '$MNT/DCIM/big.mp4' & cmp -s '$STORE/DCIM/big.mp4' '$MNT/DCIM/big.mp4'; a=\$?; wait \$!; b=\$?; test \$a = 0 -a \$b = 0"
stop
rm -f "$STORE/DCIM/big.mp4"

say "12. Icône du volume"
head -c 300000 /dev/urandom > "$WORK/icon.icns"
start --volicon "$WORK/icon.icns"
check "icône servie à la racine (.VolumeIcon.icns)" cmp -s "$WORK/icon.icns" "$MNT/.VolumeIcon.icns"
check "icône en lecture seule" bash -c "! rm -f '$MNT/.VolumeIcon.icns' 2>/dev/null && test -f '$MNT/.VolumeIcon.icns'"
check "icône jamais envoyée au téléphone" bash -c "! find '$PHONE' -name '.VolumeIcon.icns' | grep -q ."
stop

echo
say "Résultat : $PASS réussis, $FAIL échoués"
[ "$FAIL" -eq 0 ]
