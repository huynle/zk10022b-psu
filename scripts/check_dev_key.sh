#!/bin/sh
# Release gate: is the DEV signing key (esp-fleet-ota-dev v1) inside a built firmware image?
#
#   scripts/check_dev_key.sh --absent  firmware.bin    exit 0 if the image does NOT contain it (production esp32c3, rollbacktest)
#   scripts/check_dev_key.sh --present firmware.bin    exit 0 if the image DOES contain it (esp32c3-bench)
#
# Exit 1 = the check failed, 2 = usage error or unreadable image (never a pass). The needles are the two base64 lines of the dev key's PEM
# (firmware/include/ota_keys.h, kOtaKeyEspFleetOtaDevV1Pem; fingerprint d9601240...392b); --absent also refuses the key id. A native test
# (test_ota) runs this script against images made from the embedded PEM, so the needles cannot drift from the key. See docs/ota.md.
set -u
mode="${1:-}"
img="${2:-}"
case "$mode" in --absent|--present) ;; *) echo "usage: $0 --absent|--present <firmware.bin>" >&2; exit 2 ;; esac
[ -n "$img" ] && [ -f "$img" ] && [ -r "$img" ] || { echo "check_dev_key: cannot read image: $img" >&2; exit 2; }

line1='MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAETty0Qjnvvops1rN8ZJkRSEw0QOBz'
line2='qhpCpAHKK7jsJompsJpl5yDzNTANyiYtaXhKYc5WvD6mrJq/h4cxSAusAw=='
keyid='esp-fleet-ota-dev'

found() { LC_ALL=C grep -a -q -F -e "$1" -- "$img"; }

if [ "$mode" = "--absent" ]; then
    bad=0
    for n in "$line1" "$line2" "$keyid"; do
        if found "$n"; then echo "check_dev_key: $img CONTAINS the dev key ($n)" >&2; bad=1; fi
    done
    [ "$bad" = 0 ] && echo "check_dev_key: $img: no dev key (ok)"
    exit "$bad"
fi
for n in "$line1" "$line2"; do
    found "$n" || { echo "check_dev_key: $img does NOT contain the dev key ($n)" >&2; exit 1; }
done
echo "check_dev_key: $img: dev key present (ok)"
exit 0
