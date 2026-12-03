// macOS/Linux port of image_io.cpp: PNG (and JPEG) through stb_image and
// stb_image_write instead of Windows Imaging Component; the folder listing
// through std::filesystem. Same results: RGBA8, rows top to bottom.
#include "image_io.h"

#include <cstdio>
#include <filesystem>
#include <fnmatch.h>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#include "stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

bool png_load(const std::string& path, int& w, int& h, std::vector<uint8_t>& rgba) {
    int n = 0;
    stbi_uc* px = stbi_load(path.c_str(), &w, &h, &n, 4);
    if (!px) return false;
    bool ok = w > 0 && h > 0;
    if (ok) rgba.assign(px, px + size_t(w) * h * 4);
    stbi_image_free(px);
    return ok;
}

bool png_save(const std::string& path, int w, int h, const uint8_t* rgba) {
    return w > 0 && h > 0 && stbi_write_png(path.c_str(), w, h, 4, rgba, w * 4) != 0;
}

std::vector<std::string> list_files(const std::string& dir, const char* pattern) {
    std::vector<std::string> out;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
        std::string name = e.path().filename().string();
        if (fnmatch(pattern, name.c_str(), FNM_CASEFOLD) == 0) out.push_back(name);   // (as Windows: any case)
    }
    return out;
}

void list_hashes(const std::string& dir, std::unordered_set<uint64_t>& out) {
    for (const std::string& name : list_files(dir, "*.png")) {
        unsigned long long hash = 0;
        if (sscanf(name.c_str(), "%16llx", &hash) == 1) out.insert(hash);
    }
}
