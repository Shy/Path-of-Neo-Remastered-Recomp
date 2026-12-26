// The game in assets: its files, or a disc image (.iso) with this executable's xbe on it. The xbe must be the one
// this executable was recompiled from; another release's would run its own data under this code.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <string_view>

#include "app/app.h"
#include "core/log.h"
#include "image_symbols.h"
#include "kernel/crypto.h"
#include "kernel/disc.h"
#include "app/test_dialog.h"  // LOCAL (PON): no modal dialogs in self tests

extern const char kImageSha1[];  // the xbe recompiled into this executable, written by CMake

namespace app {

namespace {

namespace fs = std::filesystem;

// assets beside the exe or in any folder above it (the build output)
fs::path FindAssets() {
    auto dir = ExeDir();
    std::error_code ec;
    for (int i = 0; i < 6; i++) {
        if (fs::is_directory(dir / "assets", ec)) return dir / "assets";
        if (!dir.has_parent_path() || dir.parent_path() == dir) break;
        dir = dir.parent_path();
    }
    return {};
}

// the xbe this executable was recompiled from, or another release of it with its own config
bool Runs(const std::string& sha) {
    if (sha == kImageSha1) return true;
    for (auto& [xbe, release] : kGame.releases)
        if (std::string_view(xbe) == IMAGE_XBE && sha == release) return true;
    return false;
}

bool ReadHostFile(const fs::path& path, std::vector<uint8_t>& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), {});
    return true;
}

}  // namespace

std::string Sha1(const std::vector<uint8_t>& data) {
    alignas(8) uint8_t ctx[128];
    uint8_t digest[20];
    crypto::ShaInit(ctx);
    crypto::ShaUpdate(ctx, data.data(), data.size());
    crypto::ShaFinal(ctx, digest);
    std::string hex;
    for (uint8_t b : digest) {
        hex += "0123456789abcdef"[b >> 4];
        hex += "0123456789abcdef"[b & 15];
    }
    return hex;
}

fs::path RememberedGamePath() {
    std::ifstream f(ExeDir() / "game_path.txt", std::ios::binary);
    std::string line;
    if (!f || !std::getline(f, line)) return {};
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) line.pop_back();
    if (line.empty()) return {};
    std::error_code ec;
    fs::path p = fs::u8path(line);
    return fs::exists(p, ec) ? p : fs::path{};
}

bool RememberGamePath(const fs::path& path) {
    std::ofstream f(ExeDir() / "game_path.txt", std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f << reinterpret_cast<const char*>(path.u8string().c_str()) << "\n";
    return bool(f);
}

std::string PathText(const fs::path& path) {
    const auto u = path.u8string();
    return {reinterpret_cast<const char*>(u.c_str()), u.size()};
}

static std::wstring LowerExtension(const fs::path& path) {
    std::wstring ext = path.extension().wstring();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](wchar_t c) { return wchar_t(std::towlower(c)); });
    return ext;
}

bool IsGameFolder(const fs::path& path) {
    std::error_code ec;
    return fs::is_directory(path, ec) || LowerExtension(path) == L".xbe";
}

fs::path GameFolderOf(const fs::path& path) {
    std::error_code ec;
    return fs::is_directory(path, ec) ? path : path.parent_path();
}

bool ReadGame(const fs::path& path, GameFiles& game) {
    game.dir = GameFolderOf(path);
    if (IsGameFolder(path)) return ReadHostFile(game.dir / IMAGE_XBE, game.xbe);
    kernel::Disc disc;
    std::string error;
    return disc.Open(path, error) && disc.Load(IMAGE_XBE, game.xbe);
}

// why an image is no Xbox disc, by what it is instead
static std::string NotXbox(const fs::path& path) {
    std::ifstream f(path, std::ios::binary);
    std::string head(0x8100, '\0');
    f.read(head.data(), std::streamsize(head.size()));
    head.resize(size_t(f.gcount()));
    if (head.size() >= 0x8028 && head.compare(0x8001, 5, "CD001") == 0 && head.compare(0x8008, 11, "PLAYSTATION") == 0)
        return "That is a PlayStation 2 disc. This port needs the original Xbox version.";
    if (head.size() >= 0x20 && head.compare(0x1C, 4, "\xC2\x33\x9F\x3D") == 0)
        return "That is a GameCube disc. This port needs the original Xbox version.";
    return "That is not an Xbox disc image, or it is damaged.";
}

