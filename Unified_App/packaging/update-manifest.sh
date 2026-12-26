#!/usr/bin/env bash
# Writes <folder>/update-manifest.txt, which installed copies read to find a
# newer build (src/update/Manifest.h has the format): the commit, its time and
# the SHA-512 of every file in the folder, signed with UPDATE_SIGNING_KEY.
#
#   UPDATE_SIGNING_KEY=<PEM> update-manifest.sh <folder> <version>
#
# For a throwaway build with a key of its own, UPDATE_PUBLIC_KEY_OVERRIDE is that
# key's public half.
set -euo pipefail
: "${UPDATE_SIGNING_KEY:?is not set, so installed copies would refuse this release}"
DIR=$1
VERSION=$2
HERE=$(dirname "$(readlink -f "$0")")
COMMIT=$(git -C "$HERE" rev-parse HEAD)
TIME=$(git -C "$HERE" show -s --format=%ct HEAD)
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

rm -f "$DIR/update-manifest.txt"
{
    printf 'labrador-update 1\ncommit %s\ntime %s\nversion %s\n' "$COMMIT" "$TIME" "$VERSION"
    (cd "$DIR" && sha512sum --text -- *)
} > "$WORK/body"
(umask 077 && printf '%s\n' "$UPDATE_SIGNING_KEY" > "$WORK/key.pem")

# The app has the public half built in. A different key would be accepted here
# and refused by every installed copy.
WANT=$(sed -n 's/.*set(LABRADOR_UPDATE_PUBLIC_KEY "\([0-9a-f]*\)".*/\1/p' "$HERE/../CMakeLists.txt")
GOT=$(openssl pkey -in "$WORK/key.pem" -pubout -outform DER | tail -c 32 | od -An -tx1 | tr -d ' \n')
if [ "${UPDATE_PUBLIC_KEY_OVERRIDE:-$WANT}" != "$GOT" ]; then
    echo "UPDATE_SIGNING_KEY is not the key whose public half is in CMakeLists.txt" >&2
    exit 1
fi

openssl pkeyutl -sign -rawin -inkey "$WORK/key.pem" -in "$WORK/body" -out "$WORK/sig"
{ cat "$WORK/body"; printf 'signature %s\n' "$(od -An -v -tx1 "$WORK/sig" | tr -d ' \n')"; } > "$DIR/update-manifest.txt"
cat "$DIR/update-manifest.txt"
