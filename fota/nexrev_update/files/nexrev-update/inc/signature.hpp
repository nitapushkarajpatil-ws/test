#pragma once
// Ed25519 manifest signatures (OpenSSL libcrypto).
//
// The server publishes manifest.json and manifest.json.sig: the Ed25519
// signature of the exact manifest.json bytes, either raw (64 bytes) or
// base64. Sign with tools/sign_manifest.sh. Public keys are PEM
// ("-----BEGIN PUBLIC KEY-----").

#include <string>
#include <vector>

namespace nexrev {

struct PublicKey {
    std::string label;  // where it came from, for messages
    std::string pem;
};

// Keys compiled into the binary (CMake: -DNEXREV_MANIFEST_PUBKEYS=...).
std::vector<PublicKey> builtin_public_keys();

// Returns "" if any key verifies the signature (matched_label set), else why not.
std::string verify_manifest_signature(const std::string& manifest, const std::string& signature_file,
                                      const std::vector<PublicKey>& keys, std::string& matched_label);

}  // namespace nexrev