// one file, folder or image: is it this game? (LOCAL ETM, the launcher's game file window; LOCAL (PON) texts)
GameProbe CheckGamePath(const fs::path& path) {
    GameProbe r;
    r.path = path;
    auto no = [&r](const char* title, const char* detail, const char* found) {
        r.title = title;
        r.detail = detail;
        r.found = found;
        return r;
    };
    std::error_code ec;
    if (!fs::exists(path, ec)) return no("That file is not there any more", "It may have been moved or deleted. Choose it again.", "Nothing");
    const std::wstring ext = LowerExtension(path);
    const bool folder = IsGameFolder(path);
    r.name = folder ? "Extracted game files" : PathText(path.filename());
    if (ext == L".7z" || ext == L".zip" || ext == L".rar" || ext == L".gz")
        return no("This file is still zipped",
                  "Extract it first, then choose the .iso file inside. The launcher does not open .zip, .7z or .rar files.",
                  "Compressed archive");
    if (!folder && ext != L".iso" && ext != L".xiso")
        return no("This is not a disc file", "Choose a file that ends in .iso, made from your own Xbox disc.", "Not a disc image");
    GameFiles game;
    if (!ReadGame(path, game)) {
        if (folder) return no("There is no game in that folder", "The folder has no default.xbe. Choose the .iso, or the folder the disc was extracted to.", "A folder without default.xbe");
        kernel::Disc disc;
        std::string error;
        if (disc.Open(path, error))
            return no("This file could not be read", "It may be damaged or only partly copied. Copy it from your disc again, then retry.", "Not a complete disc file");
        const std::string why = NotXbox(path);
        if (why.find("PlayStation") != std::string::npos)
            return no("This is the PlayStation 2 version",
                      "The port only works with the original Xbox version. If you own the Xbox disc, choose that file instead.",
                      "PlayStation 2 disc");
        if (why.find("GameCube") != std::string::npos)
            return no("This is a GameCube disc", "The port only works with the original Xbox version of the game. Choose the file from your Xbox disc.", "GameCube disc");
        return no("This file could not be read", "It may be damaged or only partly copied. Copy it from your disc again, then retry.", "Not a complete disc file");
    }
    const std::string sha = Sha1(game.xbe);
    const bool right = Runs(sha);
    LOGR("Game check: %s sha1 %s%s", PathText(path).c_str(), sha.c_str(), right ? "" : ", not this release");
    if (right) {
        r.state = 1;
        r.detail = "The Matrix: Path of Neo, original Xbox, North America. Ready to play.";
        return r;
    }
    // the title ID in the xbe's certificate tells another release of this game from another game
    uint32_t base = 0, cert = 0, title = 0, region = 0;
    if (game.xbe.size() > 0x180) {
        std::memcpy(&base, &game.xbe[0x104], 4);
        std::memcpy(&cert, &game.xbe[0x118], 4);
        if (const uint64_t at = uint64_t(cert) - base + 8; cert >= base && at + 4 <= game.xbe.size()) std::memcpy(&title, &game.xbe[size_t(at)], 4);
        if (const uint64_t at = uint64_t(cert) - base + 0xA0; cert >= base && at + 4 <= game.xbe.size()) std::memcpy(&region, &game.xbe[size_t(at)], 4);
    }
    r.state = title == 0x4947007C ? 2 : 0;
    if (r.state == 2 && !(region & 1))
        return r.state = 2, no("This is the European (PAL) version",
                               "It is the right game, but its files are laid out differently. The port needs the North American Xbox disc.",
                               "Original Xbox version, Europe (PAL)");
    if (r.state == 2)
        return no("This is a different release of Path of Neo",
                  "It is the right game, but not the release the port was made from. The port needs the North American Xbox disc.",
                  "Original Xbox version, another release");
    return no("This is a different Xbox game", "The disc reads fine, but it is not Path of Neo. Check the file name and choose again.",
              "Another original Xbox game");
}

