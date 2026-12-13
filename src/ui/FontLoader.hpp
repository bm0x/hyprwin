// Loads the Nerd Font bundled with the installer (<exe dir>\fonts\*.ttf) into a
// private DirectWrite collection, so nothing has to be installed system-wide.
#pragma once

#include <windows.h>
#include <dwrite_3.h>

#include <filesystem>
#include <string>

namespace hw::ui {

// Returns an owned collection (caller Releases) or nullptr when the fonts
// folder is missing or the OS lacks DirectWrite 5 (pre Win10 1809).
inline IDWriteFontCollection* loadBundledFonts(IDWriteFactory* factory) {
    IDWriteFactory5* f5 = nullptr;
    if (FAILED(factory->QueryInterface(__uuidof(IDWriteFactory5), reinterpret_cast<void**>(&f5))) || !f5)
        return nullptr;

    wchar_t module[MAX_PATH]{};
    GetModuleFileNameW(nullptr, module, MAX_PATH);
    const std::filesystem::path dir = std::filesystem::path(module).parent_path() / L"fonts";

    IDWriteFontCollection* result = nullptr;
    std::error_code        ec;
    if (std::filesystem::is_directory(dir, ec)) {
        IDWriteFontSetBuilder1* builder = nullptr;
        if (SUCCEEDED(f5->CreateFontSetBuilder(&builder)) && builder) {
            bool any = false;
            for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
                if (entry.path().extension() != L".ttf" && entry.path().extension() != L".otf")
                    continue;
                IDWriteFontFile* file = nullptr;
                if (SUCCEEDED(f5->CreateFontFileReference(entry.path().c_str(), nullptr, &file)) && file) {
                    any |= SUCCEEDED(builder->AddFontFile(file));
                    file->Release();
                }
            }
            IDWriteFontSet* set = nullptr;
            if (any && SUCCEEDED(builder->CreateFontSet(&set)) && set) {
                IDWriteFontCollection1* coll = nullptr;
                if (SUCCEEDED(f5->CreateFontCollectionFromFontSet(set, &coll)) && coll)
                    result = coll;
                set->Release();
            }
            builder->Release();
        }
    }
    f5->Release();
    return result;
}

} // namespace hw::ui
