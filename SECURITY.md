# Security

## Reporting a vulnerability

Please report security issues privately through GitHub's **"Report a vulnerability"** button (Security tab -> Advisories) of
this repository, not in a public issue. Include the firmware version (`psu_info.fw_version`), what you did and what happened.
You should get an answer within a week.

This firmware controls a power supply that can output up to 125 V / 22 A. Anything that lets a caller bypass the on-device
limits, the output lease, the tighten-only protection rule or the OTA signature check is in scope and treated as urgent.

## Keys and secrets

- **Signing keys are never in this repository.** The firmware contains only the public key it trusts
  (`firmware/include/ota_keys.h`, fingerprint pinned by a test); the private key stays in the owner's signing service.
- Wi-Fi passwords, tunnel tokens, MQTT passwords and the OTA password are runtime settings stored in the device's NVS, entered
  on the USB console or the setup portal. `firmware/include/secrets.h` (an optional dev seed) is git-ignored; only
  `secrets.example.h` with placeholders is committed.
- If a tunnel token is exposed, revoke the tunnel in the gateway portal and create a new one.