// what the game search would find now, without asking the player anything
GameProbe ProbeGame() {
    std::vector<fs::path> tries;
    std::error_code ec;
    if (fs::path c = RememberedGamePath(); !c.empty()) tries.push_back(c);
    if (fs::path a = FindAssets(); !a.empty()) {
        if (fs::exists(a / IMAGE_XBE, ec)) tries.push_back(a);
        std::vector<fs::path> isos;
        for (auto& e : fs::directory_iterator(a, ec)) {
            std::wstring ext = e.path().extension().wstring();
            std::transform(ext.begin(), ext.end(), ext.begin(), [](wchar_t ch) { return wchar_t(std::towlower(ch)); });
            if (ext == L".iso") isos.push_back(e.path());
        }
        std::sort(isos.begin(), isos.end());
        tries.insert(tries.end(), isos.begin(), isos.end());
    }
    GameProbe other;
    for (const fs::path& t : tries) {
        GameProbe r = CheckGamePath(t);
        if (r.state == 1) return r;
        if (r.state == 2 && other.state == 0) other = r;
    }
    if (other.state) return other;
    GameProbe none;
    none.detail = "Press Load game file to choose your disc image (.iso).";
    return none;
}

bool FindGame(GameFiles& game) {
    fs::path assets = FindAssets();
    std::vector<fs::path> isos;
    std::error_code ec;
    if (!assets.empty())
        for (auto& e : fs::directory_iterator(assets, ec)) {
            std::wstring ext = e.path().extension().wstring();
            std::transform(ext.begin(), ext.end(), ext.begin(), [](wchar_t c) { return wchar_t(std::towlower(c)); });
            if (ext == L".iso" && e.is_regular_file(ec)) isos.push_back(e.path());
        }
    std::sort(isos.begin(), isos.end());

    // the first copy with this xbe wins, the extracted files before any image; another release is kept to offer
    GameFiles other;
    std::unique_ptr<kernel::Disc> other_disc;
    fs::path other_name;
    auto consider = [&](const fs::path& name, std::vector<uint8_t> xbe, std::unique_ptr<kernel::Disc> disc, fs::path dir) {
        std::string sha = Sha1(xbe);
        bool match = Runs(sha);
        LOGR("Game: %s in %s, sha1 %s%s", IMAGE_XBE, name.string().c_str(), sha.c_str(), match ? "" : ", another release");
        if (match) {
            game = {dir, std::move(xbe)};
            kernel::MountDisc(std::move(disc));
            return true;
        }
        if (other_name.empty()) {
            other = {dir, std::move(xbe)};
            other_disc = std::move(disc);
            other_name = name;
        }
        return false;
    };

    std::vector<uint8_t> xbe;
    // LOCAL (ETM): the file the player chose in the launcher (game_path.txt beside the exe): an image, or the folder or
    // default.xbe of an extracted copy. It goes first.
    const fs::path chosen = RememberedGamePath();
    if (!chosen.empty()) {
        std::wstring ext = chosen.extension().wstring();
        std::transform(ext.begin(), ext.end(), ext.begin(), [](wchar_t c) { return wchar_t(std::towlower(c)); });
        if (ext == L".iso") isos.insert(isos.begin(), chosen);
        else {
            const fs::path dir = fs::is_directory(chosen, ec) ? chosen : chosen.parent_path();
            if (ReadHostFile(dir / IMAGE_XBE, xbe) && consider(dir, std::move(xbe), nullptr, dir)) return true;
        }
    }
    if (!assets.empty() && ReadHostFile(assets / IMAGE_XBE, xbe) && consider(assets, std::move(xbe), nullptr, assets)) return true;
    for (const fs::path& iso : isos) {
        auto disc = std::make_unique<kernel::Disc>();
        std::string error;
        if (!disc->Open(iso, error)) {
            LOGW("game: %s: %s", iso.string().c_str(), error.c_str());
            continue;
        }
        if (!disc->Load(IMAGE_XBE, xbe)) {
            LOGW("game: %s has no %s", iso.string().c_str(), IMAGE_XBE);
            continue;
        }
        if (consider(iso, std::move(xbe), std::move(disc), assets)) return true;
    }

    if (other_name.empty()) {
        app::TestSafeMessageBoxW(nullptr, kGame.missing, kGame.short_title, MB_ICONERROR);
        return false;
    }
    std::wstring text = other_name.filename().wstring() +
                        L" is a different release of the game than this build was made from, and will most likely "
                        L"crash.\n\nStart it anyway?";
    if (app::TestSafeMessageBoxW(nullptr, text.c_str(), kGame.short_title, MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2) != IDYES) return false;
    game = std::move(other);
    kernel::MountDisc(std::move(other_disc));
    return true;
}

}  // namespace app
