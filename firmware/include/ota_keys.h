// Trusted firmware-signing keys of this device (esp-fleet-ota). PUBLIC keys only; no secret is stored here.
//
// Every build (production esp32c3, esp32c3-rollbacktest, esp32c3-bench):
//   key_id "esp-fleet-ota", OpenBao transit key version 1 (signatures arrive as "vault:v1:..."), ECDSA P-256.
//   SPKI-DER SHA-256 fingerprint: c47d4ef66aabd9cabc15d27b7d7437bb3c5eadb9ae1c17fe091c28125d1b661e
//
// The bench build ONLY (PSU_BENCH_BUILD, set by config.h for env:esp32c3-bench only), as a SECOND entry:
//   key_id "esp-fleet-ota-dev", OpenBao transit key version 1, ECDSA P-256. It signs dev-channel manifests (bench images) only.
//   Copied verbatim from esp-fleet-ota keys/esp-fleet-ota-dev-v1.pem at commit ecf779377e5a232b3ecf6b68fea16140a3db7100.
//   SPKI-DER SHA-256 fingerprint: d9601240ee1ad5c40bebc0a4487f803360aceb53c2547ba007785c5e94aa392b
//   A production image must never contain it (it would accept anything signed for the bench): native tests check the table of both
//   flavours, and scripts/check_dev_key.sh checks the built images (docs/ota.md release checklist).
//
// Native tests pin both fingerprints (computed from the PEM text below), so a key cannot drift silently.
//
// A break-glass key "esp-fleet-ota-breakglass" (bare base64 DER signatures, no vault version => key_version 0) will be added
// in a later release as another entry of kOtaKeys. When the OpenBao key is rotated, add the new version as another entry
// (key_id "esp-fleet-ota", version 2) BEFORE signing with it, and remove version 1 only once every device runs a release that
// no longer needs it (docs/ota.md). The table is plain data: key ids must match the manifests' key_id byte for byte.
#pragma once
#include <cstddef>
#include <cstdint>
#include "config.h"
#include "fota_signature.h"
// inline (C++17): ONE definition program-wide, so the table the library gets is the table the tests inspect.

inline const char kOtaKeyEspFleetOtaV1Pem[] =
    "-----BEGIN PUBLIC KEY-----\n"
    "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAERtyf2PwsomNbJdb5jwyhFIhcflQh\n"
    "myWPC5ZCu0ul43WoXeAUQrgufNPsQqFvmHPmPBUXhnYA/SazzhnFSjyrtQ==\n"
    "-----END PUBLIC KEY-----\n";
// SHA-256 of the DER (SPKI) form of kOtaKeyEspFleetOtaV1Pem, lowercase hex.
inline const char kOtaKeyEspFleetOtaV1Fingerprint[] = "c47d4ef66aabd9cabc15d27b7d7437bb3c5eadb9ae1c17fe091c28125d1b661e";

#if PSU_BENCH_BUILD
// esp-fleet-ota-dev v1: BENCH BUILD ONLY (see above). Fingerprint d9601240ee1ad5c40bebc0a4487f803360aceb53c2547ba007785c5e94aa392b.
inline const char kOtaKeyEspFleetOtaDevV1Pem[] =
    "-----BEGIN PUBLIC KEY-----\n"
    "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAETty0Qjnvvops1rN8ZJkRSEw0QOBz\n"
    "qhpCpAHKK7jsJompsJpl5yDzNTANyiYtaXhKYc5WvD6mrJq/h4cxSAusAw==\n"
    "-----END PUBLIC KEY-----\n";
inline const char kOtaKeyEspFleetOtaDevV1Fingerprint[] = "d9601240ee1ad5c40bebc0a4487f803360aceb53c2547ba007785c5e94aa392b";
#endif

inline const fota::TrustedKey kOtaKeys[] = {
    {"esp-fleet-ota", 1, (const uint8_t*)kOtaKeyEspFleetOtaV1Pem, sizeof(kOtaKeyEspFleetOtaV1Pem) - 1},
#if PSU_BENCH_BUILD
    {"esp-fleet-ota-dev", 1, (const uint8_t*)kOtaKeyEspFleetOtaDevV1Pem, sizeof(kOtaKeyEspFleetOtaDevV1Pem) - 1},
#endif
};
inline const size_t kOtaKeyCount = sizeof(kOtaKeys) / sizeof(kOtaKeys[0]);
