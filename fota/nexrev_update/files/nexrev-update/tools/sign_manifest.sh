#!/bin/sh
# Ed25519 release keys and manifest signatures (needs OpenSSL 3.x).
#
#   sign_manifest.sh genkey release.key release.pub   new key pair (keep release.key SECRET,
#                                                     never on a device or in the repo)
#   sign_manifest.sh sign   release.key manifest.json -> manifest.json.sig (64 raw bytes)
#   sign_manifest.sh verify release.pub manifest.json  check manifest.json.sig
#
# Publish manifest.json and manifest.json.sig side by side on the server.
# Sign the exact bytes you publish: any later edit (even whitespace)
# invalidates the signature. release.pub is built into production binaries
# (-DNEXREV_MANIFEST_PUBKEYS=release.pub).
#
# Set OPENSSL=/path/to/openssl if the default one is LibreSSL (macOS).

set -eu
OPENSSL=${OPENSSL:-openssl}

usage() {
    sed -n '2,8p' "$0" >&2
    exit 2
}

[ $# -ge 1 ] || usage
case $1 in
genkey)
    [ $# -eq 3 ] || usage
    umask 077
    "$OPENSSL" genpkey -algorithm ed25519 -out "$2"
    "$OPENSSL" pkey -in "$2" -pubout -out "$3"
    echo "private key: $2 (keep secret)"
    echo "public key:  $3"
    ;;
sign)
    [ $# -eq 3 ] || usage
    "$OPENSSL" pkeyutl -sign -inkey "$2" -rawin -in "$3" -out "$3.sig"
    echo "signed: $3.sig"
    ;;
verify)
    [ $# -eq 3 ] || usage
    "$OPENSSL" pkeyutl -verify -pubin -inkey "$2" -rawin -in "$3" -sigfile "$3.sig"
    ;;
*)
    usage
    ;;
esac
