#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace hw {

// Metadata of an installable widget package, read from widget.conf:
//
//   name = clock
//   version = 1.0.0
//   author = someone
//   entry = index.html
//   permissions = bar.left, ipc.dispatch
//
// Widgets are untrusted UI. The manifest only declares intent; the host
// enforces it (see docs/DESIGN.md, "Modelo de seguridad").
struct WidgetManifest {
    std::string              name;
    std::string              version;
    std::string              author;
    std::string              entry;
    std::vector<std::string> permissions;
};

struct WidgetValidationResult {
    bool                     valid = false;
    WidgetManifest           manifest;
    std::vector<std::string> errors;
};

// Validates a widget package directory before installation:
// - widget.conf exists and parses
// - name/version/author/entry are well formed
// - entry is a relative .html path that stays inside the package
// - every permission is known and unique
// - the package contains no symlinks and stays under `maxPackageBytes`
WidgetValidationResult validateWidgetPackage(const std::filesystem::path& packageDir, std::uintmax_t maxPackageBytes = 5 * 1024 * 1024);

}
