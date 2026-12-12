#include "WidgetManifest.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <set>

namespace {

using hw::WidgetManifest;

constexpr std::size_t kMaxNameLength    = 64;
constexpr std::size_t kMaxVersionLength = 32;
constexpr std::size_t kMaxAuthorLength  = 128;
constexpr std::size_t kMaxEntryLength   = 256;
constexpr std::uintmax_t kMaxFiles      = 2048;

// Capabilities a widget may request. Everything else is rejected.
const std::set<std::string> kAllowedPermissions = {
    "bar.center",
    "bar.left",
    "bar.right",
    "ipc.dispatch",
    "ipc.events",
    "notify",
};

std::string trim(const std::string& text) {
    const auto isSpace = [](unsigned char character) { return std::isspace(character) != 0; };
    const auto begin   = std::find_if_not(text.begin(), text.end(), isSpace);
    const auto end     = std::find_if_not(text.rbegin(), text.rend(), isSpace).base();
    if (begin >= end)
        return {};
    return std::string(begin, end);
}

bool validName(const std::string& name) {
    if (name.empty() || name.size() > kMaxNameLength)
        return false;

    return std::all_of(name.begin(), name.end(), [](unsigned char character) {
        return std::islower(character) || std::isdigit(character) || character == '-' || character == '_' || character == '.';
    });
}

// A safe entry is a relative .html path without '..' components, drive
// letters or leading separators.
bool validEntry(const std::string& entry) {
    if (entry.empty() || entry.size() > kMaxEntryLength)
        return false;

    if (entry.find('\0') != std::string::npos)
        return false;

    if (entry.front() == '/' || entry.front() == '\\')
        return false;

    if (entry.size() >= 2 && std::isalpha(static_cast<unsigned char>(entry.front())) && entry[1] == ':')
        return false;

    const std::filesystem::path path(entry);
    if (path.extension() != ".html")
        return false;

    for (const auto& part : path) {
        if (part == "..")
            return false;
    }

    return true;
}

WidgetManifest parseManifest(const std::filesystem::path& file, std::vector<std::string>& errors) {
    WidgetManifest manifest;

    std::ifstream stream(file);
    if (!stream) {
        errors.emplace_back("cannot open widget.conf");
        return manifest;
    }

    std::string line;
    int         lineNumber = 0;
    while (std::getline(stream, line)) {
        ++lineNumber;

        if (const auto comment = line.find('#'); comment != std::string::npos)
            line.erase(comment);

        line = trim(line);
        if (line.empty())
            continue;

        const auto equals = line.find('=');
        if (equals == std::string::npos) {
            errors.push_back("widget.conf:" + std::to_string(lineNumber) + ": expected key = value");
            continue;
        }

        const std::string key   = trim(line.substr(0, equals));
        const std::string value = trim(line.substr(equals + 1));

        if (key == "name")
            manifest.name = value;
        else if (key == "version")
            manifest.version = value;
        else if (key == "author")
            manifest.author = value;
        else if (key == "entry")
            manifest.entry = value;
        else if (key == "permissions") {
            std::string current;
            for (const char character : value) {
                if (character == ',') {
                    if (!current.empty())
                        manifest.permissions.push_back(current);
                    current.clear();
                } else if (!std::isspace(static_cast<unsigned char>(character)))
                    current += character;
            }
            if (!current.empty())
                manifest.permissions.push_back(current);
        } else
            errors.push_back("widget.conf:" + std::to_string(lineNumber) + ": unknown key '" + key + "'");
    }

    return manifest;
}

}

namespace hw {

WidgetValidationResult validateWidgetPackage(const std::filesystem::path& packageDir, std::uintmax_t maxPackageBytes) {
    WidgetValidationResult result;
    std::error_code        error;

    if (!std::filesystem::is_directory(packageDir, error)) {
        result.errors.push_back("package directory does not exist: " + packageDir.string());
        return result;
    }

    const auto manifestPath = packageDir / "widget.conf";
    if (!std::filesystem::is_regular_file(manifestPath, error)) {
        result.errors.emplace_back("missing widget.conf");
        return result;
    }

    result.manifest = parseManifest(manifestPath, result.errors);
    const auto& manifest = result.manifest;

    if (!validName(manifest.name))
        result.errors.emplace_back("invalid widget name: lowercase letters, digits, '-', '_' and '.' only (1-64 chars)");

    if (manifest.version.empty() || manifest.version.size() > kMaxVersionLength)
        result.errors.emplace_back("invalid widget version (required, max 32 chars)");

    if (manifest.author.size() > kMaxAuthorLength)
        result.errors.emplace_back("author field is too long (max 128 chars)");

    if (!validEntry(manifest.entry))
        result.errors.emplace_back("invalid entry: must be a relative .html path without '..'");

    std::set<std::string> seenPermissions;
    for (const auto& permission : manifest.permissions) {
        if (!kAllowedPermissions.contains(permission))
            result.errors.push_back("unknown permission '" + permission + "'");
        else if (!seenPermissions.insert(permission).second)
            result.errors.push_back("duplicate permission '" + permission + "'");
    }

    if (validEntry(manifest.entry)) {
        const auto entryPath = packageDir / manifest.entry;
        if (!std::filesystem::is_regular_file(entryPath, error))
            result.errors.push_back("entry file does not exist: " + manifest.entry);
        else {
            const auto base = std::filesystem::weakly_canonical(packageDir, error);
            const auto file = std::filesystem::weakly_canonical(entryPath, error);
            if (!error) {
                std::string baseStr = base.generic_string();
                if (!baseStr.empty() && baseStr.back() == '/')
                    baseStr.pop_back();

                const std::string fileStr = file.generic_string();
                const bool        inside =
                    fileStr.size() > baseStr.size() && fileStr.compare(0, baseStr.size(), baseStr) == 0 && fileStr[baseStr.size()] == '/';
                if (!inside)
                    result.errors.emplace_back("entry escapes the package directory");
            }
        }
    }

    std::uintmax_t totalBytes = 0;
    std::uintmax_t fileCount  = 0;

    for (std::filesystem::recursive_directory_iterator it(packageDir, std::filesystem::directory_options::skip_permission_denied, error), end;
         !error && it != end; it.increment(error)) {
        const auto& entry = *it;

        if (entry.is_symlink(error)) {
            result.errors.push_back("package contains a symlink: " + entry.path().lexically_relative(packageDir).generic_string());
            it.disable_recursion_pending();
            continue;
        }

        if (entry.is_regular_file(error)) {
            totalBytes += entry.file_size(error);
            ++fileCount;
        }
    }

    if (error)
        result.errors.push_back("failed to inspect package: " + error.message());

    if (fileCount > kMaxFiles)
        result.errors.push_back("package contains too many files (" + std::to_string(fileCount) + " > " + std::to_string(kMaxFiles) + ")");

    if (totalBytes > maxPackageBytes)
        result.errors.push_back("package is too large (" + std::to_string(totalBytes) + " > " + std::to_string(maxPackageBytes) + " bytes)");

    result.valid = result.errors.empty();
    return result;
}

}
