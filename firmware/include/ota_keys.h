// Trusted firmware-signing keys of this device (esp-fleet-ota). PUBLIC keys only; no secret is stored here.
//
// ONE key for now:
//   key_id "esp-fleet-ota", OpenBao transit key version 1 (signatures arrive as "vault:v1:..."), ECDSA P-256.
//   SPKI-DER SHA-256 fingerprint: c47d4ef66aabd9cabc15d27b7d7437bb3c5eadb9ae1c17fe091c28125d1b661e
//   (a native test pins this fingerprint, so the key cannot drift silently).
//
// A break-glass key "esp-fleet-ota-breakglass" (bare base64 DER signatures, no vault version => key_version 0) will be added
// in a later release as a second entry of kOtaKeys. When the OpenBao key is rotated, add the new version as another entry
// (key_id "esp-fleet-ota", version 2) BEFORE signing with it, and remove version 1 only once every device runs a release that
// no longer needs it (docs/ota.md). The table is plain data: key ids must match the manifests' key_id byte for byte.
#pragma once
#include <cstddef>
#include <cstdint>
#include "fota_signature.h"
// inline (C++17): ONE definition program-wide, so the table the library gets is the table the tests inspect.

inline const char kOtaKeyEspFleetOtaV1Pem[] =
    "-----BEGIN PUBLIC KEY-----\n"
    "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAERtyf2PwsomNbJdb5jwyhFIhcflQh\n"
    "myWPC5ZCu0ul43WoXeAUQrgufNPsQqFvmHPmPBUXhnYA/SazzhnFSjyrtQ==\n"
    "-----END PUBLIC KEY-----\n";

inline const fota::TrustedKey kOtaKeys[] = {
    {"esp-fleet-ota", 1, (const uint8_t*)kOtaKeyEspFleetOtaV1Pem, sizeof(kOtaKeyEspFleetOtaV1Pem) - 1},
};
inline const size_t kOtaKeyCount = sizeof(kOtaKeys) / sizeof(kOtaKeys[0]);
// SHA-256 of the DER (SPKI) form of kOtaKeyEspFleetOtaV1Pem, lowercase hex.
inline const char kOtaKeyEspFleetOtaV1Fingerprint[] = "c47d4ef66aabd9cabc15d27b7d7437bb3c5eadb9ae1c17fe091c28125d1b661e";
