#include "core/WidgetManifest.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

int g_failures = 0;

void expect(bool condition, const char* what) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    } else
        std::printf("ok: %s\n", what);
}

const std::filesystem::path g_root = std::filesystem::temp_directory_path() / "hyprwin-widget-tests";

std::filesystem::path makePackage(const std::string& name, const std::string& manifest, const std::string& entryHtml) {
    const auto dir = g_root / name;
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);

    if (!manifest.empty()) {
        std::ofstream(dir / "widget.conf") << manifest;
    }
    if (!entryHtml.empty()) {
        std::ofstream(dir / "index.html") << entryHtml;
    }

    return dir;
}

const std::string kValidManifest = "name = clock\n"
                                   "version = 1.0.0\n"
                                   "author = someone\n"
                                   "entry = index.html\n"
                                   "permissions = bar.left, ipc.dispatch\n";

bool hasError(const hw::WidgetValidationResult& result, const std::string& fragment) {
    for (const auto& error : result.errors) {
        if (error.find(fragment) != std::string::npos)
            return true;
    }
    return false;
}

}

int main() {
    std::filesystem::remove_all(g_root);

    {
        const auto dir    = makePackage("valid", kValidManifest, "<html></html>");
        const auto result = hw::validateWidgetPackage(dir);
        expect(result.valid, "valid package is accepted");
        expect(result.manifest.name == "clock", "manifest name parsed");
        expect(result.manifest.permissions.size() == 2, "permissions parsed");
    }

    {
        const auto dir = makePackage("no-manifest", "", "<html></html>");
        expect(!hw::validateWidgetPackage(dir).valid, "missing widget.conf is rejected");
    }

    {
        const auto dir    = makePackage("traversal", "name = clock\nversion = 1\nentry = ../evil.html\n", "<html></html>");
        const auto result = hw::validateWidgetPackage(dir);
        expect(!result.valid, "entry with '..' is rejected");
        expect(hasError(result, "invalid entry"), "traversal reports an entry error");
    }

    {
        const auto dir    = makePackage("absolute", "name = clock\nversion = 1\nentry = C:/Windows/evil.html\n", "<html></html>");
        expect(!hw::validateWidgetPackage(dir).valid, "absolute entry path is rejected");
    }

    {
        const auto dir    = makePackage("bad-name", "name = Clock!/..\nversion = 1\nentry = index.html\n", "<html></html>");
        expect(!hw::validateWidgetPackage(dir).valid, "invalid widget name is rejected");
    }

    {
        const auto dir    = makePackage("bad-permission", "name = clock\nversion = 1\nentry = index.html\npermissions = ipc.everything\n", "<html></html>");
        const auto result = hw::validateWidgetPackage(dir);
        expect(!result.valid, "unknown permission is rejected");
        expect(hasError(result, "unknown permission"), "unknown permission is reported");
    }

    {
        const auto dir    = makePackage("dup-permission", "name = clock\nversion = 1\nentry = index.html\npermissions = notify, notify\n", "<html></html>");
        const auto result = hw::validateWidgetPackage(dir);
        expect(!result.valid, "duplicate permission is rejected");
        expect(hasError(result, "duplicate permission"), "duplicate permission is reported");
    }

    {
        const auto dir = makePackage("missing-entry", "name = clock\nversion = 1\nentry = index.html\n", "");
        expect(!hw::validateWidgetPackage(dir).valid, "missing entry file is rejected");
    }

    {
        const auto dir = makePackage("not-html", "name = clock\nversion = 1\nentry = script.js\n", "<html></html>");
        std::ofstream(dir / "script.js") << "alert(1)";
        expect(!hw::validateWidgetPackage(dir).valid, "non-html entry is rejected");
    }

    {
        const auto dir = makePackage("too-big", kValidManifest, "<html></html>");
        std::ofstream(dir / "blob.bin", std::ios::binary) << std::string(4096, 'x');
        expect(!hw::validateWidgetPackage(dir, 1024).valid, "package over the size limit is rejected");
    }

    {
        const auto dir = makePackage("unknown-key", "name = clock\nversion = 1\nentry = index.html\nmalicious = yes\n", "<html></html>");
        const auto result = hw::validateWidgetPackage(dir);
        expect(hasError(result, "unknown key"), "unknown manifest key is reported");
    }

    std::filesystem::remove_all(g_root);

    if (g_failures == 0) {
        std::printf("all widget tests passed\n");
        return 0;
    }

    std::fprintf(stderr, "%d widget test(s) failed\n", g_failures);
    return 1;
}
