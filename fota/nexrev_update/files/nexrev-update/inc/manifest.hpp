#pragma once
// The release manifest (see docs/README.md for a full example):
//
// {
//   "release": {
//     "releaseId": "nexrev-fleet-2026.11.0",      required
//     "sequence": 42,                             required, whole number >= 1: the
//                                                 device refuses a LOWER sequence than
//                                                 it has accepted (replay/downgrade
//                                                 protection); raise it every publish
//     "releaseDate": "2026-11-01",                optional, informational
//     "notes": "...",                             optional, informational
//     "components": [
//       {
//         "component": "nrf91_app",               required, unique, [A-Za-z0-9_.-]
//         "provider": "nexrev",                   optional, informational
//         "name": "tricard-app",                  optional, informational
//         "version": "v2.2.8-14-gabc1234",        required: target version
//         "compatibility": [ {...}, ... ],        required, see device_props.hpp
//         "firmware": {
//           "url": "https://.../fota/current/firmware/nrf91_app/v2.2.8/app.hex",
//           "sha256": "<64 hex>",                 required (no placeholders)
//           "sizeBytes": 1750856                  required, exact size
//         },
//         "stepHandler": {
//           "name": "mcuboot_swap",               required, [A-Za-z0-9_.-]
//           "url": "https://.../fota/current/step_handlers/mcuboot_swap/1.0.0/mcuboot_swap.sh",
//           "sha256": "<64 hex>",                 url/sha256/sizeBytes: all or none.
//           "sizeBytes": 9688                     Given: the handler as ONE script
//         },                                      (<script> <step> <component> ...),
//                                                 downloaded only if the component
//                                                 is updated, used for all its steps.
//                                                 None: <handler_dir>/<name>/.
//                                                 See docs/HANDLERS.md.
//         "rebootRequired": false                 optional: applied last, takes
//       }                                         effect on the next i.MX93 boot
//     ]
//   }
// }

#include "json.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace nexrev {

struct Component {
    std::string name;          // "component"
    std::string provider;
    std::string display_name;  // "name"
    std::string version;
    Json compatibility;        // array of objects
    std::string url;
    std::string sha256;        // lowercase hex
    std::uint64_t size_bytes = 0;
    std::string file_name;     // local name: last path segment of url
    std::string handler;       // "stepHandler"."name"
    // "stepHandler" url/sha256/sizeBytes (optional): empty script_url = use the
    // installed handler <handler_dir>/<handler>/.
    std::string script_url;
    std::string script_sha256;
    std::uint64_t script_size_bytes = 0;
    std::string script_file_name;  // last path segment of script_url (--local)
    bool reboot_required = false;
    // D20: "enabled": false -- skipped before the compatibility check,
    // nothing downloaded for it. The block is still validated.
    bool enabled = true;
};

struct Manifest {
    std::string release_id;
    std::uint64_t sequence = 0;
    std::string release_date;
    std::string notes;
    std::vector<Component> components;
};

// Validates everything; throws Fatal with a message naming the bad field.
Manifest parse_manifest(const std::string& text, const std::string& source);

}  // namespace nexrev
